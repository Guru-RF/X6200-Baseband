#include "sdr_limiter.h"

#include <math.h>

#include "app_event.h"
#include "board_config.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "drv_codec.h"
#include "sdr_common.h"

#define LOG_TAG "app.sdr.limiter"

#define SDR_LIMITER_THRESHOLD        1.0f
#define SDR_LIMITER_DELAY_SAMPLES    128u
#define SDR_LIMITER_ATTACK_MS        2u
#define SDR_LIMITER_HOLD_MS          50u
#define SDR_LIMITER_RELEASE_MS       100u
#define SDR_LIMITER_ATTACK_SAMPLES   (SDR_LIMITER_ATTACK_MS * \
                                      BOARD_AUDIO_SAMPLE_RATE_HZ / 1000u)
#define SDR_LIMITER_HOLD_SAMPLES     (SDR_LIMITER_HOLD_MS * \
                                      BOARD_AUDIO_SAMPLE_RATE_HZ / 1000u)
#define SDR_LIMITER_RELEASE_SAMPLES  (SDR_LIMITER_RELEASE_MS * \
                                      BOARD_AUDIO_SAMPLE_RATE_HZ / 1000u)
#define SDR_LIMITER_PEAK_FLOOR_DB    (-120.0f)

_Static_assert(BOARD_AUDIO_SAMPLE_RATE_HZ % 1000u == 0u,
               "limiter times require an integer number of samples per ms");
_Static_assert(SDR_LIMITER_DELAY_SAMPLES == 2u * DRV_CODEC_BLOCK_FRAMES,
               "delay line must cover two codec blocks");
_Static_assert(SDR_LIMITER_ATTACK_SAMPLES < SDR_LIMITER_DELAY_SAMPLES,
               "attack must finish before the delayed peak reaches the output");

typedef struct {
    float    delay[SDR_LIMITER_DELAY_SAMPLES];
    uint32_t delay_pos;
    uint32_t filled;
    float    gain;
    float    target;
    float    attack_step;
    float    attack_target;
    uint32_t attack_left;
    float    release_step;
    float    release_target;
    uint32_t release_left;
    uint32_t hold_left;
    float    peak_abs;
    SdrModulation tx_mode;
    AppRadioMode  radio_mode;
} SdrLimiter;

static SdrLimiter s_limiter;

static void limiter_reset_state(SdrLimiter *l)
{
    l->delay_pos      = 0u;
    l->filled         = 0u;
    l->gain           = 1.0f;
    l->target         = 1.0f;
    l->attack_step    = 0.0f;
    l->attack_target  = 1.0f;
    l->attack_left    = 0u;
    l->release_step   = 0.0f;
    l->release_target = 1.0f;
    l->release_left   = 0u;
    l->hold_left      = 0u;
    l->peak_abs       = 0.0f;
}

static void limiter_update_gain(SdrLimiter *l, float target)
{
    if (target < l->gain) {
        l->release_left = 0u;
        if (l->attack_left == 0u) {
            l->attack_target = target;
            l->attack_left   = SDR_LIMITER_ATTACK_SAMPLES;
            l->attack_step   = (l->gain - target) /
                               (float)SDR_LIMITER_ATTACK_SAMPLES;
        } else if (target < l->attack_target) {
            l->attack_target = target;
            l->attack_step   = (l->gain - target) / (float)l->attack_left;
        }
        if (l->attack_left <= 1u) {
            l->gain        = l->attack_target;
            l->attack_left = 0u;
        } else {
            l->gain -= l->attack_step;
            l->attack_left--;
        }
    } else if (target > l->gain) {
        l->attack_left = 0u;
        if (l->release_left == 0u || target > l->release_target) {
            l->release_target = target;
            l->release_left   = SDR_LIMITER_RELEASE_SAMPLES;
            l->release_step   = (target - l->gain) /
                                (float)SDR_LIMITER_RELEASE_SAMPLES;
        } else if (target < l->release_target) {
            l->release_target = target;
            l->release_step   = (target - l->gain) / (float)l->release_left;
        }
        if (l->release_left <= 1u) {
            l->gain         = l->release_target;
            l->release_left = 0u;
        } else {
            l->gain += l->release_step;
            l->release_left--;
        }
    } else {
        l->attack_left  = 0u;
        l->release_left = 0u;
    }
}

