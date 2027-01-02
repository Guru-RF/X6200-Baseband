/* Host test of RDS in wide FM receive: an FM station goes in as 192 kHz I/Q, as
 * Sdr_Rx_Process hands it to the demodulator, and the bytes checked are the ones
 * App_HostLinkExt_Read gives the host at 0x4200. Built against the real
 * sdr_rds.c, sdr_wfm.c, sdr_fm_disc.c and app_hostlink_ext.c; the CORDIC, the
 * clock, the events and what the rest of the host link drives are stand-ins.
 *
 * The station is made here from the standard (IEC 62106), not from the decoder:
 * check words, differential and biphase coding, half-cosine pulses, and a
 * suppressed 57 kHz subcarrier under a stereo programme with its pilot. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "app_event.h"
#include "app_hostlink_ext.h"
#include "app_scheduler.h"
#include "app_stream.h"
#include "app_telemetry.h"
#include "bsp_cordic.h"
#include "bsp_irq.h"
#include "bsp_time.h"
#include "drv_codec.h"
#include "sdr_agc.h"
#include "sdr_cessb.h"
#include "sdr_cw.h"
#include "sdr_rds.h"
#include "sdr_tx.h"
#include "sdr_wfm.h"

#define BLOCK    (DRV_CODEC_BLOCK_FRAMES * 4u)
/* The station's clock runs 50 ppm fast of the receiver's. Its bits drift, and its
 * subcarrier turns past every phase three times a second. */
#define FS       (192000.0 / 1.00005)
#define BIT_RATE 1187.5
#define REPORT   0x4200u
#define REPORT_BYTES 28u

/* Two minutes before the millisecond counter wraps: no test may notice. */
#define START_MS (0u - 120000u)

/* ---- stand-ins ---- */

static uint32_t now_ms = START_MS;
uint32_t Bsp_Time_GetMs(void) { return now_ms; }

void Bsp_Cordic_Atan2(const float *x, const float *y, float *out, uint32_t size)
{
    for (uint32_t n = 0; n < size; n++) {
        out[n] = atan2f(y[n], x[n]);
    }
}

static AppEventRxCfgFn cfg_fn[4];
static AppEventRxTxFn  rxtx_fn[4];
static unsigned        cfg_fns, rxtx_fns;
int App_Event_SubscribeRxCfg(AppEventRxCfgFn cb, void *user) { (void)user; cfg_fn[cfg_fns++] = cb; return 0; }
int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user) { (void)user; rxtx_fn[rxtx_fns++] = cb; return 0; }

int  App_Scheduler_AddEvent(AppSchedulerEventFn fn, AppSchedulerEvent ev) { (void)fn; (void)ev; return 0; }
void App_Scheduler_Notify(AppSchedulerEvent ev) { (void)ev; }
AppStreamMode App_Stream_GetMode(void) { return APP_STREAM_MODE_DEFAULT; }
void App_Stream_SetMode(AppStreamMode mode) { (void)mode; }
void App_Stream_SetDemodTap(AppStreamTapPoint tap) { (void)tap; }
void App_Stream_SetHostAudioRoutes(uint8_t routes) { (void)routes; }
void App_Telemetry_SetProfile(uint8_t profile) { (void)profile; }
uint8_t App_Telemetry_GetProfile(void) { return 0u; }
void Sdr_AGC_SetNoiseDeltaDb(float db) { (void)db; }
void Sdr_Cessb_SetParams(bool on, float level_db) { (void)on; (void)level_db; }
void Sdr_CW_SetPeak(bool on, float q) { (void)on; (void)q; }
void Sdr_Tx_SetFilterFreq(uint32_t low_hz, uint32_t high_hz) { (void)low_hz; (void)high_hz; }

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- the station ---- */

#define MAX_BITS 8192
static struct {
    uint8_t  level[MAX_BITS]; /* the bits after differential coding */
    unsigned bits;
    uint64_t sample;          /* since it came on the air */
    double   phase;
    double   noise;           /* rms in I and in Q; the station is 0.1 */
} air;

static uint32_t rng = 1u;
static double noise(void) /* about Gaussian, rms 1 */
{
    double sum = 0.0;

    for (int k = 0; k < 6; k++) {
        rng = rng * 1664525u + 1013904223u;
        sum += (double)(rng >> 8) / 16777216.0 - 0.5;
    }
    return sum * 1.41421356;
}

