#include "app_radio.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <math.h>

#include "app_alc.h"
#include "app_event.h"
#include "app_ptt.h"
#include "app_mic_pre.h"
#include "app_protect.h"
#include "app_radio_rfpath.h"
#include "app_radio_state.h"
#include "app_scheduler.h"
#include "app_stream.h"
#include "app_telemetry.h"
#include "app_tx_latch.h"
#include "board_config.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "bsp_board.h"
#include "drv_adc_mon.h"
#include "drv_codec.h"

#include "arm_math.h"
#include "bsp_gpio.h"
#include "bsp_time.h"
#include "main.h"
#include "drv_fpga.h"
#include "sdr_agc.h"
#include "sdr_am.h"
#include "sdr_audio_eq.h"
#include "sdr_audio_resample.h"
#include "sdr_cw.h"
#include "sdr_cw_decoder.h"
#include "sdr_limiter.h"
#include "sdr_nb.h"
#include "sdr_nbfm.h"
#include "sdr_notch.h"
#include "sdr_nr.h"
#include "sdr_resample.h"
#include "sdr_rx.h"
#include "sdr_squelch.h"
#include "sdr_spectrum.h"
#include "sdr_ssb.h"
#include "sdr_tx.h"
#include "sdr_two_tone.h"
#include "sdr_wfm.h"

#include "app_tx_monitor.h"

#define LOG_TAG "app.radio"

#define Q31_SCALE (2147483648.0f)

/* Fixed codec PGA for the host line-in (IN3_R), shared by host-keyed TX and
 * voice_rec; tune on hardware. */
#define APP_RADIO_HOST_IN_GAIN 0x10u



/* Host DEMOD stream level normalizer: a slow gain from the spectrum noise
 * estimate so the band noise sits near APP_RADIO_STREAM_NOISE_DBFS, leaving
 * int16 headroom for strong signals. Tune the target and the slew on hardware. */
#define APP_RADIO_STREAM_NOISE_DBFS  (-60.0f)
#define APP_RADIO_STREAM_GAIN_MIN_DB (-60.0f)
#define APP_RADIO_STREAM_GAIN_MAX_DB (60.0f)
#define APP_RADIO_STREAM_SLEW_DB     0.02f
#define APP_RADIO_STREAM_NOISE_DOWN  0.002f
#define APP_RADIO_STREAM_NOISE_UP    0.0005f

static volatile AppRadioMode s_radio_mode = APP_RADIO_MODE_OFF;

/* TX path settle window, opened at TX entry only when the LPF band changes. */
static uint32_t s_tx_settle_until_ms;

/* Output silence window: while it is in the future App_Radio_TxPublish sends
 * zeros instead of the modulator output, so the spectrum, the ALC statistics and
 * the FPGA all see silence during the switch/relay settle. Kept separate from
 * s_tx_settle_until_ms, which drives the CW keyer guard. */
static volatile uint32_t s_tx_mute_until_ms;
static volatile bool     s_tx_mute_hold;

/* TX microphone entry gate: the PTT button shares the enclosure with the
 * microphone and the codec DMA still holds the mechanical click when the path
 * switches to TX. Tune the hold-off and ramp on hardware. */
#define APP_RADIO_TX_MIC_MUTE_BLOCKS 4u
#define APP_RADIO_TX_MIC_RAMP_BLOCKS 4u
#define APP_RADIO_TX_MIC_MUTE_SAMPLES \
    (APP_RADIO_TX_MIC_MUTE_BLOCKS * DRV_CODEC_BLOCK_FRAMES)
#define APP_RADIO_TX_MIC_RAMP_SAMPLES \
    (APP_RADIO_TX_MIC_RAMP_BLOCKS * DRV_CODEC_BLOCK_FRAMES)
#define APP_RADIO_TX_MIC_GATE_SAMPLES \
    (APP_RADIO_TX_MIC_MUTE_SAMPLES + APP_RADIO_TX_MIC_RAMP_SAMPLES)
_Static_assert(APP_RADIO_TX_MIC_RAMP_SAMPLES > 0u,
               "tx mic ramp must not be empty");

/* Samples consumed by the TX microphone entry gate; fully open at
 * APP_RADIO_TX_MIC_GATE_SAMPLES. Written by the audio ISR and reset on entry. */
static volatile uint32_t s_tx_mic_gate_pos;

/* TX stall guard: TIM7 watches main-loop and audio-block heartbeats and the
 * ADC fault latch, and drops the PA if any of them trips in TX. Emergency RX is
 * then completed in main loop. */
#define APP_RADIO_TX_GUARD_TIMEOUT_MS 150u

/* Graceful TX exit timing. The ramp length is tune on hardware; the transport
 * delay is the measured FPGA IQ input to DAC/RF delay (keep in sync with
 * APP_ALC_FWD_DELAY_SCANS). The drain timeout bounds the wait if the FPGA tick
 * stalls. */
#define APP_RADIO_TX_EXIT_RAMP_MS           5u
#define APP_RADIO_TX_EXIT_RAMP_FRAMES       \
    (BOARD_AUDIO_SAMPLE_RATE_HZ * APP_RADIO_TX_EXIT_RAMP_MS / 1000u)
#define APP_RADIO_TX_EXIT_TRANSPORT_US      6200u
#define APP_RADIO_TX_EXIT_DRAIN_TIMEOUT_MS  50u
_Static_assert(APP_RADIO_TX_EXIT_RAMP_FRAMES > 1u, "tx exit ramp needs >1 sample");

static volatile uint32_t s_main_loop_cycles;
static volatile uint32_t s_audio_block_cycles;
static uint32_t          s_tx_guard_timeout_cycles;
static bool              s_tx_guard_tripped;
static volatile bool     s_emergency_rx;
static volatile bool s_tx_emergency;

static volatile uint32_t s_aic_samples;

/* TX modulation mode: inactive VFO when split, active VFO otherwise. Only the
 * TX modulator consumes it; RX demodulation and the spectrum keep the
 * active-VFO mode. */
static SdrModulation s_tx_mode = SDR_MOD_LSB;

/* TX request state pushed by the PTT arbiter. The winning source selects the
 * TX audio input; a calibration request also inhibits the TX signal path. Read
 * from the main loop (audio) and the I2S DMA ISR (inhibit). */
static AppPttSource  s_tx_source = APP_PTT_SOURCE_NONE;
static volatile AppPttSource s_tx_source_last = APP_PTT_SOURCE_NONE;
static volatile bool s_tx_signal_inhibit;

/* Tune carrier used by the ATU and the SWR scan. The envelope ramps between 0
 * and 1 over APP_RADIO_TUNE_RAMP_MS so a relay blank is a smooth fade rather
 * than a hard gate; carrier_on is the ISR-visible target written by
 * App_Radio_SetTuneCarrier(). */
#define APP_RADIO_TUNE_RAMP_MS 1u

typedef struct {
    volatile AppRadioTuneCarrierState state;
    float                            env;
    float                            env_step;
} AppRadioCarrier;

/* A hair below unity so the float -> Q1.31 conversion in App_Radio_TxPublish
 * cannot round up to 2^31 and overflow. */
#define APP_RADIO_CAL_CARRIER_FULL_SCALE 0.999f

/* Silent until the console tandem mode sets a level. */
static float s_cal_carrier_db;
static float s_cal_carrier_amp;

typedef enum {
    APP_RADIO_TX_IN_NONE = 0,
    APP_RADIO_TX_IN_MIC,
    APP_RADIO_TX_IN_USB,
    APP_RADIO_TX_IN_HOST
} AppRadioTxInput;

typedef enum {
    APP_RADIO_TX_EXIT_NONE = 0,
    APP_RADIO_TX_EXIT_RAMP,
    APP_RADIO_TX_EXIT_DRAIN,
    APP_RADIO_TX_EXIT_WAIT,
    APP_RADIO_TX_EXIT_RECOVER
} AppRadioTxExitPhase;

typedef struct {
    volatile AppRadioTxExitPhase phase;
    volatile bool                ramp_done;
    volatile uint32_t            ramp_pos;
    uint32_t                     transport_cycles;
    uint32_t                     phase_start_ms;
    uint32_t                     wait_start_cycles;
} AppRadioTxExit;

static AppRadioCarrier s_carrier;
static AppRadioTxInput s_tx_audio_in = APP_RADIO_TX_IN_NONE;

/* TX publish staging: convert one I2S block of float I/Q to Q1.31 before
 * handing it to the FPGA driver. Small fixed buffers keep the conversion off
 * the stack in the I2S DMA ISR. */
static int32_t  s_tx_pub_i[DRV_CODEC_BLOCK_FRAMES];
static int32_t  s_tx_pub_q[DRV_CODEC_BLOCK_FRAMES];
static float    s_tx_pub_f_i[DRV_CODEC_BLOCK_FRAMES];
static float    s_tx_pub_f_q[DRV_CODEC_BLOCK_FRAMES];
/* All-zero I/Q published during the settle window. The ALC processes this
 * buffer in place after flushing its look-ahead line, so it stays zero. */
static float s_tx_mute_i[DRV_CODEC_BLOCK_FRAMES];
static float s_tx_mute_q[DRV_CODEC_BLOCK_FRAMES];
/* Samples rejected by the TX staging ring since the last housekeeping log.
 * Accumulated atomically; never logged from the ISR. */
