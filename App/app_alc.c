#include "app_alc.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "app_atu.h"
#include "app_ptt.h"
#include "app_radio_state.h"
#include "app_tx_monitor.h"
#include "board_config.h"
#include "bsp_irq.h"
#include "drv_adc_mon.h"
#include "drv_codec.h"
#include "sdr_common.h"

#define APP_ALC_Q15_ONE ((int32_t)32768)

/* External ALC layer, enabled by default. The compile switch is a stepping stone
 * to a future per-device "external amplifier present" setting. */
#ifndef APP_ALC_EXT_ALC_ENABLE
#define APP_ALC_EXT_ALC_ENABLE 1
#endif

#define APP_ALC_FAST_LIMIT_PERCENT 120u
#define APP_ALC_FAST_HYST_PERCENT 105u
#define APP_ALC_FAST_HOLD_SCANS 16u
#define APP_ALC_ATTACK_DIV 3

#define APP_ALC_RELEASE_STEP ((int32_t)(32768u * 156u / 500000u))
#define APP_ALC_SWR_RELEASE_STEP ((int32_t)(32768u * 156u / 2000000u))

#define APP_ALC_SWR_REF_LIMIT_MW 1000u
#define APP_ALC_SWR_RELEASE_HYST_MW 700u
/* Input power in the normalized IQ domain (mean square of a block), not watts. */
#define APP_ALC_SWR_RELEASE_POW_MIN 0.01f
#define APP_ALC_SWR_HOLD_SCANS 3200u
#define APP_ALC_SWR_ATTACK_COOLDOWN_SCANS 32u

/* External ALC backoff (EXT ALC line): a raw-count profile between the zero
 * anchor and the quantization floor at APP_ALC_EXT_RAW_MIN. Only attenuation is
 * possible, so the power factor is >= 1 and the applied gain never exceeds
 * unity. */
#define APP_ALC_EXT_RAW_ZERO ((2500u * 4096u) / DRV_ADC_MON_VREF_MV)
#define APP_ALC_EXT_RAW_MIN  ((160u * 4096u) / DRV_ADC_MON_VREF_MV)

/* Effective averaging length of the K estimate, in DSP blocks. The window is a
 * leaky (exponentially forgetting) accumulator, so K_est is updated every block
 * and moves smoothly instead of in ~0.5 s steps. */
#define APP_ALC_K_WIN_TAU_BLOCKS 375.0f
#define APP_ALC_K_WIN_DECAY (1.0f - 1.0f / APP_ALC_K_WIN_TAU_BLOCKS)
/* Accumulated weight required before K_est is first published. It is a start
 * gate only: once valid, the window keeps updating while its denominator is
 * positive, so a persistently down-weighted signal cannot freeze K_est. */
#define APP_ALC_K_WIN_TRUST 75.0f
/* Conservative starting transfer estimate, used until the average window has
 * measured the real one. A higher K means more attenuation, so the seeded first
 * blocks are already safe instead of open-loop. */
#define APP_ALC_K_SEED_RATIO 1.5f
#define APP_ALC_K_SEED (BOARD_TX_MAX_POWER_W * APP_ALC_K_SEED_RATIO)
/* The ramp probe reads slightly below the operating-point transfer. One learned
 * ratio corrects the ramp anchor: it opens at APP_ALC_K_RATIO_INIT on a cold unit
 * and is refined once both estimates exist, so the anchor tracks each unit's
 * measured transfer instead of assuming one bias fits all. The switch settle
 * removes the RX/TX preamp transient, so the probe is close to the real transfer
 * and the seed only sits a little above unity; held across bands, never below
 * unity. */
#define APP_ALC_K_RATIO_INIT 1.2f
#define APP_ALC_K_RATIO_ALPHA 0.25f

/* The avg-window estimate may lead the slow drift, but no further than this
 * factor (3 dB, power) from the ramp estimate for the band. */
#define APP_ALC_K_DRIFT_RATIO 2.0f
/* Confidence weighting of the K window. A block's weight falls as its output
 * peak approaches the PA non-linear region (tapering to zero at
 * APP_ALC_K_PEP_HI_RATIO) and as its instantaneous transfer departs from the
 * reference. For a constant envelope the peak is the measured forward power;
 * otherwise it is predicted from the commanded drive and the reference, because
 * the detector's PEP path under-reads fast envelope peaks. First cut, tune on
 * hardware. */
#define APP_ALC_K_PEP_HI_RATIO 1.5f
#define APP_ALC_K_DEV0 0.2f
/* Linear-transfer reference for the K weight: it follows a real transfer
 * increase quickly and a decrease slowly, so compressed blocks cannot drag the
 * reference down with them. */
#define APP_ALC_K_REF_RISE_ALPHA 0.1f
#define APP_ALC_K_REF_FALL_ALPHA (1.0f / 750.0f)
/* Calibration baseline bounds. The upper bound is the explicit headroom for
 * unit spread and temperature over the per-band level table; the lower bound
 * keeps a broken K estimate from muting the drive. */
#define APP_ALC_G_CAL_MIN 0.1f
#define APP_ALC_G_CAL_MAX_DB 3.0f
/* Backoff applied to the calibration gain until the transfer is measured for
 * the current band: a cold start from the seed K overshoots the setpoint, so it
 * begins this far below and climbs through the learned K. */
#define APP_ALC_COLD_BACKOFF_DB 2.0f
/* Slew limit of the calibration gain, dB per second. K_est moves smoothly, but a
 * band recall or a large level correction can still ask for a step in the
 * applied gain. */
#define APP_ALC_G_CAL_SLEW_DB_PER_S 20.0f

/* Slow level limiter: attack on sustained average forward power above the
 * setpoint, release in pauses. The deadband keeps modulated envelopes from
 * breathing around the setpoint. */
#define APP_ALC_SCAN_DT_S ((float)DRV_ADC_MON_SCAN_PERIOD_US * 1.0e-6f)
#define APP_ALC_G_LEVEL_HYST 0.03f
/* The level limiter closes a loop through the 50 ms fwd_avg filter; a much
 * faster attack is underdamped and overshoots the setpoint. */
#define APP_ALC_G_LEVEL_ATTACK_TAU_S 0.05f
/* Release while a weak signal is still present (fwd above the silence floor):
 * the working point must follow a drive reduction quickly. In deep silence
 * (pre-carrier pause, TX gaps) release is much slower so the learned level
 * survives into the next transmission. */
#define APP_ALC_G_LEVEL_RELEASE_TAU_S 1.0f
#define APP_ALC_G_LEVEL_SILENCE_TAU_S 10.0f
#define APP_ALC_G_LEVEL_SILENCE_FRAC 0.05f
#define APP_ALC_G_LEVEL_MIN 0.01f

/* Feed-forward peak limiter: per-sample smoothing in the sample domain plus a
 * look-ahead line of one TX block, so a peak at the start of a block is seen
 * early enough for the attack ramp. */
#define APP_ALC_LOOKAHEAD_SAMPLES DRV_CODEC_BLOCK_FRAMES
#define APP_ALC_G_FAST_ATTACK_SAMPLES 16.0f
#define APP_ALC_G_FAST_RELEASE_SAMPLES 384.0f

/* Clamp window for the per-band level calibration (dBFS). Guards against a held
 * console key overdriving the PA. */
#define APP_ALC_LEVEL_DB_MIN (-40.0f)
#define APP_ALC_LEVEL_DB_MAX (0.0f)
/* Forward-power floor of the detector's low-count region. Only blocks with a
 * measured fwd at or above it are trustworthy; below it the true output is
 * unknown and smaller, so such blocks are excluded from the K window rather than
 * clamped. Do not lower it into the nonlinear region. */
#define APP_ALC_K_MIN_FWD_W 0.3f
/* Input mean power below which the feed-forward model is not applied. */
#define APP_ALC_MIN_IQ_POW 0.03177f
/* Fast limiter headroom over the setpoint, derived from the percent above so
 * the reactive (measured) and feed-forward (predicted) ceilings stay equal. */
#define APP_ALC_FF_LIMIT_RATIO ((float)APP_ALC_FAST_LIMIT_PERCENT / 100.0f)
/* Soft-start ramp length in ADC scans (1 scan = 156 us). It is the probe
 * excitation: longer gives the detector's low-pass time to settle the forward
 * slope, but a CW element is short (a 40 WPM dit is ~30 ms). So the long ramp is
 * used on cold start (K not yet trusted) and for steady non-CW; a trusted CW
 * transmission uses the short one so its first element is not attenuated. */
#define APP_ALC_TX_RAMP_STEPS_LONG  64u
#define APP_ALC_TX_RAMP_STEPS_SHORT 32u
/* Transport delay from the applied drive to the measured forward power, measured
 * on hardware. The prediction is formed on the delayed block that is actually
 * staged, so the look-ahead line does not change this delay. K compares the
 * current fwd against the prediction from that many blocks ago; this matters
 * only on fast level changes (AM/SSB voice). */
#define APP_ALC_K_DELAY_BLOCKS 6u
/* Blocks of TX drive ignored before the first K update. After the drive was
 * absent the delay line holds no TX data, and dividing the detector floor by a
 * near-zero prediction throws K up by orders of magnitude. */
#define APP_ALC_K_SETTLE_BLOCKS 96u

/* Ramp probe. The soft-start gain ramp is only the excitation. The probe buffers
 * the drive and forward amplitudes over the ramp scans and, at the end, takes
 * the per-scan ratio of the forward and drive derivatives as the transfer (the
 * drive is the stronger, known excitation; the rounded onset and a saturating
 * shoulder show up as a changing ratio). The first above-floor forward scan is
 * delayed and lands at an unknown position on the ramp, so the position is swept
 * and the alignment with the most constant ratio is kept. All thresholds are
 * first-cut and tune on hardware. */
/* Scans observed past the ramp end: the detector delays the forward rise, so the
 * window must run past the ramp to cover the whole rise. */
