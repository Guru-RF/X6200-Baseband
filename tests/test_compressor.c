/* Host test for App/SDR/sdr_compressor.c: the RMS detector must come back to
 * silence after a long loud passage, as float round-off must not stay in the
 * running sum of squares. Built against the real source; only the IRQ guards,
 * the log and the event subscription are stand-ins. */
#include <math.h>
#include <stdio.h>
#include "app_event.h"
#include "bsp_log.h"
#include "sdr_compressor.h"

int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user) { (void)cb; (void)user; return 0; }
int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{ (void)level; (void)tag; (void)fmt; return 0; }

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* Loud, level-modulated noise for `secs`, then digital silence; returns the
 * detector level the compressor reports in the silence. */
static float silence_after(double secs, float low_noise)
{
    float buf[48];
    unsigned seed = 1u;
    long blocks = (long)(secs * 48000.0 / 48.0);

    Sdr_Compressor_Init();
    Sdr_Compressor_Enable(true);
    for (long b = 0; b < blocks; b++) {
        for (int k = 0; k < 48; k++) {
            seed = seed * 1664525u + 1013904223u;
            float u = (float)(seed >> 8) * (1.0f / 16777216.0f) - 0.5f;
            buf[k] = u * 1.2f * (1.0f + 0.9f * sinf((float)b * 0.01f));
        }
        Sdr_Compressor_Process(buf, 48);
    }
    for (int b = 0; b < 200; b++) {
        for (int k = 0; k < 48; k++) {
            buf[k] = (k & 1) ? low_noise : -low_noise;
        }
        Sdr_Compressor_Process(buf, 48);
    }
    SdrCompressorStats st;
    Sdr_Compressor_GetStats(&st);
    return st.rms_in_db;
}

int main(void)
{
    const double secs[] = { 1.0, 30.0, 120.0 };
    for (unsigned i = 0; i < sizeof(secs) / sizeof(secs[0]); i++) {
        float db = silence_after(secs[i], 0.0f);
        CHECK(db < -150.0f, "%.0f s loud, then silence: detector reads %.1f dB", secs[i], (double)db);
        /* A quiet signal at -80 dB must read as -80 dB, not as the leftover. */
        db = silence_after(secs[i], 1.0e-4f);
        CHECK(fabsf(db + 80.0f) < 0.5f, "%.0f s loud, then -80 dB: detector reads %.1f dB", secs[i], (double)db);
    }
    if (failures == 0) {
        printf("test_compressor: all pass\n");
    }
    return failures != 0;
}
