#include "app_alc_probe.h"

#include <stdint.h>

#include "app_alc.h"
#include "app_event.h"
#include "app_protect.h"
#include "app_radio.h"
#include "app_radio_state.h"
#include "app_scheduler.h"
#include "app_tx_monitor.h"
#include "board_config.h"
#include "bsp_log.h"
#include "sdr_common.h"

#if APP_ALC_PROBE

#define LOG_TAG "app.alcprobe"

/* ALC/TX diagnostic probe: see app_alc_probe.h. Logs at INFO so it is compiled
 * into Release (BSP_LOG_MAX_LEVEL = INFO there). */
#define APP_ALCPROBE_PERIOD_MS 300u

static const char *alcprobe_mode_name(SdrModulation m) {
    switch (m) {
    case SDR_MOD_LSB:   return "lsb";
    case SDR_MOD_LSB_D: return "lsbd";
    case SDR_MOD_USB:   return "usb";
    case SDR_MOD_USB_D: return "usbd";
    case SDR_MOD_CW:    return "cw";
    case SDR_MOD_CWR:   return "cwr";
    case SDR_MOD_AM:    return "am";
    case SDR_MOD_SAM:   return "sam";
    case SDR_MOD_NFM:   return "nfm";
    case SDR_MOD_WFM:   return "wfm";
    default:            return "?";
    }
}

/* Periodic while transmitting: regulation state, then transfer/measurement. */
static void alcprobe_task(void) {
    AppAlcSnapshot       a;
    AppTxMonitorSnapshot m;
    AppProtectSnapshot   prot;
    SdrModulation        md;

    if (App_Radio_GetRadioMode() != APP_RADIO_MODE_TX) {
        return;
    }
    md = App_RadioState_GetTxMode();
    App_Alc_GetSnapshot(&a);
    if (!a.ramp_probed) {
        return;
    }
    App_TxMonitor_GetSnapshot(&m);
    App_Protect_GetSnapshot(&prot);

    LOG_INFO("p %s set=%.1fW lvl=%.1f vin=%.1fV bat=%.1fV gcal=%.2f glev=%.2f gf=%.2f ly=%u k=%.2f kv=%u kr=%.2f ram=%u/%u ind=%.2f od=%.2f swr=%.2f ext=%.2f",
             alcprobe_mode_name(md), (double)(a.limit_mw / 1000.0f),
             (double)App_Alc_AdjustLevelDb(0.0f),
             (double)(prot.vext_mv / 1000.0f),
             (double)(prot.gauge.batt_mv / 1000.0f), (double)a.g_cal,
             (double)a.g_level, (double)a.g_fast,
             (unsigned)a.active_layer, (double)a.k_mod,
             (unsigned)a.k_valid, (double)a.k_ramp_ratio, (unsigned)a.ramp_active,
             (unsigned)a.ramp_const_env, (double)a.level,
             (double)a.level_overdrive, (double)a.level_swr,
             (double)a.level_ext);
    LOG_INFO("q %s kest=%.2f kramp=%.2f win=%u iq=%.3f fwd=%.2fW pk=%.2fW pep=%.2fW",
             alcprobe_mode_name(md), (double)a.k_est, (double)a.k_ramp,
             (unsigned)a.k_win_blocks, (double)a.iq_pow_pk,
             (double)a.fwd_avg_w, (double)m.fwd_power_peak,
             (double)m.fwd_power_pep);
}

/* One-shot markers on the TX/RX transition (main-loop context). */
static void alcprobe_rxtx(const AppEventRxTxEvent *evt, void *user) {
    AppAlcSnapshot a;
    SdrModulation  md;

    (void)user;
    md = App_RadioState_GetTxMode();
    App_Alc_GetSnapshot(&a);
    if (!a.ramp_probed) {
        return;
    }
    if (evt->mode == APP_RADIO_MODE_TX) {
        LOG_INFO("start %s set=%.1fW lvl=%.1f f=%ukHz rstep=%u",
                 alcprobe_mode_name(md), (double)(a.limit_mw / 1000.0f),
                 (double)App_Alc_AdjustLevelDb(0.0f),
                 (unsigned)(App_RadioState_GetTxFreq() / 1000u),
                 (unsigned)a.ramp_steps);
    } else {
        LOG_INFO("stop %s kramp=%.2f sd=%.3f sf=%.3f tau=%u fl=%u rn=%u rip=%.2f env=%u kest=%.2f gcal=%.2f glev=%.2f fwd=%.2fW",
                 alcprobe_mode_name(md), (double)a.k_ramp, (double)a.ramp_s_d,
                 (double)a.ramp_s_f, (unsigned)a.ramp_tau, (unsigned)a.ramp_floor,
                 (unsigned)a.ramp_run,
                 (double)a.ramp_ripple,
                 (unsigned)a.ramp_env_ok, (double)a.k_est,
                 (double)a.g_cal, (double)a.g_level, (double)a.fwd_avg_w);
    }
}

void App_AlcProbe_Init(void) {
    (void)App_Event_SubscribeRxTx(alcprobe_rxtx, 0);
    (void)App_Scheduler_Add(alcprobe_task, APP_ALCPROBE_PERIOD_MS);
}

#else

void App_AlcProbe_Init(void) {
}

#endif