static volatile uint32_t s_tx_rejected;
/* Set once per silence window: the ALC look-ahead line is flushed on entry. */
static bool s_tx_muted_stream;

static AppRadioTxExit s_tx_exit;
static float          s_tx_exit_ramp[APP_RADIO_TX_EXIT_RAMP_FRAMES];

static bool     s_hp_initialized;
static bool     s_hp_candidate;
static bool     s_hp_stable;
static uint32_t s_hp_change_ms;
static bool     s_speaker_written;
static bool     s_speaker_last;

/* Codec audio configuration last written by App_Radio_ApplyAudioConfig/ForTx.
 * s_applied_mic is the resolved type (BUILTIN/HANDLE), not the raw micsel. */
static DrvCodecInputL s_applied_input;
static uint8_t        s_applied_gain = 0;
static uint8_t        s_applied_mic;
static uint8_t        s_applied_loutg;
static bool           s_loutg_valid;
static int8_t         s_applied_hpr_gain;
static bool           s_applied_hpr_mute;
static bool           s_hpr_valid;
static DrvCodecInputR s_applied_input_r;
static uint8_t        s_applied_gain_r;
static bool           s_input_r_valid;

static float s_mic_audio[DRV_CODEC_BLOCK_FRAMES] __attribute__((aligned(32)));
static float s_in_audio[DRV_CODEC_BLOCK_FRAMES];
static float s_mon_audio[DRV_CODEC_BLOCK_FRAMES];
static float s_rx_audio[DRV_CODEC_BLOCK_FRAMES];

/* Host stream: the demodulated 24 kHz tap accumulator with its level
 * normalizer, the current sidetone block for the AUDIO tap, and the host
 * playback route staging into the 48 kHz DAC block. */
typedef struct {
    float    noise_db;
    float    gain_db;
    bool     primed;
    uint32_t acc_len;
    float    acc[APP_STREAM_FRAME_SAMPLES];
    const float *sidetone;
} AppRadioStream;

static AppRadioStream s_stream;
static float s_stream_mix24[SDR_AUDIO_BLOCK_24K];
static AppStreamTapPoint s_applied_tap = APP_STREAM_TAP_DEMOD;
static int16_t s_play_i16[SDR_AUDIO_BLOCK_24K];
static float   s_play_f24[SDR_AUDIO_BLOCK_24K];
static float   s_play_48[DRV_CODEC_BLOCK_FRAMES];

/* Host microphone route: raw microphone staged down to 24 kHz and accumulated
 * into a MIC frame; host transmit route: host audio staged up to 48 kHz for
 * the modulator. */
static struct {
    float    f24[SDR_AUDIO_BLOCK_24K];
    int16_t  i16[APP_STREAM_FRAME_SAMPLES];
    uint32_t acc_len;
} s_mic;
static int16_t s_txin_i16[SDR_AUDIO_BLOCK_24K];
static float   s_txin_f24[SDR_AUDIO_BLOCK_24K];
static float   s_txin_48[DRV_CODEC_BLOCK_FRAMES];

static SdrAudioDecim  s_mic_decim;
static float          s_mic_decim_state[SDR_AUDIO_DECIM_48_STATE_LEN]
    __attribute__((aligned(32)));
static SdrAudioInterp s_txin_interp;
static float          s_txin_interp_state[SDR_AUDIO_INTERP_24_STATE_LEN]
    __attribute__((aligned(32)));
static SdrAudioInterp s_play_interp;
static float          s_play_interp_state[SDR_AUDIO_INTERP_24_STATE_LEN]
    __attribute__((aligned(32)));

/* Clamp a normalized float sample to int16 with symmetric full scale. */
static int16_t audio_f32_to_i16(float v) {
    float s = v * 32767.0f;

    if (s > 32767.0f) {
        s = 32767.0f;
    } else if (s < -32768.0f) {
        s = -32768.0f;
    }
    return (int16_t)s;
}

/* Accumulate one 24 kHz block into the host DEMOD frame. Caller owns the
 * route check and the content (raw demod or recording mix). */
static void radio_stream_push_24k(const float *samples) {
    int16_t pcm[APP_STREAM_FRAME_SAMPLES];

    if (s_stream.acc_len + SDR_AUDIO_BLOCK_24K > APP_STREAM_FRAME_SAMPLES) {
        s_stream.acc_len = 0u;
    }
    for (uint32_t i = 0u; i < SDR_AUDIO_BLOCK_24K; i++) {
        s_stream.acc[s_stream.acc_len + i] = samples[i];
    }
    s_stream.acc_len += SDR_AUDIO_BLOCK_24K;
    if (s_stream.acc_len < APP_STREAM_FRAME_SAMPLES) {
        return;
    }
    s_stream.acc_len = 0u;

    for (uint32_t i = 0u; i < APP_STREAM_FRAME_SAMPLES; i++) {
        pcm[i] = audio_f32_to_i16(s_stream.acc[i]);
    }
    App_Stream_SendAudio(APP_STREAM_FRAME_DEMOD, pcm, APP_STREAM_FRAME_SAMPLES);
}

/* Queue silence in the recording stream so the host keeps a continuous
 * timeline while a TX branch has no monitor audio. */
static void radio_stream_push_silence(void) {
    for (uint32_t i = 0u; i < SDR_AUDIO_BLOCK_24K; i++) {
        s_stream_mix24[i] = 0.0f;
    }
    radio_stream_push_24k(s_stream_mix24);
}

/* Slow normalizer gain for the DEMOD stream: the spectrum noise estimate is
 * smoothed, the gain aims the band noise at APP_RADIO_STREAM_NOISE_DBFS and
 * slews toward it. Returns the linear gain. */
static float radio_stream_gain(void) {
    float target_db;
    float step;

    if (Sdr_Spectrum_Is_Noise_Valid()) {
        float nz = Sdr_Spectrum_Get_Demod_Noise_Est_Db();

        if (!s_stream.primed) {
            s_stream.noise_db = nz;
            s_stream.primed   = true;
        } else if (nz < s_stream.noise_db) {
            s_stream.noise_db +=
                (nz - s_stream.noise_db) * APP_RADIO_STREAM_NOISE_DOWN;
        } else {
            s_stream.noise_db +=
                (nz - s_stream.noise_db) * APP_RADIO_STREAM_NOISE_UP;
        }
    }

    target_db = APP_RADIO_STREAM_NOISE_DBFS - s_stream.noise_db;
    if (target_db < APP_RADIO_STREAM_GAIN_MIN_DB) {
        target_db = APP_RADIO_STREAM_GAIN_MIN_DB;
    } else if (target_db > APP_RADIO_STREAM_GAIN_MAX_DB) {
        target_db = APP_RADIO_STREAM_GAIN_MAX_DB;
    }

    step = target_db - s_stream.gain_db;
    if (step > APP_RADIO_STREAM_SLEW_DB) {
        step = APP_RADIO_STREAM_SLEW_DB;
    } else if (step < -APP_RADIO_STREAM_SLEW_DB) {
        step = -APP_RADIO_STREAM_SLEW_DB;
    }
    s_stream.gain_db += step;

    return Sdr_Db2Lin(s_stream.gain_db);
}

/* Demodulated 24 kHz tap: normalizes, accumulates a frame and queues it as a
 * DEMOD frame when the route is enabled. Runs in the I2S DMA ISR. The raw tap
 * is always normalized to a constant noise floor; the processed tap already
 * carries the AGC, so it is normalized only while the AGC is off. Only the
 * processed tap carries the CW sidetone; the raw tap stays clean for host
 * decoding. */
static void radio_demod_tap(SdrRxTapPoint point, const float *samples,
                            uint32_t n, void *ctx) {
    AppRadioStream *st = ctx;
    const float    *sidetone;
    float           gain;

    if (st == 0 || n != SDR_AUDIO_BLOCK_24K) {
        return;
    }
    if ((App_Stream_GetHostAudioRoutes() & APP_STREAM_ROUTE_DEMOD) == 0u) {
        return;
    }
    if (s_radio_mode != APP_RADIO_MODE_RX) {
        return;
    }

    gain = radio_stream_gain();
    if (point == SDR_RX_TAP_AUDIO) {
        if (Sdr_AGC_IsEnabled()) {
            gain = 1.0f;
        } else {
            gain /= Sdr_AGC_Get_Off_Gain_Lin();
        }
    }

    /* The sidetone is a pure tone below the 24 kHz Nyquist, so every other
     * sample is enough; it is not scaled by the stream normalizer. */
    sidetone = (point == SDR_RX_TAP_AUDIO) ? st->sidetone : 0;
    for (uint32_t i = 0u; i < n; i++) {
        s_stream_mix24[i] = samples[i] * gain +
                            (sidetone ? sidetone[2u * i] : 0.0f);
    }
    radio_stream_push_24k(s_stream_mix24);
}

/* Raw microphone tap: the left ADC at 48 kHz, decimated to 24 kHz and
 * accumulated into a MIC frame when the route is enabled and the microphone is
 * the active capture source. Runs in the I2S DMA ISR. */
