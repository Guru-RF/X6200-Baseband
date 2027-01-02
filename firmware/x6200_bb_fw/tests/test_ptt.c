/* Host test for App/app_ptt.c with App/app_radio.c: a protection trip that
 * lands while the radio keys up must end in receive. TX entry drops the trip's
 * emergency flag, which leaves a normal TX exit, and the arbiter used to cancel
 * that exit because PTT was still held: the base went on showing TX with the PA
 * off until PTT was released. Both sources are the real ones, what they drive is
 * a stand-in. The trip is tried at every point of a key-up at which interrupts
 * are let in again, which is where a held-off protection tick runs. */
#include <stdio.h>
#include "app_alc.h"
#include "app_atu.h"
#include "app_event.h"
#include "app_mic_pre.h"
#include "app_nvram.h"
#include "app_protect.h"
#include "app_ptt.h"
#include "app_radio.h"
#include "app_radio_rfpath.h"
#include "app_radio_state.h"
#include "app_scheduler.h"
#include "app_stream.h"
#include "app_telemetry.h"
#include "app_tx_latch.h"
#include "app_tx_monitor.h"
#include "bsp_board.h"
#include "bsp_exti.h"
#include "bsp_gpio.h"
#include "bsp_log.h"
#include "bsp_time.h"
#include "drv_adc_mon.h"
#include "drv_codec.h"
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
#include "sdr_spectrum.h"
#include "sdr_squelch.h"
#include "sdr_ssb.h"
#include "sdr_two_tone.h"
#include "sdr_tx.h"
#include "sdr_wfm.h"

/* What the test looks at. */
static bool pa_pwr, pa_bias, fpga_tx, telemetry_tx;
static int  pa_cuts;
void Bsp_Board_SetPAPwr(bool on) { pa_pwr = on; }
void Bsp_Board_SetPABias(bool on) { pa_bias = on; }
void Bsp_Board_RfKill(void) { pa_pwr = pa_bias = false; pa_cuts++; }
void Drv_Fpga_SetTxActive(int active) { fpga_tx = active != 0; }
void App_Telemetry_SetTx(bool tx) { telemetry_tx = tx; }

/* Time, at one CPU cycle per microsecond, and the scheduler. */
static uint32_t            now_ms;
static DWT_Type            dwt;
DWT_Type                  *DWT = &dwt;
static AppSchedulerTaskFn  tasks[4];
static int                 task_count;
static AppSchedulerEventFn ptt_handler;
static bool                ptt_due;
uint32_t Bsp_Time_GetMs(void) { return now_ms; }
uint32_t Bsp_Time_GetCpuHz(void) { return 1000000u; }
int  App_Scheduler_Add(AppSchedulerTaskFn fn, uint32_t period_ms)
{ (void)period_ms; tasks[task_count++] = fn; return 0; }
int  App_Scheduler_AddEvent(AppSchedulerEventFn fn, AppSchedulerEvent ev)
{ if (ev == APP_SCHED_EV_PTT) { ptt_handler = fn; } return 0; }
void App_Scheduler_Notify(AppSchedulerEvent ev) { ptt_due = ptt_due || ev == APP_SCHED_EV_PTT; }

/* The protection tick, held off until interrupts are let in for the trip_at-th
 * time since the count was cleared. 0: no trip. */
GPIO_TypeDef g_test_gpio;
uint32_t     g_test_basepri, g_test_primask;
static int   let_in, trip_at;
void test_irq_mask_changed(void)
{
    if (g_test_basepri == 0u && g_test_primask == 0u && ++let_in == trip_at) {
        App_Ptt_ForceRx();
    }
}

/* The ADC monitor's hardware fault, and the 1 ms guard that watches it in TX. */
static bool                 adc_fault;
static BspTimeTimerCallback tx_guard;
bool Drv_AdcMon_HasFault(void) { return adc_fault; }

