#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_ptt.h"

/*
 * TX automatic level control. App_Alc_ProcessTxBlock() applies the final float
 * scale in place before the Q1.31 conversion and the FPGA staging ring; the FPGA
 * emits the staged samples unchanged.
 *
 * Regulation is envelope-linear: the output is a scaled copy of the input.
 * g_cal = sqrt(BOARD_TX_MAX_POWER_W / K) is the slow transfer calibration
 * baseline; K is the measured forward power over the commanded drive and
 * includes the per-band level offset, learned per band from a leaky
 * energy-weighted window anchored to the band ramp probe. g_level is the slow
 * limiter over measured average forward power, g_fast a per-sample feed-forward
 * peak limiter with a look-ahead line, and fast_clamp, swr_clamp and the external
 * ALC backoff are protection limits. The limiters are relative to g_cal and
 * combined by min; the soft-start ramp scales the result.
 *
 * The telemetry level from App_Alc_GetLevel() is a limitation indicator, not the
 * raw total gain: it combines the limiter excess over the calibration baseline,
 * the SWR clamp and the external ALC backoff.
 *
 * The learned transfer, g_cal, g_level, the input power average and the
 * protection clamps are kept across key-down, so a CW/FM transmission starts at
 * the configured level instead of open-loop. g_level keeps releasing while
 * silent; it resets on Init, a band change, tune entry/exit and bypass exit.
 * The K window integrates only blocks whose measured forward power clears the
 * detector floor, each weighted by its confidence, and is reset on a band change
 * and on tune entry/exit.
 */

/* Number of per-band TX calibration slots. */
#define APP_ALC_BAND_COUNT 11u

/* Compile-time switch for the ALC/TX diagnostic logging probe. Off in normal
 * builds; enable it (and rebuild) to capture the ramp-probe internals when
 * investigating a power-delivery problem. See app_alc_probe.c. */
#ifndef APP_ALC_PROBE
#define APP_ALC_PROBE 0
#endif

/* Layer that produced the last total gain, for `AppAlcSnapshot.active_layer`. */
#define APP_ALC_LAYER_NONE       0u
#define APP_ALC_LAYER_SLOW       1u
#define APP_ALC_LAYER_FAST       2u
#define APP_ALC_LAYER_FAST_CLAMP 3u
#define APP_ALC_LAYER_SWR_CLAMP  4u
#define APP_ALC_LAYER_EXT        5u
#define APP_ALC_LAYER_LEVEL      6u

/* Fast limiter headroom over the setpoint, in percent of setpoint power. */
#define APP_ALC_FAST_LIMIT_PERCENT 105u

/* SWR-scan carrier setpoint. This is the ALC target, not a calibrated watt:
 * the tune branch holds forward power near it while the GUI sweeps the VFO. */
#define APP_ALC_SWR_SCAN_POWER_W 1.0f

typedef struct {
    uint32_t limit_mw;
    float    k_mod;
    float    g_cal;
    float    g_level;
    float    g_fast;
    float    fast_clamp;
    float    swr_clamp;
    float    gain;
    float    level;
    float    iq_pow_pk;
    float    iq_pow_avg;
    float    gain_avg;
    float    fwd_avg_w;
    float    k_est;
    float    k_inst;
    float    k_win;
    uint32_t k_win_blocks;
    bool     k_valid;
    float    p_pred;
    float    tx_ramp;
    uint32_t ramp_steps;
    float    k_ramp;
    float    k_ramp_ratio;
    bool     ramp_active;
    bool     ramp_const_env;
    /* Diagnostic: last ramp-probe finalize internals, consumed by the logging
     * probe behind APP_ALC_PROBE. */
    float    ramp_s_d;
    float    ramp_s_f;
    float    ramp_ripple;
    bool     ramp_env_ok;
    bool     ramp_probed;
    uint32_t ramp_tau;
    uint32_t ramp_floor;
    uint32_t ramp_run;
    uint32_t fast_attacks;
    uint32_t swr_attacks;
    uint8_t  active_layer;
    uint32_t slow_blocks;
    uint32_t fast_blocks;
    float    level_overdrive;
    float    level_swr;
    float    level_ext;
} AppAlcSnapshot;

