#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * TX/PTT arbiter. Combines every transmit source into one request and drives
 * the radio TX/RX transition from the main loop. The winner is the
 * highest-priority active source, recomputed whenever flags or TX mode change.
 * The forced-RX latch keeps any still-held source from re-entering TX after
 * protection forced RX.
 */
typedef enum {
    APP_PTT_SOURCE_NONE = 0,
    APP_PTT_SOURCE_MTX,
    APP_PTT_SOURCE_IPTT,
    APP_PTT_SOURCE_CIVPTT,
    APP_PTT_SOURCE_HPTT,
    APP_PTT_SOURCE_CWKEY,
    APP_PTT_SOURCE_CALIB,
    APP_PTT_SOURCE_ATU_TUNE,
    APP_PTT_SOURCE_SWR_SCAN,
    APP_PTT_SOURCE_TWO_TONE,
    APP_PTT_SOURCE_TANDEM_CAL
} AppPttSource;

typedef struct {
    bool mtx;
    bool iptt;
    bool civptt;
    bool hptt;
    bool cwkey;
    bool calib;
    bool atu_tune;
    bool swr_scan;
    bool two_tone;
    bool tandem_cal;
    bool blocked; /* latch after a forced RX or a refused TX */
} AppPttStatus;

int  App_Ptt_Init(void);
void App_Ptt_SetMtx(bool on);
void App_Ptt_SetIptt(bool on);
void App_Ptt_SetCivPtt(bool on);

/* Calibration TX request, driven by the host `cal` flag and the console bias
 * mode. Keys TX with the signal path inhibited so the PA is driven without a
 * signal. */
void App_Ptt_SetCalibrate(bool on);

/* CW keyer TX request, driven from the keyer (ISR context, per debounce commit
 * and once per codec block). Includes the qsk tail; see sdr_cw.c. */
void App_Ptt_SetCwKey(bool on);

/* ATU tune-carrier TX request, driven by the ATU state machine (main loop). */
void App_Ptt_SetAtuTune(bool on);

/* SWR-scan TX request, driven by host `sple_atue_trx` bit 4. The radio keys an
 * unmodulated carrier at the scan power instead of the modulator. */
void App_Ptt_SetSwrScan(bool on);

/* Two-tone TX request, driven by the console IMD calibration mode. The radio
 * keys the two-tone generator instead of the modulator. */
void App_Ptt_SetTwoTone(bool on);

/* Tandem-match ADC calibration TX request, driven by the console tandem mode.
 * The radio keys a level-controlled DC carrier instead of the modulator. */
void App_Ptt_SetTandemCal(bool on);

/* True while the SWR-scan source owns TX and the host bit is still held. The
 * carrier and ALC tune mode are gated on this, not on the source latch alone.
 * ISR-safe (plain read of a volatile flag). */
bool App_Ptt_IsSwrScanActive(void);

/* Winning source of the current TX request (fixed priority among active flags,
 * recomputed on every evaluation and flag change). */
AppPttSource App_Ptt_GetSource(void);

/* True when freq_hz may key TX for source: non-zero and at most
 * BOARD_TX_FREQ_MAX_HZ; the SWR scan, two-tone and tandem-match calibration
 * also bypass the NVRAM transmit ranges (the scan carrier is gated separately
 * by App_Ptt_RefreshSwrScanEmission). */
bool App_Ptt_TxFreqAllowed(uint32_t freq_hz, AppPttSource source);

/* Gate the SWR scan tune carrier for tx_freq_hz via App_Nvram_TxAllowed()
 * without leaving TX or latching PTT; called on scan frequency and source
 * changes. */
void App_Ptt_RefreshSwrScanEmission(uint32_t tx_freq_hz);

/* Protection/guard requested RX. Any active source stays latched (no TX
 * re-entry until every source is released) and the ISR-safe hardware kill runs
 * at once; the main loop completes the RX transition on the PTT event. */
void App_Ptt_ForceRx(void);

/* Snapshot of the source flags and the latch under the IRQ lock. */
void App_Ptt_GetStatus(AppPttStatus *out);