/* The rest: a configured radio on 20 m USB, no fault, no audio. */
#define DOES_NOTHING(name)       void name(void) {}
#define IGNORES(name, type)      void name(type a) { (void)a; }
#define GIVES(type, name, value) type name(void) { return value; }
#define TAKES(name, type)        int name(type a) { (void)a; return 0; }
DOES_NOTHING(App_Alc_NotifyTxStart)
DOES_NOTHING(App_Alc_NotifyTxStop)
DOES_NOTHING(App_Alc_ResetTxStream)
DOES_NOTHING(App_MicPre_Init)
DOES_NOTHING(App_MicPre_Reset)
DOES_NOTHING(App_TxMonitor_NotifyTxStart)
DOES_NOTHING(Drv_Fpga_TxReset)
DOES_NOTHING(Sdr_AGC_Init)
DOES_NOTHING(Sdr_AGC_ResetStats)
DOES_NOTHING(Sdr_AM_Init)
DOES_NOTHING(Sdr_AudioEq_Init)
DOES_NOTHING(Sdr_CW_Init)
DOES_NOTHING(Sdr_CwDecoder_Init)
DOES_NOTHING(Sdr_Limiter_Init)
DOES_NOTHING(Sdr_NBFM_Init)
DOES_NOTHING(Sdr_NB_Init)
DOES_NOTHING(Sdr_NR_Init)
DOES_NOTHING(Sdr_Notch_Init)
DOES_NOTHING(Sdr_Resample_Init)
DOES_NOTHING(Sdr_Rx_Init)
DOES_NOTHING(Sdr_SSB_Init)
DOES_NOTHING(Sdr_Spectrum_Process)
DOES_NOTHING(Sdr_Squelch_Init)
DOES_NOTHING(Sdr_TwoTone_Init)
DOES_NOTHING(Sdr_Tx_Init)
DOES_NOTHING(Sdr_WFM_Init)
IGNORES(App_Alc_NotifyFrequency, uint32_t)
IGNORES(App_Alc_NotifyTxSource, AppPttSource)
IGNORES(App_Alc_SetSwrScanActive, bool)
IGNORES(App_MicPre_SetEnabled, bool)
IGNORES(App_RadioRfPath_SetFreq, uint32_t)
IGNORES(Bsp_Board_ConnectRxADC, bool)
IGNORES(Bsp_Board_SetAccTrx, bool)
IGNORES(Bsp_Board_SetStatusLedGreen, bool)
IGNORES(Bsp_Board_SetStatusLedRed, bool)
IGNORES(Bsp_Board_SetTxRelay, bool)
IGNORES(Sdr_Audio_Decim_Reset, SdrAudioDecim *)
IGNORES(Sdr_Audio_Interp_Reset, SdrAudioInterp *)
IGNORES(Sdr_Rx_SetAudioTapPoint, SdrRxTapPoint)
IGNORES(Sdr_Spectrum_SetModulation, SdrModulation)
IGNORES(Sdr_Spectrum_SetTxMode, bool)
GIVES(bool, App_Atu_IsTuning, false)
GIVES(bool, App_Protect_IsTxInhibited, false)
GIVES(bool, App_RadioRfPath_IsFault, false)
GIVES(bool, App_RadioState_GetSpmode, false)
GIVES(bool, App_RadioState_GetVoiceRec, false)
GIVES(bool, App_RadioState_IsConfigured, true)
GIVES(bool, App_RadioState_IsMuted, false)
GIVES(bool, Bsp_Board_IsExtMicConnected, false)
GIVES(bool, Bsp_Board_IsExtMicPttPressed, false)
GIVES(bool, Sdr_AGC_IsEnabled, false)
GIVES(bool, Sdr_Spectrum_Is_Noise_Valid, false)
GIVES(float, App_RadioState_GetLeftDacScale, 0.0f)
GIVES(float, App_RadioState_GetMonitorK, 0.0f)
GIVES(float, App_RadioState_GetRightDacScale, 0.0f)
GIVES(float, Sdr_AGC_Get_Off_Gain_Lin, 1.0f)
GIVES(float, Sdr_Spectrum_Get_Demod_Noise_Est_Db, 0.0f)
GIVES(float *, Sdr_CW_KeyerUpdate, 0)
GIVES(int, Drv_Codec_Init, 0)
GIVES(int, Drv_Codec_Start, 0)
GIVES(int, Drv_Codec_Stop, 0)
GIVES(int8_t, App_RadioState_GetHprGainDb, 0)
GIVES(uint8_t, App_RadioState_GetHmicg, 0u)
GIVES(uint8_t, App_RadioState_GetImicg, 0u)
GIVES(uint8_t, App_RadioState_GetLing, 0u)
GIVES(uint8_t, App_RadioState_GetLoutg, 0u)
GIVES(uint8_t, App_RadioState_GetMicSel, 0u)
GIVES(uint32_t, App_RadioRfPath_TxBlankRemainingMs, 0u)
GIVES(uint32_t, App_RadioState_GetRxFreq, 14074000u)
GIVES(uint32_t, App_RadioState_GetTxFreq, 14074000u)
GIVES(uint32_t, Drv_Fpga_TxPending, 0u)
GIVES(AppStreamTapPoint, App_Stream_GetDemodTap, (AppStreamTapPoint)0)
GIVES(SdrModulation, App_RadioState_GetRxMode, SDR_MOD_USB)
GIVES(SdrModulation, App_RadioState_GetTxMode, SDR_MOD_USB)
TAKES(App_Event_NotifyRxTx, AppRadioMode)
TAKES(Bsp_Exti_Unregister, uint16_t)
TAKES(Drv_Codec_SetInGainL, uint8_t)
TAKES(Drv_Codec_SetInGainR, uint8_t)
TAKES(Drv_Codec_SetInputL, DrvCodecInputL)
TAKES(Drv_Codec_SetInputR, DrvCodecInputR)
TAKES(Drv_Codec_SetUsbOutGain, int8_t)
bool App_Nvram_TxAllowed(uint32_t freq_hz) { (void)freq_hz; return true; }
bool App_RadioRfPath_LpfWillChange(uint32_t freq_hz) { (void)freq_hz; return false; }
bool Sdr_Tx_ModeSupported(SdrModulation mode) { (void)mode; return true; }
int  Bsp_Exti_Register(uint16_t pin, BspExtiHandlerFn fn, void *ctx) { (void)pin; (void)fn; (void)ctx; return 0; }
int  Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{ (void)level; (void)tag; (void)fmt; return 0; }
int  Bsp_Time_StartTimer(BspTimeTimer timer, BspTimeTimerCallback callback, void *ctx)
{ (void)ctx; if (timer == BSP_TIME_TIMER_TX_GUARD) { tx_guard = callback; } return 0; }
GPIO_PinState Bsp_Gpio_Read(BspPin pin) { (void)pin; return GPIO_PIN_RESET; }
void Bsp_Gpio_Write(BspPin pin, GPIO_PinState state) { (void)pin; (void)state; }
int  Drv_Codec_SetHPLGain(bool on, int8_t level) { (void)on; (void)level; return 0; }
int  Drv_Codec_SetHPRGain(bool on, int8_t level) { (void)on; (void)level; return 0; }
uint32_t Drv_Fpga_TxWrite(const int32_t *i, const int32_t *q, uint32_t count) { (void)i; (void)q; return count; }
void App_Alc_ProcessTxBlock(float *i, float *q, uint32_t count) { (void)i; (void)q; (void)count; }
void Sdr_Spectrum_AppendTx(const float *i, const float *q, uint32_t count) { (void)i; (void)q; (void)count; }