static void radio_mic_tap(const float *mic48, bool mic_active) {
    if ((App_Stream_GetHostAudioRoutes() & APP_STREAM_ROUTE_MIC) == 0u ||
        !mic_active) {
        s_mic.acc_len = 0u;
        return;
    }

    /* The raw microphone, without the local modulation preamp, so a host codec
     * that feeds it back through the transmit chain does not clip. */
    if (Sdr_Audio_Decim_Process(&s_mic_decim, mic48, DRV_CODEC_BLOCK_FRAMES,
                                s_mic.f24) != SDR_AUDIO_BLOCK_24K) {
        return;
    }
    if (s_mic.acc_len + SDR_AUDIO_BLOCK_24K > APP_STREAM_FRAME_SAMPLES) {
        s_mic.acc_len = 0u;
    }
    for (uint32_t i = 0u; i < SDR_AUDIO_BLOCK_24K; i++) {
        s_mic.i16[s_mic.acc_len + i] = audio_f32_to_i16(s_mic.f24[i]);
    }
    s_mic.acc_len += SDR_AUDIO_BLOCK_24K;
    if (s_mic.acc_len < APP_STREAM_FRAME_SAMPLES) {
        return;
    }
    s_mic.acc_len = 0u;
    App_Stream_SendAudio(APP_STREAM_FRAME_MIC, s_mic.i16, APP_STREAM_FRAME_SAMPLES);
}

/* Host transmit route: read a 24 kHz frame from the host and interpolate it to
 * the 48 kHz modulator input. A shortfall is silence and bumps the underrun
 * counter. Runs in the I2S DMA ISR. */
static void radio_txin_inject(float *in_audio, unsigned n_samples) {
    if (App_Stream_ReadAudio(APP_STREAM_FRAME_TXIN, s_txin_i16,
                             SDR_AUDIO_BLOCK_24K) == SDR_AUDIO_BLOCK_24K) {
        for (uint32_t k = 0u; k < SDR_AUDIO_BLOCK_24K; k++) {
            s_txin_f24[k] = (float)s_txin_i16[k] * (1.0f / 32768.0f);
        }
        Sdr_Audio_Interp_Process(&s_txin_interp, s_txin_f24,
                                 SDR_AUDIO_BLOCK_24K, s_txin_48);
        for (unsigned i = 0u; i < n_samples; i++) {
            in_audio[i] = s_txin_48[i];
        }
    } else {
        for (unsigned i = 0u; i < n_samples; i++) {
            in_audio[i] = 0.0f;
        }
    }
}

/* Read one host PLAY frame and interpolate it to 48 kHz; returns false with no
 * audio on a shortfall. Runs in the I2S DMA ISR. */
static bool radio_play_fetch(float *out48) {
    if (App_Stream_ReadAudio(APP_STREAM_FRAME_PLAY, s_play_i16,
                             SDR_AUDIO_BLOCK_24K) != SDR_AUDIO_BLOCK_24K) {
        return false;
    }
    for (uint32_t k = 0u; k < SDR_AUDIO_BLOCK_24K; k++) {
        s_play_f24[k] = (float)s_play_i16[k] * (1.0f / 32768.0f);
    }
    Sdr_Audio_Interp_Process(&s_play_interp, s_play_f24, SDR_AUDIO_BLOCK_24K,
                             out48);
    return true;
}

/*
 * Publish one modulator output block. Called from the I2S DMA ISR. Every float
 * sample goes to the spectrum first (the spectrum shows what reaches the output,
 * not only the part the driver accepted), then the block is converted to Q1.31
 * and copied into the FPGA staging ring in chunks. A short acceptance is counted
 * and logged later from housekeeping; no log, block or divide happens here.
 *
 * While the switch/relay settle window is open the zeros buffer is published
 * instead of the signal: the spectrum, the ALC statistics and the FPGA then all
 * see silence, and the soft-start ramp does not start before the signal does.
 */
static bool tx_deadline_active(uint32_t until_ms) {
    return (int32_t)(until_ms - Bsp_Time_GetMs()) > 0;
}

static bool radio_tx_exit_active(void) {
    AppRadioTxExitPhase phase = s_tx_exit.phase;

    return phase == APP_RADIO_TX_EXIT_RAMP ||
           phase == APP_RADIO_TX_EXIT_DRAIN ||
           phase == APP_RADIO_TX_EXIT_WAIT;
}

static AppPttSource radio_tx_effective_source(void) {
    if (s_tx_source == APP_PTT_SOURCE_NONE &&
        s_radio_mode == APP_RADIO_MODE_TX) {
        return s_tx_source_last;
    }
    return s_tx_source;
}

static bool radio_tx_exit_hold_writes(void) {
    AppRadioTxExitPhase phase = s_tx_exit.phase;

    return phase == APP_RADIO_TX_EXIT_DRAIN ||
           phase == APP_RADIO_TX_EXIT_WAIT ||
           (phase == APP_RADIO_TX_EXIT_RAMP && s_tx_exit.ramp_done);
}

void App_Radio_TxPublish(float *i, float *q, uint32_t count) {
    float   *src_i = i;
    float   *src_q = q;
    uint32_t offset;
    uint32_t accepted;

    if (i == NULL || q == NULL || count == 0u) {
        return;
    }

    if (s_radio_mode == APP_RADIO_MODE_TX &&
        (s_tx_mute_hold || tx_deadline_active(s_tx_mute_until_ms) ||
         App_RadioRfPath_TxBlankRemainingMs() > 0u)) {
        src_i = s_tx_mute_i;
        src_q = s_tx_mute_q;
        if (!s_tx_muted_stream) {
            App_Alc_ResetTxStream();
            s_tx_muted_stream = true;
        }
    } else {
        s_tx_muted_stream = false;
        s_tx_mute_until_ms = 0u;
    }

    if (radio_tx_exit_hold_writes()) {
        Sdr_Spectrum_AppendTx(s_tx_mute_i, s_tx_mute_q, count);
        return;
    }

    Sdr_Spectrum_AppendTx(src_i, src_q, count);

    /* The spectrum stays pre-regulation; only the output stage is scaled.
     * App_Alc_ProcessTxBlock() applies k_mod, the per-band level offset and the
     * ALC gain in place before the Q1.31 conversion. */
    App_Alc_ProcessTxBlock(src_i, src_q, count);

    AppRadioTxExitPhase exit_phase = s_tx_exit.phase;
    bool                ramp_down  = exit_phase == APP_RADIO_TX_EXIT_RAMP;
    bool                ramp_up    = exit_phase == APP_RADIO_TX_EXIT_RECOVER;
    bool                ramp_up_done = false;
    uint32_t            ramp_pos   = s_tx_exit.ramp_pos;

    accepted = 0u;
    for (offset = 0u; offset < count; offset += DRV_CODEC_BLOCK_FRAMES) {
        uint32_t n = count - offset;
        uint32_t out = 0u;
        bool     stop = false;

        if (n > DRV_CODEC_BLOCK_FRAMES) {
            n = DRV_CODEC_BLOCK_FRAMES;
        }
        for (uint32_t k = 0; k < n; ++k) {
            float gi = src_i[offset + k];
            float gq = src_q[offset + k];

            if (ramp_down) {
                if (ramp_pos >= APP_RADIO_TX_EXIT_RAMP_FRAMES - 1u) {
                    stop = true;
                    break;
                }
                float g = s_tx_exit_ramp[ramp_pos++];

                gi *= g;
                gq *= g;
            } else if (ramp_up) {
                float g = s_tx_exit_ramp[ramp_pos];

                gi *= g;
                gq *= g;
                if (ramp_pos > 0u) {
                    ramp_pos--;
                } else {
                    ramp_up_done = true;
                    ramp_up      = false;
                }
            }
            s_tx_pub_i[out] = clip_q63_to_q31((q63_t)(gi * Q31_SCALE));
            s_tx_pub_q[out] = clip_q63_to_q31((q63_t)(gq * Q31_SCALE));
            out++;
        }
        /* A full ring rejects the rest of the block; the loop still converts
         * every chunk so the spectrum always sees the complete TX signal. */
        if (out > 0u) {
            accepted += Drv_Fpga_TxWrite(s_tx_pub_i, s_tx_pub_q, out);
        }
        if (stop) {
            break;
        }
    }

    if (ramp_down) {
        s_tx_exit.ramp_pos = ramp_pos;
        if (ramp_pos >= APP_RADIO_TX_EXIT_RAMP_FRAMES - 1u) {
            s_tx_exit.ramp_done = true;
        }
    } else if (exit_phase == APP_RADIO_TX_EXIT_RECOVER) {
        s_tx_exit.ramp_pos = ramp_pos;
        if (ramp_up_done) {
            s_tx_exit.phase = APP_RADIO_TX_EXIT_NONE;
        }
    }

    if (!ramp_down && accepted < count) {
        uint32_t key = Bsp_Irq_SaveLow();

        s_tx_rejected += count - accepted;
        Bsp_Irq_RestoreLow(key);
    }
}

void App_Radio_LogTxDrops(void) {
    uint32_t rejected;
    uint32_t key = Bsp_Irq_SaveLow();

    rejected     = s_tx_rejected;
    s_tx_rejected = 0u;
    Bsp_Irq_RestoreLow(key);

    if (rejected != 0u) {
        LOG_WARN("tx staging overflow: %u samples", (unsigned)rejected);
    }
}

/* Fill one block of the tune carrier: a ramped DC envelope on
 * I, zero on Q. Runs in the I2S DMA ISR. */
