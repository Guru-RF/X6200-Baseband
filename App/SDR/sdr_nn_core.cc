#include "sdr_nn_core.h"

#include <cstdint>
#include <cstring>
#include <new>

#include "tensorflow/lite/micro/cortex_m_generic/debug_log_callback.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

extern "C" {
#include "bsp_log.h"
#include "bsp_memory.h"
#include "sdr_nr_tables.h"
}

#define LOG_TAG "app.sdr.nn_core"

extern const unsigned char cofilite_model_tflite[];
extern const unsigned int  cofilite_model_tflite_len;

namespace {

/* Arena sized for the core with int16 activations; measured used bytes are
 * logged at init and leave headroom for CMSIS-NN scratch. Placed in RAM_D1 next
 * to the rest of the large non-DMA buffers. */
constexpr size_t   kArenaBytes = 148u * 1024u;
constexpr unsigned kOpCount    = 17u;

constexpr size_t kErbFeatInput = 0u;
constexpr size_t kLfbFeatInput = 1u;
constexpr size_t kDeOutput     = 0u;
constexpr size_t kDfOutput     = 1u;

constexpr size_t kErbFeatFloats = 3u * SDR_NR_ERB_FEAT_BINS;
constexpr size_t kLfbFeatFloats = 9u * SDR_NR_LFB_BINS;
constexpr size_t kDeFloats      = SDR_NR_ERB_FEAT_BINS;
constexpr size_t kDfFloats      = SDR_NR_LFB_BINS;

/* Cache wiring: an output ordinal feeds the matching input ordinal on the next
 * frame. The exported graph keeps the caches out of the graph state, so the
 * firmware owns the int16 copies and feeds them back before each Invoke. */
struct LinkCfg {
    size_t in;
    size_t out;
};

constexpr LinkCfg kLinks[] = {
    {2u, 2u},   {3u, 3u},   {4u, 4u},   {5u, 5u},   {6u, 6u},   {7u, 7u},
    {8u, 8u},   {9u, 9u},   {10u, 10u}, {11u, 11u}, {12u, 12u}, {13u, 13u},
    {14u, 14u}, {15u, 15u}, {16u, 16u}, {17u, 17u}, {18u, 18u}, {19u, 19u},
};
constexpr size_t kLinkCount = sizeof(kLinks) / sizeof(kLinks[0]);

/* Firmware-owned int16 copy of every recurrent cache; sized to the exported
 * graph's total state. Checked at init so a model swap cannot overflow it. */
constexpr size_t kStatePoolElems = 3156u;

struct StateLink {
    TfLiteTensor *in;
    TfLiteTensor *out;
    int16_t      *state;
    size_t        elems;
};

tflite::MicroInterpreter *s_interpreter;
TfLiteTensor *s_lfb_feat;
TfLiteTensor *s_erb_feat;
TfLiteTensor *s_de;
TfLiteTensor *s_df;
StateLink     s_links[kLinkCount];
bool          s_ready;

alignas(16) uint8_t s_arena[kArenaBytes] BSP_RAM_D1_BSS_32;
int16_t s_state_pool[kStatePoolElems] BSP_RAM_D1_BSS_32;
alignas(16) uint8_t s_resolver_storage[sizeof(tflite::MicroMutableOpResolver<kOpCount>)];
alignas(16) uint8_t s_interpreter_storage[sizeof(tflite::MicroInterpreter)];

bool register_ops(tflite::MicroMutableOpResolver<kOpCount> *r) {
    return r->AddAdd() == kTfLiteOk &&
           r->AddConcatenation() == kTfLiteOk &&
           r->AddConv2D() == kTfLiteOk &&
           r->AddDequantize() == kTfLiteOk &&
           r->AddDepthwiseConv2D() == kTfLiteOk &&
           r->AddFullyConnected() == kTfLiteOk &&
           r->AddLogistic() == kTfLiteOk &&
           r->AddMean() == kTfLiteOk &&
           r->AddMul() == kTfLiteOk &&
           r->AddQuantize() == kTfLiteOk &&
           r->AddReshape() == kTfLiteOk &&
           r->AddResizeNearestNeighbor() == kTfLiteOk &&
           r->AddSlice() == kTfLiteOk &&
           r->AddStridedSlice() == kTfLiteOk &&
           r->AddSub() == kTfLiteOk &&
           r->AddTanh() == kTfLiteOk &&
           r->AddTranspose() == kTfLiteOk;
}

bool tensor_is_float(const TfLiteTensor *t, size_t floats) {
    return t != nullptr && t->type == kTfLiteFloat32 &&
           t->bytes == floats * sizeof(float);
}

void load_state(void) {
    for (size_t i = 0; i < kLinkCount; i++) {
        memcpy(s_links[i].in->data.i16, s_links[i].state,
               s_links[i].elems * sizeof(int16_t));
    }
}

void store_state(void) {
    for (size_t i = 0; i < kLinkCount; i++) {
        memcpy(s_links[i].state, s_links[i].out->data.i16,
               s_links[i].elems * sizeof(int16_t));
    }
}

}  // namespace

