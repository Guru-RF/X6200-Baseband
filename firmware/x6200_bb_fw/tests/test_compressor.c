/* Host test for App/SDR/sdr_compressor.c: the RMS detector must come back to
 * silence after a long loud passage, the noise tracker must follow a stationary
 * noise floor, and the static curve must cross unity at the reported threshold
 * and follow the selected compression ratio. Built against the real source;
 * only the IRQ guards, the log and the event subscription are stand-ins. */
#include <math.h>
#include <stdio.h>
#include "app_event.h"
#include "bsp_log.h"
#include "sdr_compressor.h"

#define TEST_FS    48000u
#define TEST_BLOCK 64u

int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user) { (void)cb; (void)user; return 0; }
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

int main(void)
{
    test_roundoff();
    test_disabled_passthrough();
    test_threshold_tracking();
    test_unity_crossing();
    test_compression_ratio();
    if (failures == 0) {
        printf("test_compressor: all pass\n");
    }
    return failures != 0;
}
