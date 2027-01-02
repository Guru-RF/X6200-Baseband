/* Host test of the TX level in the telemetry packet: how hot the signal is in
 * front of CESSB. A tone goes in through Sdr_Tx_Process with CESSB on, and the
 * bytes checked are the ones App_Stream_SendTelemetry gets. Built against the
 * real TX chain and app_telemetry.c; the CRC unit, the events and whatever else
 * the packet reports are stand-ins.
 *
 * Each OEM packet is also checked as the host library in OpenX6X00 reads it
 * (X6200Control v0.1.1): 552 bytes, taken by magic and CRC, with the bytes at
 * 0x214..0x21F skipped. It does not undo SLIP, so a byte that needs an escape
 * costs it the packet. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app_alc.h"
#include "app_atu.h"
#include "app_event.h"
#include "app_power.h"
#include "app_protect.h"
#include "app_radio_rfpath.h"
#include "app_radio_state.h"
#include "app_scheduler.h"
#include "app_stream.h"
#include "app_telemetry.h"
#include "app_tx_monitor.h"
#include "bsp_board.h"
#include "bsp_crc.h"
#include "bsp_log.h"
#include "drv_codec.h"
#include "drv_fpga.h"
#include "drv_hm_key.h"
#include "sdr_am.h"
#include "sdr_cessb.h"
#include "sdr_cw.h"
#include "sdr_nbfm.h"
#include "sdr_resample.h"
#include "sdr_rx.h"
#include "sdr_spectrum.h"
#include "sdr_squelch.h"
#include "sdr_ssb.h"
#include "sdr_tx.h"

#define BLOCK     DRV_CODEC_BLOCK_FRAMES
#define SETTLE    40u    /* blocks until the TX filters have settled */
#define NO_LEVEL  (-128)
#define COUNTDOWN 0x1234u
#define HKEY      0xE1u

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- stand-ins ---- */

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t crc32(const uint8_t *p, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t n = 0; n < len; n += 4u) {
        crc ^= word(p + n);
        for (int bit = 0; bit < 32; bit++) {
            crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04C11DB7u : crc << 1;
        }
    }
    return crc;
}

int Bsp_Crc32_Calc(const void *data, size_t len, uint32_t *out) { *out = crc32(data, len); return 0; }
int Bsp_Crc32_SelfTest(void) { return 0; }

static AppSchedulerEventFn spectrum_ready;
int App_Scheduler_AddEvent(AppSchedulerEventFn fn, AppSchedulerEvent ev)
{ if (ev == APP_SCHED_EV_SPECTRUM_READY) { spectrum_ready = fn; } return 0; }

static uint8_t packet[2048];
static size_t  packet_len;
void App_Stream_SendTelemetry(const uint8_t *p, size_t len) { memcpy(packet, p, len); packet_len = len; }
AppStreamMode App_Stream_GetMode(void) { return APP_STREAM_MODE_CUSTOM; }
bool App_Stream_TelemetryPending(void) { return false; }

static AppEventRxTxFn  rxtx_fn[APP_EVENT_MAX_SUBSCRIBERS];
static AppEventTxCfgFn txcfg_fn[APP_EVENT_MAX_SUBSCRIBERS];
static unsigned        rxtx_fns, txcfg_fns;
int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user) { (void)user; rxtx_fn[rxtx_fns++] = cb; return 0; }
int App_Event_SubscribeTxCfg(AppEventTxCfgFn cb, void *user) { (void)user; txcfg_fn[txcfg_fns++] = cb; return 0; }
int App_Event_SubscribeRxCfg(AppEventRxCfgFn cb, void *user) { (void)cb; (void)user; return 0; }

static SdrModulation tx_mode;
SdrModulation App_RadioState_GetTxMode(void) { return tx_mode; }

