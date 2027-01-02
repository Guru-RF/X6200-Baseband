#include "app_protect.h"

#include <stdbool.h>
#include <stdint.h>

#include "app_pa_temp_comp.h"
#include "app_power.h"
#include "app_ptt.h"
#include "app_radio.h"
#include "app_tx_monitor.h"
#include "board_config.h"
#include "bsp_board.h"
#include "bsp_i2c_bus.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "bsp_time.h"
#include "drv_adc_mon.h"
#include "drv_charger.h"
#include "drv_gauge.h"

#define LOG_TAG "app.protect"

#if BSP_PROF_ENABLE
/* TEMPORARY bench instrumentation for the remaining synchronous burst work
 * (ADC + adapter). The I2C2 gauge/charger/charge writes are non-blocking now,
 * so they no longer appear as tick steps; a stall is caught by the job timeout
 * in service_io(). Remove with the measurement build. */
#define APP_PROTECT_SLOW_STEP_US 500u

typedef enum {
    APP_PROTECT_STEP_ADC = 0,
    APP_PROTECT_STEP_ADAPTER,
    APP_PROTECT_STEP_COUNT
} AppProtectStep;

static const char *const s_step_name[APP_PROTECT_STEP_COUNT] = {
    "adc", "adapter",
};
static struct {
    uint32_t max_us;
    uint32_t over;
} s_step[APP_PROTECT_STEP_COUNT];
static uint32_t s_step_cpu_hz;
#endif

/* Charge state last written to the charger; UNSYNCED = not yet written. */
typedef enum {
    APP_PROTECT_CHARGE_ALLOWED   = 0,
    APP_PROTECT_CHARGE_INHIBITED = 1,
    APP_PROTECT_CHARGE_UNSYNCED  = 2
} AppProtectChargeState;

/* One non-blocking I2C2 operation at a time, driven from the tick. */
typedef enum {
    APP_PROTECT_JOB_IDLE = 0,
    APP_PROTECT_JOB_GAUGE,
    APP_PROTECT_JOB_CHARGER,
    APP_PROTECT_JOB_APPLY
} AppProtectJob;

/* Charge writes are a short ordered sequence; each step is one async transfer
 * (WATCHDOG is a read-modify-write inside the driver). */
typedef enum {
    APP_PROTECT_APPLY_WATCHDOG = 0,
    APP_PROTECT_APPLY_CURRENT,
    APP_PROTECT_APPLY_VOLTAGE,
    APP_PROTECT_APPLY_OPTION
} AppProtectApplyStep;

static AppProtectSnapshot    s_snap;
static uint32_t              s_tick;
static uint8_t               s_fail_streak;
static AppProtectChargeState s_inhibit_written = APP_PROTECT_CHARGE_UNSYNCED;
static bool                  s_inhibit_desired = true;
static bool                  s_adapter_present_prev;
static uint8_t               s_adapter_debounce;
static bool                  s_adapter_seeded;
static uint8_t               s_charge_allow_samples;
/* Host/NVPARAM charger-enable preference; false inhibits charging unless a
 * protection trip already does. Written from the main loop, read by the tick. */
static volatile bool         s_user_charge_enabled = true;
/* STICKY: PA over-temperature or invalid NTC reading blocks TX. */
static bool                  s_pa_tx_inhibit;
static bool                  s_pa_hot_logged;
static bool                  s_adc_tx_inhibit;
static uint8_t               s_adc_ok_ticks;
static bool                  s_cell_invalid_warned;
static uint16_t              s_pa_ntc_trip_code;
static uint16_t              s_pa_ntc_release_code;

/* Hysteresis latches, one per condition. */
static bool s_batt_temp_high;
static bool s_batt_temp_low;
static bool s_batt_temp_cold;
static bool s_cell_ov;
static bool s_cell_uv;
static bool s_chg_full;
static uint8_t s_chg_term_count;
static bool s_pack_low;
static bool s_soc_low;
static bool s_dc_in_low;
static bool s_batt_warning;

/* Non-blocking I2C2 burst state. The completion flags/status are written by the
 * I2C2 event ISR and consumed by the tick; the plan/scratch below is tick-only. */
static AppProtectJob          s_job;
static DrvGaugeMeas           s_gauge_rd;
static DrvChargerStatus       s_charger_rd;
static int                    s_gauge_rc;
static int                    s_charger_rc;
static volatile bool          s_gauge_done;
static volatile bool          s_charger_done;
static volatile bool          s_apply_done;
static bool                   s_sample_pending;
static bool                   s_apply_pending;
static uint8_t                s_job_ticks;
static AppProtectApplyStep    s_apply_plan[4];
static uint8_t                s_apply_n;
static uint8_t                s_apply_idx;
static bool                   s_apply_option_inhibit;