#define APP_ALC_RAMP_TAIL_SCANS 48u
/* Buffered scans: the drive ramp samples plus the delayed forward tail. */
#define APP_ALC_RAMP_BUF_MAX (APP_ALC_TX_RAMP_STEPS_LONG + APP_ALC_RAMP_TAIL_SCANS)
/* Peak-input ripple (max-min)/min above which a modulated envelope disqualifies
 * the measurement for modes that are not known constant. */
#define APP_ALC_RAMP_ENV_RIPPLE_MAX 0.5f
/* Fewest aligned samples an amplitude fit needs to be trusted. */
#define APP_ALC_RAMP_MIN_SAMPLES 4u
/* Detector transport delay, scans: measured on hardware (analysis/fwd_delay.md:
 * tau ~ 6.2 ms ~ 40 scans, stable). The forward is aligned to the drive at this
 * lag; a +-1 scan search around it absorbs per-unit spread. */
#define APP_ALC_FWD_DELAY_SCANS 40u
/* Output falling below the fitted transfer line by more than this fraction ends
 * the fit: transistor saturation bends the forward down from the linear trend. */
#define APP_ALC_RAMP_SAT_TOL 0.2f
/* Observation cap in ADC scans: bounds the probe when no forward rise appears. */
#define APP_ALC_RAMP_MAX_SCANS 512u

typedef enum {
    ALC_TUNE_NONE = 0,
    ALC_TUNE_ATU,
    ALC_TUNE_SWR_SCAN
} AlcTuneOwner;

/* Per-band TX calibration: reference frequency and drive level offset in dBFS.
 * The band is selected by the real TX frequency, not the BPF index (several
 * bands share one filter). Level is calibrated so the input-to-output transfer
 * settles at BOARD_TX_MAX_POWER_W on every band. The measured transfer still
 * includes this offset, so it is learned and cached per band. The array is
 * writable so trims update it in RAM (no persistence); s_band_default keeps the
 * factory values for a reset. */
typedef struct {
    uint32_t freq_hz;
    float    level_db;
} AlcBandCal;

typedef struct {
    volatile float    g_cal;
    volatile float    g_level;
    volatile float    g_fast;
    volatile int32_t  fast_clamp_q15;
    volatile int32_t  swr_clamp_q15;
    volatile int32_t  ext_alc_q15;
    volatile int32_t  gain_rel_q15;
    volatile uint32_t gain_q15;
    volatile uint8_t  active_layer;
} AlcLayers;

typedef struct {
    volatile uint32_t limit_mw;
    volatile float    k_mod;
} AlcSetpoint;

typedef struct {
    volatile bool active;
    AlcTuneOwner  owner;
    uint32_t      saved_limit_mw;
    float         saved_k_mod;
} AlcTune;

typedef struct {
    volatile float fwd_pep_w;
    volatile float fwd_avg_w;
    volatile float fwd_peak_w;
    volatile float ref_avg_w;
    volatile float iq_pow_pk;
    volatile float p_pred;
    volatile float drive_pow_pk;
    float          iq_pow_avg;
    float          pred_pow_avg;
    float          gain_avg;
} AlcMeasure;

/* Leaky energy-weighted K estimate: exponentially forgetting sums of measured
 * fwd and delayed prediction over the trustworthy blocks, so K_est is the
 * weighted fwd/pred ratio and moves smoothly every block. count tracks the
 * effective number of integrated blocks for diagnostics. Filled in the I2S DMA
 * ISR; reset from the transition points under the IRQ lock that covers them. */
typedef struct {
    float    num;
    float    den;
    float    wsum;
    float    count;
} AlcKWindow;

typedef struct {
    volatile float k_est;
    volatile float k_inst;
    volatile float k_ref;
    volatile bool  k_valid;
    volatile bool  k_ref_valid;
    uint32_t       k_settle;
    volatile float k_ratio;
    AlcKWindow     win;
} AlcKState;

typedef struct {
    float    pow[APP_ALC_K_DELAY_BLOCKS];
    uint32_t pos;
} AlcPredDelay;

typedef struct {
    volatile float    tx_ramp;
    float             applied; /* ramp value applied by the last TX block */
    volatile bool     tx_ramp_active;
    volatile bool     armed;   /* ramp started this transmission */
    volatile uint32_t pos;     /* scans into the ramp, for the raised-cosine shape */
    volatile uint32_t steps;   /* ramp length of the current transmission, scans */
} AlcTxRamp;

/* Soft-start ramp probe. Filled in the ADC DMA ISR (App_Alc_Update) at the scan
 * rate; reset from the transition points under the IRQ lock that covers it. */
typedef struct {
    volatile bool active;
    bool          const_env;   /* envelope known constant for this mode */
    uint32_t      elapsed;     /* scans since TX start */
    uint32_t      count;       /* buffered scans (one per drive-ramp scan) */
    /* Per-scan drive and forward amplitudes over the ramp, plus a validity flag
     * for the forward sample (it is only trustworthy above the detector floor).
     * The per-scan derivative ratio is evaluated at the end of the ramp. */
    float         a_drive[APP_ALC_RAMP_BUF_MAX];
    float         a_fwd[APP_ALC_RAMP_BUF_MAX];
    uint8_t       fwd_ok[APP_ALC_RAMP_BUF_MAX];
    /* Input-envelope floor and ceiling over the probe window. Seeded by the first
     * above-floor block so a pre-signal zero cannot pin the minimum. */
    bool          iq_seeded;
    float         iq_min;
    float         iq_max;
} AlcRampProbe;

typedef struct {
    uint32_t          fast_hold;
    uint32_t          swr_hold;
    uint32_t          swr_attack_cooldown;
    volatile uint32_t fast_attacks;
    volatile uint32_t swr_attacks;
    volatile uint32_t slow_blocks;
    volatile uint32_t fast_blocks;
} AlcCounters;

typedef struct {
    bool  active;
    bool  tune;
    float g_level;
    float g_fast;
    float fast_clamp;
    float swr_clamp;
    float ext_alc;
    float p_pred;
    float target_w;
} AlcIndState;

/* TX float-domain stage state: look-ahead line and the smoothed feed-forward
 * gain curve. Filled and consumed in the I2S DMA ISR; reset at TX start, band
 * change, tune/bypass transitions and when silence replaces the stream. */
typedef struct {
    float    i[APP_ALC_LOOKAHEAD_SAMPLES];
    float    q[APP_ALC_LOOKAHEAD_SAMPLES];
    uint32_t pos;
    float    g_smooth;
    float    fast_attack_alpha;
    float    fast_release_alpha;
    float    g_cal_max;
    float    level_attack_alpha;
    float    level_release_alpha;
    float    level_release_silence_alpha;
} AlcTxFloat;

typedef struct {
    uint8_t band_index;
    bool    band_valid;
    float   level_scale;
} AlcBandState;

/* Learned transfer per band: the ramp-probe estimate and the avg-window
 * estimate. Kept per band so returning to a tuned band is immediate instead of
 * re-converging through the avg window. Written from the ADC/I2S DMA ISRs and
 * read across them, hence volatile. */
typedef struct {
    volatile float k_ramp;
    volatile bool  k_ramp_valid;
    volatile float k_est;
    volatile bool  k_est_valid;
} AlcBandK;

static const AlcBandCal s_band_default[APP_ALC_BAND_COUNT] = {
    {  1900000u, -16.3f },
    {  3700000u, -19.5f },
    {  5360000u, -19.0f },
    {  7100000u, -18.6f },
    { 10100000u, -16.7f },
    { 14200000u, -16.9f },
    { 18100000u, -17.9f },
    { 21200000u, -17.6f },
    { 24900000u, -15.7f },
    { 28500000u, -15.0f },
    { 51000000u, -8.0f },
};

static AlcBandCal    s_band[APP_ALC_BAND_COUNT];
static AlcBandState  s_band_state;
static AlcBandK      s_band_k[APP_ALC_BAND_COUNT];

static AlcLayers     s_layers;
static AlcSetpoint   s_setpoint;
static AlcTune       s_tune;
static AlcMeasure    s_measure;
static AlcKState     s_k;
static AlcPredDelay  s_delay;
static AlcTxRamp     s_tx_ramp;
static AlcRampProbe  s_ramp;
static AlcCounters   s_counters;
static AlcTxFloat    s_tx_f;

/* Internals of the last ramp-probe finalize, consumed by the logging probe
 * (APP_ALC_PROBE). Not reset between transmissions. */
static struct {
    volatile float    s_d;
    volatile float    s_f;
    volatile float    ripple;
    volatile bool     env_ok;
    volatile uint32_t tau;
    volatile uint32_t floor;
    volatile uint32_t run;
} s_ramp_info;

static volatile bool          s_bypass;
static volatile AppPttSource  s_bypass_source;
static volatile AppPttSource  s_tx_source;
static volatile bool          s_tx_active;
static volatile bool          s_tx_const_env;