static void radio_tune_carrier_block(uint32_t n, float *i, float *q) {
    AppRadioTuneCarrierState state  = s_carrier.state;
    float                    target = (state == APP_RADIO_TUNE_CARRIER_ON)
                                          ? 1.0f
                                          : 0.0f;

    if (s_tx_mute_hold || state == APP_RADIO_TUNE_CARRIER_BLANK) {
        s_carrier.env = 0.0f;
        for (uint32_t k = 0u; k < n; ++k) {
            i[k] = 0.0f;
            q[k] = 0.0f;
        }
        return;
    }
    for (uint32_t k = 0u; k < n; ++k) {
        if (s_carrier.env < target) {
            s_carrier.env += s_carrier.env_step;
            if (s_carrier.env > target) {
                s_carrier.env = target;
            }
        } else if (s_carrier.env > target) {
            s_carrier.env -= s_carrier.env_step;
            if (s_carrier.env < target) {
                s_carrier.env = target;
            }
        }
        i[k] = s_carrier.env;
        q[k] = 0.0f;
    }
}

/* Fill one block of the tandem-match calibration carrier: a constant DC level
 * on I, zero on Q. Runs in the I2S DMA ISR. */
static void radio_cal_carrier_block(uint32_t n, float *i, float *q) {
    for (uint32_t k = 0u; k < n; ++k) {
        i[k] = s_cal_carrier_amp;
        q[k] = 0.0f;
    }
}

/* Select the single TX audio input. MTX always takes the host line-in, CIVPTT
 * and digital modes take the USB line-in, and voice modes take the microphone.
 * Tune carriers, CW and the calibration carriers do not use audio. */
static AppRadioTxInput audio_tx_input_select(AppPttSource source, SdrModulation mode) {
    if (source == APP_PTT_SOURCE_ATU_TUNE ||
        source == APP_PTT_SOURCE_SWR_SCAN ||
        source == APP_PTT_SOURCE_TWO_TONE ||
        source == APP_PTT_SOURCE_TANDEM_CAL ||
        mode == SDR_MOD_CW || mode == SDR_MOD_CWR) {
        return APP_RADIO_TX_IN_NONE;
    }
    if (source == APP_PTT_SOURCE_MTX) {
        return APP_RADIO_TX_IN_HOST;
    }
    if (source == APP_PTT_SOURCE_CIVPTT ||
        mode == SDR_MOD_LSB_D || mode == SDR_MOD_USB_D) {
        return APP_RADIO_TX_IN_USB;
    }
    return APP_RADIO_TX_IN_MIC;
}

static void radio_block_cb(const int32_t *in_audio_buf, int32_t *out_audio_buf, unsigned n_samples,
                           void *ctx) {
    (void)ctx;

    s_audio_block_cycles = Bsp_Time_GetCycles();

    AppStreamTapPoint tap = App_Stream_GetDemodTap();

    /* Mirror the host tap-point setting into the RX DSP; a no-op when it has
     * not changed. A tap switch changes the stream content, so drop any
     * partial frame. */
    Sdr_Rx_SetAudioTapPoint(tap == APP_STREAM_TAP_AUDIO ? SDR_RX_TAP_AUDIO
                                                        : SDR_RX_TAP_DEMOD);
    if (tap != s_applied_tap) {
        s_applied_tap    = tap;
        s_stream.acc_len = 0u;
    }

    float *sidetone = Sdr_CW_KeyerUpdate();
    s_stream.sidetone = sidetone;

    s_aic_samples += n_samples;

    bool out_filled = false;

    /* The AUDIO tap is the recording stream: it carries the local monitor
     * content in both directions. */
    bool stream_record = tap == APP_STREAM_TAP_AUDIO &&
                         (App_Stream_GetHostAudioRoutes() &
                          APP_STREAM_ROUTE_DEMOD) != 0u &&
                         n_samples == DRV_CODEC_BLOCK_FRAMES;

    /* TX modulation mode: inactive VFO when split, active VFO otherwise. Only
     * the modulator consumes it; RX demodulation and the spectrum keep the
     * active-VFO mode. */
    if (s_radio_mode == APP_RADIO_MODE_TX) {
        SdrModulation tx_mode = App_RadioState_GetTxMode();
        if (tx_mode != s_tx_mode) {
            s_tx_mode = tx_mode;
        }
    }

    /* Build the modulation input from the stereo ADC pair. The PTT source and
     * modulation select one input: MTX takes the host line-in (right ADC),
     * CIVPTT and digital modes take the USB line-in (left ADC), and voice modes
     * take the microphone (left ADC). Tune carriers and CW use no audio. */
    float audio_in_q31_to_f = 1.0f / Q31_SCALE;
    AppRadioTxInput tx_in = s_radio_mode == APP_RADIO_MODE_TX
                             ? s_tx_audio_in
                             : APP_RADIO_TX_IN_NONE;
    float left_in_k  = 0.0f;
    float right_in_k = 0.0f;
    /* Microphone preamp applied to the mic audio after the shared EQ; the raw
     * microphone itself is kept at unity. */
    float mic_pre    = 1.0f;

    switch (tx_in) {
    case APP_RADIO_TX_IN_MIC:
        mic_pre   = 3.0f;
        left_in_k = audio_in_q31_to_f;
        break;
    case APP_RADIO_TX_IN_USB:
        left_in_k = audio_in_q31_to_f;
        break;
    case APP_RADIO_TX_IN_HOST:
        right_in_k = audio_in_q31_to_f;
        break;
    case APP_RADIO_TX_IN_NONE:
    default:
        break;
    }

    /* The microphone is the active capture source for the hand microphone in
     * transmit and for the voice-recording loop in receive. */
    bool mic_active = tx_in == APP_RADIO_TX_IN_MIC ||
                      (s_radio_mode == APP_RADIO_MODE_RX &&
                       App_RadioState_GetVoiceRec());
    if (mic_active) {
        left_in_k = audio_in_q31_to_f;
    }

    for (size_t i = 0; i < n_samples; i++) {
        s_mic_audio[i] = (float)in_audio_buf[2 * i] * left_in_k;
    }

    if (tx_in == APP_RADIO_TX_IN_MIC &&
        s_tx_mic_gate_pos < APP_RADIO_TX_MIC_GATE_SAMPLES) {
        for (size_t i = 0; i < n_samples; i++) {
            uint32_t pos = s_tx_mic_gate_pos;
            float gain;

            if (pos >= APP_RADIO_TX_MIC_GATE_SAMPLES) {
                break;
            }
            if (pos < APP_RADIO_TX_MIC_MUTE_SAMPLES) {
                gain = 0.0f;
            } else {
                gain = (float)(pos - APP_RADIO_TX_MIC_MUTE_SAMPLES + 1u) /
                       (float)APP_RADIO_TX_MIC_RAMP_SAMPLES;
            }
            s_mic_audio[i] *= gain;
            s_tx_mic_gate_pos = pos + 1u;
        }
    }

    /* Microphone EQ for the receive-side microphone branches: voice recording
     * and the host MIC tap. In transmit it runs after the compressor in
     * Sdr_Tx_Process. The USB and host inputs bypass it. */
    if (mic_active && s_radio_mode != APP_RADIO_MODE_TX) {
        if (s_applied_mic == (uint8_t)APP_RADIO_MIC_HANDLE) {
            // App_MicPre_Process(s_mic_audio, n_samples);
        }
        Sdr_AudioEq_Process(SDR_AUDIO_EQ_MIC, s_mic_audio, n_samples);
    }

    for (size_t i = 0; i < n_samples; i++) {
        s_in_audio[i] = s_mic_audio[i] * mic_pre +
                        (float)in_audio_buf[2 * i + 1] * right_in_k;
    }

    /* Host audio routes. In transmit, the host input replaces the modulator
     * audio for any audio-carrying source. */
    bool txin_active = s_radio_mode == APP_RADIO_MODE_TX &&
                       tx_in != APP_RADIO_TX_IN_NONE &&
                       (App_Stream_GetHostAudioRoutes() & APP_STREAM_ROUTE_TXIN) != 0u;

    radio_mic_tap(s_mic_audio, mic_active);
    if (txin_active) {
        radio_txin_inject(s_in_audio, n_samples);
    }

    /* One multiplier per DAC per block: left DAC (host) and right DAC
     * (HPR + USB/LOR). No I2C or state reads in the loop. */
    float left_audio_out_k  = App_RadioState_GetLeftDacScale() * Q31_SCALE;
    float right_audio_out_k = App_RadioState_GetRightDacScale() * Q31_SCALE;


    if (s_radio_mode == APP_RADIO_MODE_RX) {
        if (App_RadioState_GetVoiceRec()) {
            /* Voice recording: neither demodulation nor modulation runs. The
             * microphone (after the microphone EQ) goes to the left DAC (host)
             * and the host line-in to the right DAC (HPR speaker). s_in_audio
             * stays a TX-only buffer. */
            if ((App_Stream_GetHostAudioRoutes() & APP_STREAM_ROUTE_PLAY) != 0u) {
                /* Host playback route: the recovered host audio drives the
                 * speaker in place of the local monitor passthrough. */
                bool play_ok = radio_play_fetch(s_play_48);

                for (size_t i = 0; i < n_samples; i++) {
                    float sample = play_ok ? s_play_48[i] : 0.0f;
                    out_audio_buf[2u * i] =
                        clip_q63_to_q31(sample * left_audio_out_k);
                    out_audio_buf[2u * i + 1] =
                        clip_q63_to_q31(sample * right_audio_out_k);
                }
            } else {
                /* Microphone preamp into the host DAC; tune on hardware. */
                const float mic_k  = 6.0f * left_audio_out_k;
                const float host_k = audio_in_q31_to_f * right_audio_out_k;

                for (size_t i = 0; i < n_samples; i++) {
                    out_audio_buf[2u * i] =
                        clip_q63_to_q31((q63_t)(s_mic_audio[i] * mic_k));
                    out_audio_buf[2u * i + 1] =
                        clip_q63_to_q31((q63_t)((float)in_audio_buf[2 * i + 1] * host_k));
                }
            }
            out_filled = true;
        } else if (Sdr_Rx_Process(s_rx_audio, DRV_CODEC_BLOCK_FRAMES)) {
            bool  play_mode = (App_Stream_GetHostAudioRoutes() &
                               APP_STREAM_ROUTE_PLAY) != 0u;
            bool  play_ok   = false;

            /* Host playback route: replace the local demodulated audio with the
             * host PLAY stream, interpolated 24 -> 48 kHz; a shortfall is
             * silence. Without the route the local audio is used. */
            if (play_mode) {
                play_ok = radio_play_fetch(s_play_48);
            }

            for (size_t i = 0; i < DRV_CODEC_BLOCK_FRAMES; i++) {
                float sample = play_mode ? (play_ok ? s_play_48[i] : 0.0f)
                                         : s_rx_audio[i];
                if (sidetone) {
                    sample += sidetone[i];
                }
                out_audio_buf[2u * i]     = clip_q63_to_q31(sample * left_audio_out_k);
                out_audio_buf[2u * i + 1] = clip_q63_to_q31(sample * right_audio_out_k);
            }
            out_filled = true;
        }
    } else if (s_radio_mode == APP_RADIO_MODE_TX) {
        /*
         * Modulate one block and publish the I/Q to the TX staging ring and the
         * TX spectrum. The tune-carrier branch bypasses the modulator; the TX
         * audio monitor below stays silent. During a graceful exit the last
         * active source keeps shaping the ramp-down signal.
         */
        AppPttSource tx_source = radio_tx_effective_source();

        if (tx_source == APP_PTT_SOURCE_TWO_TONE) {
            /* Two-tone calibration: the generator feeds the publish path
             * directly. The ALC bypass keeps the amplitude open-loop, so the
             * published peak is exactly the commanded IQ amplitude. */
            Sdr_TwoTone_Process(DRV_CODEC_BLOCK_FRAMES, s_tx_pub_f_i,
                                s_tx_pub_f_q);
            App_Radio_TxPublish(s_tx_pub_f_i, s_tx_pub_f_q,
                                DRV_CODEC_BLOCK_FRAMES);
            if (stream_record) {
                radio_stream_push_silence();
            }
        } else if (tx_source == APP_PTT_SOURCE_TANDEM_CAL) {
            /* Tandem-match ADC calibration: a level-controlled DC carrier feeds
             * the publish path directly. The ALC bypass keeps the amplitude
             * open-loop, so the published IQ is exactly the commanded level. */
            radio_cal_carrier_block(DRV_CODEC_BLOCK_FRAMES, s_tx_pub_f_i,
                                    s_tx_pub_f_q);
            App_Radio_TxPublish(s_tx_pub_f_i, s_tx_pub_f_q,
                                DRV_CODEC_BLOCK_FRAMES);
            if (stream_record) {
                radio_stream_push_silence();
            }
        } else if (tx_source == APP_PTT_SOURCE_ATU_TUNE ||
            tx_source == APP_PTT_SOURCE_SWR_SCAN) {
            /* Tune carrier: no modulator, no monitor audio. The envelope
             * blank (App_Radio_SetTuneCarrier(OFF)) owns the relay-switch mute
             * instead of s_tx_signal_inhibit. */
            radio_tune_carrier_block(DRV_CODEC_BLOCK_FRAMES, s_tx_pub_f_i,
                                    s_tx_pub_f_q);
            App_Radio_TxPublish(s_tx_pub_f_i, s_tx_pub_f_q,
                                DRV_CODEC_BLOCK_FRAMES);
            if (stream_record) {
                radio_stream_push_silence();
            }
        } else {
            Sdr_Tx_Process(s_in_audio, DRV_CODEC_BLOCK_FRAMES, s_tx_mode,
                           tx_in == APP_RADIO_TX_IN_MIC || txin_active,
                           s_tx_pub_f_i, s_tx_pub_f_q, s_mon_audio);

            if (!s_tx_signal_inhibit) {
                App_Radio_TxPublish(s_tx_pub_f_i, s_tx_pub_f_q,
                                    DRV_CODEC_BLOCK_FRAMES);
            }

            /* Monitor level scales only the modulated-signal monitor; the
             * sidetone keeps the same gain as in the RX/training path. */
            float mon_k = App_RadioState_GetMonitorK();
            for (unsigned i = 0; i < n_samples; ++i) {
                float sample = s_mon_audio[i] * mon_k;
                if (sidetone) {
                    sample += sidetone[i];
                }
                if (stream_record && (i & 1u) == 0u) {
                    s_stream_mix24[i >> 1] = sample;
                }
                out_audio_buf[2u * i] = clip_q63_to_q31(sample * left_audio_out_k);
                out_audio_buf[2u * i + 1] = clip_q63_to_q31(sample * right_audio_out_k);
            }
            if (stream_record) {
                radio_stream_push_24k(s_stream_mix24);
            }
            out_filled = true;
        }
    }

    if (!out_filled) {
        for (unsigned i = 0; i < n_samples; ++i) {
            out_audio_buf[2u * i]     = 0;
            out_audio_buf[2u * i + 1] = 0;
        }
    }

    Sdr_Spectrum_Process();
}