/* ADC DMA diagnostics and TX-interlock state (100 Hz tick). */
static struct {
    bool     started;
    uint32_t cpu_hz;
    uint32_t scan_cycles;
    uint32_t cycles_prev;
    uint32_t scans_prev;
    uint32_t missed_total;
    uint32_t missed_logged;
    uint32_t overruns_logged;
    uint32_t errors_logged;
    uint32_t restarts_logged;
    uint32_t gap_max_cycles;
    uint32_t log_tick;
    uint32_t errors_prev_tick;
    uint32_t overruns_prev_tick;
    uint32_t restarts_prev_tick;
} s_adc_diag;

static bool latch_high(bool state, int32_t value, int32_t trip,
                       int32_t release) {
    if (!state) {
        return value >= trip;
    }
    return value > release;
}

static bool latch_low(bool state, int32_t value, int32_t trip,
                      int32_t release) {
    if (!state) {
        return value <= trip;
    }
    return value < release;
}

/* Per-cell voltages are only usable when both cells report a reading; a zero
 * on either cell is treated as invalid data (all packs are provisioned the
 * same way), not as a balanced pack. */
static bool per_cell_mv(int32_t *c1, int32_t *c2) {
    uint32_t a = s_snap.gauge.cell1_mv;
    uint32_t b = s_snap.gauge.cell2_mv;

    *c1 = (int32_t)a;
    *c2 = (int32_t)b;
    return a != 0u && b != 0u;
}

/* Charge-current policy: weak cell (s_cell_uv, min cell <= 3.0 V with the
 * 3.1 V release) first, then taper by max per-cell voltage; the same write
 * refreshes the bq24725 SMBus watchdog while charging is allowed. */
static uint32_t charge_current_policy(void) {
    int32_t c1;
    int32_t c2;
    int32_t cmax;

    if (s_cell_uv) {
        return BOARD_CHG_PRECHARGE_CURRENT_MA;
    }

    if (!per_cell_mv(&c1, &c2)) {
        return BOARD_CHG_PRECHARGE_CURRENT_MA;
    }
    cmax = (c1 > c2) ? c1 : c2;
    if (cmax >= (int32_t)BOARD_CHG_TAPER2_CELL_MV) {
        return BOARD_CHG_TAPER2_CURRENT_MA;
    }
    if (cmax >= (int32_t)BOARD_CHG_TAPER1_CELL_MV) {
        return BOARD_CHG_TAPER1_CURRENT_MA;
    }
    return DRV_CHARGER_CHG_CURRENT_MA;
}

/* Charging is allowed only when the user preference enables it and no
 * protection condition forbids it. */
static bool charge_inhibit_now(void) {
    int32_t c1;
    int32_t c2;

    return !s_user_charge_enabled || !s_snap.data_valid ||
           !per_cell_mv(&c1, &c2) || s_batt_temp_high || s_batt_temp_low ||
           s_cell_ov || s_chg_full;
}

#if BSP_PROF_ENABLE
static void protect_step_note(AppProtectStep step, uint32_t cycles) {
    uint32_t us;

    if (s_step_cpu_hz == 0u) {
        return;
    }
    us = (uint32_t)(((uint64_t)cycles * 1000000u) / s_step_cpu_hz);
    if (us > s_step[step].max_us) {
        s_step[step].max_us = us;
    }
    if (us >= APP_PROTECT_SLOW_STEP_US) {
        s_step[step].over++;
    }
}

static void protect_step_report(void) {
    for (uint32_t i = 0u; i < APP_PROTECT_STEP_COUNT; i++) {
        if (s_step[i].max_us >= APP_PROTECT_SLOW_STEP_US) {
            LOG_WARN("protect step %s max %u us, over %u", s_step_name[i],
                     (unsigned)s_step[i].max_us, (unsigned)s_step[i].over);
        }
        s_step[i].max_us = 0u;
        s_step[i].over   = 0u;
    }
}
#endif

/* Charge is applied asynchronously: the request only sets a pending flag, and
 * the tick runs the write sequence through the non-blocking I2C2 path. A
 * UNSYNCED state (first run, or the adapter just returned after a charger
 * reset) rewrites current, voltage and option so the charger is brought back to
 * a known envelope. While charging the current and voltage writes double as the
 * SMBus watchdog refresh; a long inhibit lets that watchdog lapse on purpose. */
static void apply_request(void) {
    s_apply_pending = true;
}

static void apply_finish(void) {
    s_apply_done = true;
}

static void apply_step(void);

/* A failed step aborts the rest of the plan; when charging must stay
 * inhibited, retry only the inhibit write instead of continuing a stale
 * sequence. */
static void apply_failed(bool option_step) {
    if (!option_step && s_inhibit_desired) {
        s_apply_plan[0] = APP_PROTECT_APPLY_OPTION;
        s_apply_n       = 1u;
        s_apply_idx     = 0u;
        apply_step();
        return;
    }
    apply_finish();
}

