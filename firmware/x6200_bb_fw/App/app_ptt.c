#include "app_ptt.h"

#include "app_alc.h"
#include "app_atu.h"
#include "app_nvram.h"
#include "app_radio.h"
#include "app_radio_state.h"
#include "app_scheduler.h"
#include "board_config.h"
#include "bsp_board.h"
#include "bsp_exti.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "main.h"
#include "sdr_tx.h"

#define LOG_TAG "app.ptt"

/* hptt is written from the EXTI ISR, the other flags from the main loop. */
static AppPttStatus s_status;
static AppPttSource s_source;
static volatile bool s_swr_scan_out;
static AppPttSource s_applied_source;

static void set_blocked(bool on) {
    uint32_t key = Bsp_Irq_SaveLow();
    s_status.blocked = on;
    Bsp_Irq_RestoreLow(key);
}

static bool any_source_active_locked(void) {
    return s_status.mtx || s_status.iptt || s_status.civptt || s_status.hptt ||
           s_status.cwkey || s_status.calib || s_status.atu_tune ||
           s_status.swr_scan || s_status.two_tone || s_status.tandem_cal;
}

/* The host mtx flag keys TX only for non-CW modulations. In CW the host must
 * use civptt or the key, so mtx is ignored entirely and must not hold TX on. */
static bool modulation_is_cw(SdrModulation mode) {
    return mode == SDR_MOD_CW || mode == SDR_MOD_CWR;
}

/* Deterministic winner among the active requests. The ATU owns the PA while
 * tuning; calibration sources take priority over voice/host PTT so their path
 * and signal inhibit apply; the SWR scan never takes over another source. */
static AppPttSource source_from_flags_locked(SdrModulation tx_mode) {
    if (s_status.atu_tune) {
        return APP_PTT_SOURCE_ATU_TUNE;
    }
    if (s_status.two_tone) {
        return APP_PTT_SOURCE_TWO_TONE;
    }
    if (s_status.tandem_cal) {
        return APP_PTT_SOURCE_TANDEM_CAL;
    }
    if (s_status.calib) {
        return APP_PTT_SOURCE_CALIB;
    }
    if (s_status.hptt) {
        return APP_PTT_SOURCE_HPTT;
    }
    if (s_status.iptt) {
        return APP_PTT_SOURCE_IPTT;
    }
    if (s_status.civptt) {
        return APP_PTT_SOURCE_CIVPTT;
    }
    if (s_status.mtx && !modulation_is_cw(tx_mode)) {
        return APP_PTT_SOURCE_MTX;
    }
    if (s_status.cwkey) {
        return APP_PTT_SOURCE_CWKEY;
    }
    if (s_status.swr_scan) {
        return APP_PTT_SOURCE_SWR_SCAN;
    }
    return APP_PTT_SOURCE_NONE;
}

static void set_host_flag(bool *field, bool on) {
    bool changed;
    AppPttSource cur;
    uint32_t key = Bsp_Irq_SaveLow();

    changed = *field != on;
    *field = on;
    s_source = source_from_flags_locked(App_RadioState_GetTxMode());
    cur = s_source;
    Bsp_Irq_RestoreLow(key);

    App_Radio_SetTxSource(cur);

    if (changed) {
        App_Scheduler_Notify(APP_SCHED_EV_PTT);
    }
}

/* The scan carrier and its forced ALC setpoint follow the actual TX winner, not
 * the host bit alone: a scan request cannot take over an already keyed TX. */
static void update_scan_output(void) {
    bool on;
    uint32_t key = Bsp_Irq_SaveLow();

    on = (s_source == APP_PTT_SOURCE_SWR_SCAN) && s_status.swr_scan;
    if (on == s_swr_scan_out) {
        Bsp_Irq_RestoreLow(key);
        return;
    }
    s_swr_scan_out = on;
    Bsp_Irq_RestoreLow(key);

    App_Radio_SetTuneCarrier(
        on ? (App_Nvram_TxAllowed(App_RadioState_GetTxFreq())
                  ? APP_RADIO_TUNE_CARRIER_ON
                  : APP_RADIO_TUNE_CARRIER_BLANK)
           : APP_RADIO_TUNE_CARRIER_OFF);
    App_Alc_SetSwrScanActive(on);
}

/* No logs, no delays and no hardware access in ISR context. */
static void ptt_exti_cb(void *ctx) {
    bool on;
    AppPttSource cur;
    uint32_t key;

    (void)ctx;
    on = Bsp_Board_IsExtMicPttPressed();
    key = Bsp_Irq_SaveLow();
    s_status.hptt = on;
    s_source = source_from_flags_locked(App_RadioState_GetTxMode());
    cur = s_source;
    Bsp_Irq_RestoreLow(key);
    App_Radio_SetTxSource(cur);
    App_Scheduler_Notify(APP_SCHED_EV_PTT);
}