void App_Protect_GetSnapshot(AppProtectSnapshot *out) { memset(out, 0, sizeof(*out)); }
void App_TxMonitor_GetSnapshot(AppTxMonitorSnapshot *out) { memset(out, 0, sizeof(*out)); }
const float *Sdr_Spectrum_Get_Db(void) { static float db[TELEMETRY_FLOW_V1_FFT_BINS]; return db; }
int Sdr_Spectrum_SetFftSize(uint16_t n) { (void)n; return 0; }
void Sdr_AM_Mod(const float *audio, Sdr_IQ_Data *out) { (void)audio; (void)out; }
void Sdr_NBFM_Mod(const float *audio, Sdr_IQ_Data *out) { (void)audio; (void)out; }
void Sdr_CW_Mod(const float *audio, Sdr_IQ_Data *out) { (void)audio; (void)out; }
int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{ (void)level; (void)tag; (void)fmt; return 0; }

static DrvFpgaStatus fpga;
void Drv_Fpga_GetStatus(DrvFpgaStatus *out) { *out = fpga; }

#define GIVES(type, name, value) type name(void) { return value; }
GIVES(SdrModulation, App_RadioState_GetRxMode, SDR_MOD_USB)
GIVES(uint32_t, App_RadioState_GetRxFreq, 14100000u)
GIVES(uint32_t, App_RadioState_GetTxFreq, 14100000u)
GIVES(float, App_RadioRfPath_GetRxGainDb, 0.0f)
GIVES(float, App_Alc_GetLevel, 0.0f)
GIVES(bool, App_Atu_IsTuning, false)
GIVES(uint32_t, App_Atu_GetParams, 0u)
GIVES(bool, App_Power_IsAutoOffActive, false)
GIVES(uint16_t, App_Power_GetCountdownS, COUNTDOWN)
GIVES(bool, Bsp_Board_IsPowerButtonPressed, false)
GIVES(uint8_t, Drv_HmKey_GetCode, HKEY)
GIVES(float, Sdr_Rx_Get_Level_Db, -100.0f)
GIVES(bool, Sdr_Squelch_IsMuted, false)
GIVES(uint16_t, Sdr_Spectrum_Get_Fft_Size, TELEMETRY_FLOW_V1_FFT_BINS)
GIVES(uint8_t, Sdr_Spectrum_Get_Bw_Exp, 0u)
GIVES(bool, Sdr_Spectrum_Is_Noise_Valid, false)
GIVES(float, Sdr_Spectrum_Get_Demod_Noise_Est_Db, -120.0f)

/* ---- the radio ---- */

static void key(bool tx)
{
    AppEventRxTxEvent evt = { .mode = tx ? APP_RADIO_MODE_TX : APP_RADIO_MODE_RX };

    App_Telemetry_SetTx(tx);
    for (unsigned n = 0; n < rxtx_fns; n++) {
        rxtx_fn[n](&evt, 0);
    }
}

static void set_mode(SdrModulation mode)
{
    SdrTxCfg cfg = { .tx_mode = mode };

    tx_mode = mode;
    for (unsigned n = 0; n < txcfg_fns; n++) {
        txcfg_fn[n](&cfg, 0);
    }
}

/* Blocks of a 1 kHz tone into the line input; the peak of the I/Q that leaves
 * the TX chain. */
static double tone(double amplitude, unsigned blocks)
{
    static float    audio[BLOCK], out_i[BLOCK], out_q[BLOCK], monitor[BLOCK];
    static unsigned sample;
    double          peak = 0.0;

    while (blocks-- > 0u) {
        for (unsigned k = 0; k < BLOCK; k++, sample = (sample + 1u) % 48u) {
            audio[k] = (float)(amplitude * cos(2.0 * M_PI * sample / 48.0));
        }
        Sdr_Tx_Process(audio, BLOCK, tx_mode, false, out_i, out_q, monitor);
        for (unsigned k = 0; k < BLOCK; k++) {
            peak = fmax(peak, hypot(out_i[k], out_q[k]));
        }
    }
    return peak;
}