void App_Radio_UpdateSpeaker(void) {
    bool     connected;
    bool     att;
    uint32_t now;

    connected = Bsp_Gpio_Read((BspPin){HEADPHONE_DETECT_GPIO_Port,
                                       HEADPHONE_DETECT_Pin}) == GPIO_PIN_RESET;
    now       = Bsp_Time_GetMs();

    if (!s_hp_initialized) {
        s_hp_candidate   = connected;
        s_hp_stable      = connected;
        s_hp_change_ms   = now;
        s_hp_initialized = true;
    } else if (connected != s_hp_candidate) {
        s_hp_candidate = connected;
        s_hp_change_ms = now;
    } else if (s_hp_candidate != s_hp_stable &&
               (now - s_hp_change_ms) >= 200u) {
        s_hp_stable = s_hp_candidate;
        LOG_DEBUG("headphone %s", s_hp_stable ? "connected" : "disconnected");
    }

    att = !s_hp_stable ? false : App_RadioState_GetSpmode();

    if (!s_speaker_written || att != s_speaker_last) {
        Bsp_Gpio_Write((BspPin){AUDIO_OUT_ATT_GPIO_Port, AUDIO_OUT_ATT_Pin},
                       att ? GPIO_PIN_RESET : GPIO_PIN_SET);
        s_speaker_written = true;
        s_speaker_last    = att;
        LOG_DEBUG("speaker %s (hp %u, spmode %u)", att ? "off" : "on",
                  (unsigned)s_hp_stable,
                  (unsigned)App_RadioState_GetSpmode());
    }
}

static void audio_apply_input_gain(DrvCodecInputL input, uint8_t gain) {
    int rc;

    if (input != s_applied_input) {
        rc = Drv_Codec_SetInputL(input);
        if (rc == 0) {
            s_applied_input = input;
            LOG_DEBUG("audio input %u", (unsigned)input);
        } else {
            LOG_WARN("audio input %u failed (%d)", (unsigned)input, rc);
        }
    }
    if (gain != s_applied_gain) {
        rc = Drv_Codec_SetInGainL(gain);
        if (rc == 0) {
            s_applied_gain = gain;
            LOG_DEBUG("audio gain %u", (unsigned)gain);
        } else {
            LOG_WARN("audio gain %u failed (%d)", (unsigned)gain, rc);
        }
    }
}

static AppRadioMicSel audio_resolve_mic(void) {
    uint8_t sel = App_RadioState_GetMicSel();

    if (sel == (uint8_t)APP_RADIO_MIC_AUTO) {
        return Bsp_Board_IsExtMicConnected() ? APP_RADIO_MIC_HANDLE
                                             : APP_RADIO_MIC_BUILTIN;
    }
    return (AppRadioMicSel)sel;
}

static void audio_apply_mic(void) {
    AppRadioMicSel mic = audio_resolve_mic();

    if (mic == APP_RADIO_MIC_HANDLE) {
        audio_apply_input_gain(DRV_CODEC_IN_L_HMIC, App_RadioState_GetHmicg());
    } else {
        audio_apply_input_gain(DRV_CODEC_IN_L_IMIC, App_RadioState_GetImicg());
    }
    App_MicPre_SetEnabled(mic == APP_RADIO_MIC_HANDLE);
    if (s_applied_mic != (uint8_t)mic) {
        s_applied_mic = (uint8_t)mic;
        LOG_DEBUG("audio mic %u", (unsigned)mic);
    }
}