static void add_bit(unsigned bit)
{
    unsigned before = air.bits ? air.level[air.bits - 1u] : 0u;

    air.level[air.bits++] = (uint8_t)(before ^ bit);
}

/* A block on the air: 16 data bits, then the remainder of the division by
 * x^10 + x^8 + x^7 + x^5 + x^4 + x^3 + 1 with the block's offset word added. */
static uint32_t block_on_air(uint16_t data, unsigned place)
{
    static const uint16_t offset[5] = { 0x0FC, 0x198, 0x168, 0x1B4, 0x350 };
    uint32_t rest = (uint32_t)data << 10;

    for (int k = 25; k >= 10; k--) {
        if (rest & (1u << k)) {
            rest ^= 0x5B9u << (k - 10);
        }
    }
    return ((uint32_t)data << 10) | (rest ^ offset[place]);
}

/* damage: bits to turn over, one mask per block. */
static void add_group(const uint16_t w[4], const uint32_t damage[4])
{
    for (unsigned k = 0; k < 4u; k++) {
        uint32_t block = block_on_air(w[k], k == 2u && (w[1] & 0x0800u) ? 4u : k);

        if (damage) {
            block ^= damage[k];
        }
        for (int b = 25; b >= 0; b--) {
            add_bit((block >> b) & 1u);
        }
    }
}

/* Bits that belong to no group, so that the group before has left the filters. */
static void add_tail(void)
{
    for (unsigned k = 0; k < 8u; k++) {
        add_bit(k & 1u);
    }
}

static double pulse(double t) /* t in bits from its middle */
{
    double x = 8.0 * t;

    return fabs(fabs(x) - 1.0) < 1e-6 ? M_PI / 4.0 : cos(4.0 * M_PI * t) / (1.0 - x * x);
}

static double data_signal(double t) /* t in bits */
{
    double sum = 0.0;
    int    mid = (int)floor(t);

    for (int k = mid - 2; k <= mid + 2; k++) {
        if (k >= 0 && k < (int)air.bits) {
            sum += (air.level[k] ? 1.0 : -1.0) * (pulse(t - k - 0.25) - pulse(t - k - 0.75));
        }
    }
    return sum;
}

static float audio[DRV_CODEC_BLOCK_FRAMES];

static void read_report(uint8_t got[REPORT_BYTES]);

/* The host link reads the report in an interrupt that can come in the middle of
 * the receiver's. So the report may only change while that one is masked, or the
 * host gets the old hour with the new minute. The age (bytes 8 to 11) runs by
 * itself. */
static uint8_t seen[REPORT_BYTES];
static bool    torn;

static void check_report_unchanged(void)
{
    uint8_t now[REPORT_BYTES];

    read_report(now);
    torn = torn || memcmp(now, seen, 8u) != 0 || memcmp(now + 12, seen + 12, REPORT_BYTES - 12u) != 0;
}

static void on_irq_mask(int masked)
{
    g_test_irq_hook = NULL; /* reading the report masks it too */
    if (masked != 0) {
        check_report_unchanged();
    } else {
        read_report(seen);
    }
    g_test_irq_hook = on_irq_mask;
}

static void receive(float *i, float *q)
{
    Sdr_IQ_Data iq = { i, q, BLOCK };

    read_report(seen);
    g_test_irq_hook = on_irq_mask;
    Sdr_WFM_Demod(&iq, audio);
    g_test_irq_hook = NULL;
    check_report_unchanged();
}

/* One block of the station: 75 kHz full deviation, RDS at 2 kHz, tuned 3 kHz off. */
static void station_block(void)
{
    static float i[BLOCK], q[BLOCK];

    for (unsigned n = 0; n < BLOCK; n++) {
        double t     = (double)(air.sample + n) / FS;
        double left  = 0.5 * sin(2.0 * M_PI * 440.0 * t) + 0.5 * sin(2.0 * M_PI * 5100.0 * t);
        double right = sin(2.0 * M_PI * 1700.0 * t);
        double pilot = 2.0 * M_PI * 19000.0 * t;
        double mpx   = 0.8 * (0.5 * (left + right) + 0.5 * (left - right) * sin(2.0 * pilot)) + 0.09 * sin(pilot) +
                       2.0 / 75.0 * data_signal(t * BIT_RATE) * cos(3.0 * pilot);

        air.phase = fmod(air.phase + 2.0 * M_PI * (75000.0 * mpx + 3000.0) / FS, 2.0 * M_PI);
        i[n] = (float)(0.1 * cos(air.phase) + air.noise * noise());
        q[n] = (float)(0.1 * sin(air.phase) + air.noise * noise());
    }
    air.sample += BLOCK;
    now_ms = START_MS + (uint32_t)(air.sample * 1000u / 192000u);
    receive(i, q);
}

