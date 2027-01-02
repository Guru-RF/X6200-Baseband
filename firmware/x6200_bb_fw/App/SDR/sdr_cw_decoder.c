#include "sdr_cw_decoder.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "app_event.h"
#include "app_scheduler.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "sdr_halfband_decim.h"
#include "sdr_resampling_filters.h"

#define LOG_TAG "app.sdr.cw_decoder"

#define CW_DEC_FS 1500.0f
#define CW_DEC_FFT_SIZE 128u
#define CW_DEC_FFT_HOP 24u
#define CW_DEC_SPECTRUM_SIZE CW_DEC_FFT_SIZE
#define CW_DEC_SEARCH_HZ 600.0f
#define CW_DEC_INTEG_SIZE_NORMAL 24u
#define CW_DEC_INTEG_SIZE_LONG 36u
#define CW_DEC_INTEG_SIZE_MAX CW_DEC_INTEG_SIZE_LONG
#define CW_DEC_INTEG_HOP 6u
#define CW_DEC_BIN_SIZE_MS 4
#define CW_DEC_WPM_K 1200.0f
#define CW_DEC_NOISE_MEDIAN_TO_MEAN 0.69314718f
#define CW_DEC_NOISE_GUARD_BINS 2
#define CW_DEC_SNR_HOLD_DECAY_DB 0.1f
#define CW_DEC_INTEG_LONG_MIN_WPM 24u
#define CW_DEC_INTEG_LONG_MAX_WPM 31u
#define CW_DEC_INTEG_WEAK_ENTER_DB 32.0f
#define CW_DEC_INTEG_WEAK_EXIT_DB 36.0f
/* Mean-noise SNR gate: random noise peaks must not retune the tracker. */
#define CW_DEC_FFT_STRONG_DB 13.0f
#define CW_DEC_STABLE_FRAMES_MIN 2
#define CW_DEC_RETUNE_HOLD_FRAMES 64u
#define CW_DEC_BB_FILTER_FREQ 100.0f
#define CW_DEC_NTAPS_SLOW 81u
#define CW_DEC_NTAPS_FAST 31u
#define CW_DEC_NTAPS_MAX CW_DEC_NTAPS_SLOW
#define CW_DEC_FILTER_ENTER_FAST_WPM 30u
#define CW_DEC_FILTER_EXIT_FAST_WPM 26u
#define CW_DEC_FILTER_SWITCH_GAP_K 2.0f
#define CW_DEC_PLL_ALPHA 0.001f
#define CW_DEC_PLL_BETA 0.031622777f
#define CW_DEC_ALIVE_DECIM 4
#define CW_DEC_ALIVE_EMA 0.0625f
#define CW_DEC_VETO_THRESHOLD 4.0f
#define CW_DEC_VETO_LENGTH 64
#define CW_DEC_PLL_WEIGHT_LO 2.0f
#define CW_DEC_PLL_WEIGHT_HI 5.0f
#define CW_DEC_RETUNE_BINS 2.0f
#define CW_DEC_RING_SIZE 512u
#define CW_DEC_RING_MASK (CW_DEC_RING_SIZE - 1u)
#define CW_DEC_IN_BLOCK 16u
#define CW_DEC_IN_RATE_BLOCKS 8u
#define CW_DEC_OUT_BLOCK (CW_DEC_IN_BLOCK / CW_DEC_IN_RATE_BLOCKS)
#define CW_DEC_MAX_SAMPLES_PER_EVENT 128u

#define CW_DEC_HIST_BINS 300u
#define CW_DEC_HIST_BIN_MS 4.0f
#define CW_DEC_UNIT_MS_DEFAULT (CW_DEC_WPM_K / 20.0f)
#define CW_DEC_UNIT_MS_MIN (CW_DEC_WPM_K / 50.0f)
#define CW_DEC_UNIT_MS_MAX (CW_DEC_WPM_K / 10.0f)
#define CW_DEC_DOT_DASH_TH_K 2.0f
#define CW_DEC_ELEM_LETTER_TH_K 1.7f
#define CW_DEC_LETTER_WORD_TH_K 5.0f
#define CW_DEC_HIST_FORGET 0.9f
#define CW_DEC_SPREAD_HALF_BINS 4
#define CW_DEC_PEAK_PROMINENCE_FRAC 0.08f
#define CW_DEC_CLUSTER_SEP_K 1.7f
#define CW_DEC_CENTROID_CAP_K 2.2f
#define CW_DEC_SPEED_RELOCK_FRAC 0.25f
#define CW_DEC_SPEED_CONFIRM_FRAMES 4
#define CW_DEC_MIN_RELOCK_SAMPLES 16
/* Detector crossings arrive on 8 ms hops, so shorter intervals are noise, not
 * the fastest (50 WPM) dot. */
#define CW_DEC_HIST_MIN_INTERVAL_MS (0.5f * CW_DEC_UNIT_MS_MIN)
/* Reject far candidates below this instead of clamping noise up to 50 WPM. */
#define CW_DEC_RELOCK_MIN_UNIT_MS (0.75f * CW_DEC_UNIT_MS_MIN)
#define CW_DEC_UNIT_EMA_GAIN 0.3f
#define CW_DEC_IDLE_WORD_K 5.0f
#define CW_DEC_IDLE_WORD_MIN_MS 200.0f
#define CW_DEC_HYP_COUNT 21u
#define CW_DEC_HYP_UNIT_STEP 1.08382f
#define CW_DEC_HYP_DECAY 0.6f
/* Octaves on the log2((duration + unit) / unit) ladder (levels 1..3). */
#define CW_DEC_HYP_TOL 0.3f
#define CW_DEC_HYP_SPACE_WEIGHT 0.5f
#define CW_DEC_HYP_CONF_MIN 0.55f
#define CW_DEC_HYP_GAIN_MIN 1.25f
#define CW_DEC_HYP_CONFIRM 2
#define CW_DEC_HYP_FAR_K 1.2f

#define CW_DEC_THRESHOLD_MIN_DB 0.0f
#define CW_DEC_THRESHOLD_MAX_DB 50.0f

typedef enum {
    CW_TOKEN_NONE = 0,
    CW_TOKEN_DOT,
    CW_TOKEN_DASH,
    CW_TOKEN_ELEMENT_SPACE,
    CW_TOKEN_LETTER_SPACE,
    CW_TOKEN_WORD_SPACE
} CwToken;

typedef enum {
    CW_FILTER_SLOW = 0,
    CW_FILTER_FAST,
    CW_FILTER_COUNT
} CwFilterMode;

typedef struct {
    float freq_hz;
    float snr_lin;
    int   stable_frames;
} CwFrameObservation;

typedef struct {
    float t_on;
    float t_off;
    float t_cross;
    float snr_peak;
    bool  state;
    uint32_t n_on;
    uint32_t n_off;
    uint32_t cnt_on;
    uint32_t cnt_off;
    float user_floor_db;
    float r_before;
    float r_after;
} CwDetector;

typedef struct {
    int   edge;
    float dt;
} CwDetectorResult;

typedef struct {
    float hist[CW_DEC_HIST_BINS];
    int   hist_samples;
    bool  is_now_on;
    float current_duration_ms;
    bool  idle_reported;
    float unit_ms;
    float candidate_unit_ms;
    int   relock_frames;
    float threshold_dot_dash;
    float threshold_elem_letter;
    float threshold_letter_word;
    float hyp_unit[CW_DEC_HYP_COUNT];
    float hyp_score[CW_DEC_HYP_COUNT];
    float hyp_max_score;
    float cur_hyp_score;
    int   hyp_best;
    int   hyp_pending;
    int   hyp_pending_frames;
} CwTimeClassifier;

typedef struct {
    size_t tree_index;
    char   raw_buffer[12];
    size_t buffer_len;
    char   last_char;
} CwMorse;

typedef struct {
    float    ring_re[CW_DEC_FFT_SIZE];
    float    ring_im[CW_DEC_FFT_SIZE];
    uint32_t ring_w;
    uint32_t count;
    float    window[CW_DEC_FFT_SIZE];
    float    fft_buf[CW_DEC_FFT_SIZE * 2u];
    float    power[CW_DEC_SPECTRUM_SIZE];
    float    scratch[CW_DEC_SPECTRUM_SIZE];
    float    noise_bin_smoothed;
    float    noise_integr;
    int      prev_peak_bin;
    bool     prev_peak_valid;
    int      stable_frames;
    float    current_freq_hz;
    float    stable_freq_hz;
    float    snr_hold_db;
} CwFftAnalyzer;

