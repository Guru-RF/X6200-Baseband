#include "sdr_nr.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "arm_math.h"

#include "bsp_irq.h"
#include "bsp_log.h"
#include "bsp_memory.h"
#include "bsp_pendsv.h"
#include "bsp_prof.h"
#include "sdr_common.h"
#include "sdr_nn_core.h"
#include "sdr_nr_tables.h"
#include "sdr_spectrum.h"

#define LOG_TAG "app.sdr.nr"

/* CoFi-Lite front-end/back-end on the 24 kHz common RX audio chain: causal STFT
 * with 50% overlap, the network's ERB/LFB features, and a weighted
 * overlap-add inverse. Bins above the model's high limit are dropped. */
#define NR_NFFT     1024u
#define NR_HOP      512u
#define NR_OVERLAP  (NR_NFFT - NR_HOP)

/* Input scaling target: the network was trained with the noise floor near this
 * level in the demodulated-audio (20*log) domain. The scale follows the
 * spectrum noise estimate so the signal keeps that absolute operating point. */
#define NR_GAIN_TARGET_DB (-35.0f)
#define NR_GAIN_LIMIT_DB 30.0f
/* One-pole on the scale in dB, ~0.7 s at the frame rate. */
#define NR_GAIN_SMOOTH 0.03f

#define NR_IN_CAP  (NR_NFFT * 2u)
#define NR_OUT_CAP (NR_NFFT * 2u)
#define NR_OLA_CAP NR_NFFT

#define NR_ERB_FEAT_FLOATS (3u * SDR_NR_ERB_FEAT_BINS)
#define NR_LFB_FEAT_FLOATS (9u * SDR_NR_LFB_BINS)

typedef struct {
    float            *data;
    uint32_t          cap;
    volatile uint32_t w;
    volatile uint32_t r;
} NrRing;

static float s_in_data[NR_IN_CAP]   BSP_RAM_D1_BSS_32;
static float s_out_data[NR_OUT_CAP] BSP_RAM_D1_BSS_32;
static float s_ola_data[NR_OLA_CAP] BSP_RAM_D1_BSS_32;
static float s_w2_data[NR_OLA_CAP]  BSP_RAM_D1_BSS_32;

static float s_signal[NR_NFFT]  BSP_RAM_D1_BSS_32;
static float s_z[NR_NFFT]       BSP_RAM_D1_BSS_32;
static float s_window[NR_NFFT]  BSP_RAM_D1_BSS_32;
static float s_window2[NR_NFFT] BSP_RAM_D1_BSS_32;

static float s_a[SDR_NR_FREQ_BINS]                       BSP_RAM_D1_BSS_32;
static float s_log[SDR_NR_LFB_BINS]                      BSP_RAM_D1_BSS_32;
static float s_ricr[SDR_NR_LFB_BINS]                     BSP_RAM_D1_BSS_32;
static float s_rici[SDR_NR_LFB_BINS]                     BSP_RAM_D1_BSS_32;
static float s_erb_amp[SDR_NR_ERB_FEAT_BINS]             BSP_RAM_D1_BSS_32;
static float s_erb_feat[NR_ERB_FEAT_FLOATS]              BSP_RAM_D1_BSS_32;
static float s_lfb_feat[NR_LFB_FEAT_FLOATS]              BSP_RAM_D1_BSS_32;
static float s_de[SDR_NR_ERB_FEAT_BINS]                  BSP_RAM_D1_BSS_32;
static float s_df[SDR_NR_LFB_BINS]                       BSP_RAM_D1_BSS_32;
static float s_env[SDR_NR_FREQ_BINS]                     BSP_RAM_D1_BSS_32;

/* s_in: written by the ISR (Process), read by the task.
 * s_out: written by the task, read by the ISR (Process).
 * s_ola/s_w2: overlap-add sum and window-power normalizer, task-only. */
static NrRing s_in;
static NrRing s_out;
static NrRing s_ola;
static NrRing s_w2;

static struct {
    arm_rfft_fast_instance_f32 rfft;

    uint32_t N;
    uint32_t hop;
    uint32_t overlap;

    float thr;
    float dry_lin;
    float wet_lin;

    /* Input scale in dB, updated once per frame from the noise estimate. */
    float gain_db;

    bool core_ok;
    volatile bool enabled;
} s_nr;

static inline void nr_ring_put(NrRing *b, float v) {
    b->data[b->w & (b->cap - 1u)] = v;
    b->w++;
}

static inline void nr_ring_add(NrRing *b, float v) {
    b->data[b->w & (b->cap - 1u)] += v;
    b->w++;
}