static void apply_write_done(int status, void *ctx) {
    AppProtectApplyStep step = s_apply_plan[s_apply_idx];

    (void)ctx;
    if (step == APP_PROTECT_APPLY_OPTION) {
        if (status == 0) {
            s_inhibit_written = s_apply_option_inhibit
                                ? APP_PROTECT_CHARGE_INHIBITED
                                : APP_PROTECT_CHARGE_ALLOWED;
        }
        if (s_apply_option_inhibit != s_inhibit_desired) {
            apply_request();
        }
    }
    if (status != 0) {
        apply_failed(step == APP_PROTECT_APPLY_OPTION);
        return;
    }
    s_apply_idx++;
    if (s_apply_idx < s_apply_n) {
        apply_step();
    } else {
        apply_finish();
    }
}

static void apply_step(void) {
    int rc;

    switch (s_apply_plan[s_apply_idx]) {
    case APP_PROTECT_APPLY_WATCHDOG:
        rc = Drv_Charger_StartArmWatchdog(apply_write_done, 0);
        break;
    case APP_PROTECT_APPLY_CURRENT:
        rc = Drv_Charger_StartSetChargeCurrent(charge_current_policy(),
                                               apply_write_done, 0);
        break;
    case APP_PROTECT_APPLY_VOLTAGE:
        rc = Drv_Charger_StartSetChargeVoltage(DRV_CHARGER_CHG_VOLTAGE_MV,
                                               apply_write_done, 0);
        break;
    case APP_PROTECT_APPLY_OPTION:
    default:
        s_apply_option_inhibit = s_inhibit_desired;
        rc = Drv_Charger_StartSetChargeInhibit(s_apply_option_inhibit,
                                               apply_write_done, 0);
        break;
    }
    if (rc != 0) {
        apply_failed(s_apply_plan[s_apply_idx] == APP_PROTECT_APPLY_OPTION);
    }
}

static void apply_start(void) {
    s_apply_n = 0u;
    if (!s_snap.adapter_present) {
        /* Charger is unpowered without the adapter; force a full re-sync once
         * power returns. */
        s_inhibit_written = APP_PROTECT_CHARGE_UNSYNCED;
        return;
    }
    if (s_inhibit_written == APP_PROTECT_CHARGE_UNSYNCED) {
        s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_WATCHDOG;
        s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_CURRENT;
        s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_VOLTAGE;
        s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_OPTION;
    } else if (s_inhibit_desired) {
        if (s_inhibit_written != APP_PROTECT_CHARGE_INHIBITED) {
            s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_OPTION;
        }
    } else {
        s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_CURRENT;
        s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_VOLTAGE;
        if (s_inhibit_written != APP_PROTECT_CHARGE_ALLOWED) {
            s_apply_plan[s_apply_n++] = APP_PROTECT_APPLY_OPTION;
        }
    }
    if (s_apply_n == 0u) {
        return;
    }
    s_job = APP_PROTECT_JOB_APPLY;
    s_job_ticks = 0u;
    s_apply_done = false;
    s_apply_idx = 0u;
    apply_step();
}

/* ADC (vext + PA NTC) and the adapter debounce: the synchronous part of a
 * burst, shared by the periodic start and the blocking seed at init. */
static void sample_adc_adapter(void) {
    uint16_t raw = 0;
    int32_t  pa_mc = 0;
#if BSP_PROF_ENABLE
    uint32_t pb_t0 = Bsp_Time_GetCycles();
#endif

    if (Drv_AdcMon_Sample() != 0) {
        s_snap.pa_valid = false;
    } else {
        (void)Drv_AdcMon_ReadVextMv(&s_snap.vext_mv);
        (void)Drv_AdcMon_ReadRaw(DRV_ADC_MON_VEXT, &s_snap.vext_raw);
        if (Drv_AdcMon_ReadRaw(DRV_ADC_MON_PA_NTC, &raw) == 0 &&
            Drv_AdcMon_ReadPaTemp(&pa_mc) == 0) {
            s_snap.pa_ntc_raw = raw;
            s_snap.pa_temp_mc = pa_mc;
            s_snap.pa_valid = true;
        } else {
            s_snap.pa_valid = false;
        }
    }
#if BSP_PROF_ENABLE
    protect_step_note(APP_PROTECT_STEP_ADC, Bsp_Time_GetCycles() - pb_t0);
    pb_t0 = Bsp_Time_GetCycles();
#endif

    {
        bool raw_present = Bsp_Board_IsExternalDcPresent();

        if (!s_adapter_seeded) {
            s_adapter_seeded = true;
            s_snap.adapter_present = raw_present;
            s_adapter_present_prev = raw_present;
            s_adapter_debounce = 0u;
        } else if (raw_present != s_snap.adapter_present) {
            if (s_adapter_debounce < BOARD_PROTECT_ADAPTER_DEBOUNCE_SAMPLES) {
                s_adapter_debounce++;
            }
            if (s_adapter_debounce >= BOARD_PROTECT_ADAPTER_DEBOUNCE_SAMPLES) {
                s_snap.adapter_present = raw_present;
                s_adapter_debounce = 0u;
            }
        } else {
            s_adapter_debounce = 0u;
        }
    }
    if (s_snap.adapter_present && !s_adapter_present_prev) {
        /* Power restored: the BQ24725 has reset to its defaults, so force a
         * full current/voltage/option rewrite and close the default-charge
         * window before safe data is confirmed. */
        s_inhibit_written = APP_PROTECT_CHARGE_UNSYNCED;
        s_inhibit_desired = true;
        s_charge_allow_samples = 0u;
    }
    s_adapter_present_prev = s_snap.adapter_present;
#if BSP_PROF_ENABLE
    protect_step_note(APP_PROTECT_STEP_ADAPTER, Bsp_Time_GetCycles() - pb_t0);
#endif
}