typedef struct {
    Sdr_Nco nco;
    float omega;
    float fir_coeffs[CW_FILTER_COUNT][CW_DEC_NTAPS_MAX];
    float fir_re[CW_DEC_NTAPS_MAX];
    float fir_q[CW_DEC_NTAPS_MAX];
    uint8_t fir_mode;
    float win_re[CW_DEC_INTEG_SIZE_MAX];
    float win_q[CW_DEC_INTEG_SIZE_MAX];
    uint32_t integ_size;
    uint32_t win_w;
    uint32_t n_samples;
    uint32_t n_pll;
    float acc_pll_re;
    float acc_pll_q;
    float prev_avg_re;
    float prev_avg_q;
    float noise4;
    float ema_power4;
    bool  ema_seeded;
    int   alive_counter;
    uint32_t retune_hold_frames;
    float own_snr_db;
    bool  was_alive;
} CwToneTracker;

typedef struct {
    CwFftAnalyzer   fft;
    CwToneTracker   tracker;
    CwDetector      detector;
    CwTimeClassifier classifier;
    CwMorse         morse;
} CwDecoderState;

static const char s_morse_tree[63] = {
    ' ', 'E', 'T', 'I', 'A', 'N', 'M', 'S',
    'U', 'R', 'W', 'D', 'K', 'G', 'O', 'H',
    'V', 'F', ' ', 'L', ' ', 'P', 'J', 'B',
    'X', 'C', 'Y', 'Z', 'Q', ' ', ' ', '5',
    '4', ' ', '3', ' ', ' ', ' ', '2', ' ',
    ' ', ' ', ' ', ' ', ' ', ' ', '1', '6',
    '=', '/', ' ', ' ', ' ', ' ', ' ', '7',
    ' ', ' ', ' ', '8', ' ', '9', '0'
};

typedef struct {
    const char *morse;
    const char *text;
} CwMorseException;

static const CwMorseException s_morse_exceptions[] = {
    { "--..--", "," },
    { "..--..", "?" },
    { "-.-.--", "!" },
    { "..--.", "!" },
    { "..--.-", "_" },
    { ".-..-.", "\"" },
    { ".--.-.", "@" },
    { ".----.", "'" },
    { ".-.-.-", "." },
    { "-....-", "-" },
    { "---...", ":" },
    { "-.-.-.", ";" },
    { "...-..-", "$" },
    { "...-.-", "<SK>" },
    { "...-.", "<SN>" },
    { "-.--.", "<KN>" },
    { "-.-.-", "<CT>" },
    { ".-.-.", "<AR>" },
    { ".-...", "<AS>" },
    { "-.-.--.-", "<CQ>" },
    { "-...-.-", "<BK>" },
    { "-.-..-..", "<CL>" },
    { "...---...", "<SOS>" },
    { "......", "<ERR>" },
    { ".......", "<ERR>" },
    { "........", "<ERR>" }
};

static CwDecoderState s_dec;
static arm_cfft_instance_f32 s_cfft;

static SdrHalfbandDecim s_hb_i[3];
static SdrHalfbandDecim s_hb_q[3];

static float s_hb_state_12_6[2][SDR_DECIM_CW_12_6_NUM_TAPS + 16u - 1u];
static float s_hb_state_6_3[2][SDR_DECIM_CW_6_3_NUM_TAPS + 8u - 1u];
static float s_hb_state_3_1p5[2][SDR_DECIM_CW_3_1P5_NUM_TAPS + 4u - 1u];

static float s_ring_i[CW_DEC_RING_SIZE];
static float s_ring_q[CW_DEC_RING_SIZE];
static volatile uint32_t s_ring_wr;
static volatile uint32_t s_ring_rd;
static volatile bool s_ring_overflow;

static float s_dec_i[CW_DEC_IN_BLOCK / 2u];
static float s_dec_q[CW_DEC_IN_BLOCK / 2u];
static float s_dec_i1[CW_DEC_IN_BLOCK / 4u];
static float s_dec_q1[CW_DEC_IN_BLOCK / 4u];
static float s_dec_i2[CW_DEC_IN_BLOCK / 8u];
static float s_dec_q2[CW_DEC_IN_BLOCK / 8u];

static volatile bool s_enabled;
static volatile bool s_mode_active;
static volatile bool s_feed_active;
static volatile uint8_t s_mode_reset_pending;
static volatile bool s_reset_isr_pending;
static volatile int32_t s_pass_low_hz;
static volatile int32_t s_pass_high_hz;
static SdrModulation s_mode;
static bool s_rx_tx_subscribed;

static char s_text[SDR_CW_DECODER_TEXT_SIZE];
static size_t s_text_len;
static volatile float s_wpm;
static bool s_wpm_valid;

static float s_bessel_i0(float x) {
    float sum = 1.0f;
    float term = 1.0f;
    float y = x * x * 0.25f;

    for (unsigned k = 1u; k < 40u; k++) {
        term *= y / ((float)k * (float)k);
        sum += term;
        if (term < sum * 1.0e-8f) {
            break;
        }
    }
    return sum;
}

static uint32_t cw_filter_taps(CwFilterMode mode) {
    switch (mode) {
    case CW_FILTER_SLOW:
        return CW_DEC_NTAPS_SLOW;
    case CW_FILTER_FAST:
        return CW_DEC_NTAPS_FAST;
    default:
        return CW_DEC_NTAPS_SLOW;
    }
}

static float cw_filter_delay_ms(CwFilterMode mode) {
    return 0.5f * (float)(cw_filter_taps(mode) - 1u) * 1000.0f / CW_DEC_FS;
}

static void cw_fir_design(float *coeffs, uint32_t ntaps) {
    const float fc = CW_DEC_BB_FILTER_FREQ / CW_DEC_FS;
    const float beta = 0.1102f * (60.0f - 8.7f);
    const float denom = s_bessel_i0(beta);
    const int   center = (int)(ntaps / 2u);
    float       sum = 0.0f;

    for (uint32_t i = 0u; i < ntaps; i++) {
        float t = (float)i - (float)center;
        float x = 2.0f * fc * t;
        float s;
        float r = 2.0f * t / (float)(ntaps - 1u);
        float a;

        if (fabsf(x) < 0.01f) {
            s = cosf((float)M_PI * x * 0.5f) *
                cosf((float)M_PI * x * 0.25f) *
                cosf((float)M_PI * x * 0.125f);
        } else {
            s = sinf((float)M_PI * x) / ((float)M_PI * x);
        }
        a = s_bessel_i0(beta * sqrtf(fmaxf(0.0f, 1.0f - r * r))) / denom;
        coeffs[i] = 2.0f * fc * s * a;
        sum += coeffs[i];
    }
    if (sum > 0.0f) {
        for (uint32_t i = 0u; i < ntaps; i++) {
            coeffs[i] /= sum;
        }
    }
}

static float cw_db_to_lin(float db) {
    return powf(10.0f, db * 0.1f);
}

static float cw_noise_align(uint32_t integ_size) {
    return (1.0f / CW_DEC_NOISE_MEDIAN_TO_MEAN) *
           (float)CW_DEC_FFT_SIZE /
           (1.5f * (float)integ_size);
}

static float cw_noise4_scale(uint32_t integ_size) {
    float sum = (float)CW_DEC_ALIVE_DECIM;
    float hop = (float)CW_DEC_INTEG_HOP;
    float size = (float)integ_size;

    for (int k = 1; k < CW_DEC_ALIVE_DECIM; k++) {
        float r = 1.0f - (float)k * hop / size;

        if (r > 0.0f) {
            sum += 2.0f * (float)(CW_DEC_ALIVE_DECIM - k) * r;
        }
    }
    return sum / (float)(CW_DEC_ALIVE_DECIM * CW_DEC_ALIVE_DECIM);
}

static void cw_fft_init(CwFftAnalyzer *f) {
    float sum = 0.0f;

    for (uint32_t i = 0u; i < CW_DEC_FFT_SIZE; i++) {
        f->window[i] = 0.5f - 0.5f * cosf(
            (2.0f * (float)M_PI * (float)i) / (float)(CW_DEC_FFT_SIZE - 1u));
        sum += f->window[i];
    }
    for (uint32_t i = 0u; i < CW_DEC_FFT_SIZE; i++) {
        f->window[i] /= sum;
    }
    arm_cfft_init_f32(&s_cfft, CW_DEC_FFT_SIZE);
}

static void cw_fft_reset(CwFftAnalyzer *f) {
    memset(f->ring_re, 0, sizeof(f->ring_re));
    memset(f->ring_im, 0, sizeof(f->ring_im));
    f->ring_w = 0u;
    f->count = 0u;
    f->noise_bin_smoothed = -1.0f;
    f->noise_integr = -1.0f;
    f->prev_peak_bin = 0;
    f->prev_peak_valid = false;
    f->stable_frames = 0;
    f->current_freq_hz = 0.0f;
    f->stable_freq_hz = 0.0f;
    f->snr_hold_db = 0.0f;
}

static int cw_search_bins(void) {
    return (int)(CW_DEC_SEARCH_HZ * (float)CW_DEC_FFT_SIZE / CW_DEC_FS);
}

static float cw_fft_bin_power(const CwFftAnalyzer *f, int signed_bin) {
    int k = signed_bin & (int)(CW_DEC_FFT_SIZE - 1u);

    return f->power[k];
}