/* The audio interrupt, which the test runs itself where it needs it: the host's
 * TXIN stream carries a steady 0.25, and the test sees the lowest and the
 * highest sample of a block that reaches the modulator. */
static DrvCodecBlockCb audio_block;
static uint8_t         routes;
static float           mod_min, mod_max;
int  Drv_Codec_SetBlockCallback(DrvCodecBlockCb cb, void *ctx) { audio_block = cb; (void)ctx; return 0; }
uint8_t App_Stream_GetHostAudioRoutes(void) { return routes; }
size_t App_Stream_ReadAudio(uint8_t type, int16_t *pcm, size_t samples)
{
    (void)type;
    for (size_t k = 0u; k < samples; k++) {
        pcm[k] = 8192;
    }
    return samples;
}
void App_Stream_SendAudio(uint8_t type, const int16_t *pcm, size_t samples) { (void)type; (void)pcm; (void)samples; }
void Sdr_AudioEq_Process(SdrAudioEqProfile profile, float *samples, uint32_t size)
{ (void)profile; (void)samples; (void)size; }
void Sdr_Audio_Decim_Init(SdrAudioDecim *d, float32_t *state) { (void)d; (void)state; }
uint32_t Sdr_Audio_Decim_Process(SdrAudioDecim *d, const float *in, uint32_t in_size, float *out)
{ (void)d; (void)in; (void)in_size; (void)out; return 0u; }
void Sdr_Audio_Interp_Init24To48(SdrAudioInterp *r, float32_t *state) { (void)r; (void)state; }
uint32_t Sdr_Audio_Interp_Process(SdrAudioInterp *r, const float *in, uint32_t in_size, float *out)
{
    (void)r;
    for (uint32_t k = 0u; k < 2u * in_size; k++) {
        out[k] = in[k / 2u];
    }
    return 2u * in_size;
}
bool Sdr_Rx_Process(float *audio48, uint32_t n) { (void)audio48; (void)n; return false; }
void Sdr_Rx_SetAudioTap(SdrRxAudioTapFn fn, void *ctx) { (void)fn; (void)ctx; }
void Sdr_TwoTone_Process(uint32_t n, float *out_i, float *out_q) { (void)n; (void)out_i; (void)out_q; }
void Sdr_Tx_Process(const float *audio48, uint32_t n, SdrModulation mode, bool mic_input, float *out_i, float *out_q,
                    float *monitor)
{
    (void)mode; (void)mic_input; (void)out_i; (void)out_q; (void)monitor;
    mod_min = mod_max = audio48[0];
    for (uint32_t k = 1u; k < n; k++) {
        mod_min = audio48[k] < mod_min ? audio48[k] : mod_min;
        mod_max = audio48[k] > mod_max ? audio48[k] : mod_max;
    }
}

