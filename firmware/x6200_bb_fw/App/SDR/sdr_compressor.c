#include "sdr_compressor.h"

#include <math.h>

#include <arm_math.h>

#include "app_event.h"
#include "board_config.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "drv_codec.h"
#include "sdr_common.h"

#define LOG_TAG "app.sdr.compressor"

#define SDR_COMPRESSOR_FS       BOARD_AUDIO_SAMPLE_RATE_HZ
#define SDR_COMPRESSOR_WINDOW   DRV_CODEC_BLOCK_FRAMES

#define SDR_COMPRESSOR_CROSSOVER_HZ        900.0f
#define SDR_COMPRESSOR_CROSSOVER_STAGES    2u

#define SDR_COMPRESSOR_UNITY_DB            (-8.0f)
#define SDR_COMPRESSOR_KNEE_WIDTH_DB       6.0f
#define SDR_COMPRESSOR_RATIO_GATE          0.33f
#define SDR_COMPRESSOR_INV_RATIO_GATE      (1.0f / SDR_COMPRESSOR_RATIO_GATE)
#define SDR_COMPRESSOR_MAX_GATE_SUPPRESSION_DB 40.0f
#define SDR_COMPRESSOR_THRESHOLD_MARGIN_DB 3.0f

#define SDR_COMPRESSOR_TH_LOW_DEFAULT_DB   (-46.0f)
#define SDR_COMPRESSOR_TH_HIGH_DEFAULT_DB  (-51.0f)
#define SDR_COMPRESSOR_RATIO_DEFAULT       4u

#define SDR_COMPRESSOR_ATT_LOW_MS          15.0f
#define SDR_COMPRESSOR_RELEASE_LOW_MS      200.0f
#define SDR_COMPRESSOR_ATT_HIGH_MS         2.0f
#define SDR_COMPRESSOR_RELEASE_HIGH_MS     60.0f

#define SDR_COMPRESSOR_TH_OFFSET_LOW_DB    18.0f
#define SDR_COMPRESSOR_TH_OFFSET_HIGH_DB   12.0f

#define SDR_COMPRESSOR_HIST_BLOCKS         16u
#define SDR_COMPRESSOR_HIST_UPDATE_BLOCKS  (SDR_COMPRESSOR_HIST_BLOCKS / 2u)
#define SDR_COMPRESSOR_NOISE_CREST_DB      13.0f
#define SDR_COMPRESSOR_NOISE_FALL_DB_S     10.0f
#define SDR_COMPRESSOR_NOISE_TRACK_DB_S    0.5f
/* How far the tracker may move a threshold from its default. The rise limit
 * keeps a steady -20 dBFS tone from fading by more than 6 dB, the fall limit
 * bounds the makeup gain: it stops the thresholds at -67 and -72 dB. Lower
 * defaults need a smaller fall limit, or quiet TXIN audio is turned up more. */
#define SDR_COMPRESSOR_TH_RISE_MAX_DB      6.0f
#define SDR_COMPRESSOR_TH_FALL_MAX_DB      21.0f
/* A band this quiet, about one int16 step, is digital silence or dither on
 * TXIN. The codec's own noise is above it once the mic preamp adds 9.5 dB. */
#define SDR_COMPRESSOR_SILENCE_DB          (-90.0f)

typedef struct {
    float sample;
    float power;
} SdrCompressorDelayEntry;