/* Async completion callbacks (I2C2 event ISR): record the result only; the tick
 * commits it, so no snapshot state is touched from the ISR. */
static void gauge_done_cb(int status, void *ctx) {
    (void)ctx;
    s_gauge_rc = status;
    s_gauge_done = true;
}

static void charger_done_cb(int status, void *ctx) {
    (void)ctx;
    s_charger_rc = status;
    s_charger_done = true;
}

/* Charge completion is inferred from a sustained low battery current at CV;
 * the bq24725 does not terminate on its own. Radio TX makes the gauge current
 * drop or go negative (battery supplement), so only quiet bursts count. */
static void charge_termination_update(void) {
    int32_t c1;
    int32_t c2;
    int32_t cmax;

    if (s_chg_full || !s_snap.adapter_present || s_inhibit_desired ||
        s_cell_ov || s_snap.gauge.curr_ma < 0 || !per_cell_mv(&c1, &c2)) {
        s_chg_term_count = 0u;
        return;
    }
    cmax = (c1 > c2) ? c1 : c2;
    if (App_Radio_GetRadioMode() == APP_RADIO_MODE_TX ||
        cmax < (int32_t)BOARD_CHG_TAPER2_CELL_MV ||
        (uint32_t)s_snap.gauge.curr_ma >= BOARD_CHG_TERM_CURRENT_MA) {
        s_chg_term_count = 0u;
        return;
    }
    if (s_chg_term_count < BOARD_CHG_TERM_SAMPLES) {
        s_chg_term_count++;
    }
    if (s_chg_term_count >= BOARD_CHG_TERM_SAMPLES) {
        s_chg_full = true;
        s_chg_term_count = 0u;
        LOG_INFO("charge complete");
    }
}

/* Commit a finished burst: any failed word keeps the old cache and counts
 * toward the unknown-data threshold; then (re)decide the charge policy. */
static void finish_burst(int rc) {
    if (rc == 0) {
        s_snap.gauge = s_gauge_rd;
        s_snap.charger = s_charger_rd;
        s_snap.data_valid = true;
        s_fail_streak = 0u;
    } else if (s_fail_streak < 0xFFu) {
        s_fail_streak++;
        if (s_fail_streak >= BOARD_PROTECT_I2C_FAIL_MAX) {
            s_snap.data_valid = false;
        }
    }
    if (rc == 0) {
        charge_termination_update();
    } else {
        s_chg_term_count = 0u;
    }

    /* Inhibit is immediate; only allowing charge waits for stable safe data. */
    if (charge_inhibit_now()) {
        s_charge_allow_samples = 0u;
        s_inhibit_desired = true;
    } else if (s_charge_allow_samples < BOARD_PROTECT_CHARGE_ENABLE_DEBOUNCE_SAMPLES) {
        s_charge_allow_samples++;
        if (s_charge_allow_samples >= BOARD_PROTECT_CHARGE_ENABLE_DEBOUNCE_SAMPLES) {
            s_inhibit_desired = false;
        }
    }

    apply_request();
}

/* Start the periodic burst: ADC/adapter now, then the gauge read asynchronously.
 * Called only when no job is in flight. */
static void sample_burst(void) {
    sample_adc_adapter();
    s_gauge_done = false;
    if (Drv_Gauge_StartRead(&s_gauge_rd, gauge_done_cb, 0) != 0) {
        /* Bus refused the start: record a failed burst so the fail streak and
         * the charge policy still advance. */
        s_gauge_rc = -1;
        s_gauge_done = true;
    }
    s_job = APP_PROTECT_JOB_GAUGE;
    s_job_ticks = 0u;
}

/* Synchronous seed used by App_Protect_Init before the tick (and the async
 * path) start. */
static void sample_burst_blocking(void) {
    int rc;

    sample_adc_adapter();
    rc = Drv_Gauge_ReadMeasurements(&s_gauge_rd);
    if (rc == 0 && s_snap.adapter_present) {
        rc = Drv_Charger_ReadStatus(&s_charger_rd);
    } else {
        s_charger_rd.option = 0u;
        s_charger_rd.ac_ok = false;
    }
    finish_burst(rc);
}

/* Advance the non-blocking burst/apply job and start queued work. Runs from the
 * tick; an apply requested by evaluate() is picked up on the same tick. */