/* The main loop, with a millisecond of samples to the FPGA while in TX: they
 * move the ramp of a TX exit. */
static void run(uint32_t ms)
{
    static float i[48], q[48];

    while (ms-- > 0u) {
        now_ms++;
        dwt.CYCCNT = now_ms * 1000u;
        if (App_Radio_GetRadioMode() == APP_RADIO_MODE_TX) {
            App_Radio_TxPublish(i, q, 48u);
        }
        for (int k = 0; k < task_count; k++) {
            tasks[k]();
        }
        if (ptt_due) {
            ptt_due = false;
            ptt_handler();
        }
    }
}

static int failures;

/* Mode, telemetry, FPGA and PA all say the same. */
static void expect(const char *step, bool tx)
{
    bool mode_tx = App_Radio_GetRadioMode() == APP_RADIO_MODE_TX;

    if (mode_tx != tx || telemetry_tx != tx || fpga_tx != tx || pa_pwr != tx || pa_bias != tx) {
        failures++;
        printf("FAIL: %s (trip %d): mode %s, telemetry %s, FPGA %s, PA %s, expected %s\n", step, trip_at,
               mode_tx ? "TX" : "RX", telemetry_tx ? "TX" : "RX", fpga_tx ? "TX" : "RX",
               pa_pwr && pa_bias ? "on" : "off", tx ? "TX" : "RX");
    }
}

/* The host's PTT, and 100 ms: a TX exit takes about 14. */
static void ptt(bool on)
{
    let_in = 0;
    App_Ptt_SetIptt(on);
    run(100);
}

/* The click of the PTT button is in the first microphone samples of a
 * transmission: four blocks are silent, the next four fade in. What the host
 * sends on TXIN has no click and starts at once. */