typedef struct {
    SdrCompressorDelayEntry ring[SDR_COMPRESSOR_WINDOW];
    uint32_t                w;
    uint32_t                filled;
    float                   power_sum;
    float                   block_peak;

    float level_comp;
    float level_gate;
    float gain_db;

    float rms_in_db;
    float rms_out_db;
    float applied_db;

    float ratio;
    float threshold_db;
    float knee_db;
    float makeup;
    float makeup_offset;
    float th_low;
    float th_high;
    float x1;
    float gate_c1;
    float gate_c0;
    float comp_c1;
    float comp_c0;
    float knee_c1;
    float knee_c2;
    float knee_c0;

    float    rms_hist[SDR_COMPRESSOR_HIST_BLOCKS];
    float    peak_hist[SDR_COMPRESSOR_HIST_BLOCKS];
    uint32_t hist_i;
    uint32_t hist_blocks;
    float    hist_rms_sum;
    float    th_offset;
    float    fall_step;
    float    track_step;
    float    rms_smooth;
    bool     is_noise;
    bool     eval_pending;

    float attack_alpha;
    float release_alpha;
    float th_default;
} SdrCompressorBand;

typedef struct {
    SdrCompressorBand low;
    SdrCompressorBand high;
    bool              enabled;
} SdrCompressor;

typedef struct {
    uint8_t low;
    uint8_t high;
} SdrCompressorRatioPreset;

typedef struct {
    float threshold_db;
    float knee_db;
    float makeup;
    float th_low;
    float th_high;
    float x1;
    float gate_c1;
    float gate_c0;
    float comp_c1;
    float comp_c0;
    float knee_c2;
    float knee_c1;
    float knee_c0;
} SdrCompressorShape;

static const SdrCompressorRatioPreset s_ratio_presets[] = {
    {  2u,  4u },
    {  4u,  8u },
    {  6u, 10u },
    {  8u, 12u },
    { 10u, 12u },
};

static SdrCompressor s_comp;
static AppRadioMode s_radio_mode = APP_RADIO_MODE_OFF;

static arm_biquad_casd_df1_inst_f32 s_low_inst;
static float s_low_coeffs[SDR_COMPRESSOR_CROSSOVER_STAGES * 5u];
static float s_low_state[SDR_COMPRESSOR_CROSSOVER_STAGES * 4u]
    __attribute__((aligned(32)));

static arm_biquad_casd_df1_inst_f32 s_high_inst;
static float s_high_coeffs[SDR_COMPRESSOR_CROSSOVER_STAGES * 5u];
static float s_high_state[SDR_COMPRESSOR_CROSSOVER_STAGES * 4u]
    __attribute__((aligned(32)));

static float s_low_buf[SDR_COMPRESSOR_WINDOW] __attribute__((aligned(32)));
static float s_high_buf[SDR_COMPRESSOR_WINDOW] __attribute__((aligned(32)));

static float band_curve_at(float ratio, float x, float t)
{
    float inv_ratio = 1.0f / ratio;
    float th_low    = t - SDR_COMPRESSOR_KNEE_WIDTH_DB * 0.5f;
    float th_high   = t + SDR_COMPRESSOR_KNEE_WIDTH_DB * 0.5f;

    if (x < th_low) {
        return t + (x - t) * SDR_COMPRESSOR_INV_RATIO_GATE;
    }
    if (x < th_high) {
        float d      = x - th_low;
        float knee_a = (inv_ratio - SDR_COMPRESSOR_INV_RATIO_GATE) /
                       (2.0f * SDR_COMPRESSOR_KNEE_WIDTH_DB);
        return t + (x - t) * SDR_COMPRESSOR_INV_RATIO_GATE + knee_a * d * d;
    }
    return t + (x - t) * inv_ratio;
}

static float band_makeup(float ratio, float makeup_offset, float t)
{
    return (SDR_COMPRESSOR_UNITY_DB - t) * (1.0f - 1.0f / ratio) +
           makeup_offset;
}