/* ATU tune, SWR scan, calibration and the two-tone/tandem-match calibration
 * key the PA without the modulator, so they are allowed in any modulation.
 * Every other source needs a TX modulator. */
static bool tx_mode_allowed(const AppPttStatus *st, bool swr_scan_active) {
    if (st->atu_tune || st->calib || st->two_tone || st->tandem_cal ||
        swr_scan_active) {
        return true;
    }
    return Sdr_Tx_ModeSupported(App_RadioState_GetTxMode());
}

/* Split, RIT and XIT are already folded into GetTxFreq(). The SWR scan and the
 * two-tone/tandem-match calibrations keep only the absolute upper limit here;
 * the scan carrier itself is gated by App_Nvram_TxAllowed() on every frequency
 * change so a sweep across disallowed ranges stays keyed but emits nothing. */
bool App_Ptt_TxFreqAllowed(uint32_t freq_hz, AppPttSource source) {
    if (freq_hz == 0u || freq_hz > BOARD_TX_FREQ_MAX_HZ) {
        return false;
    }
    if (source == APP_PTT_SOURCE_SWR_SCAN ||
        source == APP_PTT_SOURCE_TWO_TONE ||
        source == APP_PTT_SOURCE_TANDEM_CAL) {
        return true;
    }
    return App_Nvram_TxAllowed(freq_hz);
}

static void app_ptt_evaluate(void) {
    AppPttStatus st;
    AppPttSource cur;
    SdrModulation tx_mode;
    uint32_t key;
    AppRadioMode mode = App_Radio_GetRadioMode();
    bool swr_scan_active;
    bool swr_scan_request;
    bool tx_requested;

    if (App_Radio_TakeEmergencyRx() && mode == APP_RADIO_MODE_TX) {
        (void)App_Radio_SetRadioMode(APP_RADIO_MODE_RX);
        mode = App_Radio_GetRadioMode();
        LOG_DEBUG("tx off (emergency)");
    }

    tx_mode = App_RadioState_GetTxMode();
    key = Bsp_Irq_SaveLow();
    s_source = source_from_flags_locked(tx_mode);
    cur = s_source;
    st = s_status;
    Bsp_Irq_RestoreLow(key);

    update_scan_output();

    /* A tune owns the PA until it finishes; the scan must not preempt it before
     * the ATU has set its own TX source. */
    swr_scan_active  = App_Ptt_IsSwrScanActive();
    swr_scan_request = swr_scan_active && !App_Atu_IsTuning();
    tx_requested = (st.mtx && !modulation_is_cw(tx_mode)) ||
                   st.iptt || st.civptt || st.hptt || st.cwkey ||
                   st.calib || st.atu_tune || st.two_tone || st.tandem_cal ||
                   swr_scan_request;

    if (!tx_requested) {
        set_blocked(false);
        App_Radio_SetTxSource(cur);
        if (mode == APP_RADIO_MODE_TX) {
            (void)App_Radio_SetRadioMode(APP_RADIO_MODE_RX);
            LOG_DEBUG("tx exit (no ptt sources)");
        } else {
            s_applied_source = APP_PTT_SOURCE_NONE;
        }
        return;
    }

    /* A PTT that comes back cancels a normal exit. A forced RX is final: the PA
     * is off already, and the latch holds until every source is released. */
    if (mode == APP_RADIO_MODE_TX && App_Radio_TxExitPending() && !st.blocked) {
        App_Radio_CancelTxExit();
    }

    App_Radio_SetTxSource(cur);
    if (mode == APP_RADIO_MODE_TX && cur != s_applied_source) {
        App_Radio_ApplyAudioForTx();
        s_applied_source = cur;
    }

    /* Voice recording owns the RX audio path; no source may key TX while it is
     * set. The state layer re-notifies PTT when the flag clears, so a still-held
     * request is evaluated again then. An already running TX is not interrupted
     * here: the no-request path above still ends it normally. */
    if (App_RadioState_GetVoiceRec()) {
        return;
    }

    if (st.blocked) {
        return; /* wait until every source is released */
    }

    /* The tune owns the transition from its first request until it takes TX
     * ownership; other PTT sources must not key TX while its relays move. */
    if (App_Atu_IsTuning() && !st.atu_tune) {
        return;
    }

    if (mode == APP_RADIO_MODE_RX) {
        if (!tx_mode_allowed(&st, swr_scan_active)) {
            set_blocked(true);
            LOG_DEBUG("tx refused, mode %u has no modulator",
                      (unsigned)App_RadioState_GetTxMode());
        } else if (!App_Ptt_TxFreqAllowed(App_RadioState_GetTxFreq(), cur)) {
            set_blocked(true);
            LOG_WARN("tx refused, frequency not allowed");
        } else if (App_Radio_SetRadioMode(APP_RADIO_MODE_TX) != 0) {
            set_blocked(true);
            LOG_WARN("tx refused, latched until sources release");
        } else {
            s_applied_source = cur;
            LOG_DEBUG("tx on (mtx %u iptt %u civptt %u hptt %u calh %u)",
                      (unsigned)st.mtx, (unsigned)st.iptt,
                      (unsigned)st.civptt, (unsigned)st.hptt,
                      (unsigned)st.calib);
        }
    }
}

