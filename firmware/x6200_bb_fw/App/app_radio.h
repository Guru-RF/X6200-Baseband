#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_ptt.h"
#include "sdr_common.h"

typedef enum {
    APP_RADIO_MODE_RX = 0,
    APP_RADIO_MODE_TX,
    APP_RADIO_MODE_OFF
} AppRadioMode;

typedef enum {
    APP_RADIO_TUNE_CARRIER_OFF = 0, /* ramp down to zero */
    APP_RADIO_TUNE_CARRIER_ON,      /* ramp up to full level */
    APP_RADIO_TUNE_CARRIER_BLANK    /* hard zero, envelope reset */
} AppRadioTuneCarrierState;

/* Silence published at the output while the RX/TX switch (pin diodes) settles
 * after entering TX: the transition ends by then and the FPGA switch adds its
 * own delay, so the signal reaches the air clear of the step. Single source of
 * truth for the iq_mute window (app_radio) and the CW envelope delay (sdr_cw). */
#define APP_TX_SWITCH_SETTLE_MS 14u

/* Time to let the LPF relay sequence and the analog TX path settle after a band
 * change; longer than APP_TX_SWITCH_SETTLE_MS because the relays are slower. */
#define APP_RADIO_TX_RELAY_SETTLE_MS 120u

int          App_Radio_Init(void);
/*
 * Normal TX -> RX goes through a graceful exit (output ramp, staging drain,
 * transport delay) and keeps GetRadioMode() == TX until the RX commit
 * completes. Emergency paths (EmergencyTxOff, ForceRx, power-off, IAP, faults)
 * bypass it and kill RF immediately.
 */
int          App_Radio_SetRadioMode(AppRadioMode mode);
AppRadioMode App_Radio_GetRadioMode(void);
/* True while a normal TX exit is in progress (radio still reports TX). */
bool         App_Radio_TxExitPending(void);
/* Abort a pending graceful exit before the RX commit: the ramp returns to
 * unity and TX stays keyed. Main-loop context. */
void         App_Radio_CancelTxExit(void);

/* Frames (48 kHz) the CW keyer must still hold the start of the first element
 * after requesting TX: the relay/analog path settle window when the LPF band
 * actually changes, 0 otherwise (or once the window has elapsed). Safe to call
 * from the codec ISR. */
uint32_t App_Radio_TxSettleRemainingFrames(void);

/* Extend the TX output silence to last at least ms from now; overlapping calls
 * never shorten it. Used at TX entry for the switch settle and for a band-change
 * relay settle. Safe from any context. */
void App_Radio_TxMuteMs(uint32_t ms);

/* Hold the TX output at zero until explicitly released (idempotent). Used by
 * the ATU relay sequence; does not block TX exit or emergency RF kill. */
void App_Radio_TxMuteHold(bool hold);

/* Apply the speaker enable policy: headphones disconnected -> speaker on,
 * headphones connected -> speaker follows the host spmode setting. Debounces
 * HEADPHONE DETECT and only writes SPEAKER ENABLE when the result changes. */
void App_Radio_UpdateSpeaker(void);

/* Apply the microphone selection/gains and the RX audio route (normal RX or
 * voice_rec) received from hostlink to the codec. Called from
 * App_RadioState_Apply() after the staged edit commits. */
void App_Radio_ApplyAudioConfig(void);

/* Re-apply the microphone/line-in routing for the PTT source that is about to
 * key TX. Called at the start of the TX transition. */
void App_Radio_ApplyAudioForTx(void);

/*
 * TX signal publication. Appends the pre-ALC block to the TX spectrum, applies
 * the ALC output scale and gain curves to the writable float I/Q in place,
 * converts it to Q1.31 and copies it into the FPGA TX staging ring. Safe from
 * the I2S DMA ISR. The driver may accept fewer samples than offered when its
 * ring is full; those are counted and reported once per second by
 * App_Radio_LogTxDrops().
 */
void App_Radio_TxPublish(float *i, float *q, uint32_t count);

/* Read and clear the TX staging overflow counter; logs a warning when it was
 * non-zero. Call once per second from housekeeping (main context). */
void App_Radio_LogTxDrops(void);

/* ISR-safe immediate TX kill: request the FPGA RX branch and force the PA
 * power, bias enable, T/R relays and ACC TRX to the safe RX/off state. Leaves
 * the mode unchanged and marks an emergency RX for the main loop. */
void App_Radio_EmergencyTxOff(void);
/* Read and clear the emergency RX request. Main loop context. */
bool App_Radio_TakeEmergencyRx(void);

/*
 * Winner of the PTT arbitration, pushed by app_ptt whenever it changes (the
 * highest-priority active source, recomputed on flags/mode changes). The radio
 * derives the TX audio input from it and inhibits the TX signal path for a
 * calibration request so the PA is keyed without a signal.
 */
void App_Radio_SetTxSource(AppPttSource source);

/*
 * Tune carrier: when the TX source is APP_PTT_SOURCE_ATU_TUNE or
 * APP_PTT_SOURCE_SWR_SCAN the TX branch generates a steady carrier
 * (I = envelope, Q = 0) with a ramp instead of the modulator. OFF ramps down,
 * ON ramps up (the relay blank), BLANK resets the envelope and emits zeros
 * immediately (SWR scan outside permitted TX ranges). Safe from any context.
 */
void App_Radio_SetTuneCarrier(AppRadioTuneCarrierState state);

/*
 * Tandem-match ADC calibration carrier: when the TX source is
 * APP_PTT_SOURCE_TANDEM_CAL the TX branch generates a steady DC on I, zero on
 * Q, at the level set here. Generated open-loop (the caller holds the ALC in
 * bypass), so the published IQ equals the commanded level. db is clamped to
 * 0 dBFS; the calibration floor is the caller's policy. Main-loop/console
 * context, not ISR.
 */
void  App_Radio_SetCalCarrierDb(float db);
float App_Radio_GetCalCarrierDb(void);

/*
 * AIC frames accumulated since the last call (read-and-clear, like
 * Drv_Fpga_SampleCount). A rate consumer compares them against the FPGA
 * tick-equivalent (samples / M) only while the branch and M are unchanged over
 * the window; one that straddled a switch is not comparable.
 */
uint32_t App_Radio_GetAicSamples(void);