static uint32_t isqrt_u32(uint32_t x) {
    uint32_t res = 0u;
    uint32_t bit = 1u << 30;

    while (bit > x) {
        bit >>= 2;
    }
    while (bit != 0u) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

/* Move toward target with the fixed 1/3 attack rate. Only used above a limit,
 * where target is always below current: never increase the gain here. */
static int32_t alc_attack(int32_t current, int32_t target) {
    int32_t next;

    if (target >= current) {
        return current;
    }
    next = current - (current - target + APP_ALC_ATTACK_DIV - 1) /
                         APP_ALC_ATTACK_DIV;
    if (next < 0) {
        next = 0;
    }
    return next;
}

static uint32_t watts_to_mw(float w) {
    if (!(w > 0.0f)) {
        return 0u;
    }
    return (uint32_t)(w * 1000.0f);
}

/* Full scale 25 dB, 0 = unity gain (no limitation); a zero factor is full
 * limitation, not the "muted" state of the raw gain. */
static float alc_level_from_factor(float factor) {
    float db;

    if (!(factor > 0.0f)) {
        return 25.0f;
    }
    if (factor >= 1.0f) {
        return 0.0f;
    }
    db = -20.0f * log10f(factor);
    if (db >= 25.0f) {
        return 25.0f;
    }
    return db;
}

static bool alc_bypass_active_locked(void) {
    return s_bypass && s_bypass_source != APP_PTT_SOURCE_NONE &&
           s_tx_source == s_bypass_source;
}

static void alc_indicator_read_locked(AlcIndState *st) {
    st->active = !alc_bypass_active_locked() && !s_tx_ramp.tx_ramp_active;
    st->tune = s_tune.active;
    st->g_level = s_layers.g_level;
    st->g_fast = s_layers.g_fast;
    st->fast_clamp =
        (float)s_layers.fast_clamp_q15 / (float)APP_ALC_Q15_ONE;
    st->swr_clamp = (float)s_layers.swr_clamp_q15 / (float)APP_ALC_Q15_ONE;
#if APP_ALC_EXT_ALC_ENABLE
    st->ext_alc = (float)s_layers.ext_alc_q15 / (float)APP_ALC_Q15_ONE;
#else
    st->ext_alc = 1.0f;
#endif
    st->p_pred   = s_measure.p_pred;
    st->target_w = (float)s_setpoint.limit_mw * 0.001f;
}

static float alc_indicator_calc(const AlcIndState *st,
                                float *overdrive_level, float *swr_level,
                                float *ext_level) {
    float od  = 0.0f;
    float swr = 0.0f;
    float ext = 0.0f;
    float total;
    float g_limit;
    float g_over;

    if (!st->active) {
        if (overdrive_level != 0) {
            *overdrive_level = 0.0f;
        }
        if (swr_level != 0) {
            *swr_level = 0.0f;
        }
        if (ext_level != 0) {
            *ext_level = 0.0f;
        }
        return 0.0f;
    }

    g_limit = (st->g_level < st->fast_clamp) ? st->g_level : st->fast_clamp;
    if (st->g_fast < g_limit) {
        g_limit = st->g_fast;
    }
    if (!(g_limit > 0.0f)) {
        od = 25.0f;
    } else {
        g_over = g_limit;
        if (g_over > 1.0f) {
            g_over = 1.0f;
        }
        od = alc_level_from_factor(g_over);
    }

    if (st->p_pred > st->target_w && st->p_pred > 0.0f &&
        st->target_w > 0.0f) {
        od += alc_level_from_factor(sqrtf(st->target_w / st->p_pred));
        if (od > 25.0f) {
            od = 25.0f;
        }
    }

    if (!st->tune) {
        swr = alc_level_from_factor(st->swr_clamp);
        ext = alc_level_from_factor(st->ext_alc);
    }

    total = (od > swr) ? od : swr;
    if (ext > total) {
        total = ext;
    }

    if (overdrive_level != 0) {
        *overdrive_level = od;
    }
    if (swr_level != 0) {
        *swr_level = swr;
    }
    if (ext_level != 0) {
        *ext_level = ext;
    }
    return total;
}

/* Pure function: safe to call outside the IRQ lock. */
static uint8_t alc_band_from_freq(uint32_t freq_hz) {
    for (uint8_t i = 0u; i + 1u < APP_ALC_BAND_COUNT; i++) {
        uint32_t mid = (s_band[i].freq_hz + s_band[i + 1u].freq_hz) / 2u;

        if (freq_hz < mid) {
            return i;
        }
    }
    return APP_ALC_BAND_COUNT - 1u;
}

/* Called from transition points that already hold the IRQ lock covering the
 * I2S DMA ISR that fills the window. */
static void alc_k_window_reset(void) {
    s_k.win.num   = 0.0f;
    s_k.win.den   = 0.0f;
    s_k.win.wsum  = 0.0f;
    s_k.win.count = 0.0f;
}

/* Save the current band's avg-window estimate into its per-band slot.
 * Called under the IRQ lock from the band-change transition. */
static void alc_band_k_store(void) {
    uint8_t b = s_band_state.band_index;

    if (s_band_state.band_valid && b < APP_ALC_BAND_COUNT) {
        s_band_k[b].k_est       = s_k.k_est;
        s_band_k[b].k_est_valid = s_k.k_valid;
    }
}

static void alc_band_k_recall(uint8_t band) {
    if (band < APP_ALC_BAND_COUNT && s_band_k[band].k_est_valid) {
        s_k.k_est   = s_band_k[band].k_est;
        s_k.k_valid = true;
    } else {
        s_k.k_est   = APP_ALC_K_SEED;
        s_k.k_valid = false;
    }
    s_k.k_ref_valid = false;
}

/* The band's ramp estimate corrected by the learned bias ratio; 0 when the band
 * has no ramp estimate yet. */
static float alc_k_ramp_anchor(uint8_t band) {
    if (band < APP_ALC_BAND_COUNT && s_band_k[band].k_ramp_valid &&
        s_band_k[band].k_ramp > 0.0f) {
        return s_band_k[band].k_ramp * s_k.k_ratio;
    }
    return 0.0f;
}

/* Linear-transfer reference used by the K weight. Until the first measured
 * block it falls back to the band's corrected ramp estimate, then to the seed. */
static float alc_k_ref_get(void) {
    float anchor = alc_k_ramp_anchor(s_band_state.band_index);

    if (s_k.k_ref_valid) {
        return s_k.k_ref;
    }
    if (anchor > 0.0f) {
        return anchor;
    }
    return APP_ALC_K_SEED;
}

/* Fold the measured transfer into the ramp-anchor ratio once both estimates are
 * available; the ratio never drops below unity (the ramp underestimates). */
static void alc_k_ratio_track(void) {
    uint8_t band = s_band_state.band_index;

    if (s_k.k_valid && s_k.k_est > 0.0f &&
        band < APP_ALC_BAND_COUNT && s_band_k[band].k_ramp_valid &&
        s_band_k[band].k_ramp > 0.0f) {
        float r = s_k.k_est / s_band_k[band].k_ramp;

        if (r < 1.0f) {
            r = 1.0f;
        }
        s_k.k_ratio += APP_ALC_K_RATIO_ALPHA * (r - s_k.k_ratio);
        if (s_k.k_ratio < 1.0f) {
            s_k.k_ratio = 1.0f;
        }
    }
}

static void alc_k_ref_track(float k_inst) {
    if (!(k_inst > 0.0f)) {
        return;
    }
    if (!s_k.k_ref_valid) {
        s_k.k_ref       = k_inst;
        s_k.k_ref_valid = true;
        return;
    }
    if (k_inst > s_k.k_ref) {
        s_k.k_ref += APP_ALC_K_REF_RISE_ALPHA * (k_inst - s_k.k_ref);
    } else {
        s_k.k_ref += APP_ALC_K_REF_FALL_ALPHA * (k_inst - s_k.k_ref);
    }
}

/* K used by the feed-forward model: the avg estimate bounded ±3 dB around the
 * band's corrected ramp estimate. */
static float alc_k_used(void) {
    float k_used = s_k.k_est;
    float anchor = alc_k_ramp_anchor(s_band_state.band_index);

    if (anchor > 0.0f) {
        float k_lo = anchor / APP_ALC_K_DRIFT_RATIO;
        float k_hi = anchor * APP_ALC_K_DRIFT_RATIO;

        if (k_used < k_lo) {
            k_used = k_lo;
        } else if (k_used > k_hi) {
            k_used = k_hi;
        }
    }
    return k_used;
}

/* Calibration baseline: sqrt(MAX/K) with the bounded K estimate, clamped between
 * the lower drive floor and the explicit headroom above unity. */
static float alc_g_cal_target(void) {
    float k_used = alc_k_used();
    float g;
    float g_max = Sdr_Db2Lin(APP_ALC_G_CAL_MAX_DB);

    if (!(k_used > 0.0f)) {
        return 1.0f;
    }
    g = sqrtf(BOARD_TX_MAX_POWER_W / k_used);
    if (!s_k.k_valid) {
        g *= Sdr_Db2Lin(-APP_ALC_COLD_BACKOFF_DB);
    }
    if (!(g > APP_ALC_G_CAL_MIN)) {
        g = APP_ALC_G_CAL_MIN;
    } else if (g > g_max) {
        g = g_max;
    }
    return g;
}

/* Minimum of the relative limiter layers (calibration independent) and the
 * layer that produced it. The tune modes ignore SWR and external ALC. */
static float alc_base_limiter(uint8_t *layer_out) {
    float   g = 1.0f;
    float   layer_g;
    uint8_t layer = APP_ALC_LAYER_NONE;

    if (s_layers.g_level < g) {
        g     = s_layers.g_level;
        layer = APP_ALC_LAYER_LEVEL;
    }
    layer_g = (float)s_layers.fast_clamp_q15 / (float)APP_ALC_Q15_ONE;
    if (layer_g < g) {
        g     = layer_g;
        layer = APP_ALC_LAYER_FAST_CLAMP;
    }
    /* The SWR clamp is skipped during a tune mode (ATU/SWR scan): a mismatched
     * network is the normal starting point and would otherwise strangle the tune
     * carrier. */
    if (!s_tune.active) {
        layer_g = (float)s_layers.swr_clamp_q15 / (float)APP_ALC_Q15_ONE;
        if (layer_g < g) {
            g     = layer_g;
            layer = APP_ALC_LAYER_SWR_CLAMP;
        }
    }
    /* The external ALC line is a power-backoff command from the amplifier (a
     * lower voltage asks for more attenuation). Skipped during a tune mode, like
     * the SWR clamp: the tune carrier must ignore it. */
#if APP_ALC_EXT_ALC_ENABLE
    if (!s_tune.active) {
        layer_g = (float)s_layers.ext_alc_q15 / (float)APP_ALC_Q15_ONE;
        if (layer_g < g) {
            g     = layer_g;
            layer = APP_ALC_LAYER_EXT;
        }
    }
#endif
    if (layer_out != 0) {
        *layer_out = layer;
    }
    return g;
}

static void alc_reset_tx_delay_locked(void) {
    for (uint32_t idx = 0u; idx < APP_ALC_LOOKAHEAD_SAMPLES; idx++) {
        s_tx_f.i[idx] = 0.0f;
        s_tx_f.q[idx] = 0.0f;
    }
    s_tx_f.pos = 0u;
}

static void alc_reset_tx_fast_locked(void) {
    s_tx_f.g_smooth = 1.0f;
    s_layers.g_fast = 1.0f;
}

static void alc_reset_tx_stream_locked(void) {
    alc_reset_tx_delay_locked();
    alc_reset_tx_fast_locked();
}

static void alc_reset_level_locked(void) {
    s_layers.g_level = 1.0f;
}

static void alc_bypass_enter_locked(void) {
    s_layers.gain_q15     = (uint32_t)APP_ALC_Q15_ONE;
    s_layers.gain_rel_q15 = APP_ALC_Q15_ONE;
    alc_reset_tx_delay_locked();
}

static void alc_bypass_leave_locked(void) {
    alc_reset_level_locked();
    alc_reset_tx_stream_locked();
    s_layers.fast_clamp_q15 = APP_ALC_Q15_ONE;
    s_layers.swr_clamp_q15  = APP_ALC_Q15_ONE;
    s_layers.ext_alc_q15    = APP_ALC_Q15_ONE;
}

static void tune_enter(AlcTuneOwner owner, float power_w) {
    float k_mod = sqrtf(power_w / BOARD_TX_MAX_POWER_W);

    if (k_mod > 1.0f) {
        k_mod = 1.0f;
    }
    s_tune.saved_limit_mw = s_setpoint.limit_mw;
    s_tune.saved_k_mod    = s_setpoint.k_mod;
    s_setpoint.limit_mw   = (uint32_t)(power_w * 1000.0f + 0.5f);
    s_setpoint.k_mod      = k_mod;
    s_tune.owner          = owner;
    s_tune.active         = true;
    alc_reset_level_locked();
    alc_k_window_reset();
}

static void tune_leave(void) {
    s_setpoint.limit_mw = s_tune.saved_limit_mw;
    s_setpoint.k_mod    = s_tune.saved_k_mod;
    s_tune.owner        = ALC_TUNE_NONE;
    s_tune.active       = false;
    alc_reset_level_locked();
    alc_k_window_reset();
}

/* Modes whose TX envelope is known constant, so the ramp applicability test can
 * be skipped. Tune and bypass are handled separately (the probe does not run). */
static bool alc_ramp_mode_const_env(SdrModulation mode) {
    switch (mode) {
    case SDR_MOD_CW:
    case SDR_MOD_CWR:
    case SDR_MOD_NFM:
        return true;
    default:
        return false;
    }
}

/* CW/CWR key per element, so the soft-start ramp must fit inside one element. */
static bool alc_ramp_mode_cw(SdrModulation mode) {
    return mode == SDR_MOD_CW || mode == SDR_MOD_CWR;
}

/* Arm the ramp probe for a new transmission. Runs under the IRQ lock that
 * covers the ADC DMA ISR that fills it. */
static void alc_ramp_probe_reset(bool const_env) {
    s_ramp.active       = true;
    s_ramp.const_env    = const_env;
    s_ramp.elapsed      = 0u;
    s_ramp.count        = 0u;
    for (uint32_t k = 0u; k < APP_ALC_RAMP_BUF_MAX; k++) {
        s_ramp.a_drive[k] = 0.0f;
        s_ramp.a_fwd[k]   = 0.0f;
        s_ramp.fwd_ok[k]  = 0u;
    }
    s_ramp.iq_seeded    = false;
    s_ramp.iq_min       = 0.0f;
    s_ramp.iq_max       = 0.0f;
}

/* Close the ramp probe: the drive ramp excites the PA and the forward is its
 * delayed response, so with the forward aligned to the drive at the transport lag
 * the two amplitudes are proportional (a_fwd = T * a_drive) across the linear
 * region. Every above-floor sample is regressed least-squares up to the point
 * where the dependency breaks (transistor saturation) or the ramp ends; the slope
 * T is the amplitude transfer, its square is K. A +-1 scan lag search around the
 * measured delay absorbs per-unit spread. Applies the applicability test and
 * stashes the per-band result. Runs in the ADC DMA ISR (or under the IRQ lock
 * from App_Alc_NotifyTxStop). */
static void alc_ramp_probe_finalize(void) {
    uint32_t n       = s_ramp.count;
    uint32_t ramp_n  = (s_tx_ramp.steps < n) ? s_tx_ramp.steps : n;
    uint32_t first   = n;
    uint32_t lag     = APP_ALC_FWD_DELAY_SCANS;
    uint32_t floor   = 0u;
    uint32_t run_len = 0u;
    float    k_ramp  = 0.0f;
    float    s_d     = 0.0f;
    float    s_f     = 0.0f;
    float    ripple  = 0.0f;
    bool     env_ok;
    bool     valid;
    uint32_t i;

    s_ramp.active = false;

    for (i = 0u; i < n; i++) {
        if (s_ramp.fwd_ok[i]) {
            first = i;
            break;
        }
    }

    if (first < n && first > lag) {
        float    best_err = 0.0f;
        uint32_t best_lag = 0u;
        float    best_T   = 0.0f;
        float    best_dm  = 0.0f;
        uint32_t best_cnt = 0u;
        uint32_t l;

        for (l = (lag > 1u) ? lag - 1u : 1u; l <= lag + 1u; l++) {
            float    sdd = 0.0f, sdf = 0.0f, sff = 0.0f;
            uint32_t cnt = 0u;
            uint32_t j;

            if (l >= ramp_n) {
                break;
            }
            for (j = first; j < n; j++) {
                int32_t m;
                float   d, f;

                if (!s_ramp.fwd_ok[j]) {
                    continue;
                }
                m = (int32_t)j - (int32_t)l;
                if (m < 1 || (uint32_t)m >= ramp_n) {
                    break;   /* ramp ended: no more aligned drive to compare */
                }
                d = s_ramp.a_drive[m];
                f = s_ramp.a_fwd[j];
                if (!(d > 0.0f) || !(f > 0.0f)) {
                    continue;
                }
                if (cnt >= APP_ALC_RAMP_MIN_SAMPLES && sdd > 0.0f) {
                    float t = sdf / sdd;

                    if (f < t * d * (1.0f - APP_ALC_RAMP_SAT_TOL)) {
                        break;   /* saturation: forward bent down from the line */
                    }
                }
                sdd += d * d;
                sdf += d * f;
                sff += f * f;
                cnt++;
            }
            if (cnt >= APP_ALC_RAMP_MIN_SAMPLES && sdd > 0.0f && sff > 0.0f) {
                float T   = sdf / sdd;
                float e   = sff - 2.0f * T * sdf + T * T * sdd;
                float err;

                if (e < 0.0f) {
                    e = 0.0f;
                }
                err = sqrtf(e) / sqrtf(sff);
                if (best_cnt == 0u || err < best_err) {
                    best_err = err;
                    best_lag = l;
                    best_T   = T;
                    best_cnt = cnt;
                    best_dm  = sqrtf(sdd / (float)cnt);
                }
            }
        }

        if (best_cnt != 0u) {
            lag     = best_lag;
            floor   = first - lag;
            k_ramp  = best_T * best_T;
            s_f     = best_T;
            s_d     = best_dm;
            run_len = best_cnt;
        }
    }

    if (s_ramp.iq_min > 0.0f) {
        ripple = (s_ramp.iq_max - s_ramp.iq_min) / s_ramp.iq_min;
    }
    env_ok = s_ramp.const_env ||
             (s_ramp.iq_seeded && s_ramp.iq_min > APP_ALC_MIN_IQ_POW &&
              ripple < APP_ALC_RAMP_ENV_RIPPLE_MAX);
    /* Snapshot the finalize internals for the diagnostic probe. */
    s_ramp_info.s_d    = s_d;
    s_ramp_info.s_f    = s_f;
    s_ramp_info.ripple = ripple;
    s_ramp_info.env_ok = env_ok;
    s_ramp_info.tau    = lag;
    s_ramp_info.floor  = floor;
    s_ramp_info.run    = run_len;
    valid = (k_ramp > 0.0f) && env_ok;
    if (valid && s_band_state.band_index < APP_ALC_BAND_COUNT &&
        s_tx_ramp.steps == APP_ALC_TX_RAMP_STEPS_LONG) {
        uint8_t b = s_band_state.band_index;

        s_band_k[b].k_ramp       = k_ramp;
        s_band_k[b].k_ramp_valid = true;
    }
}

void App_Alc_Init(void) {
    s_setpoint.limit_mw     = (uint32_t)(BOARD_TX_MIN_POWER_W * 1000.0f + 0.5f);
    s_setpoint.k_mod        =
        sqrtf(BOARD_TX_MIN_POWER_W / BOARD_TX_MAX_POWER_W);
    s_layers.g_cal          = 1.0f;
    s_layers.g_level        = 1.0f;
    s_layers.g_fast         = 1.0f;
    s_layers.fast_clamp_q15 = APP_ALC_Q15_ONE;
    s_layers.swr_clamp_q15  = APP_ALC_Q15_ONE;
    s_layers.ext_alc_q15    = APP_ALC_Q15_ONE;
    s_layers.gain_rel_q15   = APP_ALC_Q15_ONE;
    s_layers.gain_q15       = 0u;
    s_layers.active_layer   = APP_ALC_LAYER_NONE;
    s_tx_f.fast_attack_alpha =
        1.0f - expf(-1.0f / APP_ALC_G_FAST_ATTACK_SAMPLES);
    s_tx_f.fast_release_alpha =
        1.0f - expf(-1.0f / APP_ALC_G_FAST_RELEASE_SAMPLES);
    s_tx_f.g_cal_max = Sdr_Db2Lin(APP_ALC_G_CAL_MAX_DB);
    s_tx_f.level_attack_alpha =
        1.0f - expf(-APP_ALC_SCAN_DT_S / APP_ALC_G_LEVEL_ATTACK_TAU_S);
    s_tx_f.level_release_alpha =
        1.0f - expf(-APP_ALC_SCAN_DT_S / APP_ALC_G_LEVEL_RELEASE_TAU_S);
    s_tx_f.level_release_silence_alpha =
        1.0f - expf(-APP_ALC_SCAN_DT_S / APP_ALC_G_LEVEL_SILENCE_TAU_S);
    alc_reset_tx_stream_locked();
    s_k.k_est               = APP_ALC_K_SEED;
    s_k.k_inst              = 0.0f;
    s_k.k_ref               = APP_ALC_K_SEED;
    s_k.k_valid             = false;
    s_k.k_ref_valid         = false;
    s_k.k_settle            = 0u;
    s_k.k_ratio             = APP_ALC_K_RATIO_INIT;
    alc_k_window_reset();
    for (uint32_t idx = 0u; idx < APP_ALC_K_DELAY_BLOCKS; idx++) {
        s_delay.pow[idx] = 0.0f;
    }
    s_delay.pos             = 0u;
    s_measure.p_pred        = 0.0f;
    s_measure.iq_pow_pk     = 0.0f;
    s_measure.drive_pow_pk  = 0.0f;
    s_measure.fwd_pep_w     = 0.0f;
    s_measure.fwd_avg_w     = 0.0f;
    s_measure.fwd_peak_w    = 0.0f;
    s_measure.ref_avg_w     = 0.0f;
    s_measure.iq_pow_avg    = 0.0f;
    s_measure.pred_pow_avg  = 0.0f;
    s_measure.gain_avg      = 1.0f;
    s_tx_ramp.tx_ramp        = 1.0f;
    s_tx_ramp.applied        = 1.0f;
    s_tx_ramp.tx_ramp_active = false;
    s_tx_ramp.armed          = false;
    s_tx_ramp.pos            = 0u;
    s_tx_ramp.steps          = APP_ALC_TX_RAMP_STEPS_LONG;
    s_bypass                 = false;
    s_bypass_source          = APP_PTT_SOURCE_NONE;
    s_tx_source              = APP_PTT_SOURCE_NONE;
    s_tx_active              = false;
    s_tx_const_env           = false;
    alc_ramp_probe_reset(false);
    s_ramp.active            = false;
    s_counters.fast_hold           = 0u;
    s_counters.swr_hold            = 0u;
    s_counters.swr_attack_cooldown = 0u;
    s_counters.fast_attacks        = 0u;
    s_counters.swr_attacks         = 0u;
    s_counters.slow_blocks         = 0u;
    s_counters.fast_blocks         = 0u;
    s_tune.active            = false;
    s_tune.owner             = ALC_TUNE_NONE;
    s_tune.saved_limit_mw    = 0u;
    s_tune.saved_k_mod       = 0.0f;
    s_band_state.band_index  = 0u;
    s_band_state.band_valid  = false;
    s_band_state.level_scale = 1.0f;
    for (uint32_t idx = 0u; idx < APP_ALC_BAND_COUNT; idx++) {
        s_band[idx] = s_band_default[idx];
        s_band_k[idx].k_ramp       = 0.0f;
        s_band_k[idx].k_ramp_valid = false;
        s_band_k[idx].k_est        = 0.0f;
        s_band_k[idx].k_est_valid  = false;
    }
}

void App_Alc_SetPowerLimit(float txpwr_w) {
    float    k_mod;
    uint32_t irq;

    if (!(txpwr_w >= BOARD_TX_MIN_POWER_W)) {
        txpwr_w = BOARD_TX_MIN_POWER_W;
    } else if (txpwr_w > BOARD_TX_MAX_POWER_W) {
        txpwr_w = BOARD_TX_MAX_POWER_W;
    }
    k_mod = sqrtf(txpwr_w / BOARD_TX_MAX_POWER_W);

    irq = Bsp_Irq_Save();
    if (s_tune.active) {
        s_tune.saved_limit_mw = (uint32_t)(txpwr_w * 1000.0f + 0.5f);
        s_tune.saved_k_mod    = k_mod;
        Bsp_Irq_Restore(irq);
        return;
    }
    s_setpoint.limit_mw = (uint32_t)(txpwr_w * 1000.0f + 0.5f);
    s_setpoint.k_mod    = k_mod;
    Bsp_Irq_Restore(irq);
}

/* Confidence of one K-window block: unity on a linear block, falling as the
 * block's output peak nears the PA non-linear region and as its instantaneous
 * transfer falls below the reference. Only the low side is weighted: saturation
 * lowers the transfer, while a high outlier is rare and harmless under the
 * energy weighting, and down-weighting the linear blocks relative to a stale
 * reference would stall convergence. For a constant envelope the peak is the
 * measured forward power; otherwise it is predicted from the exact IQ peak
 * (K * iq_pk * k_mod^2 * gain^2), because the detector's PEP path is low-pass
 * (~250-300 Hz) and under-reads fast envelope peaks. k_ref = 0 disables the
 * transfer term. */
static float alc_k_block_weight(float k_inst, float out_peak_w, float k_ref) {
    float w_p;
    float w_k = 1.0f;
    float x   = out_peak_w / BOARD_TX_MAX_POWER_W;

    if (x >= APP_ALC_K_PEP_HI_RATIO) {
        w_p = 0.0f;
    } else if (x > 1.0f) {
        w_p = (APP_ALC_K_PEP_HI_RATIO - x) / (APP_ALC_K_PEP_HI_RATIO - 1.0f);
    } else {
        w_p = 1.0f;
    }
    if (k_ref > 0.0f && k_inst > 0.0f) {
        float lo = (1.0f - APP_ALC_K_DEV0) * k_ref;

        if (k_inst < lo) {
            w_k = k_inst / lo;
        }
    }
    return w_p * w_k;
}

static void alc_level_update(float fwd_avg_w, uint32_t limit_mw) {
    float g = s_layers.g_level;
    float limit_w = (float)limit_mw * 0.001f;
    float rel_alpha;

    /* Keep the working point across RX gaps; inside TX silence still lets the
     * slow limiter release. */
    if (!s_tx_active) {
        return;
    }

    rel_alpha = (fwd_avg_w < limit_w * APP_ALC_G_LEVEL_SILENCE_FRAC)
                    ? s_tx_f.level_release_silence_alpha
                    : s_tx_f.level_release_alpha;

    if (fwd_avg_w > limit_w * (1.0f + APP_ALC_G_LEVEL_HYST)) {
        float target = g * sqrtf(limit_w / fwd_avg_w);

        if (target > 1.0f) {
            target = 1.0f;
        }
        if (target < g) {
            g += s_tx_f.level_attack_alpha * (target - g);
        }
    } else if (fwd_avg_w < limit_w * (1.0f - APP_ALC_G_LEVEL_HYST)) {
        g += rel_alpha * (1.0f - g);
    }
    if (!(g > APP_ALC_G_LEVEL_MIN)) {
        g = APP_ALC_G_LEVEL_MIN;
    } else if (g > 1.0f) {
        g = 1.0f;
    }
    s_layers.g_level = g;
}

void App_Alc_Update(float fwd_peak_w, float fwd_pep_w, float fwd_avg_w,
                    float ref_fast_w, float ref_avg_w, uint16_t ext_alc_raw) {
    uint32_t fwd_peak_mw;
    uint32_t ref_fast_mw;
    uint32_t fast_limit_mw;
#if APP_ALC_EXT_ALC_ENABLE
    uint32_t ext_raw;
    float    ext_corr;
#endif

    if (alc_bypass_active_locked()) {
        s_layers.gain_q15       = (uint32_t)APP_ALC_Q15_ONE;
        s_layers.gain_rel_q15   = APP_ALC_Q15_ONE;
        s_layers.active_layer   = APP_ALC_LAYER_NONE;
        return;
    }

    /* External ALC: a lower code asks for more attenuation; ext_corr is a power
     * factor, so the applied amplitude is 1/sqrt(ext_corr). */
#if APP_ALC_EXT_ALC_ENABLE
    ext_raw = ext_alc_raw;
    if (ext_raw > APP_ALC_EXT_RAW_ZERO) {
        ext_raw = APP_ALC_EXT_RAW_ZERO;
    } else if (ext_raw < APP_ALC_EXT_RAW_MIN) {
        ext_raw = APP_ALC_EXT_RAW_MIN;
    }
    ext_corr = 1.0f + 0.005f * (float)(APP_ALC_EXT_RAW_ZERO - ext_raw);
    s_layers.ext_alc_q15 =
        (int32_t)((float)APP_ALC_Q15_ONE / sqrtf(ext_corr) + 0.5f);
#else
    (void)ext_alc_raw;
    s_layers.ext_alc_q15 = APP_ALC_Q15_ONE;
#endif

    s_measure.fwd_pep_w = fwd_pep_w;
    s_measure.fwd_avg_w = fwd_avg_w;
    s_measure.fwd_peak_w = fwd_peak_w;
    s_measure.ref_avg_w = ref_avg_w;

    /* Soft-start ramp: a raised cosine, 0 -> 1 over `steps`. Its derivative is a
     * smooth bell (zero at both ends), which the probe's alignment can lock onto,
     * and it keeps the amplitude transition free of step splatter. */
    if (s_tx_ramp.tx_ramp_active) {
        if (s_tx_ramp.pos < s_tx_ramp.steps) {
            s_tx_ramp.pos++;
        }
        if (s_tx_ramp.pos >= s_tx_ramp.steps) {
            s_tx_ramp.tx_ramp        = 1.0f;
            s_tx_ramp.tx_ramp_active = false;
        } else {
            float x = (float)s_tx_ramp.pos / (float)s_tx_ramp.steps;

            s_tx_ramp.tx_ramp = 0.5f * (1.0f - cosf(3.14159265f * x));
        }
    }

    fwd_peak_mw = watts_to_mw(fwd_peak_w);
    ref_fast_mw = watts_to_mw(ref_fast_w);

    /* Layer 2: fast protection against a sudden forward-power overshoot. It caps
     * the peak at APP_ALC_FAST_LIMIT_PERCENT of the setpoint; the slow trim
     * settles on the exact setpoint. */
    fast_limit_mw =
        s_setpoint.limit_mw +
        (s_setpoint.limit_mw * (APP_ALC_FAST_LIMIT_PERCENT - 100u)) / 100u;
    if (fwd_peak_mw > fast_limit_mw) {
        /* One attack per hold window: the detector/ADC delay must catch up
         * before the next correction, otherwise the relative target compounds
         * and over-clamps on a key-up transient. */
        if (s_counters.fast_hold != 0u) {
            s_counters.fast_hold--;
        } else {
            uint32_t ratio_q16 =
                (uint32_t)(((uint64_t)fast_limit_mw << 16) / fwd_peak_mw);
            int32_t corr   = (int32_t)isqrt_u32(ratio_q16) << 7;
            int32_t target =
                (int32_t)(((int64_t)s_layers.gain_rel_q15 * corr) >> 15);

            s_layers.fast_clamp_q15 = alc_attack(s_layers.fast_clamp_q15, target);
            s_counters.fast_hold    = APP_ALC_FAST_HOLD_SCANS;
            s_counters.fast_attacks++;
        }
    } else if (s_counters.fast_hold != 0u) {
        s_counters.fast_hold--;
    } else if (fwd_peak_mw <
               (s_setpoint.limit_mw * APP_ALC_FAST_HYST_PERCENT) / 100u) {
        s_layers.fast_clamp_q15 += APP_ALC_RELEASE_STEP;
        if (s_layers.fast_clamp_q15 > APP_ALC_Q15_ONE) {
            s_layers.fast_clamp_q15 = APP_ALC_Q15_ONE;
        }
    }

    /* Layer 3: fast reflected-power clamp on the absolute applied gain, so it does
     * not multiply with the slow trim. Release is gated by the input IQ power
     * average, not the measured forward power: a forward-power release condition
     * would deadlock while the clamp holds the output down. */
    if (s_tune.active) {
        /* Tune mode: the SWR clamp layer is disabled (alc_base_limiter skips
         * it); leave its state untouched so it is not wound down by a mismatch. */
    } else if (ref_fast_mw > APP_ALC_SWR_REF_LIMIT_MW) {
        s_counters.swr_hold = APP_ALC_SWR_HOLD_SCANS;
        if (s_counters.swr_attack_cooldown != 0u) {
            s_counters.swr_attack_cooldown--;
        } else {
            uint32_t ratio_q16 = (uint32_t)(((uint64_t)APP_ALC_SWR_REF_LIMIT_MW
                                             << 16) /
                                            ref_fast_mw);
            int32_t corr   = (int32_t)isqrt_u32(ratio_q16) << 7;
            int32_t target =
                (int32_t)(((int64_t)s_layers.gain_rel_q15 * corr) >> 15);

            s_layers.swr_clamp_q15        = alc_attack(s_layers.swr_clamp_q15,
                                                       target);
            s_counters.swr_attack_cooldown = APP_ALC_SWR_ATTACK_COOLDOWN_SCANS;
            s_counters.swr_attacks++;
        }
    } else if (s_counters.swr_hold != 0u) {
        s_counters.swr_hold--;
    } else if (ref_fast_mw < APP_ALC_SWR_RELEASE_HYST_MW &&
               s_measure.iq_pow_avg > APP_ALC_SWR_RELEASE_POW_MIN) {
        s_layers.swr_clamp_q15 += APP_ALC_SWR_RELEASE_STEP;
        if (s_layers.swr_clamp_q15 > APP_ALC_Q15_ONE) {
            s_layers.swr_clamp_q15 = APP_ALC_Q15_ONE;
        }
    }

    alc_level_update(fwd_avg_w, s_setpoint.limit_mw);

    if (s_layers.g_level < 1.0f) {
        s_counters.slow_blocks++;
    }
    if (s_layers.g_fast < 1.0f) {
        s_counters.fast_blocks++;
    }

    /* Soft-start ramp probe: the gain ramp only excites the PA. The probe
     * buffers the drive and forward amplitudes over the ramp and a tail of
     * scans past its end (the detector delays the forward rise). Tune and bypass
     * are excluded; K_ramp is derived in alc_ramp_probe_finalize. */
    if (s_ramp.active && !s_tune.active) {
        s_ramp.elapsed++;

        if (s_measure.drive_pow_pk > 0.0f &&
            s_ramp.count < s_tx_ramp.steps + APP_ALC_RAMP_TAIL_SCANS) {
            float    a_drive  = sqrtf(s_measure.drive_pow_pk);
            bool     fwd_ok   = (fwd_peak_w >= APP_ALC_K_MIN_FWD_W);
            uint32_t k        = s_ramp.count;

            s_ramp.a_drive[k] = a_drive;
            s_ramp.a_fwd[k]   = fwd_ok ? sqrtf(fwd_peak_w) : 0.0f;
            s_ramp.fwd_ok[k]  = fwd_ok ? 1u : 0u;
            s_ramp.count++;
        }

        if (!s_ramp.iq_seeded) {
            if (s_measure.iq_pow_pk > APP_ALC_MIN_IQ_POW) {
                s_ramp.iq_min    = s_measure.iq_pow_pk;
                s_ramp.iq_max    = s_measure.iq_pow_pk;
                s_ramp.iq_seeded = true;
            }
        } else {
            if (s_measure.iq_pow_pk < s_ramp.iq_min) {
                s_ramp.iq_min = s_measure.iq_pow_pk;
            }
            if (s_measure.iq_pow_pk > s_ramp.iq_max) {
                s_ramp.iq_max = s_measure.iq_pow_pk;
            }
        }

        if (s_ramp.count >= s_tx_ramp.steps + APP_ALC_RAMP_TAIL_SCANS ||
            s_ramp.elapsed >= APP_ALC_RAMP_MAX_SCANS) {
            alc_ramp_probe_finalize();
        }
    }
}

void App_Alc_NotifyTxStart(void) {
    uint32_t      irq;
    SdrModulation mode      = App_RadioState_GetTxMode();
    bool          const_env = alc_ramp_mode_const_env(mode);
    bool          cw        = alc_ramp_mode_cw(mode);

    irq = Bsp_Irq_Save();
    s_tx_active = true;
    if (alc_bypass_active_locked()) {
        s_layers.gain_q15     = (uint32_t)APP_ALC_Q15_ONE;
        s_layers.gain_rel_q15 = APP_ALC_Q15_ONE;
        Bsp_Irq_Restore(irq);
        return;
    }
    /* Keep K, the slow gain and the IQ average so the feed-forward limiter acts on
     * the first block and a CW/FM key-down starts at the configured level instead
     * of unity. Only the per-transmission transients are reset. The ramp is long
     * on a cold start (K untrusted) and on steady non-CW; a trusted CW
     * transmission keeps it short so its first element is not attenuated.
     *
     * The ramp does not start here: the output is silent for the switch settle,
     * so it is armed by the first block that actually carries drive (see
     * App_Alc_ProcessTxBlock), keeping the 0 -> 1 ramp aligned with the signal. */
    s_tx_ramp.steps          = (s_k.k_valid && cw) ? APP_ALC_TX_RAMP_STEPS_SHORT
                                                   : APP_ALC_TX_RAMP_STEPS_LONG;
    s_tx_ramp.tx_ramp        = 0.0f;
    s_tx_ramp.applied        = 0.0f;
    s_tx_ramp.tx_ramp_active = false;
    s_tx_ramp.armed          = false;
    s_tx_ramp.pos            = 0u;
    s_measure.iq_pow_pk      = 0.0f;
    s_k.k_settle             = APP_ALC_K_SETTLE_BLOCKS;
    s_tx_const_env           = const_env;
    /* The probe runs on every transmission for diagnostics; on the short CW ramp
     * its estimate is contaminated by the keying envelope and is not published
     * (see the publish gate in alc_ramp_probe_finalize). */
    alc_ramp_probe_reset(const_env);
    /* Apply the recalled band's calibration at once so the soft-start ramp starts
     * from the correct working point (no post-ramp jump on a band change). The
     * look-ahead line is flushed, but the fast limiter keeps its last working
     * point across key-down. */
    s_layers.g_cal = alc_g_cal_target();
    alc_reset_tx_delay_locked();
    s_counters.fast_hold           = 0u;
    s_counters.swr_hold            = 0u;
    s_counters.swr_attack_cooldown = 0u;
    s_layers.gain_q15              = 0u;
    s_layers.gain_rel_q15          = 0;
    Bsp_Irq_Restore(irq);
}

void App_Alc_NotifyTxStop(void) {
    uint32_t irq;

    irq = Bsp_Irq_Save();
    s_tx_active = false;
    if (s_ramp.active) {
        alc_ramp_probe_finalize();
    }
    alc_k_ratio_track();
    s_tx_ramp.tx_ramp        = 1.0f;
    s_tx_ramp.applied        = 1.0f;
    s_tx_ramp.tx_ramp_active = false;
    s_tx_ramp.armed          = false;
    Bsp_Irq_Restore(irq);
}

void App_Alc_SetAtuActive(bool active) {
    uint32_t irq = Bsp_Irq_Save();
    bool     changed;

    if (active) {
        changed = (s_tune.owner == ALC_TUNE_NONE);
        if (changed) {
            tune_enter(ALC_TUNE_ATU, APP_ATU_TUNE_POWER_W);
        }
    } else {
        changed = (s_tune.owner == ALC_TUNE_ATU);
        if (changed) {
            tune_leave();
        }
    }

    Bsp_Irq_Restore(irq);
}

void App_Alc_SetSwrScanActive(bool active) {
    uint32_t irq = Bsp_Irq_Save();
    bool     changed;

    if (active) {
        changed = (s_tune.owner == ALC_TUNE_NONE);
        if (changed) {
            tune_enter(ALC_TUNE_SWR_SCAN, APP_ALC_SWR_SCAN_POWER_W);
        }
    } else {
        changed = (s_tune.owner == ALC_TUNE_SWR_SCAN);
        if (changed) {
            tune_leave();
        }
    }

    Bsp_Irq_Restore(irq);
}

void App_Alc_ResetSwrClamp(void) {
    uint32_t irq = Bsp_Irq_Save();

    s_layers.swr_clamp_q15         = APP_ALC_Q15_ONE;
    s_counters.swr_hold            = 0u;
    s_counters.swr_attack_cooldown = 0u;
    Bsp_Irq_Restore(irq);
}

void App_Alc_SetBypass(bool on, AppPttSource source) {
    uint32_t irq = Bsp_Irq_Save();
    bool     was_active = alc_bypass_active_locked();
    bool     is_active;

    s_bypass = on;
    s_bypass_source = on ? source : APP_PTT_SOURCE_NONE;
    is_active = alc_bypass_active_locked();
    if (!was_active && is_active) {
        alc_bypass_enter_locked();
    } else if (was_active && !is_active) {
        alc_bypass_leave_locked();
    }
    Bsp_Irq_Restore(irq);
}

void App_Alc_NotifyTxSource(AppPttSource source) {
    uint32_t irq = Bsp_Irq_Save();
    bool     was_active = alc_bypass_active_locked();
    bool     is_active;

    s_tx_source = source;
    is_active = alc_bypass_active_locked();
    if (!was_active && is_active) {
        alc_bypass_enter_locked();
    } else if (was_active && !is_active) {
        alc_bypass_leave_locked();
    }
    Bsp_Irq_Restore(irq);
}

void App_Alc_NotifyFrequency(uint32_t freq_hz) {
    uint32_t irq;
    uint8_t  band = alc_band_from_freq(freq_hz);

    irq = Bsp_Irq_Save();
    if (s_band_state.band_valid && band == s_band_state.band_index) {
        /* QSY inside the same band: keep the learned transfer K, the level and
         * the per-transmission transients. */
        Bsp_Irq_Restore(irq);
        return;
    }

    /* The learned transfer is kept per band: save the band being left, load the
     * new band's cached value so the working point is correct at once instead of
     * re-converging through the avg window. A probe that is still running is
     * closed under the old band; it must not carry its samples into the new one.
     * Only the per-transmission transients are reset. */
    if (s_ramp.active) {
        alc_ramp_probe_finalize();
    }
    alc_band_k_store();
    s_band_state.band_index  = band;
    s_band_state.band_valid  = true;
    s_band_state.level_scale = Sdr_Db2Lin(s_band[band].level_db);
    alc_band_k_recall(band);
    App_TxMonitor_NotifyBand(band);
    s_measure.p_pred         = 0.0f;
    s_measure.fwd_avg_w      = 0.0f;
    s_measure.ref_avg_w      = 0.0f;
    s_measure.iq_pow_pk      = 0.0f;
    s_counters.fast_hold           = 0u;
    s_counters.swr_hold            = 0u;
    s_counters.swr_attack_cooldown = 0u;
    s_layers.gain_rel_q15          = APP_ALC_Q15_ONE;
    s_layers.gain_q15              = (uint32_t)APP_ALC_Q15_ONE;
    alc_reset_level_locked();
    alc_reset_tx_stream_locked();
    alc_k_window_reset();
    Bsp_Irq_Restore(irq);
}

float App_Alc_AdjustLevelDb(float delta_db) {
    uint32_t irq;
    float    level;

    /* delta_db == 0 reads the current value without changing it. */
    irq   = Bsp_Irq_Save();
    level = s_band[s_band_state.band_index].level_db + delta_db;
    if (level < APP_ALC_LEVEL_DB_MIN) {
        level = APP_ALC_LEVEL_DB_MIN;
    } else if (level > APP_ALC_LEVEL_DB_MAX) {
        level = APP_ALC_LEVEL_DB_MAX;
    }
    s_band[s_band_state.band_index].level_db = level;
    s_band_state.level_scale = Sdr_Db2Lin(level);
    Bsp_Irq_Restore(irq);

    return level;
}

float App_Alc_ResetLevelDb(void) {
    uint32_t irq;
    float    level;

    irq   = Bsp_Irq_Save();
    level = s_band_default[s_band_state.band_index].level_db;
    s_band[s_band_state.band_index].level_db = level;
    s_band_state.level_scale = Sdr_Db2Lin(level);
    Bsp_Irq_Restore(irq);

    return level;
}

static float alc_g_fast_req(float iq_pow, float p_thresh) {
    if (!(p_thresh > 0.0f) || iq_pow <= APP_ALC_MIN_IQ_POW ||
        iq_pow <= p_thresh) {
        return 1.0f;
    }
    return sqrtf(p_thresh / iq_pow);
}

void App_Alc_ResetTxStream(void) {
    uint32_t irq = Bsp_Irq_Save();

    alc_reset_tx_delay_locked();
    Bsp_Irq_Restore(irq);
}

void App_Alc_ProcessTxBlock(float *i, float *q, uint32_t count) {
    float    peak_sq = 0.0f;
    float    sum_sq = 0.0f;
    float    pred_sum_sq = 0.0f;
    float    pred_peak_sq = 0.0f;
    float    out_gain_sum = 0.0f;
    float    out_rel_sum = 0.0f;
    float    count_f;
    float    dt;
    float    iq_pow_pk;
    float    iq_pow_avg_blk;
    float    alpha;
    float    k_mod;
    float    target_w;
    float    g_cal;
    float    base_layers;
    float    ramp_from;
    float    ramp_to;
    float    ramp_step;
    float    ramp_mid;
    float    out_base;
    float    pred_peak_base_sq = 0.0f;
    float    p_thresh = 0.0f;
    float    k_used;
    float    fwd;
    float    k_ref;
    float    pred_pow_blk;
    float    pred_pow_dly;
    float    p_pred;
    float    g_fast_min = 1.0f;
    uint8_t  base_layer;
    uint8_t  active_layer;
    uint32_t idx;

    if (i == 0 || q == 0 || count == 0u) {
        return;
    }
    if (alc_bypass_active_locked()) {
        return;
    }

    k_mod = s_setpoint.k_mod;
    if (!(k_mod > 0.0f)) {
        alc_reset_tx_delay_locked();
        for (idx = 0u; idx < count; ++idx) {
            i[idx] = 0.0f;
            q[idx] = 0.0f;
        }
        s_measure.iq_pow_pk     = 0.0f;
        s_measure.drive_pow_pk  = 0.0f;
        s_measure.p_pred        = 0.0f;
        return;
    }

    count_f = (float)count;
    dt      = count_f / (float)BOARD_AUDIO_SAMPLE_RATE_HZ;

    g_cal = s_layers.g_cal;
    if (!s_tx_ramp.tx_ramp_active) {
        float target = alc_g_cal_target();
        float g_step = 1.0f +
            APP_ALC_G_CAL_SLEW_DB_PER_S * dt * 0.11512925f;

        if (target > g_cal * g_step) {
            target = g_cal * g_step;
        } else if (target < g_cal / g_step) {
            target = g_cal / g_step;
        }
        if (!(target > APP_ALC_G_CAL_MIN)) {
            target = APP_ALC_G_CAL_MIN;
        } else if (target > s_tx_f.g_cal_max) {
            target = s_tx_f.g_cal_max;
        }
        g_cal          = target;
        s_layers.g_cal = g_cal;
    }

    base_layers = alc_base_limiter(&base_layer);
    ramp_from   = s_tx_ramp.applied;
    ramp_to     = s_tx_ramp.tx_ramp;
    ramp_step   = (ramp_to - ramp_from) / count_f;
    ramp_mid    = 0.5f * (ramp_from + ramp_to);
    out_base    = k_mod * s_band_state.level_scale * g_cal;
    target_w    = (float)s_setpoint.limit_mw * 0.001f;
    k_used      = alc_k_used();
    if (k_used > 0.0f && target_w > 0.0f) {
        float denom = k_used * k_mod * k_mod * g_cal * g_cal;

        if (denom > 0.0f) {
            p_thresh = APP_ALC_FF_LIMIT_RATIO * target_w / denom;
        }
    }

    for (idx = 0u; idx < count; ++idx) {
        float xi = i[idx];
        float xq = q[idx];
        float p_new = xi * xi + xq * xq;
        float g_req_new = alc_g_fast_req(p_new, p_thresh);
        float di;
        float dq;
        float p_del;
        float g_req_del;
        float g_fast_eff;
        float g_rel;
        float g_rel_base;
        float g_total;
        float g_total_base;
        float ramp;
        float p_base_out;

        if (g_req_new < s_tx_f.g_smooth) {
            s_tx_f.g_smooth += s_tx_f.fast_attack_alpha *
                               (g_req_new - s_tx_f.g_smooth);
        } else {
            s_tx_f.g_smooth += s_tx_f.fast_release_alpha *
                               (g_req_new - s_tx_f.g_smooth);
        }
        if (!(s_tx_f.g_smooth > 0.0f)) {
            s_tx_f.g_smooth = 0.0f;
        } else if (s_tx_f.g_smooth > 1.0f) {
            s_tx_f.g_smooth = 1.0f;
        }

        di = s_tx_f.i[s_tx_f.pos];
        dq = s_tx_f.q[s_tx_f.pos];
        s_tx_f.i[s_tx_f.pos] = xi;
        s_tx_f.q[s_tx_f.pos] = xq;
        s_tx_f.pos++;
        if (s_tx_f.pos >= APP_ALC_LOOKAHEAD_SAMPLES) {
            s_tx_f.pos = 0u;
        }

        p_del = di * di + dq * dq;
        if (p_del > peak_sq) {
            peak_sq = p_del;
        }
        sum_sq += p_del;

        g_req_del = alc_g_fast_req(p_del, p_thresh);
        g_fast_eff = s_tx_f.g_smooth;
        if (g_req_del < g_fast_eff) {
            g_fast_eff = g_req_del;
        }
        if (g_fast_eff < g_fast_min) {
            g_fast_min = g_fast_eff;
        }
        ramp = ramp_from + ramp_step * (float)(idx + 1u);
        g_rel = g_fast_eff;
        if (base_layers * ramp < g_rel) {
            g_rel = base_layers * ramp;
        }
        g_rel_base = g_fast_eff;
        if (base_layers < g_rel_base) {
            g_rel_base = base_layers;
        }
        g_total      = g_cal * g_rel;
        g_total_base = g_cal * g_rel_base;

        i[idx] = di * out_base * g_rel;
        q[idx] = dq * out_base * g_rel;

        {
            float p_pred_out = p_del * g_total * g_total;

            pred_sum_sq += p_pred_out;
            if (p_pred_out > pred_peak_sq) {
                pred_peak_sq = p_pred_out;
            }
        }
        p_base_out = p_del * g_total_base * g_total_base;
        if (p_base_out > pred_peak_base_sq) {
            pred_peak_base_sq = p_base_out;
        }
        out_gain_sum += g_total;
        out_rel_sum  += g_rel;
    }
    s_tx_ramp.applied = ramp_to;

    /* Everything below works in the power domain: iq_pow_pk is the emitted block
     * peak power and iq_pow_avg_blk its mean power, both read straight from the
     * delayed IQ sums (i*i + q*q) with no sqrt. The ramp probe model uses the
     * block-midpoint ramp so a sample-interpolated edge stays time-aligned. */
    iq_pow_pk      = peak_sq;
    iq_pow_avg_blk = sum_sq / count_f;
    s_measure.iq_pow_pk    = iq_pow_pk;
    s_measure.drive_pow_pk = k_mod * k_mod * pred_peak_base_sq *
                             ramp_mid * ramp_mid;

    /* Arm the soft-start ramp on the first emitted block that carries drive, as
     * the look-ahead line holds one block before the signal reaches the output. */
    if (!s_tx_ramp.armed && peak_sq > 0.0f) {
        s_tx_ramp.armed          = true;
        s_tx_ramp.tx_ramp_active = true;
        s_tx_ramp.pos            = 0u;
    }

    alpha = 1.0f - expf(-dt / BOARD_TX_AVG_TAU_S);
    s_measure.iq_pow_avg += alpha * (iq_pow_avg_blk - s_measure.iq_pow_avg);
    s_measure.gain_avg +=
        alpha * ((out_gain_sum / count_f) - s_measure.gain_avg);

    fwd = s_measure.fwd_avg_w;

    /* Predicted output power for this block, K excluded. Average the product
     * (block power * k_mod^2 * gain^2), not the factors: a product of averages
     * would be held up on a keying gap by the slow trim raising gain while the
     * input falls. The soft-start ramp and calibration are inside gain. */
    pred_pow_blk = k_mod * k_mod * (pred_sum_sq / count_f);
    s_measure.pred_pow_avg += alpha * (pred_pow_blk - s_measure.pred_pow_avg);

    pred_pow_dly = s_delay.pow[s_delay.pos];
    s_delay.pow[s_delay.pos] = s_measure.pred_pow_avg;
    s_delay.pos = (s_delay.pos + 1u) % APP_ALC_K_DELAY_BLOCKS;

    /* Input-to-output transfer K, a weighted power ratio integrated over the same
     * window on both sides, so a modulated envelope does not bias it. Only blocks
     * whose fwd clears the detector floor are accumulated, each scaled by its
     * confidence (alc_k_block_weight): saturating envelope peaks and anomalous
     * blocks are down-weighted instead of excluded. The applied drive is already
     * in pred_pow_dly, so every gain layer is accounted for. */
    /* The weight reference is an asymmetric tracker: a real transfer increase is
     * followed quickly, a decrease slowly, so compressed blocks cannot drag the
     * reference down. Until the first measured block it falls back to the band's
     * ramp estimate. */
    k_ref = alc_k_ref_get();

    if (s_k.k_settle != 0u) {
        s_k.k_settle--;
    }
    if (!s_tune.active && k_mod > 0.0f && pred_pow_dly > 0.0f &&
        s_k.k_settle == 0u && fwd >= APP_ALC_K_MIN_FWD_W) {
        float k_inst   = fwd / pred_pow_dly;
        float pred_pk  = k_mod * k_mod * pred_peak_sq;
        float out_peak = s_tx_const_env
                             ? s_measure.fwd_peak_w
                             : k_ref * pred_pk;
        float w        = alc_k_block_weight(k_inst, out_peak, k_ref);

        s_k.k_inst   = k_inst;
        s_k.win.num  = APP_ALC_K_WIN_DECAY * s_k.win.num  + w * fwd;
        s_k.win.den  = APP_ALC_K_WIN_DECAY * s_k.win.den  + w * pred_pow_dly;
        s_k.win.wsum = APP_ALC_K_WIN_DECAY * s_k.win.wsum + w;
        s_k.win.count = APP_ALC_K_WIN_DECAY * s_k.win.count + 1.0f;
        alc_k_ref_track(k_inst);
        /* The weight threshold only gates the first publication; afterwards the
         * window keeps following even when a down-weighted signal leaves the
         * accumulated weight below it. */
        if (s_k.win.den > 0.0f &&
            (s_k.k_valid || s_k.win.wsum >= APP_ALC_K_WIN_TRUST)) {
            s_k.k_est   = s_k.win.num / s_k.win.den;
            s_k.k_valid = true;
            if (s_band_state.band_index < APP_ALC_BAND_COUNT) {
                s_band_k[s_band_state.band_index].k_est       = s_k.k_est;
                s_band_k[s_band_state.band_index].k_est_valid = true;
            }
        }
    }

    /* Predict the PEP for the delayed block staged for the FPGA. */
    p_pred = 0.0f;
    if (s_k.k_est > 0.0f && k_mod > 0.0f && iq_pow_pk > APP_ALC_MIN_IQ_POW &&
        target_w > 0.0f) {
        p_pred = s_k.k_est * k_mod * k_mod * pred_peak_sq;
    }
    s_measure.p_pred = p_pred;

    s_layers.g_fast = g_fast_min;
    active_layer    = base_layer;
    if (g_fast_min < base_layers) {
        active_layer = APP_ALC_LAYER_FAST;
    } else if (active_layer == APP_ALC_LAYER_NONE && g_cal < 1.0f) {
        active_layer = APP_ALC_LAYER_SLOW;
    }
    s_layers.active_layer = active_layer;

    {
        float rel_avg = out_rel_sum / count_f;
        float tot_avg = out_gain_sum / count_f;
        int32_t rel_q15 = (int32_t)(rel_avg * (float)APP_ALC_Q15_ONE + 0.5f);

        if (rel_q15 < 0) {
            rel_q15 = 0;
        } else if (rel_q15 > APP_ALC_Q15_ONE) {
            rel_q15 = APP_ALC_Q15_ONE;
        }
        s_layers.gain_rel_q15 = rel_q15;
        s_layers.gain_q15 = (uint32_t)(tot_avg * (float)APP_ALC_Q15_ONE + 0.5f);
    }
}

float App_Alc_GetLevel(void) {
    uint32_t    irq;
    AlcIndState st;

    irq = Bsp_Irq_SaveLow();
    alc_indicator_read_locked(&st);
    Bsp_Irq_RestoreLow(irq);

    return alc_indicator_calc(&st, 0, 0, 0);
}

void App_Alc_GetSnapshot(AppAlcSnapshot *out) {
    uint32_t    irq;
    AlcIndState ind;
    float       od;
    float       swr;
    float       ext;

    if (out == 0) {
        return;
    }

    irq = Bsp_Irq_SaveLow();
    alc_indicator_read_locked(&ind);
    out->limit_mw       = s_setpoint.limit_mw;
    out->k_mod          = s_setpoint.k_mod;
    out->g_cal          = s_layers.g_cal;
    out->g_level        = s_layers.g_level;
    out->g_fast         = s_layers.g_fast;
    out->fast_clamp_q15 = s_layers.fast_clamp_q15;
    out->swr_clamp_q15  = s_layers.swr_clamp_q15;
    out->gain_q15       = (int32_t)s_layers.gain_q15;
    out->iq_pow_pk      = s_measure.iq_pow_pk;
    out->iq_pow_avg     = s_measure.iq_pow_avg;
    out->gain_avg       = s_measure.gain_avg;
    out->fwd_avg_w      = s_measure.fwd_avg_w;
    out->k_est          = s_k.k_est;
    out->k_inst         = s_k.k_inst;
    out->k_win          = (s_k.win.den > 0.0f)
                              ? s_k.win.num / s_k.win.den
                              : 0.0f;
    out->k_win_blocks   = (uint32_t)s_k.win.count;
    out->k_valid        = s_k.k_valid;
    out->p_pred         = s_measure.p_pred;
    out->tx_ramp        = s_tx_ramp.tx_ramp;
    out->ramp_steps     = s_tx_ramp.steps;
    out->k_ramp         = (s_band_state.band_index < APP_ALC_BAND_COUNT)
                              ? s_band_k[s_band_state.band_index].k_ramp
                              : 0.0f;
    out->k_ramp_ratio   = s_k.k_ratio;
    out->ramp_active    = s_ramp.active;
    out->ramp_const_env = s_ramp.const_env;
    out->ramp_s_d       = s_ramp_info.s_d;
    out->ramp_s_f       = s_ramp_info.s_f;
    out->ramp_ripple    = s_ramp_info.ripple;
    out->ramp_env_ok    = s_ramp_info.env_ok;
    out->ramp_probed    = !alc_bypass_active_locked() && !s_tune.active;
    out->ramp_tau       = s_ramp_info.tau;
    out->ramp_floor     = s_ramp_info.floor;
    out->ramp_run       = s_ramp_info.run;
    out->fast_attacks   = s_counters.fast_attacks;
    out->swr_attacks    = s_counters.swr_attacks;
    out->active_layer   = s_layers.active_layer;
    out->slow_blocks    = s_counters.slow_blocks;
    out->fast_blocks    = s_counters.fast_blocks;
    Bsp_Irq_RestoreLow(irq);

    /* log10f is not cheap: keep it outside the IRQ-locked section. */
    out->level           = alc_indicator_calc(&ind, &od, &swr, &ext);
    out->level_overdrive = od;
    out->level_swr       = swr;
    out->level_ext       = ext;
}