static CwFrameObservation cw_fft_analyze(CwFftAnalyzer *f) {
    const int search = cw_search_bins();
    const float bin_hz = CW_DEC_FS / (float)CW_DEC_FFT_SIZE;
    int32_t   pass_low;
    int32_t   pass_high;
    int       lo_s;
    int       hi_s;
    int       max_s = 0;
    float     max_val = -1.0f;
    int       noise_len = 0;
    int       med_idx;
    float     noise_bin_inst;
    float     precise_s;
    float     snr_lin;
    bool      is_strong;
    uint32_t  key;

    key = Bsp_Irq_SaveLow();
    pass_low = s_pass_low_hz;
    pass_high = s_pass_high_hz;
    Bsp_Irq_RestoreLow(key);
    lo_s = (int)ceilf((float)pass_low / bin_hz);
    hi_s = (int)floorf((float)pass_high / bin_hz);
    if (lo_s < -search) {
        lo_s = -search;
    }
    if (hi_s > search) {
        hi_s = search;
    }
    if (lo_s > hi_s) {
        f->stable_frames = 0;
        f->prev_peak_valid = false;
        return (CwFrameObservation){ .freq_hz = 0.0f, .snr_lin = 0.0f,
                                     .stable_frames = 0 };
    }
    for (int s = lo_s; s <= hi_s; s++) {
        int   k = s & (int)(CW_DEC_FFT_SIZE - 1u);
        float v = f->power[k];

        if (v > max_val) {
            max_val = v;
            max_s = s;
        }
    }
    for (int s = lo_s; s <= hi_s; s++) {
        if (abs(s - max_s) <= CW_DEC_NOISE_GUARD_BINS) {
            continue;
        }
        f->scratch[noise_len++] =
            f->power[s & (int)(CW_DEC_FFT_SIZE - 1u)];
    }
    if (noise_len == 0) {
        for (int s = lo_s; s <= hi_s; s++) {
            f->scratch[noise_len++] =
                f->power[s & (int)(CW_DEC_FFT_SIZE - 1u)];
        }
    }
    for (int i = 1; i < noise_len; i++) {
        float x = f->scratch[i];
        int   j = i - 1;

        while (j >= 0 && f->scratch[j] > x) {
            f->scratch[j + 1] = f->scratch[j];
            j--;
        }
        f->scratch[j + 1] = x;
    }
    med_idx = noise_len / 2;
    if (noise_len <= 0) {
        noise_bin_inst = 0.0f;
    } else if ((noise_len & 1) != 0) {
        noise_bin_inst = f->scratch[med_idx];
    } else {
        noise_bin_inst = 0.5f * (f->scratch[med_idx - 1] +
                                 f->scratch[med_idx]);
    }

    if (f->noise_bin_smoothed < 0.0f) {
        f->noise_bin_smoothed = noise_bin_inst;
    } else {
        float beta = (noise_bin_inst > f->noise_bin_smoothed) ? 0.003f : 0.01f;
        f->noise_bin_smoothed += beta * (noise_bin_inst - f->noise_bin_smoothed);
    }

    precise_s = (float)max_s;
    if (max_s > lo_s && max_s < hi_s) {
        float y1 = 10.0f * log10f(cw_fft_bin_power(f, max_s - 1) + 1.0e-15f);
        float y2 = 10.0f * log10f(cw_fft_bin_power(f, max_s) + 1.0e-15f);
        float y3 = 10.0f * log10f(cw_fft_bin_power(f, max_s + 1) + 1.0e-15f);
        float den = y1 - 2.0f * y2 + y3;

        if (den < -1.5f) {
            precise_s += 0.5f * (y1 - y3) / den;
        }
    }
    f->current_freq_hz = precise_s * bin_hz;

    snr_lin = (f->noise_bin_smoothed > 0.0f)
                  ? max_val / f->noise_bin_smoothed
                  : 0.0f;
    /* The median of an exponential noise distribution is ln(2) of its mean;
     * compare the peak against the mean so random noise peaks do not pass. */
    {
        float snr_mean = (f->noise_bin_smoothed > 0.0f)
                             ? snr_lin * CW_DEC_NOISE_MEDIAN_TO_MEAN
                             : 0.0f;
        is_strong = snr_mean >= cw_db_to_lin(CW_DEC_FFT_STRONG_DB);
    }
    f->snr_hold_db = fmaxf(f->snr_hold_db - CW_DEC_SNR_HOLD_DECAY_DB,
                           0.0f);
    if (is_strong) {
        float snr_mean_db = 10.0f * log10f(fmaxf(
            snr_lin * CW_DEC_NOISE_MEDIAN_TO_MEAN, 1.0e-12f));

        if (snr_mean_db > f->snr_hold_db) {
            f->snr_hold_db = snr_mean_db;
        }
        if (f->prev_peak_valid &&
            abs(max_s - f->prev_peak_bin) <= 1) {
            f->stable_frames++;
            f->stable_freq_hz += 0.5f * (f->current_freq_hz -
                                         f->stable_freq_hz);
        } else {
            f->stable_frames = 1;
            f->stable_freq_hz = f->current_freq_hz;
        }
        f->prev_peak_bin = max_s;
        f->prev_peak_valid = true;
    } else {
        f->stable_frames = 0;
        f->prev_peak_valid = false;
    }
    return (CwFrameObservation){
        .freq_hz = (f->stable_frames > 0) ? f->stable_freq_hz
                                          : f->current_freq_hz,
        .snr_lin = snr_lin,
        .stable_frames = f->stable_frames,
    };
}

static bool cw_fft_push(CwFftAnalyzer *f, float re, float im,
                        CwFrameObservation *obs) {
    uint32_t w;
    uint32_t start;

    w = f->ring_w;
    f->ring_re[w] = re;
    f->ring_im[w] = im;
    w = (w + 1u) & (CW_DEC_FFT_SIZE - 1u);
    f->ring_w = w;
    f->count++;
    if (f->count < CW_DEC_FFT_SIZE) {
        return false;
    }
    f->count -= CW_DEC_FFT_HOP;

    start = w;
    for (uint32_t i = 0u; i < CW_DEC_FFT_SIZE; i++) {
        uint32_t idx = (start + i) & (CW_DEC_FFT_SIZE - 1u);

        f->fft_buf[2u * i] = f->ring_re[idx] * f->window[i];
        f->fft_buf[2u * i + 1u] = f->ring_im[idx] * f->window[i];
    }
    arm_cfft_f32(&s_cfft, f->fft_buf, 0, 1);
    for (uint32_t i = 0u; i < CW_DEC_SPECTRUM_SIZE; i++) {
        float re_out = f->fft_buf[2u * i];
        float im_out = f->fft_buf[2u * i + 1u];

        f->power[i] = re_out * re_out + im_out * im_out;
    }
    *obs = cw_fft_analyze(f);
    return true;
}

static void cw_passband_bounds(float *low_hz, float *high_hz) {
    uint32_t key = Bsp_Irq_SaveLow();

    *low_hz = (float)s_pass_low_hz;
    *high_hz = (float)s_pass_high_hz;
    Bsp_Irq_RestoreLow(key);
}

static void cw_tracker_clamp_omega(CwToneTracker *t) {
    float low_hz;
    float high_hz;
    float freq_hz;

    cw_passband_bounds(&low_hz, &high_hz);
    freq_hz = t->omega * CW_DEC_FS / (2.0f * (float)M_PI);
    if (freq_hz < low_hz) {
        freq_hz = low_hz;
    } else if (freq_hz > high_hz) {
        freq_hz = high_hz;
    } else {
        return;
    }
    t->omega = 2.0f * (float)M_PI * freq_hz / CW_DEC_FS;
}

static void cw_tracker_step(CwToneTracker *t, float dphi) {
    float delta = dphi * CW_DEC_PLL_BETA;

    t->omega += dphi * CW_DEC_PLL_ALPHA;
    cw_tracker_clamp_omega(t);
    if (delta != 0.0f) {
        Sdr_Nco_Rotate(&t->nco, -delta);
    }
    Sdr_Nco_SetStep(&t->nco, cosf(t->omega), -sinf(t->omega));
}

static void cw_tracker_update_alive(CwToneTracker *t, float avg_re, float avg_q) {
    float power4 = avg_re * avg_re + avg_q * avg_q;
    float r4;
    bool  alive;

    if (t->noise4 <= 0.0f) {
        return;
    }
    if (!t->ema_seeded) {
        t->ema_power4 = power4;
        t->ema_seeded = true;
    } else {
        t->ema_power4 += CW_DEC_ALIVE_EMA * (power4 - t->ema_power4);
    }
    r4 = power4 / t->noise4;
    alive = (t->ema_power4 / t->noise4) > CW_DEC_VETO_THRESHOLD;

    if (alive) {
        t->alive_counter = 0;
    } else if (t->alive_counter < CW_DEC_VETO_LENGTH) {
        t->alive_counter++;
    }

    if (power4 > 1.0e-8f) {
        float inv = 1.0f / sqrtf(power4);
        float nr = avg_re * inv;
        float nq = avg_q * inv;

        if (t->was_alive && alive) {
            float w = (r4 - CW_DEC_PLL_WEIGHT_LO) /
                      (CW_DEC_PLL_WEIGHT_HI - CW_DEC_PLL_WEIGHT_LO);
            float phase_error;

            if (w < 0.0f) {
                w = 0.0f;
            } else if (w > 1.0f) {
                w = 1.0f;
            }
            phase_error = nq * t->prev_avg_re - nr * t->prev_avg_q;
            if (w > 0.0f) {
                cw_tracker_step(t, w * phase_error);
            }
        }
        t->prev_avg_re = nr;
        t->prev_avg_q = nq;
    }
    t->was_alive = alive;
}

