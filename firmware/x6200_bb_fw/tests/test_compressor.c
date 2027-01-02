/* Host test for App/SDR/sdr_compressor.c: the RMS detector must come back to
 * silence after a long loud passage, the noise tracker must follow a stationary
 * noise floor, and the static curve must cross unity at the reported threshold
 * and follow the selected compression ratio. Digital silence must not raise the
 * gain of what follows it, and a steady tone must not fade. Built against the
 * real source; only the IRQ guards, the log and the event subscription are
 * stand-ins. */
#include <math.h>
#include <stdio.h>
#include "app_event.h"
#include "bsp_log.h"
#include "sdr_compressor.h"

#define TEST_FS    48000u
#define TEST_BLOCK 64u

static AppEventRxTxFn rx_tx_cb;
int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user) { rx_tx_cb = cb; (void)user; return 0; }
int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{ (void)level; (void)tag; (void)fmt; return 0; }

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void fill_dc(float *buf, float value)
{
    for (uint32_t k = 0u; k < TEST_BLOCK; k++) {
        buf[k] = value;
    }
}

static void fill_noise(float *buf, unsigned *seed, float amplitude)
{
    for (uint32_t k = 0u; k < TEST_BLOCK; k++) {
        *seed = *seed * 1664525u + 1013904223u;
        float u = (float)(*seed >> 8) * (1.0f / 16777216.0f) - 0.5f;
        buf[k] = u * amplitude;
    }
}

/* Loud, level-modulated noise for `secs`, then silence or a -80 dB DC level;
 * returns the low-band detector level reported afterwards. */
static float silence_after(double secs, bool quiet_dc)
{
    float buf[TEST_BLOCK];
    unsigned seed = 1u;
    long blocks = (long)(secs * (double)TEST_FS / (double)TEST_BLOCK);

    Sdr_Compressor_Init();
    Sdr_Compressor_Enable(true);
    for (long b = 0; b < blocks; b++) {
        for (uint32_t k = 0u; k < TEST_BLOCK; k++) {
            seed = seed * 1664525u + 1013904223u;
            float u = (float)(seed >> 8) * (1.0f / 16777216.0f) - 0.5f;
            buf[k] = u * 1.2f * (1.0f + 0.9f * sinf((float)b * 0.01f));
        }
        Sdr_Compressor_Process(buf, TEST_BLOCK);
    }
    for (int b = 0; b < 200; b++) {
        fill_dc(buf, quiet_dc ? 1.0e-4f : 0.0f);
        Sdr_Compressor_Process(buf, TEST_BLOCK);
    }
    SdrCompressorStats st;
    Sdr_Compressor_GetStats(&st);
    return st.rms_in_db;
}

static void test_roundoff(void)
{
    const double secs[] = { 1.0, 30.0, 120.0 };
    for (unsigned i = 0; i < sizeof(secs) / sizeof(secs[0]); i++) {
        float db = silence_after(secs[i], false);
        CHECK(db < -150.0f, "%.0f s loud, then silence: detector reads %.1f dB", secs[i], (double)db);
        /* A quiet signal at -80 dB must read as -80 dB, not as the leftover. */
        db = silence_after(secs[i], true);
        CHECK(fabsf(db + 80.0f) < 0.5f, "%.0f s loud, then -80 dB: detector reads %.1f dB", secs[i], (double)db);
    }
}

static void test_disabled_passthrough(void)
{
    float buf[TEST_BLOCK];
    float expect[TEST_BLOCK];

    Sdr_Compressor_Init();
    Sdr_Compressor_Enable(false);
    for (uint32_t k = 0u; k < TEST_BLOCK; k++) {
        buf[k]    = 0.25f * sinf((float)k);
        expect[k] = buf[k];
    }
    Sdr_Compressor_Process(buf, TEST_BLOCK);
    for (uint32_t k = 0u; k < TEST_BLOCK; k++) {
        CHECK(buf[k] == expect[k], "disabled compressor changed sample %u", (unsigned)k);
    }
}

static void test_threshold_tracking(void)
{
    float buf[TEST_BLOCK];
    unsigned seed = 7u;
    const unsigned settle = 3000u;
    const unsigned tail = 300u;
    double db_sum = 0.0;
    SdrCompressorStats st;

    Sdr_Compressor_Init();
    Sdr_Compressor_Enable(true);
    for (unsigned b = 0u; b < settle + tail; b++) {
        fill_noise(buf, &seed, 0.0034641f);
        Sdr_Compressor_Process(buf, TEST_BLOCK);
        if (b >= settle) {
            Sdr_Compressor_GetStats(&st);
            db_sum += (double)st.rms_in_db;
        }
    }
    Sdr_Compressor_GetStats(&st);
    float avg_db = (float)(db_sum / (double)tail);
    CHECK(st.threshold < -50.0f, "noise tracker: threshold %.2f dB did not fall", (double)st.threshold);
    CHECK(fabsf(st.threshold - (avg_db + 18.0f)) < 2.5f,
          "noise tracker: threshold %.2f dB vs low-band rms %.2f dB + 18",
          (double)st.threshold, (double)avg_db);
}