static void service_io(void) {
    if (s_job == APP_PROTECT_JOB_IDLE) {
        s_job_ticks = 0u;
    } else if (++s_job_ticks >= 20u) {
        /* The async I2C2 path has no HAL timeout; a slave holding SCL would
         * otherwise leave the job (and the protection data) stuck. 20 ticks =
         * 200 ms, far above a normal burst. */
        Bsp_I2c2_Abort();
        s_job_ticks = 0u;
        s_gauge_done = false;
        s_charger_done = false;
        s_apply_done = false;
        if (s_job == APP_PROTECT_JOB_APPLY) {
            s_apply_n   = 0u;
            s_apply_idx = 0u;
        }
        if (s_job == APP_PROTECT_JOB_GAUGE || s_job == APP_PROTECT_JOB_CHARGER) {
            finish_burst(-1);
        }
        s_job = APP_PROTECT_JOB_IDLE;
    }

    switch (s_job) {
    case APP_PROTECT_JOB_GAUGE:
        if (!s_gauge_done) {
            return;
        }
        s_gauge_done = false;
        if (s_gauge_rc == 0 && s_snap.adapter_present) {
            s_charger_done = false;
            if (Drv_Charger_StartReadStatus(&s_charger_rd, charger_done_cb, 0)
                    == 0) {
                s_job = APP_PROTECT_JOB_CHARGER;
                s_job_ticks = 0u;
                return;
            }
            finish_burst(-1);
        } else {
            /* Without the adapter the bq24725 may be unpowered and not answer
             * on I2C; that is expected, so skip the charger read and keep the
             * gauge data instead of counting an unknown-data failure. */
            s_charger_rd.option = 0u;
            s_charger_rd.ac_ok = false;
            finish_burst(s_gauge_rc);
        }
        s_job = APP_PROTECT_JOB_IDLE;
        break;
    case APP_PROTECT_JOB_CHARGER:
        if (!s_charger_done) {
            return;
        }
        s_charger_done = false;
        finish_burst(s_charger_rc);
        s_job = APP_PROTECT_JOB_IDLE;
        break;
    case APP_PROTECT_JOB_APPLY:
        if (s_apply_done) {
            s_apply_done = false;
            s_job = APP_PROTECT_JOB_IDLE;
        }
        break;
    case APP_PROTECT_JOB_IDLE:
    default:
        break;
    }

    if (s_job == APP_PROTECT_JOB_IDLE) {
        if (s_apply_pending) {
            s_apply_pending = false;
            apply_start();
        } else if (s_sample_pending) {
            s_sample_pending = false;
            sample_burst();
        }
    }
}

/* ADC DMA diagnostics (100 Hz). The continuous DMA keeps transferring in
 * hardware, so missed callbacks and gap peaks measure ISR delay and data
 * freshness, not hardware failure: a delayed ISR does not shift ranks or cause
 * overruns. TX inhibit and release use the hardware fault latch and counters
 * (DMA errors, overruns, restarts) plus scan progress. The log is rate-limited
 * so a persistent fault cannot flood the ring. */