static float band_solve_knee(float ratio, float makeup_offset, float p)
{
    float inv_ratio = 1.0f / ratio;
    float denom     = inv_ratio - SDR_COMPRESSOR_INV_RATIO_GATE;
    float bcoef     = 1.0f - inv_ratio;
    float t         = (p * (1.0f - SDR_COMPRESSOR_INV_RATIO_GATE) -
                       SDR_COMPRESSOR_UNITY_DB * bcoef -
                       makeup_offset) / denom;
    float th_low    = t - SDR_COMPRESSOR_KNEE_WIDTH_DB * 0.5f;

    /* The closed form assumes the unity crossing is on the expander branch;
     * if the knee reaches it, find the crossing numerically. */
    if (p < th_low) {
        return t;
    }

    float lo = -300.0f;
    float hi = 0.0f;
    for (uint32_t i = 0u; i < 32u; i++) {
        float mid = 0.5f * (lo + hi);
        float err = band_curve_at(ratio, p, mid) +
                    band_makeup(ratio, makeup_offset, mid) - p;
        if (err > 0.0f) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5f * (lo + hi);
}

static void band_shape_calc(float ratio, float makeup_offset, float db,
                            SdrCompressorShape *out)
{
    float inv_ratio;
    float u;
    float knee_a;
    float t;

    out->threshold_db = MIN(db, SDR_COMPRESSOR_UNITY_DB -
                                   SDR_COMPRESSOR_THRESHOLD_MARGIN_DB);
    inv_ratio = 1.0f / ratio;
    t         = band_solve_knee(ratio, makeup_offset, out->threshold_db);

    out->knee_db = t;
    out->makeup  = band_makeup(ratio, makeup_offset, t);
    out->th_low  = t - SDR_COMPRESSOR_KNEE_WIDTH_DB * 0.5f;
    out->th_high = t + SDR_COMPRESSOR_KNEE_WIDTH_DB * 0.5f;

    u            = (1.0f - SDR_COMPRESSOR_INV_RATIO_GATE) /
                   (inv_ratio - SDR_COMPRESSOR_INV_RATIO_GATE);
    out->x1      = out->th_low + u * SDR_COMPRESSOR_KNEE_WIDTH_DB;
    knee_a       = (inv_ratio - SDR_COMPRESSOR_INV_RATIO_GATE) /
                   (2.0f * SDR_COMPRESSOR_KNEE_WIDTH_DB);

    out->gate_c1 = SDR_COMPRESSOR_INV_RATIO_GATE;
    out->gate_c0 = t * (1.0f - SDR_COMPRESSOR_INV_RATIO_GATE);
    out->comp_c1 = inv_ratio;
    out->comp_c0 = t * (1.0f - inv_ratio);
    out->knee_c2 = knee_a;
    out->knee_c1 = SDR_COMPRESSOR_INV_RATIO_GATE -
                   2.0f * knee_a * out->th_low;
    out->knee_c0 = t * (1.0f - SDR_COMPRESSOR_INV_RATIO_GATE) +
                   knee_a * out->th_low * out->th_low;
}

static void band_apply_shape(SdrCompressorBand *b,
                             const SdrCompressorShape *shape)
{
    b->threshold_db = shape->threshold_db;
    b->knee_db      = shape->knee_db;
    b->makeup       = shape->makeup;
    b->th_low       = shape->th_low;
    b->th_high      = shape->th_high;
    b->x1           = shape->x1;
    b->gate_c1      = shape->gate_c1;
    b->gate_c0      = shape->gate_c0;
    b->comp_c1      = shape->comp_c1;
    b->comp_c0      = shape->comp_c0;
    b->knee_c2      = shape->knee_c2;
    b->knee_c1      = shape->knee_c1;
    b->knee_c0      = shape->knee_c0;
}

static void band_set_threshold(SdrCompressorBand *b, float db)
{
    SdrCompressorShape shape;

    band_shape_calc(b->ratio, b->makeup_offset, db, &shape);
    band_apply_shape(b, &shape);
}

static void band_update_noise(SdrCompressorBand *b, float rms_smooth,
                              bool is_noise)
{
    float target = rms_smooth + b->th_offset;
    float step;

    /* Digital silence says nothing about the room. Go back to the default
     * rather than hold: speech pushes the threshold up, and when its pauses
     * are silent nothing else brings it down again. */
    if (rms_smooth < SDR_COMPRESSOR_SILENCE_DB) {
        target = b->th_default;
    }
    target = MIN(MAX(target, b->th_default - SDR_COMPRESSOR_TH_FALL_MAX_DB),
                 b->th_default + SDR_COMPRESSOR_TH_RISE_MAX_DB);

    if (is_noise && target < b->threshold_db) {
        step = MAX(-b->fall_step, target - b->threshold_db);
    } else {
        step = target - b->threshold_db;
        step = MIN(MAX(step, -b->track_step), b->track_step);
    }
    band_set_threshold(b, b->threshold_db + step);
}

static void band_push(SdrCompressorBand *b, float val,
                      float *delayed, float *rms_db, bool *valid)
{
    float power   = val * val;
    float abs_val = fabsf(val);
    bool  full    = b->filled >= SDR_COMPRESSOR_WINDOW;

    if (abs_val > b->block_peak) {
        b->block_peak = abs_val;
    }

    if (!full) {
        b->ring[b->w].sample = val;
        b->ring[b->w].power  = power;
        b->power_sum += power;
        b->w++;
        b->filled++;
        if (b->w == SDR_COMPRESSOR_WINDOW) {
            float sum = 0.0f;

            b->w = 0u;
            for (uint32_t k = 0u; k < SDR_COMPRESSOR_WINDOW; k++) {
                sum += b->ring[k].power;
            }
            b->power_sum  = sum;
            b->block_peak = 0.0f;
        }
        *delayed = 0.0f;
        *rms_db  = -120.0f;
        *valid   = false;
        return;
    }

    *delayed = b->ring[b->w].sample;
    b->power_sum += power - b->ring[b->w].power;
    b->ring[b->w].sample = val;
    b->ring[b->w].power  = power;
    b->w++;
    if (b->w == SDR_COMPRESSOR_WINDOW) {
        float sum = 0.0f;
        float rms;
        float peak_db;

        /* Added and subtracted powers round differently, and without this the
         * error stays in the sum for the rest of the over. */
        b->w = 0u;
        for (uint32_t k = 0u; k < SDR_COMPRESSOR_WINDOW; k++) {
            sum += b->ring[k].power;
        }
        b->power_sum = sum;

        rms      = Sdr_Pow2Db(b->power_sum / (float)SDR_COMPRESSOR_WINDOW);
        peak_db  = Sdr_Lin2Db(b->block_peak);
        b->block_peak = 0.0f;

        b->hist_rms_sum += rms - b->rms_hist[b->hist_i];
        b->rms_hist[b->hist_i]  = rms;
        b->peak_hist[b->hist_i] = peak_db;
        b->hist_i = (b->hist_i + 1u) % SDR_COMPRESSOR_HIST_BLOCKS;
        b->hist_blocks++;
        if (b->hist_blocks >= SDR_COMPRESSOR_HIST_UPDATE_BLOCKS) {
            float peak_max = b->peak_hist[0];

            b->hist_blocks = 0u;
            for (uint32_t k = 1u; k < SDR_COMPRESSOR_HIST_BLOCKS; k++) {
                if (b->peak_hist[k] > peak_max) {
                    peak_max = b->peak_hist[k];
                }
            }
            b->rms_smooth   = b->hist_rms_sum /
                              (float)SDR_COMPRESSOR_HIST_BLOCKS;
            b->is_noise     = (peak_max - SDR_COMPRESSOR_NOISE_CREST_DB) <
                              b->rms_smooth;
            b->eval_pending = true;
        }
    }

    *rms_db = Sdr_Pow2Db(b->power_sum / (float)SDR_COMPRESSOR_WINDOW);
    *valid  = true;
}

static float band_apply(SdrCompressorBand *b, float delayed, float rms_db,
                        bool valid)
{
    float gain_comp;
    float gain_gate;
    float comp_change;
    float gate_change;
    float corr_db;

    if (!valid) {
        return 0.0f;
    }

    gain_comp = rms_db;
    gain_gate = rms_db;
    if (rms_db < b->th_low) {
        gain_gate = b->gate_c1 * rms_db + b->gate_c0;
        if (rms_db - gain_gate > SDR_COMPRESSOR_MAX_GATE_SUPPRESSION_DB) {
            gain_gate = rms_db - SDR_COMPRESSOR_MAX_GATE_SUPPRESSION_DB;
        }
    } else if (rms_db < b->th_high) {
        float knee = b->knee_c2 * rms_db * rms_db +
                     b->knee_c1 * rms_db + b->knee_c0;

        if (rms_db < b->x1) {
            gain_gate = knee;
        } else {
            gain_comp = knee;
        }
    } else {
        gain_comp = b->comp_c1 * rms_db + b->comp_c0;
    }

    comp_change = rms_db - gain_comp;
    b->level_comp = MAX(comp_change,
                        (1.0f - b->release_alpha) * b->level_comp +
                            b->release_alpha * comp_change);
    gate_change = rms_db - gain_gate;
    b->level_gate = MIN(gate_change,
                        (1.0f - b->release_alpha) * b->level_gate +
                            b->release_alpha * gate_change);
    b->gain_db = (1.0f - b->attack_alpha) * b->gain_db +
                 b->attack_alpha * (b->level_gate + b->level_comp);

    corr_db = -b->gain_db + b->makeup;
    b->rms_in_db  = rms_db;
    b->applied_db = corr_db;
    b->rms_out_db = rms_db + corr_db;

    return delayed * Sdr_Db2Lin(corr_db);
}

static void band_reset_state(SdrCompressorBand *b)
{
    b->w = 0u;
    b->filled = 0u;
    b->power_sum = 0.0f;
    b->block_peak = 0.0f;
    b->level_comp = 0.0f;
    b->level_gate = 0.0f;
    b->gain_db = 0.0f;
    b->rms_in_db = -120.0f;
    b->rms_out_db = -120.0f;
    b->applied_db = 0.0f;
    b->eval_pending = false;
}

static void band_reset_noise(SdrCompressorBand *b, float ref)
{
    for (uint32_t k = 0u; k < SDR_COMPRESSOR_HIST_BLOCKS; k++) {
        b->rms_hist[k]  = ref;
        b->peak_hist[k] = ref;
    }
    b->hist_i       = 0u;
    b->hist_blocks  = 0u;
    b->hist_rms_sum = ref * (float)SDR_COMPRESSOR_HIST_BLOCKS;
    b->rms_smooth   = ref;
    b->is_noise     = false;
}

static void crossover_design(void)
{
    float w0     = 2.0f * (float)M_PI * SDR_COMPRESSOR_CROSSOVER_HZ /
                   (float)SDR_COMPRESSOR_FS;
    float cos_w0 = cosf(w0);
    float alpha  = sinf(w0) / (2.0f * 0.70710678f);
    float a0     = 1.0f + alpha;
    float a1     = -2.0f * cos_w0;
    float a2     = 1.0f - alpha;
    float lp_b0  = (1.0f - cos_w0) * 0.5f;
    float lp_b1  = 1.0f - cos_w0;
    float hp_b0  = (1.0f + cos_w0) * 0.5f;
    float hp_b1  = -(1.0f + cos_w0);

    for (uint32_t s = 0u; s < SDR_COMPRESSOR_CROSSOVER_STAGES; s++) {
        float *lc = &s_low_coeffs[s * 5u];
        float *hc = &s_high_coeffs[s * 5u];

        lc[0] = lp_b0 / a0;
        lc[1] = lp_b1 / a0;
        lc[2] = lp_b0 / a0;
        lc[3] = -a1 / a0;
        lc[4] = -a2 / a0;

        hc[0] = hp_b0 / a0;
        hc[1] = hp_b1 / a0;
        hc[2] = hp_b0 / a0;
        hc[3] = -a1 / a0;
        hc[4] = -a2 / a0;
    }

    arm_biquad_cascade_df1_init_f32(&s_low_inst,
                                    (uint8_t)SDR_COMPRESSOR_CROSSOVER_STAGES,
                                    s_low_coeffs, s_low_state);
    arm_biquad_cascade_df1_init_f32(&s_high_inst,
                                    (uint8_t)SDR_COMPRESSOR_CROSSOVER_STAGES,
                                    s_high_coeffs, s_high_state);
}

static void crossover_reset(void)
{
    for (uint32_t k = 0u; k < SDR_COMPRESSOR_CROSSOVER_STAGES * 4u; k++) {
        s_low_state[k]  = 0.0f;
        s_high_state[k] = 0.0f;
    }
}

static void reset(void)
{
    band_reset_state(&s_comp.low);
    band_reset_state(&s_comp.high);
    band_reset_noise(&s_comp.low,
                     s_comp.low.threshold_db - s_comp.low.th_offset);
    band_reset_noise(&s_comp.high,
                     s_comp.high.threshold_db - s_comp.high.th_offset);
    crossover_reset();
}

static void band_init(SdrCompressorBand *b, float ratio, float th_default,
                      float th_offset, float att_ms, float rel_ms,
                      float fall_step, float track_step, float makeup_db)
{
    b->ratio         = MAX(ratio, 1.0f);
    b->makeup_offset = makeup_db;
    b->th_offset     = th_offset;
    b->th_default    = th_default;
    b->attack_alpha  = 1.0f - expf(-1000.0f /
                                   (att_ms * (float)SDR_COMPRESSOR_FS));
    b->release_alpha = 1.0f - expf(-1000.0f /
                                   (rel_ms * (float)SDR_COMPRESSOR_FS));
    b->fall_step     = fall_step;
    b->track_step    = track_step;
    band_set_threshold(b, th_default);
}

static void ratio_map(uint8_t ratio, float *low, float *high)
{
    const SdrCompressorRatioPreset *best = &s_ratio_presets[0];
    uint32_t best_diff = 0xFFFFFFFFu;

    for (uint32_t i = 0u;
         i < sizeof(s_ratio_presets) / sizeof(s_ratio_presets[0]); i++) {
        const SdrCompressorRatioPreset *p = &s_ratio_presets[i];
        uint32_t diff = (ratio > p->low) ? (uint32_t)(ratio - p->low)
                                         : (uint32_t)(p->low - ratio);

        if (diff < best_diff) {
            best_diff = diff;
            best      = p;
        }
    }
    *low  = (float)best->low;
    *high = (float)best->high;
}

/* Events subscriptions */

static void on_rx_tx(const AppEventRxTxEvent *evt, void *user) {
    (void)user;
    if (evt->mode != APP_RADIO_MODE_TX && s_radio_mode != evt->mode) {
        /* Reset after TX end */
        uint32_t key = Bsp_Irq_SaveAudio();
        reset();
        Bsp_Irq_RestoreAudio(key);
    }
    s_radio_mode = evt->mode;
}

void Sdr_Compressor_Init(void)
{
    SdrCompressor *c = &s_comp;
    float period = (float)SDR_COMPRESSOR_HIST_UPDATE_BLOCKS *
                   (float)SDR_COMPRESSOR_WINDOW / (float)SDR_COMPRESSOR_FS;
    float fall_step  = SDR_COMPRESSOR_NOISE_FALL_DB_S * period;
    float track_step = SDR_COMPRESSOR_NOISE_TRACK_DB_S * period;
    float low_ratio;
    float high_ratio;

    ratio_map(SDR_COMPRESSOR_RATIO_DEFAULT, &low_ratio, &high_ratio);
    crossover_design();

    band_init(&c->low, low_ratio,
              SDR_COMPRESSOR_TH_LOW_DEFAULT_DB,
              SDR_COMPRESSOR_TH_OFFSET_LOW_DB,
              SDR_COMPRESSOR_ATT_LOW_MS, SDR_COMPRESSOR_RELEASE_LOW_MS,
              fall_step, track_step, 0.0f);
    band_init(&c->high, high_ratio,
              SDR_COMPRESSOR_TH_HIGH_DEFAULT_DB,
              SDR_COMPRESSOR_TH_OFFSET_HIGH_DB,
              SDR_COMPRESSOR_ATT_HIGH_MS, SDR_COMPRESSOR_RELEASE_HIGH_MS,
              fall_step, track_step, -6.0f);

    c->enabled = true;
    reset();

    if (App_Event_SubscribeRxTx(on_rx_tx, NULL)) {
        LOG_ERROR("App_Event_SubscribeRxTx failed");
    }
}

void Sdr_Compressor_SetRatio(uint8_t ratio)
{
    uint32_t           key;
    float              low_ratio;
    float              high_ratio;
    SdrCompressorShape low_shape;
    SdrCompressorShape high_shape;
    float              low_db;
    float              high_db;

    ratio_map(ratio, &low_ratio, &high_ratio);

    key = Bsp_Irq_SaveAudio();
    low_db  = s_comp.low.threshold_db;
    high_db = s_comp.high.threshold_db;
    Bsp_Irq_RestoreAudio(key);

    band_shape_calc(low_ratio, s_comp.low.makeup_offset, low_db, &low_shape);
    band_shape_calc(high_ratio, s_comp.high.makeup_offset, high_db, &high_shape);

    key = Bsp_Irq_SaveAudio();
    s_comp.low.ratio  = low_ratio;
    s_comp.high.ratio = high_ratio;
    band_apply_shape(&s_comp.low, &low_shape);
    band_apply_shape(&s_comp.high, &high_shape);
    Bsp_Irq_RestoreAudio(key);
}

void Sdr_Compressor_Process(float *audio, uint32_t size)
{
    SdrCompressor *c = &s_comp;

    if (!c->enabled || audio == 0 || size == 0u) {
        return;
    }
    if (size != SDR_COMPRESSOR_WINDOW) {
        return;
    }

    arm_biquad_cascade_df1_f32(&s_low_inst, audio, s_low_buf, size);
    arm_biquad_cascade_df1_f32(&s_high_inst, audio, s_high_buf, size);

    for (uint32_t n = 0u; n < size; n++) {
        float d_low;
        float d_high;
        float rms_low;
        float rms_high;
        bool  valid_low;
        bool  valid_high;

        band_push(&c->low, s_low_buf[n], &d_low, &rms_low, &valid_low);
        band_push(&c->high, s_high_buf[n], &d_high, &rms_high, &valid_high);

        if (c->low.eval_pending) {
            bool is_noise = c->low.is_noise && c->high.is_noise;

            band_update_noise(&c->low, c->low.rms_smooth, is_noise);
            band_update_noise(&c->high, c->high.rms_smooth, is_noise);
            c->low.eval_pending  = false;
            c->high.eval_pending = false;
        }

        audio[n] = band_apply(&c->low, d_low, rms_low, valid_low) +
                   band_apply(&c->high, d_high, rms_high, valid_high);
    }
}

void Sdr_Compressor_Enable(bool on)
{
    s_comp.enabled = on;
}

void Sdr_Compressor_GetStats(SdrCompressorStats *out)
{
    uint32_t irq;

    if (out == 0) {
        return;
    }

    irq = Bsp_Irq_SaveAudio();
    out->rms_in_db  = s_comp.low.rms_in_db;
    out->rms_out_db = s_comp.low.rms_out_db;
    out->applied_db = s_comp.low.applied_db;
    out->threshold  = s_comp.low.threshold_db;
    out->enabled    = s_comp.enabled;
    Bsp_Irq_RestoreAudio(irq);
}