void    App_Alc_Init(void);
/* txpwr_w is clamped to BOARD_TX_MIN_POWER_W..BOARD_TX_MAX_POWER_W. */
void    App_Alc_SetPowerLimit(float txpwr_w);
/* Runs in the ADC DMA ISR with the latest peak, PEP and reflected power, plus
 * the smoothed external ALC line code (a power-backoff command, only
 * attenuation). */
void    App_Alc_Update(float fwd_peak_w, float fwd_pep_w, float fwd_avg_w,
                       float ref_fast_w, float ref_avg_w, uint16_t ext_alc_raw);
/* Arm the RX -> TX soft-start ramp. Called from the TX branch of SetRadioMode. */
void    App_Alc_NotifyTxStart(void);
/* Close the ramp probe and stop the soft-start ramp for the transmission that
 * just ended. Call from the TX -> RX/OFF transition. */
void    App_Alc_NotifyTxStop(void);

/*
 * ATU tuning mode. While active the setpoint is forced to APP_ATU_TUNE_POWER_W
 * (the user txpwr is saved and restored on exit), the SWR gain clamp is skipped
 * and the learned transfer K is frozen (the relay blank gaps would corrupt the
 * estimate). The slow trim and the direct-power fast clamp keep running so the
 * carrier holds the tune power.
 */
void    App_Alc_SetAtuActive(bool active);
/* SWR-scan carrier mode. Shares the same forced low-power tune state as the
 * ATU: the user txpwr is saved/restored, the SWR gain clamp is skipped and the
 * learned transfer K is frozen. The two modes are mutually exclusive. */
void    App_Alc_SetSwrScanActive(bool active);
/* Release the reflected-power clamp to unity after a successful tune: it may
 * have been wound down against the old mismatched load and would otherwise
 * recover at its slow release rate on the next transmission. */
void    App_Alc_ResetSwrClamp(void);

/*
 * Measurement bypass for the TX source named in the request. While that source
 * is active the published IQ reaches the FPGA unscaled and the ALC state (K,
 * g_cal, g_level, g_fast, the protection clamps) is left untouched; for any
 * other source the request is ignored and ALC runs normally. On effective
 * release the limiters are reset to unity so a stale attenuation from a previous
 * transmission does not carry over.
 */
void    App_Alc_SetBypass(bool on, AppPttSource source);
/* Report the active TX source so the bypass applies only to its requested
 * source. Safe from ISR context. */
void    App_Alc_NotifyTxSource(AppPttSource source);
/* Report the TX-branch frequency: on a band change the per-band level offset and
 * the cached transfer for that band are selected. A probe that spans the change
 * is closed under the band it measured before the switch. */
void    App_Alc_NotifyFrequency(uint32_t freq_hz);
/* Nudge the active band's calibrated level by delta_db (clamped to
 * APP_ALC_LEVEL_DB_MIN..MAX), apply it and return the new value; delta_db == 0
 * just reads the current value. Main-loop/console context, not ISR. */
float   App_Alc_AdjustLevelDb(float delta_db);
/* Restore the active band's factory level and return it. Main-loop/console
 * context, not ISR. */
float   App_Alc_ResetLevelDb(void);

/* Apply the TX output scale and ALC gain curves to a writable float I/Q block
 * in place, update K/feed-forward and block measurements. Runs in the I2S DMA
 * ISR before the Q1.31 conversion and staging. */
void    App_Alc_ProcessTxBlock(float *i, float *q, uint32_t count);
/* Drop the TX look-ahead line without touching the fast limiter, calibration,
 * slow limiter or K. Used when the published stream is replaced by silence. */
void    App_Alc_ResetTxStream(void);
/* Current limitation level in dB: max of overdrive, SWR clamp and external
 * ALC backoff. */
float   App_Alc_GetLevel(void);
/* Copy the internal state under an IRQ lock for diagnostics. */
void    App_Alc_GetSnapshot(AppAlcSnapshot *out);