static void audio_apply_usb(void) {
    App_MicPre_SetEnabled(false);
    /* Add x * 0.5 dB for USB input */
    uint16_t gain = App_RadioState_GetLing() + 32;
    gain = gain > DRV_CODEC_MICPGA_GAIN_MAX ? DRV_CODEC_MICPGA_GAIN_MAX : gain;
    audio_apply_input_gain(DRV_CODEC_IN_L_USB, (uint8_t)gain);
}

static int8_t usb_lor_gain(uint8_t loutg) {
    /* loutg is the host line-out byte; USB (LOR, LOL) shares the speaker DAC, whose
     * base sits below the host DAC, so the driver gain is shifted up. */
    int gain = (int)loutg + 8;

    if (gain > DRV_CODEC_OUT_GAIN_MAX) {
        gain = DRV_CODEC_OUT_GAIN_MAX;
    }
    return (int8_t)gain;
}

static void audio_apply_loutg(void) {
    uint8_t loutg = App_RadioState_GetLoutg();
    int     rc;

    if (s_loutg_valid && loutg == s_applied_loutg) {
        return;
    }
    rc = Drv_Codec_SetUsbOutGain(usb_lor_gain(loutg));
    if (rc == 0) {
        s_applied_loutg = loutg;
        s_loutg_valid   = true;
        LOG_DEBUG("audio loutg %u", (unsigned)loutg);
    } else {
        LOG_WARN("audio loutg %u failed (%d)", (unsigned)loutg, rc);
    }
}

static void audio_apply_hpr(void) {
    int8_t gain = App_RadioState_GetHprGainDb();
    bool   mute = App_RadioState_IsMuted();
    int    rc;

    if (s_hpr_valid && gain == s_applied_hpr_gain && mute == s_applied_hpr_mute) {
        return;
    }
    rc = Drv_Codec_SetHPRGain(!mute, gain);
    if (rc == 0) {
        s_applied_hpr_gain = gain;
        s_applied_hpr_mute = mute;
        s_hpr_valid        = true;
        LOG_DEBUG("audio hpr gain %d mute %u", (int)gain, (unsigned)mute);
    } else {
        LOG_WARN("audio hpr gain %d failed (%d)", (int)gain, rc);
    }
}

static void audio_apply_input_r(DrvCodecInputR input, uint8_t gain) {
    int rc;

    if (s_input_r_valid && input == s_applied_input_r &&
        gain == s_applied_gain_r) {
        return;
    }
    rc = Drv_Codec_SetInputR(input);
    if (rc != 0) {
        LOG_WARN("audio input r %u failed (%d)", (unsigned)input, rc);
        return;
    }
    rc = Drv_Codec_SetInGainR(gain);
    if (rc != 0) {
        LOG_WARN("audio gain r %u failed (%d)", (unsigned)gain, rc);
        return;
    }
    s_applied_input_r = input;
    s_applied_gain_r  = gain;
    s_input_r_valid   = true;
    LOG_DEBUG("audio input r %u gain %u", (unsigned)input, (unsigned)gain);
}

/* Voice recording: microphone to the host output (HPL), host line-in to HPR. */
static void audio_apply_voice_rec(void) {
    audio_apply_mic();
    audio_apply_input_r(DRV_CODEC_IN_R_HOST, APP_RADIO_HOST_IN_GAIN);
}

/* Normal RX: host (HPL) takes the left DAC; HPR and USB (LOR) share the right. */
static void audio_apply_rx_normal(void) {
    audio_apply_mic();
    audio_apply_input_r(DRV_CODEC_IN_R_NONE, 0u);
}

static void audio_apply_tx_input(void) {
    AppRadioTxInput input = audio_tx_input_select(s_tx_source,
                                                  App_RadioState_GetTxMode());

    s_tx_audio_in = input;
    switch (input) {
    case APP_RADIO_TX_IN_MIC:
        audio_apply_mic();
        audio_apply_input_r(DRV_CODEC_IN_R_NONE, 0u);
        break;
    case APP_RADIO_TX_IN_USB:
        audio_apply_usb();
        audio_apply_input_r(DRV_CODEC_IN_R_NONE, 0u);
        break;
    case APP_RADIO_TX_IN_HOST:
        audio_apply_input_gain(DRV_CODEC_IN_L_NONE, 0u);
        audio_apply_input_r(DRV_CODEC_IN_R_HOST, APP_RADIO_HOST_IN_GAIN);
        App_MicPre_SetEnabled(false);
        break;
    case APP_RADIO_TX_IN_NONE:
    default:
        audio_apply_input_gain(DRV_CODEC_IN_L_NONE, 0u);
        audio_apply_input_r(DRV_CODEC_IN_R_NONE, 0u);
        App_MicPre_SetEnabled(false);
        break;
    }
}

void App_Radio_ApplyAudioConfig(void) {
    audio_apply_loutg();
    audio_apply_hpr();

    if (App_Radio_GetRadioMode() == APP_RADIO_MODE_TX) {
        audio_apply_tx_input();
    } else if (App_Radio_GetRadioMode() == APP_RADIO_MODE_RX) {
        if (App_RadioState_GetVoiceRec()) {
            audio_apply_voice_rec();
        } else {
            audio_apply_rx_normal();
        }
    }
}

void App_Radio_ApplyAudioForTx(void) {
    audio_apply_tx_input();
}

static void speaker_task(void) {
    s_main_loop_cycles = Bsp_Time_GetCycles();
    App_Radio_UpdateSpeaker();
}

static void tx_guard_tick(void *ctx) {
    uint32_t now;

    (void)ctx;
    if (s_radio_mode != APP_RADIO_MODE_TX) {
        s_tx_guard_tripped = false;
        return;
    }
    if (s_tx_guard_tripped) {
        return;
    }
    if (Drv_AdcMon_HasFault()) {
        s_tx_guard_tripped = true;
        LOG_WARN("adc fault, pa off");
        Bsp_Board_RfKill();
        Drv_Fpga_SetTxActive(0);
        App_Ptt_ForceRx();
        return;
    }
    now = Bsp_Time_GetCycles();
    if ((uint32_t)(now - s_main_loop_cycles) > s_tx_guard_timeout_cycles ||
        (uint32_t)(now - s_audio_block_cycles) > s_tx_guard_timeout_cycles) {
        s_tx_guard_tripped = true;
        LOG_WARN("tx guard tripped, pa off");
        Bsp_Board_RfKill();
        Drv_Fpga_SetTxActive(0);
        App_Ptt_ForceRx();
    }
}

void App_Radio_SetTxSource(AppPttSource source) {
    s_tx_source = source;
    if (source != APP_PTT_SOURCE_NONE) {
        s_tx_source_last    = source;
        s_tx_signal_inhibit = (source == APP_PTT_SOURCE_CALIB);
    } else if (s_radio_mode == APP_RADIO_MODE_TX) {
        return;
    }
    App_Alc_NotifyTxSource(source);
}

void App_Radio_EmergencyTxOff(void) {
    uint32_t key = Bsp_Irq_Save();

    s_tx_exit.phase     = APP_RADIO_TX_EXIT_NONE;
    s_tx_exit.ramp_done = false;
    s_tx_exit.ramp_pos  = 0u;
    s_tx_mute_hold      = false;
    s_tx_emergency      = true;
    Bsp_Irq_Restore(key);

    Drv_Fpga_SetTxActive(0);
    Bsp_Board_RfKill();
    s_emergency_rx = true;
}

bool App_Radio_TxExitPending(void) {
    return radio_tx_exit_active();
}

void App_Radio_CancelTxExit(void) {
    uint32_t key = Bsp_Irq_Save();

    if (radio_tx_exit_active()) {
        s_tx_exit.phase = APP_RADIO_TX_EXIT_RECOVER;
    }
    Bsp_Irq_Restore(key);
}

bool App_Radio_TakeEmergencyRx(void) {
    uint32_t key = Bsp_Irq_SaveLow();
    bool     value = s_emergency_rx;

    s_emergency_rx = false;
    Bsp_Irq_RestoreLow(key);
    return value;
}

void App_Radio_SetTuneCarrier(AppRadioTuneCarrierState state) {
    uint32_t key = Bsp_Irq_SaveLow();
    s_carrier.state = state;
    Bsp_Irq_RestoreLow(key);
}

void App_Radio_SetCalCarrierDb(float db) {
    uint32_t key;

    /* 0 dBFS is the generator ceiling; the calibration floor is the caller's. */
    if (db > 0.0f) {
        db = 0.0f;
    }

    key = Bsp_Irq_SaveLow();
    s_cal_carrier_db  = db;
    s_cal_carrier_amp = Sdr_Db2Lin(db) * APP_RADIO_CAL_CARRIER_FULL_SCALE;
    Bsp_Irq_RestoreLow(key);
}

float App_Radio_GetCalCarrierDb(void) {
    return s_cal_carrier_db;
}

