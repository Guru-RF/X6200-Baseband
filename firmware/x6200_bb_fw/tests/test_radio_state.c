/* Host test for App/app_radio_state.c: the AGC must run in the mode stored for
 * the active VFO, also after an A/B switch. The apply step used to compare the
 * new VFO's mode with that same VFO's old one, so a switch left the AGC in the
 * mode of the VFO it came from. And the RDS decoder must forget its station
 * when the receiver moves to another frequency, only then. Built against the
 * real source; what it drives is a stand-in, and the AGC's records the mode it
 * is given. */
#include <stdio.h>
#include "app_alc.h"
#include "app_atu.h"
#include "app_event.h"
#include "app_fpga.h"
#include "app_ptt.h"
#include "app_radio.h"
#include "app_radio_rfpath.h"
#include "app_radio_state.h"
#include "app_scheduler.h"
#include "bsp_log.h"
#include "drv_fpga.h"
#include "sdr_agc.h"
#include "sdr_cw.h"
#include "sdr_cw_decoder.h"
#include "sdr_rds.h"
#include "sdr_rx.h"
#include "sdr_spectrum.h"
#include "sdr_squelch.h"

/* The AGC starts off, as Sdr_AGC_Init() leaves it. */
static SdrAgcMode running = SDR_AGC_OFF;
static int        configures;
void Sdr_AGC_SetMode(SdrAgcMode mode) { running = mode; configures++; }

static int rds_clears;
void Sdr_RDS_Clear(void) { rds_clears++; }

int  Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{ (void)level; (void)tag; (void)fmt; return 0; }
void App_Alc_NotifyFrequency(uint32_t freq_hz) { (void)freq_hz; }
void App_Alc_SetPowerLimit(float txpwr_w) { (void)txpwr_w; }
bool App_Atu_IsTuning(void) { return false; }
int  App_Event_NotifyKeyTone(const SdrKeyToneCfg *cfg) { (void)cfg; return 0; }
int  App_Event_NotifyTxCfg(const SdrTxCfg *cfg) { (void)cfg; return 0; }
void App_Fpga_SetRxFrequency(uint32_t freq_hz) { (void)freq_hz; }
void App_Fpga_SetSampleRate(uint8_t fftdec) { (void)fftdec; }
void App_Fpga_SetTxFrequency(uint32_t freq_hz) { (void)freq_hz; }
void App_Fpga_TxFlush(void) {}
void App_Ptt_ForceRx(void) {}
AppPttSource App_Ptt_GetSource(void) { return APP_PTT_SOURCE_NONE; }
void App_Ptt_RefreshSwrScanEmission(uint32_t tx_freq_hz) { (void)tx_freq_hz; }
bool App_Ptt_TxFreqAllowed(uint32_t freq_hz, AppPttSource source) { (void)freq_hz; (void)source; return true; }
bool App_RadioRfPath_LpfWillChange(uint32_t freq_hz) { (void)freq_hz; return false; }
bool App_RadioRfPath_SameBand(uint32_t a_hz, uint32_t b_hz) { (void)a_hz; (void)b_hz; return true; }
void App_RadioRfPath_SetAtt(bool on) { (void)on; }
void App_RadioRfPath_SetFreq(uint32_t freq_hz) { (void)freq_hz; }
void App_RadioRfPath_SetPre(bool on) { (void)on; }
void App_RadioRfPath_SetRfg(uint8_t rfg) { (void)rfg; }
void App_Radio_ApplyAudioConfig(void) {}
AppRadioMode App_Radio_GetRadioMode(void) { return APP_RADIO_MODE_RX; }
int  App_Radio_SetRadioMode(AppRadioMode mode) { (void)mode; return 0; }
void App_Radio_SetTuneCarrier(AppRadioTuneCarrierState state) { (void)state; }
void App_Radio_TxMuteMs(uint32_t ms) { (void)ms; }
void App_Radio_UpdateSpeaker(void) {}
void App_Scheduler_Notify(AppSchedulerEvent ev) { (void)ev; }
uint8_t Drv_Fpga_GetRequestedFftdec(void) { return 0u; }
void Sdr_CW_SetKeyMode(SdrCwKeyMode mode) { (void)mode; }
void Sdr_CW_SetKeySpeed(uint32_t wpm) { (void)wpm; }
void Sdr_CW_SetPaddleMode(SdrCwPaddleMode mode) { (void)mode; }
void Sdr_CW_SetQskTimeAndRatio(uint32_t qsk_ms, uint32_t ratio_x10) { (void)qsk_ms; (void)ratio_x10; }
void Sdr_CW_SetSidetoneVolume(uint8_t cwvol) { (void)cwvol; }
void Sdr_CW_SetTraining(bool training) { (void)training; }
void Sdr_CwDecoder_SetEnabled(bool enabled) { (void)enabled; }
void Sdr_CwDecoder_SetThresholdDb(float db) { (void)db; }
void Sdr_CwDecoder_NotifyRetune(void) {}
bool Sdr_Rx_ClampFftdec(SdrModulation mode, uint8_t *fftdec) { (void)mode; (void)fftdec; return true; }
void Sdr_Rx_SetConfig(const SdrRxCfg *cfg) { (void)cfg; }
void Sdr_Spectrum_NotifyRetune(void) {}
void Sdr_Spectrum_SetFftdec(uint8_t fftdec) { (void)fftdec; }
void Sdr_Spectrum_SetFftzoomcw(uint8_t n) { (void)n; }
void Sdr_Spectrum_SetFilter(int32_t low_hz, int32_t high_hz) { (void)low_hz; (void)high_hz; }
void Sdr_Spectrum_SetModulation(SdrModulation modulation) { (void)modulation; }
void Sdr_Squelch_Configure(bool enable, uint8_t threshold, uint8_t threshold_fm)
{ (void)enable; (void)threshold; (void)threshold_fm; }