static inline float nr_ring_get(NrRing *b) {
    float v = b->data[b->r & (b->cap - 1u)];
    b->r++;
    return v;
}

static inline float nr_ring_get_set(NrRing *b, float new_val) {
    uint32_t idx = b->r & (b->cap - 1u);
    float v = b->data[idx];
    b->data[idx] = new_val;
    b->r++;
    return v;
}

static inline void nr_ring_lsr(NrRing *b, uint32_t shift) {
    b->r -= shift;
}

static inline void nr_ring_lsw(NrRing *b, uint32_t shift) {
    b->w -= shift;
}

static inline void nr_ring_reset(NrRing *b) {
    b->w = 0u;
    b->r = 0u;
}

static inline uint32_t nr_ring_ready(const NrRing *b) {
    return (b->w - b->r) & (b->cap - 1u);
}

static void nr_reset_audio(void) {
    nr_ring_reset(&s_in);
    nr_ring_reset(&s_out);
    nr_ring_reset(&s_ola);
    nr_ring_reset(&s_w2);
    arm_fill_f32(0.0f, s_ola_data, NR_OLA_CAP);
    arm_fill_f32(0.0f, s_w2_data, NR_OLA_CAP);
}

/* Update the input scale toward the -35 dB target; hold it while the noise
 * estimate is invalid (TX, retune holdoff, first frame after a resync). */
static void nr_update_gain(void) {
    float target_db;
    float db;

    if (!Sdr_Spectrum_Is_Noise_Valid()) {
        return;
    }

    target_db = NR_GAIN_TARGET_DB - Sdr_Spectrum_Get_Demod_Noise_Est_Db();
    // if (target_db > NR_GAIN_LIMIT_DB) {
    //     target_db = NR_GAIN_LIMIT_DB;
    // } else if (target_db < -NR_GAIN_LIMIT_DB) {
    //     target_db = -NR_GAIN_LIMIT_DB;
    // }

    db = s_nr.gain_db + (target_db - s_nr.gain_db) * NR_GAIN_SMOOTH;
    s_nr.gain_db = db;
}

static void nr_front_end(float g_lin) {
    /* The analysis window runs on the raw signal. The input gain is applied
     * only to the per-bin copy fed to the features, so it sets the network's
     * operating level without touching the spectrum that is synthesized. */
    for (uint32_t i = 0; i < s_nr.N; i++) {
        s_signal[i] = s_window[i] * nr_ring_get(&s_in);
    }
    nr_ring_lsr(&s_in, s_nr.overlap);

    arm_rfft_fast_f32(&s_nr.rfft, s_signal, s_z, 0u);

    /* One-sided spectrum for the model bins above DC; the DC and Nyquist bins
     * are left at zero. Log/ric of the low-frequency slice feed the LFB branch. */
    for (uint32_t f = 1u; f < SDR_NR_FREQ_BINS; f++) {
        float re = s_z[f << 1u] * g_lin;
        float im = s_z[(f << 1u) + 1u] * g_lin;
        float amp = sqrtf(re * re + im * im + 1e-12f);

        s_a[f] = amp;
        if (f < SDR_NR_LFB_BINS) {
            // TODO: retrain for 0.75
            /*
            float u    = sqrtf(amp);
            float d    = u * sqrtf(u);
            */
            float d = 1.0f  / powf(amp, 0.7f);
            s_log[f]  = log10f(amp);
            s_ricr[f] = re * d;
            s_rici[f] = im * d;
        }
    }

    /* ERB: low bins pass through, the rest are merged into triangular bands. */
    for (uint32_t i = 0; i < SDR_NR_ERB_PASS_BINS; i++) {
        s_erb_amp[i] = s_a[i];
    }
    /* The bank is stored packed per band, so each band is one contiguous run. */
    for (uint32_t b = 0u; b < SDR_NR_ERB_BANDS; b++) {
        uint32_t k = (b > 0u)
            ? (Sdr_Nr_ErbBins[b - 1u] - SDR_NR_ERB_PASS_BINS) : 0u;
        float acc = 0.0f;

        for (uint32_t n = Sdr_Nr_ErbOff[b]; n < Sdr_Nr_ErbOff[b + 1u]; n++, k++) {
            acc += Sdr_Nr_ErbW[n] * s_a[SDR_NR_ERB_PASS_BINS + k];
        }
        s_erb_amp[SDR_NR_ERB_PASS_BINS + b] = acc;
    }
    for (uint32_t i = 1u; i < SDR_NR_ERB_FEAT_BINS; i++) {
        s_erb_amp[i] = log10f(s_erb_amp[i]);
    }

    /* Sub-band feature extraction: kernel 3 over frequency, channel-major. */
    for (uint32_t k = 0u; k < 3u; k++) {
        for (uint32_t f = 0u; f < SDR_NR_ERB_FEAT_BINS; f++) {
            int32_t src = (int32_t)f + (int32_t)k - 1;
            s_erb_feat[k * SDR_NR_ERB_FEAT_BINS + f] =
                (src >= 0 && src < (int32_t)SDR_NR_ERB_FEAT_BINS)
                    ? s_erb_amp[src] : 0.0f;
        }
    }

    {
        const float *chan[3] = {s_log, s_ricr, s_rici};

        for (uint32_t c = 0u; c < 3u; c++) {
            for (uint32_t k = 0u; k < 3u; k++) {
                for (uint32_t f = 0u; f < SDR_NR_LFB_BINS; f++) {
                    int32_t src = (int32_t)f + (int32_t)k - 1;
                    s_lfb_feat[(c * 3u + k) * SDR_NR_LFB_BINS + f] =
                        (src >= 0 && src < (int32_t)SDR_NR_LFB_BINS)
                            ? chan[c][src] : 0.0f;
                }
            }
        }
    }
}