/* Play what was added, up to where a bit not added yet would shape the signal. */
static void play(void)
{
    while ((double)(air.sample + BLOCK) * BIT_RATE / FS < (double)air.bits - 2.0) {
        station_block();
    }
}

static void set_rx(SdrModulation mode, uint8_t fftdec)
{
    SdrRxCfg cfg = { mode, 0, 0, fftdec };

    for (unsigned k = 0; k < cfg_fns; k++) {
        cfg_fn[k](&cfg, NULL);
    }
}

/* A new station on a receiver that was just tuned to it, as App_RadioState does. */
static void tune(void)
{
    set_rx(SDR_MOD_WFM, 1u);
    memset(&air, 0, sizeof(air));
    air.noise = 0.0028; /* 28 dB under the station */
    now_ms = START_MS;
    Sdr_RDS_Clear();
    for (unsigned k = 0; k < 11u; k++) { /* it was on the air before */
        add_bit((0x5A6u >> k) & 1u);
    }
}

/* ---- what the host reads ---- */

static void read_report(uint8_t got[REPORT_BYTES])
{
    uint8_t buf[520];
    size_t  n;

    memset(buf, 0xEE, sizeof(buf));
    n = App_HostLinkExt_Read(REPORT, buf, sizeof(buf));
    CHECK(n == REPORT_BYTES, "the report is %u bytes", (unsigned)n);
    CHECK(buf[REPORT_BYTES] == 0xEE, "the report writes past its end");
    memcpy(got, buf, REPORT_BYTES);
}

static uint32_t report_age(void)
{
    uint8_t got[REPORT_BYTES];

    read_report(got);
    return got[8] | (uint32_t)got[9] << 8 | (uint32_t)got[10] << 16 | (uint32_t)got[11] << 24;
}

/* Every byte of the report. The age (bytes 8 to 11) is given in ms and may be 5
 * off: the filters' delay and the length of a block. */
static void expect(const char *what, const uint8_t want[REPORT_BYTES], uint32_t age_ms)
{
    uint8_t  got[REPORT_BYTES];
    uint32_t age = report_age();
    bool     same;

    read_report(got);
    same = memcmp(got, want, 8u) == 0 && memcmp(got + 12, want + 12, REPORT_BYTES - 12u) == 0;
    CHECK(same, "%s: wrong bytes", what);
    CHECK(age_ms == 0u ? age == 0u : age + 5u >= age_ms && age <= age_ms, "%s: age %u ms, not %u", what,
          (unsigned)age, (unsigned)age_ms);
    if (!same) {
        for (unsigned k = 0; k < REPORT_BYTES; k++) {
            printf("  %2u: %02x  want %02x%s\n", k, got[k], want[k],
                   got[k] != want[k] && (k < 8u || k > 11u) ? "  <--" : "");
        }
    }
}

static const uint8_t empty[REPORT_BYTES] = { 1 };

/* ---- known groups, PI 0x6201, programme type 10 ---- */

static const uint16_t name_groups[4][4] = { /* 0A: "RADIO 1 ", two characters each */
    { 0x6201, 0x0548, 0xE20D, 0x5241 },
    { 0x6201, 0x0549, 0xE20D, 0x4449 },
    { 0x6201, 0x054A, 0xE20D, 0x4F20 },
    { 0x6201, 0x054B, 0xE20D, 0x3120 },
};
static const uint16_t text_group[4] = { 0x6201, 0x2540, 0x4865, 0x6C6C }; /* 2A: radio text */
/* 4A: 29 February 2028, 23:59 UTC, local time 3.5 hours behind. Then the next
 * minute, which is 1 March. */