static void radio_rx_hardware_commit(void) {
    uint32_t rx_freq;

    /* Request the FPGA RX branch first so the analog path switches only after
     * the bus has been handed back to RX. The actual branch changes on the next
     * PE10 tick; the spectrum resyncs on its next Process. */
    Drv_Fpga_SetTxActive(0);
    /* The FPGA TX module keeps the last transmitted sample block and would
     * emit it again at the start of the next transmission (a rectangular burst
     * on the first milliseconds). Reset the module on the way out of TX. */
    Drv_Fpga_TxReset();
    /* PA supply, bias, T/R relays and ACC go to RX before any filter moves. */
    Bsp_Board_RfKill();
    Sdr_Spectrum_SetTxMode(false);
    /* A modulation change made during TX is skipped by the state apply, so
     * resync the spectrum with the committed RX mode on the way back. */
    Sdr_Spectrum_SetModulation(App_RadioState_GetRxMode());
    /* Return the RF filters to the RX (active VFO) frequency. */
    rx_freq = App_RadioState_GetRxFreq();
    App_RadioRfPath_SetFreq(rx_freq);
    App_Alc_NotifyFrequency(rx_freq);
    Drv_Codec_Start();

    Bsp_Board_SetStatusLedRed(false);
    Bsp_Board_SetStatusLedGreen(true);

    App_Telemetry_SetTx(false);
}

static void radio_mode_commit_tail(AppRadioMode from, AppRadioMode to) {
    if (from != APP_RADIO_MODE_TX && to == APP_RADIO_MODE_TX) {
        uint32_t key = Bsp_Irq_SaveAudio();

        s_tx_mic_gate_pos = 0u;
        Bsp_Irq_RestoreAudio(key);
    }
    s_radio_mode = to;
    s_tx_muted_stream = false;
    if (from == APP_RADIO_MODE_TX && to != APP_RADIO_MODE_TX) {
        App_Alc_NotifyTxStop();
        App_Alc_NotifyTxSource(APP_PTT_SOURCE_NONE);
    }
    /* Entering RX re-applies the RX audio route. The mode must already read RX
     * so ApplyAudioConfig picks the RX inputs/outputs, and a held voice_rec
     * flag takes effect here (including the initial OFF -> RX bring-up). */
    if (from != APP_RADIO_MODE_RX && to == APP_RADIO_MODE_RX) {
        App_Radio_ApplyAudioConfig();
    }
    if (from != to) {
        Sdr_Audio_Decim_Reset(&s_mic_decim);
        Sdr_Audio_Interp_Reset(&s_txin_interp);
        Sdr_Audio_Interp_Reset(&s_play_interp);
        s_stream.acc_len   = 0u;
        s_stream.sidetone  = 0;
        App_Event_NotifyRxTx(to);
        if (to == APP_RADIO_MODE_RX) {
            Sdr_AGC_ResetStats();
        }
    }
}

static void radio_tx_exit_begin(void) {
    uint32_t key = Bsp_Irq_Save();
    AppRadioTxExitPhase prev = s_tx_exit.phase;

    if (prev != APP_RADIO_TX_EXIT_RECOVER) {
        s_tx_exit.ramp_pos = 0u;
    }
    s_tx_exit.ramp_done = false;
    if (s_tx_signal_inhibit) {
        /* Calibration TX emits nothing, so there is nothing to ramp. */
        s_tx_exit.phase = APP_RADIO_TX_EXIT_DRAIN;
    } else {
        s_tx_exit.phase = APP_RADIO_TX_EXIT_RAMP;
    }
    s_tx_exit.phase_start_ms = Bsp_Time_GetMs();
    Bsp_Irq_Restore(key);
}

static void radio_tx_exit_complete(void) {
    uint32_t key = Bsp_Irq_Save();

    if (s_radio_mode != APP_RADIO_MODE_TX || !radio_tx_exit_active()) {
        Bsp_Irq_Restore(key);
        return;
    }
    s_tx_emergency = false;
    Bsp_Irq_Restore(key);

    /* Keep the exit phase armed through the RX commit so the I2S ISR cannot
     * publish a fresh full-level block while the mode still reads TX. */
    radio_rx_hardware_commit();
    radio_mode_commit_tail(APP_RADIO_MODE_TX, APP_RADIO_MODE_RX);

    key = Bsp_Irq_Save();
    s_tx_exit.phase     = APP_RADIO_TX_EXIT_NONE;
    s_tx_exit.ramp_done = false;
    s_tx_exit.ramp_pos  = 0u;
    Bsp_Irq_Restore(key);
    App_Scheduler_Notify(APP_SCHED_EV_PTT);
}

static void tx_exit_task(void) {
    AppRadioTxExitPhase phase = s_tx_exit.phase;

    if (phase == APP_RADIO_TX_EXIT_RAMP) {
        uint32_t key;

        if (!s_tx_exit.ramp_done) {
            return;
        }
        key = Bsp_Irq_Save();
        if (s_tx_exit.phase == APP_RADIO_TX_EXIT_RAMP) {
            s_tx_exit.phase         = APP_RADIO_TX_EXIT_DRAIN;
            s_tx_exit.phase_start_ms = Bsp_Time_GetMs();
        }
        Bsp_Irq_Restore(key);
    } else if (phase == APP_RADIO_TX_EXIT_DRAIN) {
        if (Drv_Fpga_TxPending() == 0u) {
            uint32_t key = Bsp_Irq_Save();

            if (s_tx_exit.phase == APP_RADIO_TX_EXIT_DRAIN) {
                s_tx_exit.phase             = APP_RADIO_TX_EXIT_WAIT;
                s_tx_exit.wait_start_cycles = Bsp_Time_GetCycles();
            }
            Bsp_Irq_Restore(key);
            return;
        }
        if ((uint32_t)(Bsp_Time_GetMs() - s_tx_exit.phase_start_ms) >=
            APP_RADIO_TX_EXIT_DRAIN_TIMEOUT_MS) {
            LOG_WARN("tx exit drain timeout, forcing rx");
            radio_tx_exit_complete();
        }
    } else if (phase == APP_RADIO_TX_EXIT_WAIT) {
        uint32_t now = Bsp_Time_GetCycles();

        if ((uint32_t)(now - s_tx_exit.wait_start_cycles) >=
            s_tx_exit.transport_cycles) {
            radio_tx_exit_complete();
        }
    }
}

int App_Radio_Init(void) {
    int rc;

    s_radio_mode  = APP_RADIO_MODE_OFF;
    s_emergency_rx = false;
    s_tx_guard_tripped = false;
    s_main_loop_cycles  = Bsp_Time_GetCycles();
    s_audio_block_cycles = s_main_loop_cycles;
    s_tx_guard_timeout_cycles = (uint32_t)(
        ((uint64_t)Bsp_Time_GetCpuHz() * APP_RADIO_TX_GUARD_TIMEOUT_MS) /
        1000u);

    s_tx_emergency    = false;
    s_tx_mute_hold    = false;
    s_tx_mic_gate_pos = APP_RADIO_TX_MIC_GATE_SAMPLES;
    s_tx_source_last  = APP_PTT_SOURCE_NONE;
    s_tx_exit.phase           = APP_RADIO_TX_EXIT_NONE;
    s_tx_exit.ramp_done       = false;
    s_tx_exit.ramp_pos        = 0u;
    s_tx_exit.transport_cycles = (uint32_t)(
        ((uint64_t)Bsp_Time_GetCpuHz() * APP_RADIO_TX_EXIT_TRANSPORT_US) /
        1000000u);
    s_tx_exit.phase_start_ms   = 0u;
    s_tx_exit.wait_start_cycles = 0u;
    for (uint32_t k = 0u; k < APP_RADIO_TX_EXIT_RAMP_FRAMES; ++k) {
        float x = 3.14159265f * (float)k /
                  (float)(APP_RADIO_TX_EXIT_RAMP_FRAMES - 1u);

        s_tx_exit_ramp[k] = 0.5f * (1.0f + cosf(x));
    }

    s_carrier.state           = APP_RADIO_TUNE_CARRIER_OFF;
    s_carrier.env             = 0.0f;
    s_carrier.env_step        = 1.0f / ((float)APP_RADIO_TUNE_RAMP_MS *
                                        (float)BOARD_AUDIO_SAMPLE_RATE_HZ /
                                        1000.0f);

    Sdr_Resample_Init();
    Sdr_SSB_Init();
    Sdr_CW_Init();
    Sdr_CwDecoder_Init();
    Sdr_Limiter_Init();
    Sdr_AM_Init();
    Sdr_NBFM_Init();
    Sdr_WFM_Init();
    Sdr_AGC_Init();
    Sdr_NR_Init();
    Sdr_NB_Init();
    Sdr_Audio_Decim_Init(&s_mic_decim, s_mic_decim_state);
    Sdr_Audio_Interp_Init24To48(&s_txin_interp, s_txin_interp_state);
    Sdr_Audio_Interp_Init24To48(&s_play_interp, s_play_interp_state);
    Sdr_AudioEq_Init();
    Sdr_Notch_Init();
    Sdr_Rx_Init();
    Sdr_Rx_SetAudioTap(radio_demod_tap, &s_stream);
    Sdr_Squelch_Init();
    Sdr_Tx_Init();
    Sdr_TwoTone_Init();
    App_MicPre_Init();

    rc = Drv_Codec_Init();
    if (rc != 0) {
        LOG_ERROR("codec init failed (%d)", rc);
        return rc;
    }
    rc = Drv_Codec_SetInputL(DRV_CODEC_IN_L_HMIC);
    // rc = Drv_Codec_SetInputL(DRV_CODEC_IN_L_USB);
    if (rc != 0) {
        LOG_ERROR("set inputs failed (%d)", rc);
        return rc;
    }
    rc = Drv_Codec_SetInGainL(s_applied_gain);
    if (rc != 0) {
        LOG_ERROR("set gain failed (%d)", rc);
        return rc;
    }
    s_applied_input = DRV_CODEC_IN_L_HMIC;
    s_applied_mic   = APP_RADIO_MIC_HANDLE;
    App_MicPre_SetEnabled(true);
    s_applied_loutg = 0u;
    s_loutg_valid   = true;
    s_hpr_valid     = false;
    s_input_r_valid = false;
    rc = Drv_Codec_SetBlockCallback(radio_block_cb, 0);
    if (rc != 0) {
        LOG_ERROR("set block callback failed (%d)", rc);
        return rc;
    }
    rc = Drv_Codec_Start();
    if (rc != 0) {
        LOG_ERROR("codec start failed (%d)", rc);
        return rc;
    }

    // Enable audio out
    Bsp_Gpio_Write((BspPin){AUDIO_OUT_EN_GPIO_Port, AUDIO_OUT_EN_Pin}, GPIO_PIN_SET);

    // Set external mic power (inverted)
    Bsp_Gpio_Write((BspPin){GPIOG, GPIO_PIN_13}, GPIO_PIN_RESET);

    /* Analog driver trim for the host line; tune on hardware. */
    Drv_Codec_SetHPLGain(true, 11); // HOST out
    Drv_Codec_SetUsbOutGain(usb_lor_gain(0u)); // USB out, LOR and LOL
    audio_apply_hpr();              // SPEAKER/phones, from the initial rxvol

    /* The radio stays APP_RADIO_MODE_OFF until the host configuration commits
     * (App_RadioState_Apply bring-up); no RF relays are driven here. */
    if (App_Scheduler_Add(speaker_task, 10u) != 0) {
        LOG_ERROR("speaker task add failed");
        return -1;
    }
    if (Bsp_Time_StartTimer(BSP_TIME_TIMER_TX_GUARD, tx_guard_tick, 0) != 0) {
        LOG_ERROR("tx guard timer start failed");
        return -1;
    }
    if (App_Scheduler_Add(tx_exit_task, 1u) != 0) {
        LOG_ERROR("tx exit task add failed");
        return -1;
    }
    return 0;
}