static void limiter_reset_locked(void)
{
    uint32_t key = Bsp_Irq_SaveAudio();

    limiter_reset_state(&s_limiter);
    Bsp_Irq_RestoreAudio(key);
}

/* Callbacks run in the main loop; the audio guard keeps the audio ISR out. */
static void on_rx_tx(const AppEventRxTxEvent *evt, void *user)
{
    (void)user;
    if (evt->mode != APP_RADIO_MODE_TX && s_limiter.radio_mode != evt->mode) {
        limiter_reset_locked();
    }
    s_limiter.radio_mode = evt->mode;
}

static void on_tx_cfg(const SdrTxCfg *cfg, void *user)
{
    (void)user;
    if (cfg->tx_mode == s_limiter.tx_mode) {
        return;
    }
    s_limiter.tx_mode = cfg->tx_mode;
    limiter_reset_locked();
}

void Sdr_Limiter_Init(void)
{
    s_limiter.tx_mode    = SDR_MOD_WFM;
    s_limiter.radio_mode = APP_RADIO_MODE_OFF;
    limiter_reset_state(&s_limiter);

    if (App_Event_SubscribeRxTx(on_rx_tx, 0)) {
        LOG_ERROR("App_Event_SubscribeRxTx failed");
    }
    if (App_Event_SubscribeTxCfg(on_tx_cfg, 0)) {
        LOG_ERROR("App_Event_SubscribeTxCfg failed");
    }
}

void Sdr_Limiter_Reset(void)
{
    limiter_reset_locked();
}

void Sdr_Limiter_Process(float *audio, uint32_t size)
{
    SdrLimiter *l = &s_limiter;

    if (audio == 0 || size == 0u) {
        return;
    }

    for (uint32_t n = 0u; n < size; n++) {
        float x     = audio[n];
        float ax    = fabsf(x);
        float d     = 0.0f;

        if (ax > l->peak_abs) {
            l->peak_abs = ax;
        }
        if (l->filled >= SDR_LIMITER_DELAY_SAMPLES) {
            d = l->delay[l->delay_pos];
        } else {
            l->filled++;
        }
        l->delay[l->delay_pos] = x;
        l->delay_pos++;
        if (l->delay_pos >= SDR_LIMITER_DELAY_SAMPLES) {
            l->delay_pos = 0u;
        }

        if (ax > SDR_LIMITER_THRESHOLD) {
            float req = SDR_LIMITER_THRESHOLD / ax;

            if (req < l->target) {
                l->target = req;
            }
            l->hold_left = SDR_LIMITER_HOLD_SAMPLES;
        } else if (l->hold_left > 0u) {
            l->hold_left--;
            if (l->hold_left == 0u) {
                l->target = 1.0f;
            }
        }

        limiter_update_gain(l, l->target);

        float gain = l->gain;
        audio[n] = d * gain;
    }
}

float Sdr_Limiter_GetPeakHoldDb(void)
{
    uint32_t key = Bsp_Irq_SaveAudio();
    float    peak = s_limiter.peak_abs;

    s_limiter.peak_abs = 0.0f;
    Bsp_Irq_RestoreAudio(key);

    if (!(peak > 0.0f)) {
        return SDR_LIMITER_PEAK_FLOOR_DB;
    }
    float db = Sdr_Lin2Db(peak);

    return (db > SDR_LIMITER_PEAK_FLOOR_DB) ? db : SDR_LIMITER_PEAK_FLOOR_DB;
}