static void test_unity_crossing(void)
{
    float buf[TEST_BLOCK];
    SdrCompressorStats st;
    float thr;

    Sdr_Compressor_Init();
    Sdr_Compressor_Enable(true);
    Sdr_Compressor_GetStats(&st);
    thr = st.threshold;
    for (unsigned b = 0u; b < 750u; b++) {
        fill_dc(buf, powf(10.0f, thr / 20.0f));
        Sdr_Compressor_Process(buf, TEST_BLOCK);
    }
    Sdr_Compressor_GetStats(&st);
    CHECK(fabsf(st.rms_in_db - thr) < 0.3f,
          "unity crossing: low-band input %.2f dB, expected %.2f",
          (double)st.rms_in_db, (double)thr);
    CHECK(fabsf(st.applied_db) < 1.5f,
          "unity crossing: applied %.2f dB at the reported threshold, expected 0",
          (double)st.applied_db);
}

static SdrCompressorStats run_dc_level(float level_db, bool set_ratio,
                                       uint8_t ratio)
{
    float buf[TEST_BLOCK];
    float value = powf(10.0f, level_db / 20.0f);
    SdrCompressorStats st;

    Sdr_Compressor_Init();
    if (set_ratio) {
        Sdr_Compressor_SetRatio(ratio);
    }
    Sdr_Compressor_Enable(true);
    for (unsigned b = 0u; b < 240u; b++) {
        fill_dc(buf, value);
        Sdr_Compressor_Process(buf, TEST_BLOCK);
    }
    Sdr_Compressor_GetStats(&st);
    return st;
}

static void test_compression_ratio(void)
{
    SdrCompressorStats a = run_dc_level(-20.0f, false, 0u);
    SdrCompressorStats b = run_dc_level(-10.0f, false, 0u);
    float diff = a.applied_db - b.applied_db;

    CHECK(fabsf(diff - 7.5f) < 0.8f,
          "ratio 4: applied step %.2f dB, expected 7.50", (double)diff);

    a = run_dc_level(-20.0f, true, 2u);
    b = run_dc_level(-10.0f, true, 2u);
    diff = a.applied_db - b.applied_db;
    CHECK(fabsf(diff - 5.0f) < 0.8f,
          "ratio 2: applied step %.2f dB, expected 5.00", (double)diff);
}

typedef enum { ZEROS, INT16_LSB, HISS, TONE } TestSignal;

static unsigned play_seed;
static unsigned long play_n;

static void start(void)
{
    play_seed = 7u;
    play_n    = 0u;
    Sdr_Compressor_Init();
    Sdr_Compressor_Enable(true);
}

/* End the transmission and key the next one. */
static void rekey(void)
{
    AppEventRxTxEvent evt = { .mode = APP_RADIO_MODE_RX };

    rx_tx_cb(&evt, NULL);
    evt.mode = APP_RADIO_MODE_TX;
    rx_tx_cb(&evt, NULL);
}

/* Plays `secs` of a signal and returns the RMS level of the output in dB; its
 * peak goes to `peak` unless that is NULL. `level_db` is the RMS level of HISS
 * and the peak level of TONE. INT16_LSB is a TXIN stream that carries nothing
 * but -1, 0 and +1. */
static float play(TestSignal sig, float level_db, double hz, double secs,
                  float *peak)
{
    float  buf[TEST_BLOCK];
    float  amp    = powf(10.0f, level_db / 20.0f);
    long   blocks = (long)(secs * (double)TEST_FS / (double)TEST_BLOCK);
    double sum    = 0.0;
    float  top    = 0.0f;

    for (long b = 0; b < blocks; b++) {
        fill_noise(buf, &play_seed, sig == HISS ? sqrtf(12.0f) * amp : 3.0f);
        for (uint32_t k = 0u; k < TEST_BLOCK; k++, play_n++) {
            if (sig == ZEROS) {
                buf[k] = 0.0f;
            } else if (sig == INT16_LSB) {
                buf[k] = roundf(buf[k]) / 32768.0f;
            } else if (sig == TONE) {
                buf[k] = amp * (float)sin(2.0 * M_PI * hz * (double)play_n /
                                          (double)TEST_FS);
            }
        }
        Sdr_Compressor_Process(buf, TEST_BLOCK);
        for (uint32_t k = 0u; k < TEST_BLOCK; k++) {
            sum += (double)buf[k] * (double)buf[k];
            top  = fmaxf(top, fabsf(buf[k]));
        }
    }
    if (peak != NULL) {
        *peak = top;
    }
    return 10.0f * log10f((float)(sum / ((double)blocks * TEST_BLOCK)) + 1.0e-30f);
}