/* The level in the next packet, in 0.2 dB. */
static int level(void)
{
    static const uint8_t magic[4] = { 0xAA, 0x55, 0x55, 0xAA };
    int                  reserved = 0;

    packet_len = 0u;
    spectrum_ready();
    for (unsigned n = 0x217; n < 0x220; n++) {
        reserved |= packet[n];
    }
    CHECK(packet_len == 552u && memcmp(packet, magic, 4) == 0 && word(packet + 0x224) == crc32(packet, 0x224),
          "the host library drops this packet of %u bytes", (unsigned)packet_len);
    CHECK(packet[0x214] == (COUNTDOWN & 0xFFu) && packet[0x215] == COUNTDOWN >> 8 && word(packet + 0x220) == HKEY,
          "the level spilled into the shutdown countdown or the hand mic key");
    CHECK(reserved == 0, "the bytes after the level are not zero");
    CHECK(packet[0x216] != 0xC0u && packet[0x216] != 0xDBu, "level byte 0x%02X needs a SLIP escape", packet[0x216]);
    return (int8_t)packet[0x216];
}

static int level_of(double amplitude)
{
    tone(amplitude, SETTLE);
    (void)level();
    tone(amplitude, 10u);
    return level();
}

/* ---- tests ---- */

static void test_scale(void)
{
    int worst = 0;

    for (double db = -8.0; db <= 20.0; db += 0.5) {
        int want = (int)lround(fmin(fmax(db, -6.0), 18.0) * 5.0);
        int got  = level_of(pow(10.0, db / 20.0));

        CHECK(abs(got - want) <= 1, "%+.1f dB reads %d, not %d", db, got, want);
        worst = got > worst ? got : worst;
    }
    CHECK(worst == 90, "the scale ends at %d, not 90", worst);
    CHECK(level_of(0.0) == -30, "silence does not read the bottom of the scale");
}

/* CESSB holds the envelope, so behind it a hot input looks like a good one. */
static void test_before_cessb(void)
{
    double peak = tone(4.0, SETTLE);

    (void)level();
    peak = tone(4.0, 10u);
    int hot = level();
    CHECK(peak < 1.1, "CESSB let %.2f through", peak);
    CHECK(hot == 60, "+12 dB reads %d, not 60", hot);
}

static void test_peak_hold(void)
{
    int quiet = level_of(0.5), burst, after;

    tone(2.0, 1u);
    tone(0.5, SETTLE);
    burst = level();
    tone(0.5, 10u);
    after = level();
    CHECK(quiet == -30 && burst > 20, "one loud block reads %d after %d", burst, quiet);
    CHECK(after == quiet, "the loud block is still there in the next packet: %d", after);
    CHECK(level() == NO_LEVEL, "a packet without new audio repeats the old level");
}

static void test_modes(void)
{
    static const struct { SdrModulation mode; bool measured; } modes[] = {
        { SDR_MOD_LSB, true }, { SDR_MOD_LSB_D, true }, { SDR_MOD_USB_D, true },
        { SDR_MOD_CW, false }, { SDR_MOD_CWR, false }, { SDR_MOD_AM, false },
        { SDR_MOD_SAM, false }, { SDR_MOD_NFM, false }, { SDR_MOD_USB, true },
    };

    for (unsigned n = 0; n < sizeof(modes) / sizeof(modes[0]); n++) {
        tone(4.0, 2u); /* left over from the mode before */
        tx_mode = modes[n].mode; /* the modulators hear of it later, in an event */
        CHECK(modes[n].measured || level() == NO_LEVEL, "mode %d shows a level before its event", (int)modes[n].mode);
        set_mode(modes[n].mode);
        CHECK(level() == NO_LEVEL, "mode %d starts with the level of the mode before", (int)modes[n].mode);
        int got = level_of(1.0);
        CHECK(modes[n].measured ? abs(got) <= 1 : got == NO_LEVEL, "mode %d at 0 dB reads %d", (int)modes[n].mode, got);
    }
}

static void test_receive(void)
{
    tone(4.0, SETTLE);
    App_Telemetry_SetTx(false); /* the modulators hear of it later, in an event */
    CHECK(level() == NO_LEVEL, "there is a TX level on receive");
    key(false);
    key(true);
    CHECK(level() == NO_LEVEL, "a transmission starts with the level of the one before");
    tone(0.5, 10u);
    CHECK(level() < 0, "a transmission starts with the peak of the one before");
}