static const uint16_t clock_group[4]  = { 0x6201, 0x4141, 0xE30D, 0x7EE7 };
static const uint16_t minute_later[4] = { 0x6201, 0x4141, 0xE30E, 0x0027 };

static void add_name(unsigned times)
{
    for (unsigned k = 0; k < 4u * times; k++) {
        add_group(name_groups[k % 4u], NULL);
    }
}

/* ms from the end of the last group to the end of the last block played. */
static uint32_t since_group(unsigned tail_bits)
{
    double end = (double)(air.bits - tail_bits) / BIT_RATE;

    return (uint32_t)((double)air.sample / FS * 1000.0 - end * 1000.0);
}

static void test_clock_station(void)
{
    static const uint8_t first[REPORT_BYTES] = {
        1, 0x03, 0x01, 0x62, 10, 0, 0, 0, 0, 0, 0, 0,
        0xEC, 0x07, 2, 29, 23, 59, 0xF9, 1, 'R', 'A', 'D', 'I', 'O', ' ', '1', ' '
    };
    static const uint8_t second[REPORT_BYTES] = {
        1, 0x03, 0x01, 0x62, 11, 0, 0, 0, 0, 0, 0, 0,
        0xEC, 0x07, 3, 1, 0, 0, 0xF9, 2, 'R', 'A', 'D', 'I', 'O', ' ', '1', ' '
    };
    uint8_t part[16];
    size_t  n;

    tune();
    expect("just tuned", empty, 0u);
    add_name(1u);
    add_group(text_group, NULL);
    add_name(1u);
    add_group(clock_group, NULL);
    add_tail();
    play();
    expect("clock time", first, since_group(8u));
    now_ms += 41000u;
    expect("41 s later", first, since_group(8u) + 41000u);

    add_group(minute_later, NULL);
    add_tail();
    play();
    expect("the next minute", second, since_group(8u));

    /* A host may read a part, and nothing answers outside the report. */
    n = App_HostLinkExt_Read(REPORT + 20u, part, sizeof(part));
    CHECK(n == 8u && memcmp(part, "RADIO 1 ", 8u) == 0, "name alone: %u bytes", (unsigned)n);
    n = App_HostLinkExt_Read(REPORT, part, 2u);
    CHECK(n == 2u && part[0] == 1u && part[1] == 0x03u, "first two bytes: %u", (unsigned)n);
    CHECK(App_HostLinkExt_Read(REPORT + REPORT_BYTES, part, sizeof(part)) == 0u, "read past the report");
    CHECK(App_HostLinkExt_Read(REPORT - 1u, part, sizeof(part)) == 0u, "read before the report");
}

static void test_no_clock_station(void)
{
    static const uint16_t not_set[][4] = { /* 4A without a usable time */
        { 0x6201, 0x4140, 0x0000, 0x0000 }, /* all zero: the station has none */
        { 0x6201, 0x4141, 0xDCE1, 0x7EC0 }, /* 2025-12-31, before this firmware */
        { 0x6201, 0x4142, 0xB00A, 0x0000 }, /* 2100-01-01 */
        { 0x6201, 0x4141, 0xE30D, 0x8EE7 }, /* hour 24 */
        { 0x6201, 0x4141, 0xE30D, 0x7F27 }, /* minute 60 */
        { 0x6201, 0x4141, 0xE30D, 0x7EFF }, /* 15.5 hours behind */
    };
    static const uint16_t open_data[4] = { 0x6201, 0x4941, 0xE30D, 0x7EE7 }; /* 4B is no clock time */
    uint8_t want[REPORT_BYTES] = {
        1, 0x02, 0x01, 0x62, 12, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 'R', 'A', 'D', 'I', 'O', ' ', '1', ' '
    };

    tune();
    add_name(2u);
    for (unsigned k = 0; k < 4u; k++) {
        add_group(text_group, NULL);
    }
    add_tail();
    play();
    expect("no clock time", want, 0u);

    for (unsigned k = 0; k < sizeof(not_set) / sizeof(not_set[0]); k++) {
        add_group(not_set[k], NULL);
    }
    add_group(open_data, NULL);
    add_tail();
    play();
    want[4] += 7u;
    expect("clock times that are none", want, 0u);
}