/* The host's AGC words. */
enum { OFF, SLOW, FAST, AUTO };
#define A APP_RADIO_VFO_A
#define B APP_RADIO_VFO_B

static int failures;

/* The AGC runs in `mode` and was configured `n` times since the last call. */
static void expect(const char *step, SdrAgcMode mode, int n)
{
    static const char *const name[] = { "off", "slow", "fast", "auto" };

    if (running != mode || configures != n) {
        failures++;
        printf("FAIL: %s: the AGC runs %s after %d configures, expected %s after %d\n", step, name[running],
               configures, name[mode], n);
    }
    configures = 0;
}

/* One host block: go to a VFO and set its AGC mode, or only one of the two. */
static void host_block(AppRadioVfo active, AppRadioVfo agc_vfo, uint32_t agc)
{
    App_RadioState_Begin();
    App_RadioState_SetActiveVfo(active);
    App_RadioState_SetAgcMode(agc_vfo, agc);
    App_RadioState_Apply();
}

static void switch_to(AppRadioVfo vfo)
{
    App_RadioState_Begin();
    App_RadioState_SetActiveVfo(vfo);
    App_RadioState_Apply();
}

/* The receive frequency was changed `n` times since the last call. */
static void expect_clears(const char *step, int n)
{
    if (rds_clears != n) {
        failures++;
        printf("FAIL: %s: RDS cleared %d times, expected %d\n", step, rds_clears, n);
    }
    rds_clears = 0;
}

static void tune(AppRadioVfo vfo, uint32_t freq_hz)
{
    App_RadioState_Begin();
    App_RadioState_SetFreq(vfo, freq_hz);
    App_RadioState_Apply();
}

int main(void)
{
    App_RadioState_Init();
    expect("boot", SDR_AGC_OFF, 0);

    host_block(A, B, AUTO);
    expect("on A (off), B set to auto", SDR_AGC_OFF, 0);
    switch_to(B);
    expect("A off, B auto: switch to B", SDR_AGC_AUTO, 1);
    switch_to(A);
    expect("A off, B auto: back to A", SDR_AGC_OFF, 1);

    /* The other way round, with the AGC started on the VFO in use. */
    host_block(A, A, AUTO);
    expect("on A, A set to auto", SDR_AGC_AUTO, 1);
    host_block(A, B, OFF);
    expect("on A (auto), B set to off", SDR_AGC_AUTO, 0);
    switch_to(B);
    expect("A auto, B off: switch to B", SDR_AGC_OFF, 1);

    host_block(B, B, SLOW);
    expect("on B, B set to slow", SDR_AGC_SLOW, 1);
    host_block(B, B, FAST);
    expect("on B, B set to fast", SDR_AGC_FAST, 1);
    host_block(B, B, FAST);
    expect("on B, B set to fast again", SDR_AGC_FAST, 0);

    host_block(B, A, FAST);
    expect("on B (fast), A set to fast", SDR_AGC_FAST, 0);
    switch_to(A);
    expect("both fast: switch to A", SDR_AGC_FAST, 0);

    host_block(B, B, SLOW);
    expect("switch to B and set it to slow in one block", SDR_AGC_SLOW, 1);
    host_block(A, A, SLOW);
    expect("switch to A and set it to B's mode in one block", SDR_AGC_SLOW, 0);

    expect_clears("both VFOs on one frequency", 0);
    tune(A, 98000000u);
    expect_clears("on A, A to 98.0 MHz", 1);
    tune(A, 98000000u);
    expect_clears("on A, A to 98.0 MHz again", 0);
    tune(B, 101500000u);
    expect_clears("on A, B to 101.5 MHz", 0);
    switch_to(B);
    expect_clears("A 98.0, B 101.5: switch to B", 1);

    if (failures == 0) {
        printf("test_radio_state: all pass\n");
    }
    return failures != 0;
}