static void test_v1_level(void)
{
    int oem = level_of(4.0);

    App_Telemetry_SetProfile(1u);
    tone(4.0, 10u);
    packet_len = 0u;
    spectrum_ready();
    CHECK(packet_len == 1064u, "v1 packet is %u bytes", (unsigned)packet_len);
    CHECK(word(packet) == 0x005555AAu, "v1 magic or version changed");
    CHECK(word(packet + 0x41c) == HKEY, "v1 hand mic key changed");
    CHECK((int8_t)packet[0x420] == oem, "v1 level is %d, OEM is %d", (int8_t)packet[0x420], oem);
    CHECK(packet[0x421] == 0 && packet[0x422] == 0 && packet[0x423] == 0,
          "v1 reserved bytes are not zero");
    CHECK(word(packet + 0x424) == crc32(packet, 0x424), "v1 CRC mismatch");

    spectrum_ready();
    CHECK((int8_t)packet[0x420] == NO_LEVEL, "v1 repeats the level without new audio");
    App_Telemetry_SetProfile(0u);
}

/* The receive ADC at full scale, 14 bits in the top of a 16-bit word, sets bit 8
 * of the flag word in both packets. Nothing else moves, and the bit goes out
 * again with the overload. */
static void test_adc_overload(void)
{
    static const struct { int16_t min, max; bool over; } adc[] = {
        { -32764, 32760, false }, { -32764, 32764, true }, { -32768, 32760, true }, { -32768, 32764, true },
    };
    static const struct { unsigned size, flags, crc; } layout[] = { { 552u, 0x204u, 0x224u }, { 1064u, 0x404u, 0x424u } };

    for (unsigned v = 0; v < 2u; v++) {
        App_Telemetry_SetProfile((uint8_t)v);
        for (unsigned n = 0; n < sizeof(adc) / sizeof(adc[0]); n++) {
            static uint8_t quiet[sizeof(packet)];
            uint8_t       *flags = packet + layout[v].flags;

            fpga.adc_min = fpga.adc_max = 0;
            spectrum_ready();
            memcpy(quiet, packet, sizeof(quiet));
            uint32_t before = word(quiet + layout[v].flags);

            fpga.adc_min = adc[n].min;
            fpga.adc_max = adc[n].max;
            spectrum_ready();
            CHECK(packet_len == layout[v].size, "profile %u: %u bytes", v, (unsigned)packet_len);
            CHECK((before & 0x100u) == 0u && word(flags) == (before | (adc[n].over ? 0x100u : 0u)),
                  "profile %u, ADC %d to %d: flags 0x%X after 0x%X", v, adc[n].min, adc[n].max,
                  (unsigned)word(flags), (unsigned)before);
            CHECK(word(packet + layout[v].crc) == crc32(packet, layout[v].crc), "profile %u: CRC mismatch", v);
            memcpy(flags, quiet + layout[v].flags, 4u);
            CHECK(memcmp(packet, quiet, layout[v].crc) == 0, "profile %u: an overload changed more than its bit", v);
        }
        fpga.adc_min = fpga.adc_max = 0;
        spectrum_ready();
        CHECK((word(packet + layout[v].flags) & 0x100u) == 0u, "profile %u: the overload bit stays on", v);
    }
    App_Telemetry_SetProfile(0u);
}

int main(void)
{
    Sdr_Resample_Init();
    Sdr_SSB_Init();
    Sdr_Tx_Init();
    App_Telemetry_Init();
    Sdr_Cessb_SetParams(true, 6.0f);

    set_mode(SDR_MOD_USB);
    CHECK(level() == NO_LEVEL, "there is a TX level before the first transmission");
    key(true);
    test_scale();
    test_before_cessb();
    test_peak_hold();
    test_modes();
    test_receive();
    test_v1_level();
    test_adc_overload();

    if (failures != 0) {
        printf("test_telemetry: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_telemetry: all pass\n");
    return 0;
}
