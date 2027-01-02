/* Host test for App/SDR/sdr_limiter.c: delay length, peak limiting, attack
 * completion inside the look-ahead, hold and release timing, reset, event
 * resets, and the peak-hold dB readout. Built against the real source; only
 * the IRQ guard, logging and event subscriptions are stand-ins. */
#include <math.h>
#include <stdio.h>

#include "app_event.h"
#include "bsp_log.h"
#include "sdr_limiter.h"

#define TEST_FS 48000u

static AppEventRxTxFn s_rxtx_cb;
static void           *s_rxtx_user;
static AppEventTxCfgFn s_txcfg_cb;
static void           *s_txcfg_user;

int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user)
{
    s_rxtx_cb = cb;
    s_rxtx_user = user;
    return 0;
}

int App_Event_SubscribeTxCfg(AppEventTxCfgFn cb, void *user)
{
    s_txcfg_cb = cb;
    s_txcfg_user = user;
    return 0;
}

int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{
    (void)level;
    (void)tag;
    (void)fmt;
    return 0;
}

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void process_block(const float *in, float *out, uint32_t n)
{
    for (uint32_t k = 0u; k < n; k++) {
        out[k] = in[k];
    }
    Sdr_Limiter_Process(out, n);
}

static void test_delay_and_passthrough(void)
{
    float in[400];
    float out[400];

    for (uint32_t k = 0u; k < 400u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 0.5f;

    Sdr_Limiter_Init();
    process_block(in, out, 400u);
    CHECK(out[0] == 0.0f && out[127] == 0.0f,
          "passthrough: impulse appeared before the delay line");
    CHECK(fabsf(out[128] - 0.5f) < 1.0e-6f,
          "passthrough: delayed impulse %.6f, expected 0.5", (double)out[128]);
    for (uint32_t k = 129u; k < 400u; k++) {
        CHECK(out[k] == 0.0f, "passthrough: unexpected output %u", (unsigned)k);
        if (out[k] != 0.0f) {
            break;
        }
    }
}

static void test_peak_limit(void)
{
    float in[400];
    float out[400];
    float max_out = 0.0f;
    float db;

    for (uint32_t k = 0u; k < 400u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 2.0f;

    Sdr_Limiter_Init();
    process_block(in, out, 400u);
    for (uint32_t k = 0u; k < 400u; k++) {
        if (fabsf(out[k]) > max_out) {
            max_out = fabsf(out[k]);
        }
    }
    CHECK(max_out <= 1.0001f, "peak: output peak %.4f exceeds threshold", (double)max_out);
    CHECK(fabsf(out[128] - 1.0f) < 1.0e-4f,
          "peak: delayed impulse %.5f, expected 1.0", (double)out[128]);

    db = Sdr_Limiter_GetPeakHoldDb();
    CHECK(fabsf(db - 6.0206f) < 0.01f, "peak hold: %.3f dB, expected 6.021", (double)db);
    db = Sdr_Limiter_GetPeakHoldDb();
    CHECK(db <= -119.0f, "peak hold: second read %.3f dB not cleared", (double)db);
}

static void test_hold_and_release(void)
{
    enum { N = 7600 };
    float in[N];
    float out[N];
    const uint32_t probe_hold = 2271u;
    const uint32_t probe_mid = 4671u;
    const uint32_t probe_end = 7071u;
    float p_hold;
    float p_mid;
    float p_end;

    for (uint32_t k = 0u; k < N; k++) {
        in[k] = 0.0f;
    }
    in[0] = 2.0f;
    in[probe_hold] = 1.0f;
    in[probe_mid] = 1.0f;
    in[probe_end] = 1.0f;

    Sdr_Limiter_Init();
    process_block(in, out, N);

    p_hold = out[probe_hold + 128u];
    p_mid = out[probe_mid + 128u];
    p_end = out[probe_end + 128u];
    CHECK(fabsf(p_hold - 0.5f) < 0.005f,
          "hold: gain %.4f at end of hold, expected 0.5", (double)p_hold);
    CHECK(fabsf(p_mid - 0.75f) < 0.015f,
          "release: gain %.4f after 50 ms of release, expected 0.75", (double)p_mid);
    CHECK(fabsf(p_end - 1.0f) < 0.015f,
          "release: gain %.4f after 100 ms, expected 1.0", (double)p_end);
}

static void test_reset(void)
{
    float in[300];
    float out[300];

    for (uint32_t k = 0u; k < 300u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 2.0f;

    Sdr_Limiter_Init();
    process_block(in, out, 1u);
    Sdr_Limiter_Reset();

    for (uint32_t k = 0u; k < 300u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 0.5f;
    process_block(in, out, 300u);
    CHECK(fabsf(out[128] - 0.5f) < 1.0e-6f,
          "reset: delayed impulse %.6f, expected 0.5", (double)out[128]);
    for (uint32_t k = 0u; k < 128u; k++) {
        CHECK(out[k] == 0.0f, "reset: stale delay output at %u", (unsigned)k);
        if (out[k] != 0.0f) {
            break;
        }
    }
}

static void test_event_reset(void)
{
    float in[200];
    float out[200];
    AppEventRxTxEvent evt;
    SdrTxCfg cfg;

    for (uint32_t k = 0u; k < 200u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 2.0f;

    Sdr_Limiter_Init();
    evt.mode = APP_RADIO_MODE_TX;
    s_rxtx_cb(&evt, s_rxtx_user);
    process_block(in, out, 1u);

    evt.mode = APP_RADIO_MODE_RX;
    s_rxtx_cb(&evt, s_rxtx_user);
    for (uint32_t k = 0u; k < 200u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 0.5f;
    process_block(in, out, 200u);
    CHECK(fabsf(out[128] - 0.5f) < 1.0e-6f,
          "event RX: delayed impulse %.6f, expected 0.5", (double)out[128]);

    cfg.tx_mode = SDR_MOD_USB;
    s_txcfg_cb(&cfg, s_txcfg_user);
    for (uint32_t k = 0u; k < 200u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 2.0f;
    process_block(in, out, 1u);
    cfg.tx_mode = SDR_MOD_AM;
    s_txcfg_cb(&cfg, s_txcfg_user);
    for (uint32_t k = 0u; k < 200u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 0.5f;
    process_block(in, out, 200u);
    CHECK(fabsf(out[128] - 0.5f) < 1.0e-6f,
          "event TX cfg: delayed impulse %.6f, expected 0.5", (double)out[128]);
}

static void test_plus12_corners(void)
{
    float in[400];
    float out[400];
    float max_out = 0.0f;
    float db;

    for (uint32_t k = 0u; k < 400u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 4.0f;

    Sdr_Limiter_Init();
    process_block(in, out, 400u);
    for (uint32_t k = 0u; k < 400u; k++) {
        if (fabsf(out[k]) > max_out) {
            max_out = fabsf(out[k]);
        }
    }
    CHECK(max_out <= 1.0001f,
          "+12 impulse: output peak %.4f exceeds threshold", (double)max_out);
    CHECK(fabsf(out[128] - 1.0f) < 1.0e-4f,
          "+12 impulse: delayed peak %.5f, expected 1.0", (double)out[128]);
    db = Sdr_Limiter_GetPeakHoldDb();
    CHECK(fabsf(db - 12.0412f) < 0.01f,
          "+12 peak hold: %.3f dB, expected 12.041", (double)db);

    for (uint32_t k = 0u; k < 400u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 2.0f;
    in[95] = 4.0f;

    Sdr_Limiter_Init();
    process_block(in, out, 400u);
    max_out = 0.0f;
    for (uint32_t k = 0u; k < 400u; k++) {
        if (fabsf(out[k]) > max_out) {
            max_out = fabsf(out[k]);
        }
    }
    CHECK(max_out <= 1.0001f,
          "+12 late peak: output peak %.4f exceeds threshold", (double)max_out);
}

static void test_plus12_sustained(void)
{
    enum { N = 4800, BLOCK = 64 };
    static float in[N];
    static float out[N];
    float max_out = 0.0f;

    for (uint32_t k = 0u; k < N; k++) {
        float t = (float)k / (float)TEST_FS;

        in[k] = 2.0f * (cosf((float)(2.0 * M_PI) * 700.0f * t) +
                        cosf((float)(2.0 * M_PI) * 1900.0f * t));
    }

    Sdr_Limiter_Init();
    for (uint32_t pos = 0u; pos < N; pos += BLOCK) {
        for (uint32_t k = 0u; k < BLOCK; k++) {
            out[pos + k] = in[pos + k];
        }
        Sdr_Limiter_Process(&out[pos], BLOCK);
    }
    for (uint32_t k = 0u; k < N; k++) {
        if (fabsf(out[k]) > max_out) {
            max_out = fabsf(out[k]);
        }
    }
    CHECK(max_out <= 1.0001f,
          "+12 sustained two-tone: output peak %.4f exceeds threshold",
          (double)max_out);
}

static void test_peak_hold_db(void)
{
    float in[200];
    float out[200];
    float db;

    for (uint32_t k = 0u; k < 200u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 0.25f;
    in[10] = 0.5f;

    Sdr_Limiter_Init();
    process_block(in, out, 200u);
    db = Sdr_Limiter_GetPeakHoldDb();
    CHECK(fabsf(db + 6.0206f) < 0.01f, "peak hold: %.3f dB, expected -6.021", (double)db);
    CHECK(Sdr_Limiter_GetPeakHoldDb() <= -119.0f,
          "peak hold: empty read did not return the floor");

    for (uint32_t k = 0u; k < 200u; k++) {
        in[k] = 0.0f;
    }
    in[0] = 0.1f;
    process_block(in, out, 200u);
    db = Sdr_Limiter_GetPeakHoldDb();
    CHECK(fabsf(db + 20.0f) < 0.02f, "peak hold: %.3f dB, expected -20", (double)db);
}

int main(void)
{
    test_delay_and_passthrough();
    test_peak_limit();
    test_hold_and_release();
    test_reset();
    test_event_reset();
    test_plus12_corners();
    test_plus12_sustained();
    test_peak_hold_db();
    if (failures == 0) {
        printf("test_limiter: all pass\n");
    }
    return failures != 0;
}