static void adc_dma_diagnostics(void) {
    DrvAdcMonStats st;
    uint32_t       now;
    uint32_t       elapsed;
    uint32_t       expected = 0u;
    uint32_t       scans = 0u;
    uint32_t       scans_delta = 0u;
    bool           stalled = false;
    bool           gap_bad = false;
    bool           first = !s_adc_diag.started;

    Drv_AdcMon_TakeStats(&st);
    now = Bsp_Time_GetCycles();
    if (first) {
        s_adc_diag.started = true;
        s_adc_diag.cpu_hz = Bsp_Time_GetCpuHz();
        s_adc_diag.scan_cycles = (uint32_t)(
            ((uint64_t)s_adc_diag.cpu_hz * DRV_ADC_MON_SCAN_PERIOD_US) /
            1000000u);
        s_adc_diag.cycles_prev = now;
        s_adc_diag.scans_prev = st.scans;
        s_adc_diag.errors_prev_tick = st.dma_errors;
        s_adc_diag.overruns_prev_tick = st.overruns;
        s_adc_diag.restarts_prev_tick = st.restarts;
    } else {
        elapsed = now - s_adc_diag.cycles_prev;
        scans = st.scans - s_adc_diag.scans_prev;
        scans_delta = scans;
        s_adc_diag.cycles_prev = now;
        s_adc_diag.scans_prev = st.scans;

        expected = (uint32_t)(((uint64_t)elapsed +
                               s_adc_diag.scan_cycles / 2u) /
                              s_adc_diag.scan_cycles);
        if (expected > scans) {
            s_adc_diag.missed_total += expected - scans;
        }
        if (st.max_gap_cycles > s_adc_diag.gap_max_cycles) {
            s_adc_diag.gap_max_cycles = st.max_gap_cycles;
        }
        stalled = scans == 0u;
        /* A gap wide enough to swallow a further completion event means the
         * DMA completion ISR was held. */
        gap_bad = s_adc_diag.gap_max_cycles >
                  (s_adc_diag.scan_cycles + s_adc_diag.scan_cycles / 2u);
    }

    /* Short TX interlock: the hardware fault latch or any new DMA error,
     * overrun or restart cuts TX at once; release waits for a run of healthy
     * ticks with scan progress. */
    {
        bool hw_fault = Drv_AdcMon_HasFault() ||
                        st.dma_errors != s_adc_diag.errors_prev_tick ||
                        st.overruns != s_adc_diag.overruns_prev_tick ||
                        st.restarts != s_adc_diag.restarts_prev_tick;
        bool healthy = !first && !Drv_AdcMon_HasFault() && scans_delta != 0u;

        s_adc_diag.errors_prev_tick = st.dma_errors;
        s_adc_diag.overruns_prev_tick = st.overruns;
        s_adc_diag.restarts_prev_tick = st.restarts;
        if (hw_fault) {
            s_adc_ok_ticks = 0u;
            if (!s_adc_tx_inhibit) {
                s_adc_tx_inhibit = true;
                LOG_WARN("adc fault, tx inhibited");
                App_Ptt_ForceRx();
            }
        } else if (s_adc_tx_inhibit) {
            if (!healthy) {
                s_adc_ok_ticks = 0u;
            } else if (s_adc_ok_ticks < 10u) {
                s_adc_ok_ticks++;
            }
            if (s_adc_ok_ticks >= 10u) {
                s_adc_tx_inhibit = false;
                LOG_INFO("adc healthy, tx released");
            }
        }
    }

    if (first) {
        return;
    }
    if ((s_tick - s_adc_diag.log_tick) < 100u) {
        return;
    }
    {
        uint32_t d_ovr  = st.overruns - s_adc_diag.overruns_logged;
        uint32_t d_err  = st.dma_errors - s_adc_diag.errors_logged;
        uint32_t d_rst  = st.restarts - s_adc_diag.restarts_logged;
        uint32_t d_miss = s_adc_diag.missed_total - s_adc_diag.missed_logged;

        if (d_ovr != 0u || d_err != 0u || d_rst != 0u || d_miss > 64u ||
            gap_bad || stalled) {
            uint32_t gap_us = (uint32_t)(
                ((uint64_t)s_adc_diag.gap_max_cycles * 1000000u) /
                s_adc_diag.cpu_hz);
            LOG_WARN("adc dma: ovr +%u miss %u err +%u restart +%u gap %u us%s",
                     (unsigned)d_ovr, (unsigned)d_miss, (unsigned)d_err,
                     (unsigned)d_rst, (unsigned)gap_us,
                     stalled ? ", stalled" : "");
            s_adc_diag.overruns_logged = st.overruns;
            s_adc_diag.errors_logged = st.dma_errors;
            s_adc_diag.restarts_logged = st.restarts;
        }
        s_adc_diag.missed_logged = s_adc_diag.missed_total;

        /* Report the peak of one logging interval, not a stale maximum. */
        s_adc_diag.gap_max_cycles = 0u;
    }
    s_adc_diag.log_tick = s_tick;
}

static const char *flag_name(uint32_t mask) {
    switch (mask) {
    case APP_PROTECT_FLAG_BATT_TEMP_HIGH: return "BATT_TEMP_HIGH";
    case APP_PROTECT_FLAG_BATT_TEMP_LOW:  return "BATT_TEMP_LOW";
    case APP_PROTECT_FLAG_BATT_TEMP_COLD: return "BATT_TEMP_COLD";
    case APP_PROTECT_FLAG_CELL_OV:        return "CELL_OV";
    case APP_PROTECT_FLAG_CELL_UV:        return "CELL_UV";
    case APP_PROTECT_FLAG_PACK_LOW:       return "PACK_LOW";
    case APP_PROTECT_FLAG_SOC_LOW:        return "SOC_LOW";
    case APP_PROTECT_FLAG_PA_TEMP_HIGH:   return "PA_TEMP_HIGH";
    case APP_PROTECT_FLAG_PA_FAULT:       return "PA_FAULT";
    case APP_PROTECT_FLAG_DC_IN_LOW:      return "DC_IN_LOW";
    case APP_PROTECT_FLAG_DATA_INVALID:   return "DATA_INVALID";
    case APP_PROTECT_FLAG_CHARGE_INHIBIT: return "CHARGE_INHIBIT";
    case APP_PROTECT_FLAG_TX_CUT:         return "TX_CUT";
    default:                              return "UNKNOWN";
    }
}

/* Threshold compares on the cached snapshot (100 Hz). Charge writes are edge
 * triggered; the flags mask is logged only when it changes. */