static void check_mic_gate(const char *step, bool txin)
{
    static int32_t in[2u * DRV_CODEC_BLOCK_FRAMES], out[2u * DRV_CODEC_BLOCK_FRAMES];
    float          before = 0.0f;

    for (uint32_t k = 0u; k < DRV_CODEC_BLOCK_FRAMES; k++) {
        in[2u * k] = 1 << 28;
    }
    routes = txin ? APP_STREAM_ROUTE_TXIN : 0u;
    ptt(true);
    for (int b = 0; b < 10; b++) {
        audio_block(in, out, DRV_CODEC_BLOCK_FRAMES, 0);
        bool steady = mod_min == mod_max && mod_min > 0.0f;
        bool ok     = txin    ? steady
                      : b < 4 ? mod_min == 0.0f && mod_max == 0.0f
                      : b < 8 ? mod_min > before && mod_max > mod_min
                              : steady && mod_min >= before;
        if (!ok) {
            failures++;
            printf("FAIL: %s, block %d: %.3f to %.3f reaches the modulator\n", step, b, (double)mod_min,
                   (double)mod_max);
        }
        before = mod_max;
    }
    ptt(false);
    routes = 0u;
}

int main(void)
{
    static int32_t silence[2u * DRV_CODEC_BLOCK_FRAMES], speaker[2u * DRV_CODEC_BLOCK_FRAMES];
    int            points;

    App_TxLatch_Init();
    if (App_Radio_Init() != 0 || App_Ptt_Init() != 0 || App_Radio_SetRadioMode(APP_RADIO_MODE_RX) != 0) {
        printf("FAIL: init\n");
        return 1;
    }
    expect("start", false);

    /* The boot latch: no TX before every start-up step has reported success,
     * and none at all after one that failed. */
    ptt(true);
    expect("PTT before the start-up is done", false);
    ptt(false);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_ALL, true);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PA_BIAS, false);
    App_TxLatch_Seal();
    ptt(true);
    expect("PTT with a failed start-up step", false);
    ptt(false);
    expect("PTT off with a failed start-up step", false);
    App_TxLatch_Init();
    App_TxLatch_Report(APP_TX_LATCH_FAULT_ALL, true);
    App_TxLatch_Seal();

    ptt(true);
    points = let_in;
    expect("PTT on", true);
    if (points == 0) {
        failures++;
        printf("FAIL: no critical section at key-up, so no trip was tried\n");
    }
    ptt(false);
    expect("PTT off", false);

    /* A PTT that comes back during a normal exit still cancels it, so the PA
     * stays on throughout. */
    ptt(true);
    App_Ptt_SetIptt(false);
    run(3);
    expect("PTT off for 3 ms", true);
    pa_cuts = 0;
    ptt(true);
    expect("PTT back on during the exit", true);
    if (pa_cuts != 0) {
        failures++;
        printf("FAIL: PTT back on during the exit: the PA was cut %d times\n", pa_cuts);
    }
    ptt(false);
    expect("PTT off again", false);

    for (int n = 1; n <= points; n++) {
        trip_at = n;
        ptt(true);
        expect("trip at key-up, PTT held", false);
        trip_at = 0;
        ptt(false);
        expect("PTT off after a trip", false);
        ptt(true);
        expect("next PTT after a trip", true);
        ptt(false);
        expect("next PTT off", false);
    }

    /* An ADC fault in TX: the guard cuts the PA on its own tick, and a PTT that
     * is still held does not key up again, not even once the fault is gone. The
     * guard also trips when the audio stalls, so let it see a block first. */
    ptt(true);
    audio_block(silence, speaker, DRV_CODEC_BLOCK_FRAMES, 0);
    tx_guard(0);
    expect("PTT on before the ADC fault", true);
    adc_fault = true;
    tx_guard(0);
    if (pa_pwr || pa_bias || fpga_tx) {
        failures++;
        printf("FAIL: ADC fault in TX: the guard left the PA or the FPGA in TX\n");
    }
    run(100);
    expect("ADC fault in TX, PTT held", false);
    adc_fault = false;
    run(100);
    expect("ADC fault over, PTT still held", false);
    ptt(false);
    ptt(true);
    expect("next PTT after an ADC fault", true);
    ptt(false);
    expect("last PTT off", false);

    check_mic_gate("microphone", false);
    check_mic_gate("microphone, next transmission", false);
    check_mic_gate("TXIN", true);

    if (failures != 0) {
        printf("test_ptt: %d failures\n", failures);
        return 1;
    }
    printf("test_ptt: all pass, a trip at each of %d points of a key-up\n", points);
    return 0;
}