/* Expand the network's band masks to FFT bins and apply the LFB gain. Falls
 * back to a unity envelope if the graph is unavailable so audio keeps flowing. */
static void nr_build_env(void) {
    if (!s_nr.core_ok ||
        Sdr_Nn_Core_Run(s_erb_feat, s_lfb_feat, s_de, s_df) != 0) {
        arm_fill_f32(1.0f, s_env, SDR_NR_FREQ_BINS);
        return;
    }

    for (uint32_t i = 0u; i < SDR_NR_ERB_PASS_BINS; i++) {
        s_env[i] = s_de[i];
    }
    /* Scatter each packed band over the same bins; the transpose needed here
     * reuses the band weights, no separate table. */
    arm_fill_f32(0.0f, s_env + SDR_NR_ERB_PASS_BINS, SDR_NR_ERB_HI_BINS);
    for (uint32_t b = 0u; b < SDR_NR_ERB_BANDS; b++) {
        uint32_t k = (b > 0u)
            ? (Sdr_Nr_ErbBins[b - 1u] - SDR_NR_ERB_PASS_BINS) : 0u;
        float band = s_de[SDR_NR_ERB_PASS_BINS + b];

        for (uint32_t n = Sdr_Nr_ErbOff[b]; n < Sdr_Nr_ErbOff[b + 1u]; n++, k++) {
            s_env[SDR_NR_ERB_PASS_BINS + k] += Sdr_Nr_ErbW[n] * band;
        }
    }
    for (uint32_t f = 0u; f < SDR_NR_LFB_BINS; f++) {
        s_env[f] *= s_df[f];
    }
}

static void nr_back_end(void) {
    /* Dry/wet mix with the network mask, in the spectrum; the dry and wet paths
     * share the same analysis/synthesis so their phase stays aligned. DC and
     * Nyquist carry no model mask, so they are zeroed. */
    s_z[0] = 0.0f;
    for (uint32_t f = 1u; f < SDR_NR_FREQ_BINS; f++) {
        float gain = s_nr.dry_lin + s_nr.wet_lin * s_env[f];

        s_z[f << 1u] *= gain;
        s_z[(f << 1u) + 1u] *= gain;
    }

    /* Nyquist sits packed at index 1; drop it and every bin above the model
     * high limit, matching the zero-padded reference spectrum. */
    s_z[1] = 0.0f;
    for (uint32_t idx = 2u * SDR_NR_FREQ_BINS; idx < NR_NFFT; idx++) {
        s_z[idx] = 0.0f;
    }

    arm_rfft_fast_f32(&s_nr.rfft, s_z, s_signal, 1u);

    /* Weighted overlap-add: synthesis window on the frame, normalize by the
     * accumulated window power so the edges are not divided by zero. */
    for (uint32_t i = 0u; i < s_nr.N; i++) {
        nr_ring_add(&s_ola, s_signal[i] * s_window[i]);
        nr_ring_add(&s_w2, s_window2[i]);
    }
    nr_ring_lsw(&s_ola, s_nr.overlap);
    nr_ring_lsw(&s_w2, s_nr.overlap);

    for (uint32_t i = 0u; i < s_nr.hop; i++) {
        float val = nr_ring_get_set(&s_ola, 0.0f);
        float w   = nr_ring_get_set(&s_w2, 0.0f);

        nr_ring_put(&s_out, val / (w > 1e-8f ? w : 1e-8f));
    }
}

static void nr_process_frame(void) {
    float g_lin;

    nr_update_gain();
    g_lin = Sdr_Db2Lin(s_nr.gain_db);

    nr_front_end(g_lin);
    nr_build_env();
    nr_back_end();
}