static void evaluate(void) {
    int32_t  c1;
    int32_t  c2;
    int32_t  cmax = 0;
    int32_t  cmin = 0;
    bool     cells_valid;
    bool     pa_hot_or_fault;
    bool     cell_uv_prev = s_cell_uv;
    uint32_t flags;

    adc_dma_diagnostics();

    s_batt_temp_high = latch_high(s_batt_temp_high, s_snap.gauge.temp_mc,
                                  BOARD_BATT_TEMP_HIGH_MC,
                                  BOARD_BATT_TEMP_HIGH_RELEASE_MC);
    s_batt_temp_low = latch_low(s_batt_temp_low, s_snap.gauge.temp_mc,
                                BOARD_BATT_TEMP_LOW_MC,
                                BOARD_BATT_TEMP_LOW_RELEASE_MC);
    s_batt_temp_cold = latch_low(s_batt_temp_cold, s_snap.gauge.temp_mc,
                                 BOARD_BATT_TEMP_COLD_MC,
                                 BOARD_BATT_TEMP_COLD_RELEASE_MC);

    cells_valid = per_cell_mv(&c1, &c2);
    if (cells_valid) {
        s_cell_invalid_warned = false;
        cmax = (c1 > c2) ? c1 : c2;
        cmin = (c1 < c2) ? c1 : c2;
        s_cell_ov = latch_high(s_cell_ov, cmax, BOARD_CELL_OV_MV,
                               BOARD_CELL_OV_RELEASE_MV);
        s_cell_uv = latch_low(s_cell_uv, cmin, BOARD_CELL_UV_MV,
                              BOARD_CELL_UV_RELEASE_MV);
        if (s_chg_full &&
            cmax <= (int32_t)BOARD_CHG_RECHARGE_CELL_MV) {
            s_chg_full = false;
            LOG_INFO("battery recharge");
        }
    } else if (!s_cell_invalid_warned) {
        s_cell_invalid_warned = true;
        LOG_WARN("per-cell invalid, charging inhibited");
    }
    s_pack_low = latch_low(s_pack_low, (int32_t)s_snap.gauge.batt_mv,
                           BOARD_PACK_LOW_MV, BOARD_PACK_LOW_RELEASE_MV);
    s_soc_low = latch_low(s_soc_low, (int32_t)s_snap.gauge.soc_d_pct,
                          BOARD_SOC_LOW_D_PCT, BOARD_SOC_LOW_RELEASE_D_PCT);

    /* DC input: only an alarm when the adapter is present. Without an
     * adapter the flag stays clear, so running from battery is normal. */
    if (!s_dc_in_low) {
        s_dc_in_low = s_snap.adapter_present &&
                      s_snap.vext_mv <= BOARD_VEXT_LOW_MV;
    } else {
        s_dc_in_low = s_snap.adapter_present &&
                      s_snap.vext_mv < BOARD_VEXT_LOW_RELEASE_MV;
    }

    /* low-battery warning while running from the
     * pack (no adapter) — a critical battery state or unknown gauge data
     * there arms the auto-off countdown. Low battery on the adapter is
     * normal (charging), so it never warns. */
    s_batt_warning = !s_snap.adapter_present &&
                     (s_cell_uv || s_pack_low || s_soc_low ||
                      !s_snap.data_valid);

    /* PA TX-inhibit latch: trip on an invalid NTC reading or over-temperature.
     * The NTC raw code falls as the temperature rises, so the hot condition is
     * raw <= trip code and the release condition is raw >= release code. The
     * latch clears only on a valid reading at or below the release threshold. */
    pa_hot_or_fault = !s_snap.pa_valid ||
                      s_snap.pa_ntc_raw <= s_pa_ntc_trip_code;
    if (!s_pa_tx_inhibit) {
        s_pa_tx_inhibit = pa_hot_or_fault;
    } else {
        s_pa_tx_inhibit = !(s_snap.pa_valid &&
                            s_snap.pa_ntc_raw >= s_pa_ntc_release_code);
    }
    if (s_pa_tx_inhibit) {
        if (!s_pa_hot_logged) {
            s_pa_hot_logged = true;
            LOG_WARN("PA hot or temp fault, forcing rx");
            App_Ptt_ForceRx();
        } else if (App_Radio_GetRadioMode() == APP_RADIO_MODE_TX) {
            /* Close the TX-entry race without logging on every tick. */
            App_Ptt_ForceRx();
        }
    } else {
        s_pa_hot_logged = false;
    }

    /* VSWR protection is a one-shot event: the DMA ISR only sets the flag,
     * the forced RX happens here in TIM6 context. */
    if (App_TxMonitor_TakeSwrTrip()) {
        LOG_WARN("vswr trip, forcing rx");
        App_Ptt_ForceRx();
    }

    /* A new inhibit trip is applied on the same tick; allowing charge is
     * debounced in finish_burst(). */
    if (charge_inhibit_now() && !s_inhibit_desired) {
        s_inhibit_desired = true;
        s_charge_allow_samples = 0u;
        apply_request();
    } else if (s_cell_uv != cell_uv_prev && !s_inhibit_desired) {
        /* Weak-cell edge: switch precharge <-> normal current without waiting
         * for the next 0.5 s burst. */
        apply_request();
    }

    flags = 0u;
    if (s_batt_temp_high) {
        flags |= APP_PROTECT_FLAG_BATT_TEMP_HIGH;
    }
    if (s_batt_temp_low) {
        flags |= APP_PROTECT_FLAG_BATT_TEMP_LOW;
    }
    if (s_batt_temp_cold) {
        flags |= APP_PROTECT_FLAG_BATT_TEMP_COLD;
    }
    if (s_cell_ov) {
        flags |= APP_PROTECT_FLAG_CELL_OV;
    }
    if (s_cell_uv) {
        flags |= APP_PROTECT_FLAG_CELL_UV;
    }
    if (s_pack_low) {
        flags |= APP_PROTECT_FLAG_PACK_LOW;
    }
    if (s_soc_low) {
        flags |= APP_PROTECT_FLAG_SOC_LOW;
    }
    if (s_pa_tx_inhibit || s_adc_tx_inhibit) {
        flags |= APP_PROTECT_FLAG_TX_CUT;
    }
    if (s_pa_tx_inhibit && s_snap.pa_valid &&
        s_snap.pa_ntc_raw <= s_pa_ntc_trip_code) {
        flags |= APP_PROTECT_FLAG_PA_TEMP_HIGH;
    }
    if (!s_snap.pa_valid) {
        flags |= APP_PROTECT_FLAG_PA_FAULT;
    }
    if (s_dc_in_low) {
        flags |= APP_PROTECT_FLAG_DC_IN_LOW;
    }
    if (!s_snap.data_valid) {
        flags |= APP_PROTECT_FLAG_DATA_INVALID;
    }
    if (s_inhibit_desired) {
        flags |= APP_PROTECT_FLAG_CHARGE_INHIBIT;
    }
    if (flags != s_snap.flags) {
        uint32_t changed = flags ^ s_snap.flags;
        uint32_t mask;

        for (mask = 1u; mask != 0u; mask <<= 1u) {
            if ((changed & mask) != 0u) {
                LOG_WARN("flag %s %s", flag_name(mask),
                         (flags & mask) != 0u ? "set" : "cleared");
            }
        }
        s_snap.flags = flags;
    }
}