static void test_noise(void)
{
    static float i[BLOCK], q[BLOCK];

    tune();
    for (unsigned b = 0; b < 3u * 750u; b++) {
        for (unsigned n = 0; n < BLOCK; n++) {
            i[n] = (float)(0.07 * noise());
            q[n] = (float)(0.07 * noise());
        }
        receive(i, q);
    }
    expect("3 s of noise", empty, 0u);
}

/* So much noise that a detector that knows the bit timing exactly would lose about
 * 3 of the 60 groups too. */
static void test_weak_station(void)
{
    uint8_t got[REPORT_BYTES];

    tune();
    air.noise = 0.0080;
    for (unsigned k = 0; k < 60u; k++) {
        add_group(text_group, NULL);
    }
    add_tail();
    play();
    read_report(got);
    CHECK(got[4] >= 50u && got[4] <= 60u, "weak station: %u groups of 60", got[4]);
}

/* One bit wrong anywhere, and the group is not used. */
static void test_damage(void)
{
    static const uint8_t want[REPORT_BYTES] = { 1, 0, 0x01, 0x62, 1 };

    tune();
    add_group(text_group, NULL);
    for (unsigned k = 0; k < 4u; k++) {
        uint32_t damage[4] = { 0 };

        damage[k] = 1u << (3u + 6u * k);
        add_group(clock_group, damage);
    }
    add_tail();
    play();
    expect("damaged clock times", want, 0u);
}

static void test_dates(void)
{
    static const struct { uint32_t mjd; unsigned year, month, day; } date[] = {
        { 61041, 2026, 1, 1 }, { 61405, 2026, 12, 31 }, { 61406, 2027, 1, 1 }, { 61464, 2027, 2, 28 },
        { 61465, 2027, 3, 1 }, { 61829, 2028, 2, 28 },  { 74739, 2063, 7, 4 }, { 86667, 2096, 2, 29 },
        { 88068, 2099, 12, 31 },
    };

    tune();
    for (unsigned k = 0; k < sizeof(date) / sizeof(date[0]); k++) {
        unsigned hour = 23u - 2u * k, minute = 59u - 7u * k, offset = k;
        uint16_t w[4] = { 0x6201, (uint16_t)(0x4140u | date[k].mjd >> 15),
                          (uint16_t)((date[k].mjd & 0x7FFFu) << 1 | hour >> 4),
                          (uint16_t)((hour & 15u) << 12 | minute << 6 | offset) };
        uint8_t  got[REPORT_BYTES];

        add_group(w, NULL);
        add_tail();
        play();
        read_report(got);
        CHECK(got[1] == 1u && (got[12] | got[13] << 8) == (int)date[k].year && got[14] == date[k].month &&
                  got[15] == date[k].day && got[16] == hour && got[17] == minute && got[18] == offset &&
                  got[19] == k + 1u,
              "day %u: %u-%02u-%02u %02u:%02u +%u, number %u", (unsigned)date[k].mjd,
              (unsigned)(got[12] | got[13] << 8), got[14], got[15], got[16], got[17], got[18], got[19]);
    }
}

/* A name that scrolls is reported only as the station showed it, never mixed. */
static void test_scrolling_name(void)
{
    static const char *const show[] = { "NEWS AT ", "TEN  NOW", "NOW  TEN" };
    char     last[8] = { 0 };
    unsigned seen = 0u;

    tune();
    for (unsigned s = 0; s < 3u; s++) {
        for (unsigned k = 0; k < (s == 1u ? 6u : 12u); k++) { /* the second one goes too soon */
            const char *c = &show[s][2u * (k % 4u)];
            uint16_t    w[4] = { 0x6201, (uint16_t)(0x0548u | (k % 4u)), 0xE20D, (uint16_t)(c[0] << 8 | c[1]) };
            uint8_t     got[REPORT_BYTES];

            add_group(w, NULL);
            play();
            read_report(got);
            if (memcmp(last, got + 20, 8u) != 0) {
                memcpy(last, got + 20, 8u);
                CHECK(memcmp(last, show[2u * seen], 8u) == 0, "name %u on the way: '%.8s'", seen, last);
                seen++;
            }
        }
    }
    add_tail();
    play();
    CHECK(seen == 2u, "%u names, not 2", seen);
}