int App_Ptt_Init(void) {
    AppPttSource cur;
    uint32_t key = Bsp_Irq_SaveLow();
    s_status.hptt = Bsp_Board_IsExtMicPttPressed();
    s_source = source_from_flags_locked(App_RadioState_GetTxMode());
    cur = s_source;
    s_applied_source = APP_PTT_SOURCE_NONE;
    Bsp_Irq_RestoreLow(key);
    App_Radio_SetTxSource(cur);

    if (Bsp_Exti_Register(EXT_MIC_PTT_Pin, ptt_exti_cb, 0) != 0) {
        LOG_WARN("ext mic ptt exti register failed");
        return -1;
    }
    if (App_Scheduler_AddEvent(app_ptt_evaluate, APP_SCHED_EV_PTT) != 0) {
        LOG_WARN("ptt event add failed");
        (void)Bsp_Exti_Unregister(EXT_MIC_PTT_Pin);
        return -1;
    }

    if (s_status.hptt) {
        App_Scheduler_Notify(APP_SCHED_EV_PTT);
    }
    LOG_INFO("ptt arbiter ready");
    return 0;
}

void App_Ptt_SetMtx(bool on) {
    set_host_flag(&s_status.mtx, on);
}

void App_Ptt_SetIptt(bool on) {
    set_host_flag(&s_status.iptt, on);
}

void App_Ptt_SetCivPtt(bool on) {
    set_host_flag(&s_status.civptt, on);
}

void App_Ptt_SetCwKey(bool on) {
    set_host_flag(&s_status.cwkey, on);
}

void App_Ptt_SetAtuTune(bool on) {
    set_host_flag(&s_status.atu_tune, on);
}

void App_Ptt_SetSwrScan(bool on) {
    set_host_flag(&s_status.swr_scan, on);
    update_scan_output();
}

void App_Ptt_SetTwoTone(bool on) {
    set_host_flag(&s_status.two_tone, on);
}

void App_Ptt_SetTandemCal(bool on) {
    set_host_flag(&s_status.tandem_cal, on);
}

bool App_Ptt_IsSwrScanActive(void) {
    return s_swr_scan_out;
}

void App_Ptt_SetCalibrate(bool on) {
    set_host_flag(&s_status.calib, on);
}

void App_Ptt_RefreshSwrScanEmission(uint32_t tx_freq_hz) {
    if (App_Ptt_GetSource() != APP_PTT_SOURCE_SWR_SCAN) {
        return;
    }
    App_Radio_SetTuneCarrier(App_Nvram_TxAllowed(tx_freq_hz)
                                 ? APP_RADIO_TUNE_CARRIER_ON
                                 : APP_RADIO_TUNE_CARRIER_BLANK);
}

AppPttSource App_Ptt_GetSource(void) {
    uint32_t key = Bsp_Irq_SaveLow();
    AppPttSource source = s_source;
    Bsp_Irq_RestoreLow(key);
    return source;
}

/* Called from protection/guard ISR context. Any source active at that moment
 * stays latched until it is released. Hardware kill is ISR-safe; the full RX
 * switch runs in app_ptt_evaluate after the PTT event. */
void App_Ptt_ForceRx(void) {
    uint32_t key = Bsp_Irq_SaveLow();

    if (any_source_active_locked()) {
        s_status.blocked = true;
    }
    Bsp_Irq_RestoreLow(key);

    App_Radio_EmergencyTxOff();
    App_Scheduler_Notify(APP_SCHED_EV_PTT);
}

void App_Ptt_GetStatus(AppPttStatus *out) {
    if (out == 0) {
        return;
    }
    uint32_t key = Bsp_Irq_SaveLow();
    *out = s_status;
    Bsp_Irq_RestoreLow(key);
}