static void cw_tracker_set_freq(CwToneTracker *t, float freq_hz) {
    t->omega = 2.0f * (float)M_PI * freq_hz / CW_DEC_FS;
    cw_tracker_clamp_omega(t);
    Sdr_Nco_SetStep(&t->nco, cosf(t->omega), -sinf(t->omega));
    t->own_snr_db = 0.0f;
    memset(t->fir_re, 0, sizeof(t->fir_re));
    memset(t->fir_q, 0, sizeof(t->fir_q));
    memset(t->win_re, 0, sizeof(t->win_re));
    memset(t->win_q, 0, sizeof(t->win_q));
    t->win_w = 0u;
    t->n_samples = 0u;
    t->n_pll = 0u;
    t->acc_pll_re = 0.0f;
    t->acc_pll_q = 0.0f;
    t->prev_avg_re = 0.0f;
    t->prev_avg_q = 0.0f;
    t->ema_seeded = false;
    t->was_alive = false;
}

static void cw_tracker_reset(CwToneTracker *t, bool full) {
    if (full) {
        Sdr_Nco_Init(&t->nco);
        t->omega = 0.0f;
        t->alive_counter = CW_DEC_VETO_LENGTH;
        t->retune_hold_frames = 0u;
        t->ema_power4 = 0.0f;
        t->noise4 = 0.0f;
        t->integ_size = CW_DEC_INTEG_SIZE_LONG;
    }
    cw_tracker_set_freq(t, 0.0f);
}

static float cw_tracker_get_freq_hz(const CwToneTracker *t) {
    return t->omega * CW_DEC_FS / (2.0f * (float)M_PI);
}

static float cw_fft_snr_at_hz(const CwFftAnalyzer *f, float freq_hz) {
    int   k;
    float value;

    if (f->noise_bin_smoothed <= 0.0f) {
        return 0.0f;
    }
    k = (int)lroundf(freq_hz * (float)CW_DEC_FFT_SIZE / CW_DEC_FS) &
        (int)(CW_DEC_FFT_SIZE - 1u);
    value = f->power[k] / f->noise_bin_smoothed *
            CW_DEC_NOISE_MEDIAN_TO_MEAN;
    return fmaxf(value, 1.0e-12f);
}

static void cw_tracker_set_noise(CwToneTracker *t, float noise_integr) {
    t->noise4 = noise_integr * cw_noise4_scale(t->integ_size);
}

static bool cw_tracker_consider_retune(CwToneTracker *t,
                                       const CwFrameObservation *obs) {
    float bin_hz = CW_DEC_FS / (float)CW_DEC_FFT_SIZE;
    bool  old_present = t->own_snr_db >= CW_DEC_FFT_STRONG_DB;

    if (t->retune_hold_frames > 0u) {
        t->retune_hold_frames--;
        if (old_present) {
            return false;
        }
    }
    if (obs->stable_frames < CW_DEC_STABLE_FRAMES_MIN) {
        return false;
    }
    if (old_present && t->alive_counter < CW_DEC_VETO_LENGTH) {
        return false;
    }
    if (fabsf(obs->freq_hz - cw_tracker_get_freq_hz(t)) <
        CW_DEC_RETUNE_BINS * bin_hz) {
        return false;
    }
    cw_tracker_set_freq(t, obs->freq_hz);
    t->retune_hold_frames = CW_DEC_RETUNE_HOLD_FRAMES;
    return true;
}

static float cw_tracker_process(CwToneTracker *t, float in_re, float in_im) {
    float bb_re = in_re * t->nco.real - in_im * t->nco.imag;
    float bb_q = in_re * t->nco.imag + in_im * t->nco.real;
    float out_re = 0.0f;
    float out_q = 0.0f;

    Sdr_Nco_Step(&t->nco);
    for (uint32_t i = CW_DEC_NTAPS_MAX - 1u; i > 0u; i--) {
        t->fir_re[i] = t->fir_re[i - 1u];
        t->fir_q[i] = t->fir_q[i - 1u];
    }
    t->fir_re[0] = bb_re;
    t->fir_q[0] = bb_q;
    {
        uint32_t taps = cw_filter_taps((CwFilterMode)t->fir_mode);

        for (uint32_t i = 0u; i < taps; i++) {
            out_re += t->fir_coeffs[t->fir_mode][i] * t->fir_re[i];
            out_q += t->fir_coeffs[t->fir_mode][i] * t->fir_q[i];
        }
    }

    t->win_re[t->win_w] = out_re;
    t->win_q[t->win_w] = out_q;
    t->win_w = (t->win_w + 1u) % t->integ_size;
    t->n_samples++;
    if (t->n_samples < CW_DEC_INTEG_HOP) {
        return -1.0f;
    }
    t->n_samples = 0u;

    {
        float avg_re = 0.0f;
        float avg_q = 0.0f;
        float power;

        for (uint32_t i = 0u; i < t->integ_size; i++) {
            avg_re += t->win_re[i];
            avg_q += t->win_q[i];
        }
        avg_re /= (float)t->integ_size;
        avg_q /= (float)t->integ_size;
        power = avg_re * avg_re + avg_q * avg_q;

        t->acc_pll_re += avg_re;
        t->acc_pll_q += avg_q;
        t->n_pll++;
        if (t->n_pll >= CW_DEC_ALIVE_DECIM) {
            float m_re = t->acc_pll_re / (float)CW_DEC_ALIVE_DECIM;
            float m_q = t->acc_pll_q / (float)CW_DEC_ALIVE_DECIM;

            t->n_pll = 0u;
            t->acc_pll_re = 0.0f;
            t->acc_pll_q = 0.0f;
            cw_tracker_update_alive(t, m_re, m_q);
        }
        return power;
    }
}

static void cw_detector_update_thresholds(CwDetector *d, float r) {
    float decay;

    if (d->state && r > d->snr_peak) {
        d->snr_peak = r;
    }
    decay = d->state ? 0.97f : 0.94f;
    d->snr_peak *= decay;
    if (d->snr_peak < 1.0f) {
        d->snr_peak = 1.0f;
    }
    d->t_on = fmaxf(d->snr_peak * cw_db_to_lin(-3.0f),
                    cw_db_to_lin(d->user_floor_db));
    d->t_off = fmaxf(d->snr_peak * cw_db_to_lin(-6.0f),
                     cw_db_to_lin(d->user_floor_db - 3.0f));
    d->t_cross = 1.0f + (d->snr_peak - 1.0f) * cw_db_to_lin(-6.0f);
}

static float cw_detector_interpolate_dt(CwDetector *d,
                                        uint32_t integ_size) {
    float s_after = sqrtf(fmaxf(d->r_after - 1.0f, 0.0f));
    float s_before = sqrtf(fmaxf(d->r_before - 1.0f, 0.0f));
    float s_cross = sqrtf(fmaxf(d->t_cross - 1.0f, 0.0f));
    float hop = (float)CW_DEC_INTEG_HOP;
    float size = (float)integ_size;
    float denom = s_after - s_before;
    float dt;

    if (fabsf(denom) < 1.0e-3f) {
        return -hop;
    }
    dt = -hop * (s_after - s_cross) / denom;
    if (dt > 0.0f) {
        dt = 0.0f;
    } else if (dt < -(size + hop)) {
        dt = -(size + hop);
    }
    return dt;
}

static CwDetectorResult cw_detector_feed(CwDetector *d, float power,
                                         float noise, uint32_t integ_size) {
    float r = (noise > 0.0f) ? power / noise : 0.0f;
    float crossing_offset = 0.0f;
    int   edge = 0;
    bool  pending_flip = false;

    if (!d->state) {
        if (r > d->t_on) {
            pending_flip = true;
            if (d->cnt_on == 0u) {
                d->r_after = r;
            }
            d->cnt_on++;
            if (d->cnt_on >= d->n_on) {
                crossing_offset = -cw_detector_interpolate_dt(d, integ_size);
                d->state = true;
                d->cnt_on = 0u;
                edge = +1;
            }
        } else {
            d->cnt_on = 0u;
        }
    } else {
        if (r < d->t_off) {
            pending_flip = true;
            if (d->cnt_off == 0u) {
                d->r_after = r;
            }
            d->cnt_off++;
            if (d->cnt_off >= d->n_off) {
                crossing_offset = -cw_detector_interpolate_dt(d, integ_size);
                d->state = false;
                d->cnt_off = 0u;
                edge = -1;
            }
        } else {
            d->cnt_off = 0u;
        }
    }
    if (!pending_flip) {
        d->r_before = r;
    }
    cw_detector_update_thresholds(d, r);
    return (CwDetectorResult){
        .edge = edge,
        .dt = 1000.0f * crossing_offset / CW_DEC_FS,
    };
}

