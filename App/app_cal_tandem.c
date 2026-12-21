#include "app_cal.h"

#include <stdbool.h>

#include "app_alc.h"
#include "app_console.h"
#include "app_ptt.h"
#include "app_radio.h"
#include "app_scheduler.h"
#include "app_tx_monitor.h"
#include "bsp_log.h"

#define LOG_TAG "app.cal.tandem"

/* Four reports per second while transmitting, so a slow scope RMS average and
 * the raw detector code can be matched by eye. */
#define APP_CAL_TANDEM_REPORT_MS 250u
#define APP_CAL_TANDEM_STEP_DB   0.2f
/* Lowest carrier level the mode dials, in dBFS. Lower it to reach test points
 * below the current floor. */
#define APP_CAL_TANDEM_DB_MIN (-60.0f)

static bool s_active;
static bool s_tx_on;

static float tandem_clamp_db(float db) {
    if (db > 0.0f) {
        return 0.0f;
    }
    if (db < APP_CAL_TANDEM_DB_MIN) {
        return APP_CAL_TANDEM_DB_MIN;
    }
    return db;
}

static void tandem_report(void) {
    LOG_INFO("level=%.1f dB tx=%u", (double)App_Radio_GetCalCarrierDb(),
             (unsigned)(App_Radio_GetRadioMode() == APP_RADIO_MODE_TX));
}

static void tandem_task(void) {
    AppTxMonitorSnapshot tx;

    if (!s_active || App_Radio_GetRadioMode() != APP_RADIO_MODE_TX) {
        return;
    }

    App_TxMonitor_GetSnapshot(&tx);
    LOG_INFO("level=%.1f dB raw_fwd=%u", (double)App_Radio_GetCalCarrierDb(),
             (unsigned)tx.raw_fwd);
}

static void tandem_enter(void) {
    s_active = true;
    s_tx_on  = false;
    App_Radio_SetCalCarrierDb(APP_CAL_TANDEM_DB_MIN);
    App_Alc_SetBypass(true, APP_PTT_SOURCE_TANDEM_CAL);
    tandem_report();
}

static void tandem_exit(void) {
    s_active = false;
    s_tx_on  = false;
    App_Ptt_SetTandemCal(false);
    App_Alc_SetBypass(false, APP_PTT_SOURCE_NONE);
}

static void tandem_on_key(char c) {
    switch (c) {
    case 't':
        s_tx_on = !s_tx_on;
        App_Ptt_SetTandemCal(s_tx_on);
        break;
    case '+':
        App_Radio_SetCalCarrierDb(tandem_clamp_db(App_Radio_GetCalCarrierDb() +
                                                  APP_CAL_TANDEM_STEP_DB));
        break;
    case '-':
        App_Radio_SetCalCarrierDb(tandem_clamp_db(App_Radio_GetCalCarrierDb() -
                                                  APP_CAL_TANDEM_STEP_DB));
        break;
    case 'p':
        break;
    default:
        LOG_WARN("unknown key '%c'", c);
        break;
    }
}

static void tandem_help(void) {
    LOG_INFO("tandem: t tx on/off, +/- %.1f dB (%.0f..0 dBFS), p print, q exit",
             (double)APP_CAL_TANDEM_STEP_DB, (double)APP_CAL_TANDEM_DB_MIN);
}

static const AppConsoleMode s_mode = {
    .key    = 'm',
    .name   = "tandem",
    .enter  = tandem_enter,
    .exit   = tandem_exit,
    .on_key = tandem_on_key,
    .report = tandem_report,
    .help   = tandem_help,
    .tick   = 0,
};

int App_CalTandem_Init(void) {
    int rc = App_Console_RegisterMode(&s_mode);

    if (rc != 0) {
        return rc;
    }
    return App_Scheduler_Add(tandem_task, APP_CAL_TANDEM_REPORT_MS);
}