static void protect_tick(void *ctx) {
    (void)ctx;
    /* Shutdown owns the buses; the tick only advances the power-off timing so
     * no new sensor transfer competes with the main-loop phase 0. */
    if (App_Power_IsShuttingDown()) {
        App_Power_Tick();
        return;
    }
    Drv_AdcMon_Service();
    s_tick++;
    if ((s_tick % BOARD_PROTECT_SAMPLE_DIV) == 0u) {
        s_sample_pending = true;
    }
    service_io();
    evaluate();
    /* evaluate() may have requested an inhibit; start it on the same tick. */
    service_io();
    /* Bias compensation shares this tick and applies its own 20/40 ms dividers. */
    App_PaTempComp_Tick10ms();
    App_Power_Tick();
#if BSP_PROF_ENABLE
    if ((s_tick % 100u) == 0u) {
        protect_step_report();
    }
#endif
}

void App_Protect_GetSnapshot(AppProtectSnapshot *out) {
    uint32_t irq;

    if (out == 0) {
        return;
    }
    irq = Bsp_Irq_SaveLow();
    *out = s_snap;
    Bsp_Irq_RestoreLow(irq);
}

bool App_Protect_IsTxInhibited(void) {
    return s_pa_tx_inhibit || s_adc_tx_inhibit || Drv_AdcMon_HasFault();
}

bool App_Protect_IsBattWarning(void) {
    return s_batt_warning;
}

void App_Protect_SetChargeEnabled(bool enabled) {
    s_user_charge_enabled = enabled;
}

int App_Protect_Init(void) {
    int rc;
#if BSP_PROF_ENABLE
    s_step_cpu_hz = Bsp_Time_GetCpuHz();
#endif
    /* Turn the PA temperature trip/release into raw-code thresholds once. If
     * the model cannot be inverted, latch the TX cut (fail-safe). */
    if (Drv_AdcMon_PaRawFromTempMc(BOARD_PA_TEMP_HIGH_MC,
                                   &s_pa_ntc_trip_code) != 0 ||
        Drv_AdcMon_PaRawFromTempMc(BOARD_PA_TEMP_HIGH_RELEASE_MC,
                                   &s_pa_ntc_release_code) != 0) {
        LOG_WARN("pa threshold failed, cutting tx");
        s_pa_ntc_trip_code = 0xFFFFu;
        s_pa_ntc_release_code = 0xFFFFu;
    }

    /* First burst in thread context, before the tick and the async path take
     * over: cached data is fresh before the tick starts and no false inhibit
     * appears. The charge write is queued and runs on the first tick. */
    sample_burst_blocking();
    evaluate();

    if (Bsp_Time_StartTimer(BSP_TIME_TIMER_PROTECT, protect_tick, 0) != 0) {
        LOG_ERROR("tim6 start failed, inhibiting charge");
        s_inhibit_desired = true;
        rc = Drv_Charger_InhibitCharge();
        if (rc != 0) {
            LOG_ERROR("charge inhibit failed (%d)", rc);
        }
        return -1;
    }
    return 0;
}