static void test_retune(void)
{
    static const uint8_t after[REPORT_BYTES] = { 1, 0, 0x01, 0x62, 1 };
    static const uint8_t other[REPORT_BYTES] = { 1, 0, 0x34, 0x12, 1 };
    static const uint16_t other_station[4] = { 0x1234, 0x2540, 0x4865, 0x6C6C };
    uint8_t got[REPORT_BYTES];

    tune();
    add_name(2u);
    add_group(clock_group, NULL);
    add_tail();
    play();
    read_report(got);
    CHECK(got[1] == 0x03u, "before the retune: flags %u", got[1]);

    /* A group that began on the old station ends on the new one: not used. */
    add_group(clock_group, NULL);
    air.bits -= 52u;
    play();
    Sdr_RDS_Clear();
    expect("retuned", empty, 0u);
    air.bits += 52u;
    add_group(text_group, NULL);
    add_tail();
    play();
    expect("first group after the retune", after, 0u);

    /* Another station on the same frequency takes the place of the first. */
    add_name(2u);
    add_group(clock_group, NULL);
    add_group(other_station, NULL);
    add_tail();
    play();
    expect("another station", other, 0u);
}

static void test_age_limit(void)
{
    uint8_t  got[REPORT_BYTES];
    uint32_t day = 24u * 60u * 60u * 1000u;

    tune();
    add_group(clock_group, NULL);
    add_tail();
    play();
    now_ms += day - 1000u;
    CHECK(report_age() >= day - 1000u, "age after a day: %u ms", (unsigned)report_age());
    now_ms += 2000u;
    {
        static float i[BLOCK], q[BLOCK];

        receive(i, q);
    }
    read_report(got);
    got[4] = 0u; /* the group itself still counts */
    got[2] = got[3] = 0u;
    CHECK(memcmp(got, empty, sizeof(empty)) == 0, "a time more than a day old is still given");
}

/* Only in wide FM with the FPGA at 192 kHz, and the sound is the same. */
static void test_where_it_runs(void)
{
    static const struct { const char *name; SdrModulation mode; uint8_t fftdec; bool runs; } rx[] = {
        { "wide FM, decimation 1", SDR_MOD_WFM, 1u, true },
        { "wide FM, decimation 0", SDR_MOD_WFM, 0u, false },
        { "NFM, decimation 1", SDR_MOD_NFM, 1u, false },
    };
    static float sound[3][750][DRV_CODEC_BLOCK_FRAMES];
    static const AppEventRxTxEvent tx = { APP_RADIO_MODE_TX }, back = { APP_RADIO_MODE_RX };

    for (unsigned k = 0; k < 3u; k++) {
        uint8_t  got[REPORT_BYTES];
        unsigned blocks = 0u;

        tune();
        rng = 1u;
        set_rx(rx[k].mode, rx[k].fftdec);
        for (unsigned f = 0; f < rxtx_fns; f++) { /* the audio filters start afresh */
            rxtx_fn[f](&tx, NULL);
            rxtx_fn[f](&back, NULL);
        }
        add_name(2u);
        add_group(clock_group, NULL);
        add_tail();
        while ((double)(air.sample + BLOCK) * BIT_RATE / FS < (double)air.bits - 2.0) {
            station_block();
            memcpy(sound[k][blocks++], audio, sizeof(audio));
        }
        read_report(got);
        if (rx[k].runs) {
            CHECK(got[1] == 0x03u && got[4] == 9u, "%s: flags %u, %u groups", rx[k].name, got[1], got[4]);
        } else {
            CHECK(memcmp(got, empty, sizeof(empty)) == 0, "%s: the decoder runs", rx[k].name);
        }
    }
    CHECK(sound[0][500][7] != 0.0f, "no sound");
    CHECK(memcmp(sound[0], sound[1], sizeof(sound[0])) == 0, "the decoder changes the sound");

    /* Leaving wide FM empties the report. */
    tune();
    add_name(2u);
    add_tail();
    play();
    set_rx(SDR_MOD_USB, 1u);
    expect("after wide FM", empty, 0u);
}

int main(void)
{
    Sdr_WFM_Init();
    test_clock_station();
    test_no_clock_station();
    test_noise();
    test_weak_station();
    test_damage();
    test_dates();
    test_scrolling_name();
    test_retune();
    test_age_limit();
    test_where_it_runs();
    CHECK(!torn, "the report changed while the host link could have read it");
    if (failures == 0) {
        printf("test_rds: all pass\n");
    }
    return failures != 0;
}