int App_Radio_SetRadioMode(AppRadioMode radio_mode) {
    AppRadioMode from = s_radio_mode;

    switch (radio_mode) {
    case APP_RADIO_MODE_RX: {
        uint32_t key;

        if (from == APP_RADIO_MODE_TX && !s_tx_emergency) {
            if (!radio_tx_exit_active()) {
                radio_tx_exit_begin();
            }
            return 0;
        }
        key = Bsp_Irq_Save();
        s_tx_exit.phase     = APP_RADIO_TX_EXIT_NONE;
        s_tx_exit.ramp_done = false;
        s_tx_exit.ramp_pos  = 0u;
        s_tx_emergency      = false;
        Bsp_Irq_Restore(key);
        radio_rx_hardware_commit();
        radio_mode_commit_tail(from, APP_RADIO_MODE_RX);
        return 0;
    }
    case APP_RADIO_MODE_TX: {
        uint32_t     tx_freq;
        uint32_t     irq;
        AppPttStatus ptt_st;
        bool         relay;
        bool         tx_ok;

        if (!App_RadioState_IsConfigured()) {
            LOG_WARN("tx refused: host configuration not loaded");
            return -1;
        }
        if (App_TxLatch_IsBlocked()) {
            LOG_WARN("tx refused: boot latch faults 0x%02X",
                     (unsigned)App_TxLatch_GetFaults());
            return -1;
        }
        if (App_Protect_IsTxInhibited()) {
            return -1;
        }
        if (App_RadioRfPath_IsFault()) {
            LOG_WARN("tx refused: rf path fault");
            return -1;
        }
        App_MicPre_Reset();
        App_Radio_ApplyAudioForTx();
        /* Apply the TX frequency (inactive VFO when split). The output always
         * starts muted for the switch settle; a band change additionally opens
         * the longer relay window, and the CW guard uses the same value to delay
         * its first element. */
        tx_freq = App_RadioState_GetTxFreq();
        relay   = App_RadioRfPath_LpfWillChange(tx_freq);

        App_Radio_TxMuteMs(APP_TX_SWITCH_SETTLE_MS);
        if (relay) {
            App_Radio_TxMuteMs(APP_RADIO_TX_RELAY_SETTLE_MS);
        }
        s_tx_settle_until_ms = Bsp_Time_GetMs() +
                               (relay ? APP_RADIO_TX_RELAY_SETTLE_MS : 0u);
        App_RadioRfPath_SetFreq(tx_freq);

        /* Re-check the protections under the IRQ mask so a TIM6 trip cannot be
         * lost between the check above and energising the PA lines. */
        tx_ok = false;
        irq   = Bsp_Irq_SaveLow();
        App_Ptt_GetStatus(&ptt_st);
        if (!App_Protect_IsTxInhibited() && !ptt_st.blocked) {
            // PF14
            Bsp_Board_SetAccTrx(true);
            // PB5
            Bsp_Gpio_Write((BspPin){T_R_RELAY_2_GPIO_Port, T_R_RELAY_2_Pin},
                           GPIO_PIN_SET);
            // PF4
            Bsp_Board_SetTxRelay(true);
            // PF5
            Bsp_Board_ConnectRxADC(false);
            // PB4
            Bsp_Board_SetPAPwr(true);
            // PF2
            Bsp_Board_SetPABias(true);
            tx_ok = true;
        }
        Bsp_Irq_RestoreLow(irq);
        if (!tx_ok) {
            LOG_WARN("tx refused: protection or latch raced entry");
            App_Radio_ApplyAudioConfig();
            return -1;
        }

        {
            uint32_t exit_key = Bsp_Irq_Save();

            s_tx_exit.phase     = APP_RADIO_TX_EXIT_NONE;
            s_tx_exit.ramp_done = false;
            s_tx_exit.ramp_pos  = 0u;
            s_tx_emergency      = false;
            Bsp_Irq_Restore(exit_key);
        }
        App_Telemetry_SetTx(true);
        Drv_Codec_Start();
        Bsp_Board_SetStatusLedRed(true);
        Bsp_Board_SetStatusLedGreen(false);

        /* FPGA last: the analog/relay path is already in TX when the bus asks
         * the FPGA to accept TX I/Q on its next tick. SetTxActive also drops
         * stale staging data so nothing from the previous transmission leaves. */
        App_Alc_NotifyFrequency(tx_freq);
        App_Alc_NotifyTxStart();
        App_TxMonitor_NotifyTxStart();
        Drv_Fpga_SetTxActive(1);
        Sdr_Spectrum_SetTxMode(true);
        break;
    }
    case APP_RADIO_MODE_OFF:
    default: {
        uint32_t key = Bsp_Irq_Save();

        s_tx_exit.phase     = APP_RADIO_TX_EXIT_NONE;
        s_tx_exit.ramp_done = false;
        s_tx_exit.ramp_pos  = 0u;
        s_tx_emergency      = false;
        s_tx_mute_hold      = false;
        Bsp_Irq_Restore(key);
        Drv_Fpga_SetTxActive(0);
        Drv_Fpga_TxReset();
        Bsp_Board_RfKill();
        Sdr_Spectrum_SetTxMode(false);
        Drv_Codec_Stop();
        break;
    }
    }
    radio_mode_commit_tail(from, radio_mode);
    return 0;
}

AppRadioMode App_Radio_GetRadioMode(void) {
    return s_radio_mode;
}

void App_Radio_TxMuteMs(uint32_t ms) {
    uint32_t key   = Bsp_Irq_SaveLow();
    uint32_t until = Bsp_Time_GetMs() + ms;

    if ((int32_t)(until - s_tx_mute_until_ms) > 0) {
        s_tx_mute_until_ms = until;
    }
    Bsp_Irq_RestoreLow(key);
}

void App_Radio_TxMuteHold(bool hold) {
    uint32_t key = Bsp_Irq_SaveLow();

    s_tx_mute_hold = hold;
    Bsp_Irq_RestoreLow(key);
}

uint32_t App_Radio_TxSettleRemainingFrames(void) {
    uint32_t ms = 0u;
    uint32_t rf = App_RadioRfPath_TxBlankRemainingMs();

    if (s_radio_mode == APP_RADIO_MODE_TX) {
        uint32_t now = Bsp_Time_GetMs();
        int32_t  left = (int32_t)(s_tx_settle_until_ms - now);

        if (left > 0) {
            ms = (uint32_t)left;
        }
        if (rf > ms) {
            ms = rf;
        }
    } else {
        /* Not yet in TX: predict the window that SetRadioMode(TX) will open. */
        uint32_t pred = App_RadioRfPath_LpfWillChange(App_RadioState_GetTxFreq())
                            ? APP_RADIO_TX_RELAY_SETTLE_MS
                            : 0u;

        ms = pred > rf ? pred : rf;
    }
    return (uint32_t)((uint64_t)ms * BOARD_AUDIO_SAMPLE_RATE_HZ / 1000u);
}

uint32_t App_Radio_GetAicSamples(void) {
    uint32_t basepri = Bsp_Irq_SaveLow();
    uint32_t value   = s_aic_samples;

    s_aic_samples = 0u;
    Bsp_Irq_RestoreLow(basepri);
    return value;
}