static void cw_detector_reset(CwDetector *d, bool full) {
    if (full) {
        d->user_floor_db = 5.0f;
    }
    d->t_on = 4.0f;
    d->t_off = 2.0f;
    d->t_cross = 2.0f;
    d->snr_peak = 10.0f;
    d->state = false;
    d->n_on = 4u;
    d->n_off = 4u;
    d->cnt_on = 0u;
    d->cnt_off = 0u;
    d->r_before = 0.0f;
    d->r_after = 0.0f;
}

static void cw_detector_set_threshold(CwDetector *d, float db) {
    if (db < CW_DEC_THRESHOLD_MIN_DB) {
        db = CW_DEC_THRESHOLD_MIN_DB;
    } else if (db > CW_DEC_THRESHOLD_MAX_DB) {
        db = CW_DEC_THRESHOLD_MAX_DB;
    }
    d->user_floor_db = db;
}

static void cw_classifier_update_boundaries(CwTimeClassifier *c) {
    c->threshold_dot_dash = CW_DEC_DOT_DASH_TH_K * c->unit_ms;
    c->threshold_elem_letter = CW_DEC_ELEM_LETTER_TH_K * c->unit_ms;
    c->threshold_letter_word = CW_DEC_LETTER_WORD_TH_K * c->unit_ms;
}