/* PendSV handler: process full windows from the input ring. The frame cap
 * bounds one entry so a catch-up cannot hold off the lower-priority ISRs. */
static void nr_task(void) {
    BSP_PROF_SECTION_BEGIN(BSP_PROF_SECTION_NR, prof_start);

    for (uint32_t frames = 0u; frames < 2u; frames++) {
        if (nr_ring_ready(&s_in) < NR_NFFT) {
            break;
        }
        nr_process_frame();
    }

    BSP_PROF_SECTION_END(BSP_PROF_SECTION_NR, prof_start);
}

void Sdr_NR_Init(void) {
    int rc;

    s_in.data = s_in_data;
    s_in.cap = NR_IN_CAP;
    s_out.data = s_out_data;
    s_out.cap = NR_OUT_CAP;
    s_ola.data = s_ola_data;
    s_ola.cap = NR_OLA_CAP;
    s_w2.data = s_w2_data;
    s_w2.cap = NR_OLA_CAP;

    arm_rfft_fast_init_1024_f32(&s_nr.rfft);
    s_nr.N = NR_NFFT;
    s_nr.hop = NR_HOP;
    s_nr.overlap = NR_OVERLAP;
    s_nr.gain_db = 0.0f;

    /* Periodic sqrt-Hann analysis/synthesis window; its square is the
     * overlap-add normalizer. */
    for (uint32_t i = 0u; i < NR_NFFT; i++) {
        float hann = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i /
                                       (float)NR_NFFT));
        s_window[i]  = sqrtf(hann);
        s_window2[i] = hann;
    }

    s_nr.thr = -1.0f;
    Sdr_NR_SetThreshold(0.0f);

    nr_reset_audio();
    s_nr.enabled = false;

    rc = Sdr_Nn_Core_Init();
    s_nr.core_ok = (rc == 0);
    if (rc != 0) {
        LOG_ERROR("nn core init failed (%d), nr will pass audio through", rc);
    } else if (Sdr_Nr_ErbBins[0] != SDR_NR_ERB_PASS_BINS ||
               Sdr_Nr_ErbBins[SDR_NR_ERB_BANDS - 1u] !=
                   (SDR_NR_FREQ_BINS - 1u)) {
        LOG_ERROR("erb bin table does not match the front-end layout");
    }

    Bsp_PendSV_Init();
    Bsp_PendSV_Register(nr_task);
}

void Sdr_NR_SetThreshold(float nrthr) {
    float dry_db;
    float dry_lin;
    float dry_pow;
    float wet_lin;
    uint32_t key;

    if (isnan(nrthr)) {
        nrthr = 0.0f;
    } else if (nrthr < 0.0f) {
        nrthr = 0.0f;
    } else if (nrthr > 100.0f) {
        nrthr = 100.0f;
    }
    if (s_nr.thr == nrthr) {
        return;
    }

    /* Split the output power between the dry and the network path: higher
     * threshold keeps less dry, and at 0 the network is fully bypassed. */
    dry_db  = -0.5f * nrthr;
    dry_lin = Sdr_Db2Lin(dry_db);
    dry_pow = dry_lin * dry_lin;
    wet_lin = sqrtf(dry_pow < 1.0f ? 1.0f - dry_pow : 0.0f);

    key = Bsp_Irq_Save();
    s_nr.thr     = nrthr;
    s_nr.dry_lin = dry_lin;
    s_nr.wet_lin = wet_lin;
    Bsp_Irq_Restore(key);
}

void Sdr_NR_SetEnabled(bool enabled) {
    uint32_t key = Bsp_Irq_Save();

    if (enabled != s_nr.enabled) {
        s_nr.enabled = enabled;
        if (!enabled) {
            /* Drop only the audio path; the network's recurrent state is kept
             * so a later enable resumes without re-learning. */
            nr_reset_audio();
        }
    }

    Bsp_Irq_Restore(key);
}

void Sdr_NR_Process(float *samples, uint32_t n) {
    if (samples == 0 || !s_nr.enabled) {
        return;
    }

    for (uint32_t i = 0u; i < n; i++) {
        nr_ring_put(&s_in, samples[i]);

        if (s_out.r != s_out.w) {
            samples[i] = s_out.data[s_out.r & (s_out.cap - 1u)];
            s_out.r++;
        } else {
            samples[i] = 0.0f;
        }
    }

    /* PendSV is below this ISR, so the handler cannot run here and the ready
     * count read is consistent. */
    if (nr_ring_ready(&s_in) >= NR_NFFT) {
        Bsp_PendSV_Trigger();
    }
}