/* TXIN carries digital silence when the host pauses or the stream runs short.
 * 10 s of it must not turn up what follows, in the same transmission or in the
 * next one: neither a quiet hiss, nor a loud start at key-down, which the TX
 * monitor would play at full scale. */
static void test_silence_keeps_gain(void)
{
    static const struct { TestSignal sig; const char *name; } gap[] = {
        { ZEROS, "zeros" }, { INT16_LSB, "+-1 LSB" },
    };
    float ref, ref_peak, db, peak;

    start();
    play(HISS, -60.0f, 0.0, 1.0, NULL);
    ref = play(HISS, -60.0f, 0.0, 1.0, NULL);
    start();
    play(TONE, -3.0f, 1000.0, 0.1, &ref_peak);

    for (unsigned g = 0u; g < sizeof(gap) / sizeof(gap[0]); g++) {
        for (unsigned next = 0u; next <= 1u; next++) {
            start();
            play(gap[g].sig, 0.0f, 0.0, 10.0, NULL);
            if (next != 0u) {
                rekey();
            }
            play(HISS, -60.0f, 0.0, 1.0, NULL);
            db = play(HISS, -60.0f, 0.0, 1.0, NULL);
            CHECK(db < ref + 3.0f, "10 s of %s: hiss %s is %.1f dB louder",
                  gap[g].name, next != 0u ? "in the next transmission" : "after it",
                  (double)(db - ref));
        }
        start();
        play(gap[g].sig, 0.0f, 0.0, 10.0, NULL);
        rekey();
        play(TONE, -3.0f, 1000.0, 0.1, &peak);
        CHECK(peak < 1.5f * ref_peak,
              "10 s of %s: next key-down peaks at %.1f x full scale, %.1f without",
              gap[g].name, (double)peak, (double)ref_peak);
    }
}

/* A steady tone reads as noise. The threshold must not climb past it, in one
 * long transmission or added up over FT8 slots. */
static void test_steady_tone_holds(void)
{
    static const double hz[] = { 750.0, 1000.0, 1500.0 };

    for (unsigned i = 0u; i < sizeof(hz) / sizeof(hz[0]); i++) {
        for (unsigned slots = 0u; slots <= 1u; slots++) {
            float first;
            float last = 0.0f;

            start();
            play(TONE, -20.0f, hz[i], 1.0, NULL);
            first = play(TONE, -20.0f, hz[i], 1.0, NULL);
            for (unsigned n = 0u; n < 5u; n++) {
                if (slots != 0u) {
                    rekey();
                }
                play(TONE, -20.0f, hz[i], 11.6, NULL);
                last = play(TONE, -20.0f, hz[i], 1.0, NULL);
            }
            CHECK(last > first - 6.0f, "-20 dBFS at %.0f Hz, %s: %.1f dB after a minute",
                  hz[i], slots != 0u ? "12.6 s slots" : "one key-down",
                  (double)(last - first));
        }
    }
}

/* Host speech often has digital silence in its pauses. The threshold climbs
 * while the voice is on, so the pauses must bring it back. */
static void test_silent_pauses(void)
{
    float first = 0.0f;
    float last  = 0.0f;

    start();
    for (unsigned n = 0u; n < 60u; n++) {
        last = play(TONE, -30.0f, 750.0, 0.3, NULL);
        play(ZEROS, 0.0f, 0.0, 0.2, NULL);
        if (n == 1u) {
            first = last;
        }
    }
    CHECK(fabsf(last - first) < 1.0f,
          "bursts with silent pauses: %+.1f dB after 30 s", (double)(last - first));
}

/* However quiet the background, the threshold stops 21 dB under its default,
 * at the floor that bounds the makeup gain. */
static void test_threshold_floor(void)
{
    SdrCompressorStats st;
    float th_default;

    start();
    Sdr_Compressor_GetStats(&st);
    th_default = st.threshold;
    play(HISS, -72.0f, 0.0, 10.0, NULL);
    Sdr_Compressor_GetStats(&st);
    CHECK(st.threshold > th_default - 21.5f,
          "-72 dBFS noise: threshold fell from %.1f to %.1f dB",
          (double)th_default, (double)st.threshold);
}

int main(void)
{
    test_roundoff();
    test_disabled_passthrough();
    test_threshold_tracking();
    test_unity_crossing();
    test_compression_ratio();
    test_silence_keeps_gain();
    test_steady_tone_holds();
    test_silent_pauses();
    test_threshold_floor();
    if (failures == 0) {
        printf("test_compressor: all pass\n");
    }
    return failures != 0;
}