static float cw_clampf(float v, float lo, float hi) {
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static void cw_classifier_decay_histogram(CwTimeClassifier *c) {
    for (uint32_t i = 0u; i < CW_DEC_HIST_BINS; i++) {
        c->hist[i] *= CW_DEC_HIST_FORGET;
    }
}

static void cw_classifier_add_sample(CwTimeClassifier *c, float duration_ms) {
    int center;
    float norm = 0.0f;

    cw_classifier_decay_histogram(c);
    if (duration_ms < CW_DEC_HIST_MIN_INTERVAL_MS) {
        return;
    }
    center = (int)lroundf(duration_ms / CW_DEC_HIST_BIN_MS);
    if (center < 0 || center >= (int)CW_DEC_HIST_BINS) {
        return;
    }
    c->hist_samples++;
    for (int k = -CW_DEC_SPREAD_HALF_BINS; k <= CW_DEC_SPREAD_HALF_BINS; k++) {
        int bin = center + k;

        if (bin >= 0 && bin < (int)CW_DEC_HIST_BINS) {
            norm += (float)(CW_DEC_SPREAD_HALF_BINS + 1 - abs(k));
        }
    }
    if (norm <= 0.0f) {
        return;
    }
    for (int k = -CW_DEC_SPREAD_HALF_BINS; k <= CW_DEC_SPREAD_HALF_BINS; k++) {
        int bin = center + k;

        if (bin < 0 || bin >= (int)CW_DEC_HIST_BINS) {
            continue;
        }
        c->hist[bin] += (float)(CW_DEC_SPREAD_HALF_BINS + 1 - abs(k)) / norm;
    }
}

static float cw_classifier_hyp_fit(float unit_ms, float duration_ms,
                                   bool is_mark) {
    int   max_level = is_mark ? 2 : 3;
    float x = log2f(duration_ms / unit_ms + 1.0f);
    int   level = (int)lroundf(x);
    float err;
    float q;

    if (level < 1) {
        level = 1;
    } else if (level > max_level) {
        level = max_level;
    }
    err = fabsf(x - (float)level);
    if (err >= CW_DEC_HYP_TOL) {
        return 0.0f;
    }
    q = 1.0f - err / CW_DEC_HYP_TOL;
    return q * q;
}

static void cw_classifier_clear_hypotheses(CwTimeClassifier *c) {
    memset(c->hyp_score, 0, sizeof(c->hyp_score));
    c->hyp_max_score = 0.0f;
    c->cur_hyp_score = 0.0f;
    c->hyp_best = -1;
    c->hyp_pending = -1;
    c->hyp_pending_frames = 0;
}

static void cw_classifier_init_hypotheses(CwTimeClassifier *c) {
    float unit = CW_DEC_UNIT_MS_MIN;

    for (uint32_t i = 0u; i < CW_DEC_HYP_COUNT; i++) {
        c->hyp_unit[i] = unit;
        unit *= CW_DEC_HYP_UNIT_STEP;
    }
    cw_classifier_clear_hypotheses(c);
}

static void cw_classifier_update_hypotheses(CwTimeClassifier *c,
                                            float duration_ms, bool is_mark) {
    float weight = is_mark ? 1.0f : CW_DEC_HYP_SPACE_WEIGHT;
    float best_score = -1.0f;
    int   best = -1;
    float confidence;
    float ratio;
    bool  far;

    c->hyp_max_score = c->hyp_max_score * CW_DEC_HYP_DECAY + weight;
    c->cur_hyp_score =
        c->cur_hyp_score * CW_DEC_HYP_DECAY +
        weight * cw_classifier_hyp_fit(c->unit_ms, duration_ms, is_mark);
    for (uint32_t i = 0u; i < CW_DEC_HYP_COUNT; i++) {
        c->hyp_score[i] =
            c->hyp_score[i] * CW_DEC_HYP_DECAY +
            weight * cw_classifier_hyp_fit(c->hyp_unit[i], duration_ms,
                                           is_mark);
        if (c->hyp_score[i] > best_score) {
            best_score = c->hyp_score[i];
            best = (int)i;
        }
    }
    c->hyp_best = best;
    if (best < 0 || c->hyp_max_score <= 0.0f) {
        c->hyp_pending = -1;
        c->hyp_pending_frames = 0;
        return;
    }
    confidence = best_score / c->hyp_max_score;
    ratio = c->hyp_unit[best] / c->unit_ms;
    far = (ratio > CW_DEC_HYP_FAR_K) || (ratio < 1.0f / CW_DEC_HYP_FAR_K);
    if (!far || confidence < CW_DEC_HYP_CONF_MIN ||
        best_score < c->cur_hyp_score * CW_DEC_HYP_GAIN_MIN) {
        c->hyp_pending = -1;
        c->hyp_pending_frames = 0;
        return;
    }
    if (c->hyp_pending == best) {
        c->hyp_pending_frames++;
    } else {
        c->hyp_pending = best;
        c->hyp_pending_frames = 1;
    }
    if (c->hyp_pending_frames < CW_DEC_HYP_CONFIRM) {
        return;
    }
    c->unit_ms = c->hyp_unit[best];
    c->cur_hyp_score = best_score;
    c->candidate_unit_ms = -1.0f;
    c->relock_frames = 0;
    memset(c->hist, 0, sizeof(c->hist));
    c->hist_samples = 0;
    cw_classifier_update_boundaries(c);
    c->hyp_pending = -1;
    c->hyp_pending_frames = 0;
}

static float cw_classifier_estimate_unit(const CwTimeClassifier *c) {
    const int bins = (int)CW_DEC_HIST_BINS;
    float max_val = 0.0f;
    float min_prom;
    int   p1 = -1;
    int   cut = -1;
    int   valley;
    float p1_ms;
    float mass = 0.0f;
    float sum = 0.0f;

    for (uint32_t i = 0u; i < CW_DEC_HIST_BINS; i++) {
        if (c->hist[i] > max_val) {
            max_val = c->hist[i];
        }
    }
    if (max_val <= 0.0f) {
        return -1.0f;
    }
    min_prom = CW_DEC_PEAK_PROMINENCE_FRAC * max_val;

    for (int i = 0; i < bins; i++) {
        float left = (i > 0) ? c->hist[i - 1] : 0.0f;
        float right = (i + 1 < bins) ? c->hist[i + 1] : 0.0f;

        if (c->hist[i] >= min_prom && c->hist[i] > left &&
            c->hist[i] >= right) {
            p1 = i;
            break;
        }
    }
    if (p1 < 0) {
        return -1.0f;
    }
    p1_ms = (float)p1 * CW_DEC_HIST_BIN_MS;
    for (int i = p1 + 1; i < bins; i++) {
        float left = c->hist[i - 1];
        float right = (i + 1 < bins) ? c->hist[i + 1] : 0.0f;

        if (c->hist[i] >= min_prom && c->hist[i] > left &&
            c->hist[i] >= right &&
            (float)i * CW_DEC_HIST_BIN_MS >= CW_DEC_CLUSTER_SEP_K * p1_ms) {
            cut = i;
            break;
        }
    }
    if (cut < 0) {
        cut = (int)lroundf(CW_DEC_CENTROID_CAP_K * p1_ms / CW_DEC_HIST_BIN_MS);
        if (cut >= bins) {
            cut = bins - 1;
        }
    }
    if (cut <= p1) {
        cut = (p1 + 1 < bins) ? p1 + 1 : bins - 1;
    }
    valley = p1;
    for (int i = p1; i <= cut; i++) {
        if (c->hist[i] < c->hist[valley]) {
            valley = i;
        }
    }
    for (int i = 0; i <= valley; i++) {
        mass += c->hist[i];
        sum += (float)i * c->hist[i];
    }
    if (mass <= 0.0f) {
        return -1.0f;
    }
    return (sum / mass) * CW_DEC_HIST_BIN_MS;
}

static void cw_classifier_update_unit(CwTimeClassifier *c) {
    float candidate = cw_classifier_estimate_unit(c);
    bool  repeats;

    if (candidate < CW_DEC_RELOCK_MIN_UNIT_MS) {
        c->candidate_unit_ms = -1.0f;
        c->relock_frames = 0;
        return;
    }
    candidate = cw_clampf(candidate, CW_DEC_UNIT_MS_MIN, CW_DEC_UNIT_MS_MAX);
    if (fabsf(candidate - c->unit_ms) <= CW_DEC_SPEED_RELOCK_FRAC * c->unit_ms) {
        c->unit_ms = cw_clampf(
            c->unit_ms + CW_DEC_UNIT_EMA_GAIN * (candidate - c->unit_ms),
            CW_DEC_UNIT_MS_MIN, CW_DEC_UNIT_MS_MAX);
        c->candidate_unit_ms = -1.0f;
        c->relock_frames = 0;
    } else {
        if (c->hist_samples < CW_DEC_MIN_RELOCK_SAMPLES) {
            c->candidate_unit_ms = -1.0f;
            c->relock_frames = 0;
            return;
        }
        repeats = c->relock_frames > 0 &&
                  fabsf(candidate - c->candidate_unit_ms) <=
                      CW_DEC_SPEED_RELOCK_FRAC * candidate;
        c->candidate_unit_ms = candidate;
        c->relock_frames = repeats ? c->relock_frames + 1 : 1;
        if (c->relock_frames >= CW_DEC_SPEED_CONFIRM_FRAMES) {
            memset(c->hist, 0, sizeof(c->hist));
            c->hist_samples = 0;
            c->unit_ms = candidate;
            c->candidate_unit_ms = -1.0f;
            c->relock_frames = 0;
        }
    }
    cw_classifier_update_boundaries(c);
}

static CwToken cw_classifier_classify(CwTimeClassifier *c, bool closed_on,
                                      float duration_ms) {
    CwToken token;

    cw_classifier_add_sample(c, duration_ms);
    cw_classifier_update_hypotheses(c, duration_ms, closed_on);
    cw_classifier_update_unit(c);
    if (closed_on) {
        token = (duration_ms < c->threshold_dot_dash)
                    ? CW_TOKEN_DOT : CW_TOKEN_DASH;
    } else if (duration_ms < c->threshold_elem_letter) {
        token = CW_TOKEN_ELEMENT_SPACE;
    } else if (duration_ms < c->threshold_letter_word) {
        token = CW_TOKEN_LETTER_SPACE;
    } else {
        token = CW_TOKEN_WORD_SPACE;
    }
    return token;
}

static CwToken cw_classifier_feed(CwTimeClassifier *c, int edge, float dt) {
    CwToken token = CW_TOKEN_NONE;

    if (edge != 0) {
        if (c->is_now_on || !c->idle_reported) {
            c->current_duration_ms -= dt;
            if (c->current_duration_ms < 0.0f) {
                c->current_duration_ms = 0.0f;
            }
            token = cw_classifier_classify(c, c->is_now_on,
                                           c->current_duration_ms);
        }
        c->is_now_on = (edge > 0);
        c->current_duration_ms = (float)CW_DEC_BIN_SIZE_MS + dt;
        if (edge > 0) {
            c->idle_reported = false;
        }
    } else {
        c->current_duration_ms += (float)CW_DEC_BIN_SIZE_MS;
    }

    if (!c->is_now_on && !c->idle_reported) {
        float limit = fmaxf(CW_DEC_IDLE_WORD_K * c->threshold_elem_letter,
                            CW_DEC_IDLE_WORD_MIN_MS);

        if (c->current_duration_ms >= limit) {
            c->idle_reported = true;
            c->current_duration_ms = 0.0f;
            token = CW_TOKEN_WORD_SPACE;
        }
    }
    return token;
}

static void cw_classifier_on_retune(CwTimeClassifier *c) {
    c->current_duration_ms = 0.0f;
    c->idle_reported = !c->is_now_on;
}

static void cw_classifier_reset(CwTimeClassifier *c, bool full) {
    if (full) {
        memset(c->hist, 0, sizeof(c->hist));
        c->hist_samples = 0;
        c->unit_ms = CW_DEC_UNIT_MS_DEFAULT;
        c->candidate_unit_ms = -1.0f;
        c->relock_frames = 0;
        cw_classifier_init_hypotheses(c);
        cw_classifier_update_boundaries(c);
    } else {
        cw_classifier_clear_hypotheses(c);
    }
    c->is_now_on = false;
    c->current_duration_ms = 0.0f;
    c->idle_reported = false;
}

static void cw_text_clear(void) {
    uint32_t key = Bsp_Irq_SaveLow();

    memset(s_text, 0, sizeof(s_text));
    s_text_len = 0u;
    s_wpm = 0.0f;
    s_wpm_valid = false;
    Bsp_Irq_RestoreLow(key);
}

static void cw_text_append_raw(char ch) {
    uint32_t key = Bsp_Irq_SaveLow();

    if (s_text_len < (SDR_CW_DECODER_TEXT_SIZE - 1u)) {
        s_text[s_text_len++] = ch;
        s_text[s_text_len] = '\0';
    } else {
        memmove(s_text, s_text + 1u, SDR_CW_DECODER_TEXT_SIZE - 2u);
        s_text[SDR_CW_DECODER_TEXT_SIZE - 2u] = ch;
        s_text[SDR_CW_DECODER_TEXT_SIZE - 1u] = '\0';
    }
    Bsp_Irq_RestoreLow(key);
}

static void cw_morse_append_char(CwMorse *m, char ch) {
    if (m->last_char == ' ' && ch == ' ') {
        return;
    }
    m->last_char = ch;
    cw_text_append_raw(ch);
}

static void cw_morse_append_string(const char *s) {
    if (s == 0) {
        return;
    }
    while (*s != '\0') {
        cw_text_append_raw(*s++);
    }
}

static bool cw_morse_check_exceptions(CwMorse *m) {
    size_t count = sizeof(s_morse_exceptions) / sizeof(s_morse_exceptions[0]);

    for (size_t i = 0u; i < count; i++) {
        const CwMorseException *ex = &s_morse_exceptions[i];
        size_t len = strlen(ex->morse);

        if (m->buffer_len == len &&
            memcmp(m->raw_buffer, ex->morse, len) == 0) {
            cw_morse_append_string(ex->text);
            return true;
        }
    }
    return false;
}

static void cw_morse_decode_pending(CwMorse *m) {
    if (m->buffer_len == 0u) {
        return;
    }
    if (!cw_morse_check_exceptions(m)) {
        char ch = ' ';

        if (m->tree_index > 0u && m->tree_index < sizeof(s_morse_tree)) {
            ch = s_morse_tree[m->tree_index];
        }
        if (ch == ' ') {
            cw_morse_append_string("<ERR>");
        } else {
            cw_morse_append_char(m, ch);
        }
    }
}

static void cw_morse_handle_token(CwMorse *m, CwToken token) {
    switch (token) {
    case CW_TOKEN_DOT:
        if (m->buffer_len < sizeof(m->raw_buffer)) {
            m->raw_buffer[m->buffer_len++] = '.';
        }
        if (m->tree_index < sizeof(s_morse_tree)) {
            m->tree_index = m->tree_index * 2u + 1u;
        }
        break;
    case CW_TOKEN_DASH:
        if (m->buffer_len < sizeof(m->raw_buffer)) {
            m->raw_buffer[m->buffer_len++] = '-';
        }
        if (m->tree_index < sizeof(s_morse_tree)) {
            m->tree_index = m->tree_index * 2u + 2u;
        }
        break;
    case CW_TOKEN_LETTER_SPACE:
        cw_morse_decode_pending(m);
        m->tree_index = 0u;
        m->buffer_len = 0u;
        break;
    case CW_TOKEN_WORD_SPACE:
        cw_morse_decode_pending(m);
        if (s_text_len > 0u && m->last_char != ' ') {
            cw_morse_append_char(m, ' ');
        }
        m->tree_index = 0u;
        m->buffer_len = 0u;
        break;
    case CW_TOKEN_ELEMENT_SPACE:
    case CW_TOKEN_NONE:
    default:
        break;
    }
}

static void cw_morse_reset(CwMorse *m, bool full) {
    m->tree_index = 0u;
    m->buffer_len = 0u;
    if (full) {
        m->last_char = 'A';
    }
}

static void cw_decoder_clear_ring(void) {
    uint32_t key = Bsp_Irq_SaveLow();

    s_ring_wr = 0u;
    s_ring_rd = 0u;
    s_ring_overflow = false;
    Bsp_Irq_RestoreLow(key);
    s_reset_isr_pending = true;
}

static void cw_decoder_hard_reset(bool clear_text) {
    cw_fft_reset(&s_dec.fft);
    cw_tracker_reset(&s_dec.tracker, true);
    cw_detector_reset(&s_dec.detector, false);
    cw_classifier_reset(&s_dec.classifier, true);
    cw_morse_reset(&s_dec.morse, true);
    cw_decoder_clear_ring();
    if (clear_text) {
        cw_text_clear();
    }
}

static void cw_decoder_soft_reset(void) {
    cw_fft_reset(&s_dec.fft);
    cw_tracker_reset(&s_dec.tracker, true);
    cw_detector_reset(&s_dec.detector, false);
    cw_classifier_reset(&s_dec.classifier, false);
    cw_classifier_on_retune(&s_dec.classifier);
    cw_morse_reset(&s_dec.morse, false);
    cw_decoder_clear_ring();
}

static void cw_set_wpm_from_classifier(void) {
    if (!s_wpm_valid) {
        return;
    }
    {
        float wpm = CW_DEC_WPM_K / s_dec.classifier.unit_ms;

        if (wpm > 999.0f) {
            wpm = 999.0f;
        }
        s_wpm = wpm;
    }
}

static void cw_decoder_set_filter_mode(CwFilterMode mode) {
    CwFilterMode old_mode = (CwFilterMode)s_dec.tracker.fir_mode;

    if (mode == old_mode) {
        return;
    }
    s_dec.tracker.fir_mode = (uint8_t)mode;
    if (!s_dec.detector.state) {
        float delta = cw_filter_delay_ms(old_mode) -
                      cw_filter_delay_ms(mode);

        /* A filter change while OFF shifts the next crossing by the group
         * delay difference; compensate the in-flight OFF interval. */
        s_dec.classifier.current_duration_ms = fmaxf(
            s_dec.classifier.current_duration_ms + delta, 0.0f);
    }
}

static uint32_t cw_decoder_want_integ_size(void) {
    uint32_t cur = s_dec.tracker.integ_size;
    uint32_t want = CW_DEC_INTEG_SIZE_NORMAL;

    if (s_wpm >= CW_DEC_INTEG_LONG_MIN_WPM &&
        s_wpm <= CW_DEC_INTEG_LONG_MAX_WPM) {
        want = CW_DEC_INTEG_SIZE_LONG;
    } else if (s_wpm < CW_DEC_INTEG_LONG_MIN_WPM) {
        float enter = CW_DEC_INTEG_WEAK_ENTER_DB;
        float exit = CW_DEC_INTEG_WEAK_EXIT_DB;

        if (cur == CW_DEC_INTEG_SIZE_LONG) {
            want = (s_dec.fft.snr_hold_db > exit)
                       ? CW_DEC_INTEG_SIZE_NORMAL
                       : CW_DEC_INTEG_SIZE_LONG;
        } else {
            want = (s_dec.fft.snr_hold_db < enter)
                       ? CW_DEC_INTEG_SIZE_LONG
                       : CW_DEC_INTEG_SIZE_NORMAL;
        }
    }
    return want;
}

static void cw_decoder_set_integ_size(uint32_t size) {
    uint32_t old = s_dec.tracker.integ_size;

    if (size == old) {
        return;
    }
    s_dec.tracker.integ_size = size;
    memset(s_dec.tracker.win_re, 0, sizeof(s_dec.tracker.win_re));
    memset(s_dec.tracker.win_q, 0, sizeof(s_dec.tracker.win_q));
    s_dec.tracker.win_w = 0u;
    if (!s_dec.detector.state) {
        float old_delay = 0.5f * (float)(old - 1u) * 1000.0f / CW_DEC_FS;
        float new_delay = 0.5f * (float)(size - 1u) * 1000.0f / CW_DEC_FS;

        s_dec.classifier.current_duration_ms = fmaxf(
            s_dec.classifier.current_duration_ms + old_delay - new_delay,
            0.0f);
    }
    if (s_dec.fft.noise_bin_smoothed > 0.0f) {
        s_dec.fft.noise_integr =
            s_dec.fft.noise_bin_smoothed * cw_noise_align(size);
        cw_tracker_set_noise(&s_dec.tracker, s_dec.fft.noise_integr);
    }
}

static void cw_decoder_adapt_integ(void) {
    uint32_t want;

    if (!s_wpm_valid) {
        return;
    }
    want = cw_decoder_want_integ_size();
    if (want == s_dec.tracker.integ_size || s_dec.detector.state) {
        return;
    }
    if (s_dec.classifier.current_duration_ms <
        CW_DEC_FILTER_SWITCH_GAP_K * s_dec.classifier.unit_ms) {
        return;
    }
    cw_decoder_set_integ_size(want);
}

static void cw_decoder_adapt_filter(void) {
    CwFilterMode mode = (CwFilterMode)s_dec.tracker.fir_mode;
    CwFilterMode want = mode;

    if (!s_wpm_valid) {
        return;
    }
    if (mode == CW_FILTER_SLOW && s_wpm >= CW_DEC_FILTER_ENTER_FAST_WPM) {
        want = CW_FILTER_FAST;
    } else if (mode == CW_FILTER_FAST &&
               s_wpm <= CW_DEC_FILTER_EXIT_FAST_WPM) {
        want = CW_FILTER_SLOW;
    }
    if (want == mode || s_dec.detector.state) {
        return;
    }
    if (s_dec.classifier.current_duration_ms <
        CW_DEC_FILTER_SWITCH_GAP_K * s_dec.classifier.unit_ms) {
        return;
    }
    cw_decoder_set_filter_mode(want);
}

static void cw_decoder_process_sample(float re, float im) {
    CwFrameObservation obs;

    bool frame_done = cw_fft_push(&s_dec.fft, re, im, &obs);

    if (frame_done && s_dec.fft.noise_bin_smoothed > 0.0f) {
        s_dec.fft.noise_integr =
            s_dec.fft.noise_bin_smoothed *
            cw_noise_align(s_dec.tracker.integ_size);
        cw_tracker_set_noise(&s_dec.tracker, s_dec.fft.noise_integr);
        {
            float own_snr = 10.0f * log10f(cw_fft_snr_at_hz(
                &s_dec.fft, cw_tracker_get_freq_hz(&s_dec.tracker)));

            s_dec.tracker.own_snr_db = fmaxf(
                s_dec.tracker.own_snr_db - CW_DEC_SNR_HOLD_DECAY_DB,
                own_snr);
        }
        if (cw_tracker_consider_retune(&s_dec.tracker, &obs)) {
            cw_classifier_on_retune(&s_dec.classifier);
        }
    }

    {
        float power = cw_tracker_process(&s_dec.tracker, re, im);

        if (power >= 0.0f && s_dec.fft.noise_integr > 0.0f) {
            CwDetectorResult res =
                cw_detector_feed(&s_dec.detector, power,
                                 s_dec.fft.noise_integr,
                                 s_dec.tracker.integ_size);
            CwToken token = cw_classifier_feed(&s_dec.classifier, res.edge,
                                               res.dt);

            if (token != CW_TOKEN_NONE) {
                s_wpm_valid = true;
                cw_set_wpm_from_classifier();
                cw_morse_handle_token(&s_dec.morse, token);
            } else if (s_wpm_valid) {
                cw_set_wpm_from_classifier();
            }
        }
    }
    cw_decoder_adapt_filter();
    cw_decoder_adapt_integ();
}

static void cw_decoder_event(void) {
    uint32_t processed = 0u;
    uint8_t  reset_kind;
    uint32_t key = Bsp_Irq_SaveLow();

    reset_kind = s_mode_reset_pending;
    s_mode_reset_pending = 0u;
    Bsp_Irq_RestoreLow(key);
    if (reset_kind == 2u) {
        cw_decoder_hard_reset(true);
        s_feed_active = s_enabled && s_mode_active;
    } else if (reset_kind == 1u) {
        cw_decoder_soft_reset();
        s_feed_active = s_enabled && s_mode_active;
    }

    if (s_ring_overflow) {
        s_ring_overflow = false;
        cw_decoder_soft_reset();
    }
    while (processed < CW_DEC_MAX_SAMPLES_PER_EVENT) {
        uint32_t rd = s_ring_rd;
        uint32_t wr = s_ring_wr;

        if (rd == wr) {
            break;
        }
        {
            uint32_t idx = rd & CW_DEC_RING_MASK;
            float re = s_ring_i[idx];
            float im = s_ring_q[idx];

            s_ring_rd = rd + 1u;
            cw_decoder_process_sample(re, im);
            processed++;
        }
    }
    if (s_ring_wr != s_ring_rd) {
        App_Scheduler_Notify(APP_SCHED_EV_CW_DEC);
    }
}

static void cw_rx_tx_event(const AppEventRxTxEvent *evt, void *user) {
    (void)evt;
    (void)user;
    cw_decoder_soft_reset();
}

static void cw_decimators_reset(void) {
    for (uint32_t i = 0u; i < 3u; i++) {
        Sdr_HalfbandDecim_Reset(&s_hb_i[i]);
        Sdr_HalfbandDecim_Reset(&s_hb_q[i]);
    }
}

void Sdr_CwDecoder_Init(void) {
    memset(&s_dec, 0, sizeof(s_dec));
    s_pass_low_hz = -(int32_t)CW_DEC_SEARCH_HZ;
    s_pass_high_hz = (int32_t)CW_DEC_SEARCH_HZ;
    s_enabled = false;
    s_mode_active = false;
    s_feed_active = false;
    s_mode_reset_pending = 0u;
    s_reset_isr_pending = false;
    s_mode = SDR_MOD_LSB;
    s_text[0] = '\0';
    s_text_len = 0u;
    s_wpm = 0.0f;
    s_wpm_valid = false;
    cw_fft_init(&s_dec.fft);
    cw_fir_design(s_dec.tracker.fir_coeffs[CW_FILTER_SLOW],
                  CW_DEC_NTAPS_SLOW);
    cw_fir_design(s_dec.tracker.fir_coeffs[CW_FILTER_FAST],
                  CW_DEC_NTAPS_FAST);
    s_dec.tracker.fir_mode = CW_FILTER_SLOW;
    s_dec.tracker.integ_size = CW_DEC_INTEG_SIZE_LONG;
    cw_detector_reset(&s_dec.detector, true);
    cw_classifier_reset(&s_dec.classifier, true);
    cw_morse_reset(&s_dec.morse, true);

    Sdr_HalfbandDecim_Init(&s_hb_i[0], sdr_decim_cw_12_6_coeffs,
                           SDR_DECIM_CW_12_6_NUM_TAPS, s_hb_state_12_6[0],
                           16u);
    Sdr_HalfbandDecim_Init(&s_hb_q[0], sdr_decim_cw_12_6_coeffs,
                           SDR_DECIM_CW_12_6_NUM_TAPS, s_hb_state_12_6[1],
                           16u);
    Sdr_HalfbandDecim_Init(&s_hb_i[1], sdr_decim_cw_6_3_coeffs,
                           SDR_DECIM_CW_6_3_NUM_TAPS, s_hb_state_6_3[0], 8u);
    Sdr_HalfbandDecim_Init(&s_hb_q[1], sdr_decim_cw_6_3_coeffs,
                           SDR_DECIM_CW_6_3_NUM_TAPS, s_hb_state_6_3[1], 8u);
    Sdr_HalfbandDecim_Init(&s_hb_i[2], sdr_decim_cw_3_1p5_coeffs,
                           SDR_DECIM_CW_3_1P5_NUM_TAPS, s_hb_state_3_1p5[0],
                           4u);
    Sdr_HalfbandDecim_Init(&s_hb_q[2], sdr_decim_cw_3_1p5_coeffs,
                           SDR_DECIM_CW_3_1P5_NUM_TAPS, s_hb_state_3_1p5[1],
                           4u);
    cw_decimators_reset();

    s_enabled = false;
    s_mode_active = false;
    s_feed_active = false;
    s_mode_reset_pending = 0u;
    s_mode = SDR_MOD_LSB;
    s_reset_isr_pending = false;
    s_ring_wr = 0u;
    s_ring_rd = 0u;
    s_ring_overflow = false;
    memset(s_text, 0, sizeof(s_text));
    s_text_len = 0u;
    s_wpm = 0.0f;
    s_wpm_valid = false;
    cw_decoder_hard_reset(true);

    if (App_Scheduler_AddEvent(cw_decoder_event, APP_SCHED_EV_CW_DEC) != 0) {
        LOG_ERROR("decoder event registration failed");
    }
    if (!s_rx_tx_subscribed &&
        App_Event_SubscribeRxTx(cw_rx_tx_event, 0) == 0) {
        s_rx_tx_subscribed = true;
    }
}

void Sdr_CwDecoder_SetEnabled(bool enabled) {
    if (s_enabled == enabled) {
        return;
    }
    s_feed_active = false;
    s_enabled = enabled;
    cw_decoder_hard_reset(true);
    s_feed_active = enabled && s_mode_active;
}

void Sdr_CwDecoder_SetThresholdDb(float db) {
    cw_detector_set_threshold(&s_dec.detector, db);
}


void Sdr_CwDecoder_SetPassband(int32_t low_hz, int32_t high_hz) {
    uint32_t key;
    int32_t  limit = (int32_t)CW_DEC_SEARCH_HZ;

    if (low_hz > high_hz) {
        int32_t tmp = low_hz;
        low_hz = high_hz;
        high_hz = tmp;
    }
    if (low_hz < -limit) {
        low_hz = -limit;
    }
    if (high_hz > limit) {
        high_hz = limit;
    }
    key = Bsp_Irq_SaveLow();
    s_pass_low_hz = low_hz;
    s_pass_high_hz = high_hz;
    Bsp_Irq_RestoreLow(key);
}

void Sdr_CwDecoder_SetMode(SdrModulation mode) {
    bool active = (mode == SDR_MOD_CW || mode == SDR_MOD_CWR);
    uint32_t key;

    if (mode == s_mode && active == s_mode_active) {
        return;
    }
    key = Bsp_Irq_SaveLow();
    s_mode_reset_pending = (active && s_mode_active) ? 1u : 2u;
    s_mode = mode;
    s_mode_active = active;
    s_feed_active = false;
    Bsp_Irq_RestoreLow(key);
    App_Scheduler_Notify(APP_SCHED_EV_CW_DEC);
}

void Sdr_CwDecoder_NotifyConfigChanged(void) {
    uint32_t key = Bsp_Irq_SaveLow();

    if (s_mode_reset_pending == 0u) {
        s_mode_reset_pending = 1u;
    }
    s_feed_active = false;
    Bsp_Irq_RestoreLow(key);
    App_Scheduler_Notify(APP_SCHED_EV_CW_DEC);
}

void Sdr_CwDecoder_FeedIq(const Sdr_IQ_Data *iq) {
    if (!s_enabled || !s_feed_active || iq == 0 || iq->i == 0 || iq->q == 0 ||
        iq->size != CW_DEC_IN_BLOCK) {
        return;
    }
    if (s_reset_isr_pending) {
        s_reset_isr_pending = false;
        cw_decimators_reset();
    }

    Sdr_HalfbandDecim_Process(&s_hb_i[0], iq->i, s_dec_i, CW_DEC_IN_BLOCK);
    Sdr_HalfbandDecim_Process(&s_hb_q[0], iq->q, s_dec_q, CW_DEC_IN_BLOCK);
    Sdr_HalfbandDecim_Process(&s_hb_i[1], s_dec_i, s_dec_i1, 8u);
    Sdr_HalfbandDecim_Process(&s_hb_q[1], s_dec_q, s_dec_q1, 8u);
    Sdr_HalfbandDecim_Process(&s_hb_i[2], s_dec_i1, s_dec_i2, 4u);
    Sdr_HalfbandDecim_Process(&s_hb_q[2], s_dec_q1, s_dec_q2, 4u);

    for (uint32_t n = 0u; n < CW_DEC_OUT_BLOCK; n++) {
        uint32_t wr = s_ring_wr;
        uint32_t rd = s_ring_rd;

        if ((uint32_t)(wr - rd) >= CW_DEC_RING_SIZE) {
            s_ring_overflow = true;
            continue;
        }
        s_ring_i[wr & CW_DEC_RING_MASK] = s_dec_i2[n];
        s_ring_q[wr & CW_DEC_RING_MASK] = s_dec_q2[n];
        s_ring_wr = wr + 1u;
    }
    if ((uint32_t)(s_ring_wr - s_ring_rd) >= CW_DEC_FFT_HOP) {
        App_Scheduler_Notify(APP_SCHED_EV_CW_DEC);
    }
}

void Sdr_CwDecoder_NotifyRetune(void) {
    cw_decoder_soft_reset();
}

float Sdr_CwDecoder_GetWpm(void) {
    return s_wpm;
}

size_t Sdr_CwDecoder_ReadText(uint16_t offset, uint8_t *dst, size_t cap) {
    size_t n;
    uint32_t key;

    if (dst == 0 || offset >= SDR_CW_DECODER_TEXT_SIZE) {
        return 0u;
    }
    n = (size_t)(SDR_CW_DECODER_TEXT_SIZE - offset);
    if (n > cap) {
        n = cap;
    }
    key = Bsp_Irq_SaveLow();
    memcpy(dst, s_text + offset, n);
    Bsp_Irq_RestoreLow(key);
    return n;
}