static void tflm_debug_log(const char *s) {
    if (s[0] == '\r' || s[0] == '\n' || s[0] == '\0') {
        return;
    }
    LOG_WARN("tflm: %s", s);
}

extern "C" int Sdr_Nn_Core_Init(void) {
    const tflite::Model *model;

    s_ready = false;

    RegisterDebugLogCallback(tflm_debug_log);

    model = tflite::GetModel(cofilite_model_tflite);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        LOG_ERROR("model schema %u, expected %u",
                  static_cast<unsigned>(model->version()),
                  static_cast<unsigned>(TFLITE_SCHEMA_VERSION));
        return -1;
    }

    tflite::MicroMutableOpResolver<kOpCount> *resolver =
        new (s_resolver_storage) tflite::MicroMutableOpResolver<kOpCount>();
    if (!register_ops(resolver)) {
        LOG_ERROR("op registration failed");
        return -1;
    }

    s_interpreter = new (s_interpreter_storage) tflite::MicroInterpreter(
        model, *resolver, s_arena, kArenaBytes, nullptr, nullptr);
    if (s_interpreter->AllocateTensors() != kTfLiteOk) {
        LOG_ERROR("allocate tensors failed, arena %u bytes",
                  static_cast<unsigned>(kArenaBytes));
        return -1;
    }
    LOG_INFO("model %u bytes, arena used %u/%u", cofilite_model_tflite_len,
             static_cast<unsigned>(s_interpreter->arena_used_bytes()),
             static_cast<unsigned>(kArenaBytes));

    s_lfb_feat = s_interpreter->input(kLfbFeatInput);
    s_erb_feat = s_interpreter->input(kErbFeatInput);
    s_de       = s_interpreter->output(kDeOutput);
    s_df       = s_interpreter->output(kDfOutput);
    if (!tensor_is_float(s_lfb_feat, kLfbFeatFloats) ||
        !tensor_is_float(s_erb_feat, kErbFeatFloats) ||
        !tensor_is_float(s_de, kDeFloats) || !tensor_is_float(s_df, kDfFloats)) {
        LOG_ERROR("feature tensor shape/type mismatch");
        return -1;
    }

    size_t state_off = 0;
    for (size_t i = 0; i < kLinkCount; i++) {
        TfLiteTensor *in  = s_interpreter->input(kLinks[i].in);
        TfLiteTensor *out = s_interpreter->output(kLinks[i].out);

        if (in == nullptr || out == nullptr ||
            in->type != kTfLiteInt16 || out->type != kTfLiteInt16 ||
            in->bytes != out->bytes) {
            LOG_ERROR("state link %u->%u mismatch",
                      static_cast<unsigned>(kLinks[i].in),
                      static_cast<unsigned>(kLinks[i].out));
            return -1;
        }
        size_t elems = in->bytes / sizeof(int16_t);
        if (state_off + elems > kStatePoolElems) {
            LOG_ERROR("state pool too small, need %u have %u",
                      static_cast<unsigned>(state_off + elems),
                      static_cast<unsigned>(kStatePoolElems));
            return -1;
        }
        s_links[i].in    = in;
        s_links[i].out   = out;
        s_links[i].state = s_state_pool + state_off;
        s_links[i].elems = elems;
        state_off += elems;
        memset(in->data.i16, 0, in->bytes);
        memset(s_links[i].state, 0, elems * sizeof(int16_t));
    }
    memset(s_lfb_feat->data.f, 0, s_lfb_feat->bytes);
    memset(s_erb_feat->data.f, 0, s_erb_feat->bytes);

    s_ready = true;
    return 0;
}

extern "C" int Sdr_Nn_Core_Run(const float *erb_feat, const float *lfb_feat,
                               float *de, float *df) {
    if (!s_ready) {
        return -1;
    }

    memcpy(s_erb_feat->data.f, erb_feat, s_erb_feat->bytes);
    memcpy(s_lfb_feat->data.f, lfb_feat, s_lfb_feat->bytes);
    load_state();

    if (s_interpreter->Invoke() != kTfLiteOk) {
        return -1;
    }

    store_state();
    memcpy(de, s_de->data.f, s_de->bytes);
    memcpy(df, s_df->data.f, s_df->bytes);
    return 0;
}

extern "C" uint32_t Sdr_Nn_Core_Arena_Used(void) {
    return s_ready ? static_cast<uint32_t>(s_interpreter->arena_used_bytes()) : 0u;
}