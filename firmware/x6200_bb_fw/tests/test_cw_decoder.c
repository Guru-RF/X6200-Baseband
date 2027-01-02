#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app_event.h"
#include "app_scheduler.h"
#include "bsp_log.h"
#include "sdr_cw_decoder.h"

#define TEST_IN_RATE 12000u
#define TEST_BLOCK 16u
#define TEST_SAMPLES_MAX 1000000u

static AppSchedulerEventFn s_event_fn[APP_SCHED_EV_COUNT];
static volatile unsigned s_pending;

int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...) {
    (void)level;
    (void)tag;
    (void)fmt;
    return 0;
}

int App_Scheduler_AddEvent(AppSchedulerEventFn fn, AppSchedulerEvent ev) {
    s_event_fn[ev] = fn;
    return 0;
}

void App_Scheduler_Notify(AppSchedulerEvent ev) {
    s_pending |= 1u << (unsigned)ev;
}

int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user) {
    (void)cb;
    (void)user;
    return 0;
}

static int failures;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            printf("FAIL: " __VA_ARGS__);                                   \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

static void drain_events(void) {
    while (s_pending != 0u) {
        unsigned pending = s_pending;

        s_pending = 0u;
        for (unsigned ev = 0u; ev < (unsigned)APP_SCHED_EV_COUNT; ev++) {
            if ((pending & (1u << ev)) != 0u && s_event_fn[ev] != 0) {
                s_event_fn[ev]();
            }
        }
    }
}

static void feed_samples(const float *i, const float *q, size_t n) {
    for (size_t off = 0u; off + TEST_BLOCK <= n; off += TEST_BLOCK) {
        Sdr_IQ_Data iq = {
            .i = (float *)i + off,
            .q = (float *)q + off,
            .size = TEST_BLOCK,
        };

        Sdr_CwDecoder_FeedIq(&iq);
        drain_events();
    }
}

static unsigned s_seed = 1u;
static float    s_noise_amp = 0.02f;
static float noise_uniform(void) {
    s_seed = s_seed * 1664525u + 1013904223u;
    return (float)(s_seed >> 8) * (1.0f / 16777216.0f) - 0.5f;
}

static size_t append_tone(float *i, float *q, size_t pos, size_t cap,
                          float freq_hz, float amp, uint32_t samples,
                          bool keyed) {
    for (uint32_t n = 0u; n < samples && pos < cap; n++, pos++) {
        float env = 0.0f;

        if (keyed) {
            const uint32_t ramp = 60u;

            if (n < ramp) {
                env = 0.5f - 0.5f * cosf((float)M_PI * (float)n / (float)ramp);
            } else if (n + ramp >= samples) {
                env = 0.5f - 0.5f * cosf((float)M_PI * (float)(samples - 1u - n) /
                                         (float)ramp);
            } else {
                env = 1.0f;
            }
        }
        {
            float ph = 2.0f * (float)M_PI * freq_hz * (float)n /
                       (float)TEST_IN_RATE;

            i[pos] = amp * env * cosf(ph) + noise_uniform() * s_noise_amp;
            q[pos] = amp * env * sinf(ph) + noise_uniform() * s_noise_amp;
        }
    }
    return pos;
}

static size_t append_symbol(float *i, float *q, size_t pos, size_t cap,
                            float freq_hz, float amp, float dot_ms,
                            const char *morse) {
    const uint32_t dot = (uint32_t)(dot_ms * (float)TEST_IN_RATE / 1000.0f);
    const uint32_t gap = dot;

    for (const char *p = morse; *p != '\0'; p++) {
        uint32_t len = (*p == '-') ? 3u * dot : dot;

        pos = append_tone(i, q, pos, cap, freq_hz, amp, len, true);
        pos = append_tone(i, q, pos, cap, freq_hz, 0.0f, gap, false);
    }
    pos = append_tone(i, q, pos, cap, freq_hz, 0.0f, 2u * dot, false);
    return pos;
}

static void start_decoder(float threshold_db) {
    Sdr_CwDecoder_Init();
    Sdr_CwDecoder_SetEnabled(true);
    Sdr_CwDecoder_SetThresholdDb(threshold_db);
    Sdr_CwDecoder_SetMode(SDR_MOD_CW);
    drain_events();
}

static void get_text(char *dst, size_t cap) {
    Sdr_CwDecoder_ReadText(0u, (uint8_t *)dst, cap);
    dst[cap - 1u] = '\0';
}

static void run_test(float freq_hz, float wpm, float threshold_db) {
    static float sig_i[TEST_SAMPLES_MAX];
    static float sig_q[TEST_SAMPLES_MAX];
    const float amp = 0.4f;
    const float dot_ms = 1200.0f / wpm;
    size_t pos = 0u;
    const size_t cap = sizeof(sig_i) / sizeof(sig_i[0]);
    char text[64];

    s_seed = 1u;
    s_noise_amp = 0.02f;
    start_decoder(threshold_db);
    pos = append_tone(sig_i, sig_q, pos, cap, freq_hz, 0.0f,
                      TEST_IN_RATE / 2u, false);
    for (unsigned n = 0u; n < 20u; n++) {
        pos = append_symbol(sig_i, sig_q, pos, cap, freq_hz, amp, dot_ms, ".");
    }
    pos = append_symbol(sig_i, sig_q, pos, cap, freq_hz, amp, dot_ms, ".-");
    pos = append_symbol(sig_i, sig_q, pos, cap, freq_hz, amp, dot_ms, "-...");
    pos = append_symbol(sig_i, sig_q, pos, cap, freq_hz, amp, dot_ms, "-.-.");
    pos = append_tone(sig_i, sig_q, pos, cap, freq_hz, 0.0f,
                      3u * TEST_IN_RATE / 2u, false);

    feed_samples(sig_i, sig_q, pos);
    get_text(text, sizeof(text));
    CHECK(strstr(text, "ABC") != 0, "freq=%+.0f wpm=%.0f text='%s'",
          (double)freq_hz, (double)wpm, text);
    {
        float out_wpm = Sdr_CwDecoder_GetWpm();

        CHECK(fabsf(out_wpm - wpm) <= 5.0f,
              "wpm output %.1f for %.0f wpm", (double)out_wpm,
              (double)wpm);
    }
}

static void test_frequencies_and_speed(void) {
    run_test(0.0f, 20.0f, 8.0f);
    run_test(300.0f, 20.0f, 8.0f);
    run_test(-300.0f, 20.0f, 8.0f);
    run_test(0.0f, 10.0f, 8.0f);
    run_test(0.0f, 30.0f, 8.0f);
    run_test(0.0f, 50.0f, 8.0f);
}

static void test_rolling_buffer(void) {
    static float sig_i[TEST_SAMPLES_MAX];
    static float sig_q[TEST_SAMPLES_MAX];
    const float dot_ms = 1200.0f / 50.0f;
    const float amp = 0.4f;
    size_t pos = 0u;
    const size_t cap = sizeof(sig_i) / sizeof(sig_i[0]);
    char text[64];

    start_decoder(8.0f);
    pos = append_tone(sig_i, sig_q, pos, cap, 0.0f, 0.0f,
                      TEST_IN_RATE / 2u, false);
    for (unsigned n = 0u; n < 20u; n++) {
        pos = append_symbol(sig_i, sig_q, pos, cap, 0.0f, amp, dot_ms, ".");
    }
    pos = append_symbol(sig_i, sig_q, pos, cap, 0.0f, amp, dot_ms, "-");
    for (unsigned n = 0u; n < 64u; n++) {
        pos = append_symbol(sig_i, sig_q, pos, cap, 0.0f, amp, dot_ms, ".");
    }
    pos = append_tone(sig_i, sig_q, pos, cap, 0.0f, 0.0f,
                      3u * TEST_IN_RATE / 2u, false);
    feed_samples(sig_i, sig_q, pos);
    get_text(text, sizeof(text));
    CHECK(strlen(text) == SDR_CW_DECODER_TEXT_SIZE - 1u,
          "rolling buffer length %zu, want %u", strlen(text),
          (unsigned)(SDR_CW_DECODER_TEXT_SIZE - 1u));
    for (size_t k = 0u; k + 1u < strlen(text); k++) {
        CHECK(text[k] == 'E', "rolling buffer char %zu is '%c'", k, text[k]);
    }
    CHECK(text[strlen(text) - 1u] == ' ',
          "rolling buffer last char is '%c'", text[strlen(text) - 1u]);
}

static void test_clear_on_disable(void) {
    char text[64];

    start_decoder(8.0f);
    Sdr_CwDecoder_SetEnabled(false);
    drain_events();
    get_text(text, sizeof(text));
    CHECK(text[0] == '\0', "text not cleared on disable: '%s'", text);
    CHECK(fabsf(Sdr_CwDecoder_GetWpm()) < 0.001f,
          "wpm not cleared on disable");
    Sdr_CwDecoder_SetMode(SDR_MOD_LSB);
    drain_events();
}

/* Quality metric: compare decoded characters with spaces removed, so word
 * merges/splits are not penalized, and report WPM error plus noise-only output.
 * Run with --metric (fast subset) or --full (WPM/offset/SNR grid). */
#define METRIC_STR_MAX 128u
#define METRIC_AMP 0.4f

typedef struct {
    float       wpm;
    float       offset_hz;
    float       snr_db;
    float       threshold_db;
    float       elem_gap_scale;
    float       letter_gap_scale;
    float       word_gap_scale;
    const char *text; /* NULL means noise-only */
} MetricCase;

typedef struct {
    unsigned signal_cases;
    unsigned exact;
    unsigned expected_chars;
    unsigned errors;
    float    wpm_abs_sum;
    unsigned noise_cases;
    unsigned noise_chars;
    unsigned trans_cases;
    float    trans_retune_ms_sum;
    unsigned trans_expected_chars;
    unsigned trans_slow_errors;
    unsigned trans_first4_errors;
    unsigned trans_first4_chars;
} MetricStats;

static const char *morse_for_char(char ch) {
    static const char *const letters[26] = {
        ".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....",
        "..", ".---", "-.-", ".-..", "--", "-.", "---", ".--.",
        "--.-", ".-.", "...", "-", "..-", "...-", ".--", "-..-",
        "-.--", "--.."
    };
    static const char *const digits[10] = {
        "-----", ".----", "..---", "...--", "....-",
        ".....", "-....", "--...", "---..", "----."
    };

    if (ch >= 'A' && ch <= 'Z') {
        return letters[ch - 'A'];
    }
    if (ch >= '0' && ch <= '9') {
        return digits[ch - '0'];
    }
    return 0;
}

static size_t append_gap(float *i, float *q, size_t pos, size_t cap,
                         uint32_t samples) {
    return append_tone(i, q, pos, cap, 0.0f, 0.0f, samples, false);
}

static size_t append_message(float *i, float *q, size_t pos, size_t cap,
                             float freq_hz, float amp, float wpm,
                             const char *text, float elem_scale,
                             float letter_scale, float word_scale) {
    const uint32_t dot =
        (uint32_t)lroundf((1200.0f / wpm) * (float)TEST_IN_RATE / 1000.0f);
    const char *p = text;

    while (*p != '\0') {
        const char *morse;
        char ch = *p;

        if (ch == ' ') {
            pos = append_gap(i, q, pos, cap,
                             (uint32_t)lroundf(7.0f * (float)dot * word_scale));
            while (*p == ' ') {
                p++;
            }
            continue;
        }
        morse = morse_for_char(ch);
        if (morse == 0) {
            p++;
            continue;
        }
        for (const char *e = morse; *e != '\0'; e++) {
            uint32_t len = (*e == '-') ? 3u * dot : dot;

            pos = append_tone(i, q, pos, cap, freq_hz, amp, len, true);
            if (e[1] != '\0') {
                pos = append_gap(i, q, pos, cap,
                                 (uint32_t)lroundf((float)dot * elem_scale));
            }
        }
        p++;
        if (*p == ' ') {
            pos = append_gap(i, q, pos, cap,
                             (uint32_t)lroundf(7.0f * (float)dot * word_scale));
            while (*p == ' ') {
                p++;
            }
        } else if (*p != '\0') {
            pos = append_gap(i, q, pos, cap,
                             (uint32_t)lroundf(3.0f * (float)dot * letter_scale));
        }
    }
    return pos;
}

static void strip_spaces(const char *src, char *dst, size_t cap) {
    size_t w = 0u;

    for (; *src != '\0' && w + 1u < cap; src++) {
        if (*src != ' ' && *src != '\t' && *src != '\r' && *src != '\n') {
            dst[w++] = *src;
        }
    }
    dst[w] = '\0';
}

static size_t edit_distance(const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    int    prev[METRIC_STR_MAX + 1u];
    int    cur[METRIC_STR_MAX + 1u];

    if (la > METRIC_STR_MAX) {
        la = METRIC_STR_MAX;
    }
    if (lb > METRIC_STR_MAX) {
        lb = METRIC_STR_MAX;
    }
    for (size_t j = 0u; j <= lb; j++) {
        prev[j] = (int)j;
    }
    for (size_t i = 1u; i <= la; i++) {
        cur[0] = (int)i;
        for (size_t j = 1u; j <= lb; j++) {
            int cost = (a[i - 1u] == b[j - 1u]) ? 0 : 1;
            int del = prev[j] + 1;
            int ins = cur[j - 1u] + 1;
            int sub = prev[j - 1u] + cost;
            int best = (del < ins) ? del : ins;

            cur[j] = (sub < best) ? sub : best;
        }
        for (size_t j = 0u; j <= lb; j++) {
            prev[j] = cur[j];
        }
    }
    return (size_t)prev[lb];
}

static void run_metric_case(const MetricCase *mc, MetricStats *stats) {
    static float sig_i[TEST_SAMPLES_MAX];
    static float sig_q[TEST_SAMPLES_MAX];
    const size_t cap = sizeof(sig_i) / sizeof(sig_i[0]);
    size_t pos = 0u;
    char raw[64];
    char stripped[METRIC_STR_MAX];
    float wpm_out;

    s_seed = 0x12345678u;
    s_noise_amp = METRIC_AMP * sqrtf(6.0f / powf(10.0f, mc->snr_db * 0.1f));
    start_decoder(mc->threshold_db);

    if (mc->text == 0) {
        pos = append_gap(sig_i, sig_q, 0u, cap, 3u * TEST_IN_RATE);
        feed_samples(sig_i, sig_q, pos);
        get_text(raw, sizeof(raw));
        strip_spaces(raw, stripped, sizeof(stripped));
        wpm_out = Sdr_CwDecoder_GetWpm();
        stats->noise_cases++;
        stats->noise_chars += (unsigned)strlen(stripped);
        printf("METRIC noise th=%4.1f chars=%u wpm=%.1f text='%s'\n",
               (double)mc->threshold_db, (unsigned)strlen(stripped),
               (double)wpm_out, raw);
        return;
    }

    pos = append_gap(sig_i, sig_q, pos, cap, TEST_IN_RATE / 2u);
    pos = append_message(sig_i, sig_q, pos, cap, mc->offset_hz, METRIC_AMP,
                         mc->wpm, mc->text, mc->elem_gap_scale,
                         mc->letter_gap_scale, mc->word_gap_scale);
    pos = append_gap(sig_i, sig_q, pos, cap, 3u * TEST_IN_RATE / 2u);
    feed_samples(sig_i, sig_q, pos);
    get_text(raw, sizeof(raw));
    strip_spaces(raw, stripped, sizeof(stripped));

    {
        char expected[METRIC_STR_MAX];
        size_t expected_len;
        size_t errors;

        strip_spaces(mc->text, expected, sizeof(expected));
        expected_len = strlen(expected);
        errors = edit_distance(stripped, expected);
        wpm_out = Sdr_CwDecoder_GetWpm();
        stats->signal_cases++;
        stats->expected_chars += (unsigned)expected_len;
        stats->errors += (unsigned)errors;
        stats->wpm_abs_sum += fabsf(wpm_out - mc->wpm);
        if (errors == 0u) {
            stats->exact++;
        }
        printf("METRIC wpm=%2.0f off=%+4.0f snr=%+5.1f th=%4.1f "
               "eg=%.2f lg=%.2f wg=%.2f cerr=%.3f wpm_out=%.1f text='%s'\n",
               (double)mc->wpm, (double)mc->offset_hz, (double)mc->snr_db,
               (double)mc->threshold_db, (double)mc->elem_gap_scale,
               (double)mc->letter_gap_scale, (double)mc->word_gap_scale,
               (double)errors / (double)expected_len, (double)wpm_out, raw);
    }
}

static void run_transition_case(const char *name, float fast_wpm,
                                float slow_wpm, float snr_db,
                                float threshold_db, const char *slow_text,
                                MetricStats *stats) {
    static float sig_i[TEST_SAMPLES_MAX];
    static float sig_q[TEST_SAMPLES_MAX];
    const size_t cap = sizeof(sig_i) / sizeof(sig_i[0]);
    const uint32_t slow_band = (uint32_t)lroundf(slow_wpm * 0.1f);
    size_t pos = 0u;
    size_t slow_pos;
    size_t before_len;
    char   before[64];
    char   after[64];
    const char *slow_part;
    char   stripped[METRIC_STR_MAX];
    char   expected[METRIC_STR_MAX];
    size_t errors;
    size_t first4_errors = 0u;
    size_t first4_chars = 0u;
    uint32_t last_out = 0u;
    float  wpm_before;
    float  retune_ms;

    s_seed = 0x12345678u;
    s_noise_amp = METRIC_AMP * sqrtf(6.0f / powf(10.0f, snr_db * 0.1f));
    start_decoder(threshold_db);

    pos = append_gap(sig_i, sig_q, pos, cap, TEST_IN_RATE / 2u);
    if (fast_wpm > 0.0f) {
        pos = append_message(sig_i, sig_q, pos, cap, 0.0f, METRIC_AMP,
                             fast_wpm, "CQ DE TEST", 1.0f, 1.0f, 1.0f);
        pos = append_gap(sig_i, sig_q, pos, cap, TEST_IN_RATE);
    } else {
        pos = append_gap(sig_i, sig_q, pos, cap, 2u * TEST_IN_RATE);
    }
    slow_pos = pos;
    pos = append_message(sig_i, sig_q, pos, cap, 0.0f, METRIC_AMP,
                         slow_wpm, slow_text, 1.0f, 1.0f, 1.0f);
    pos = append_gap(sig_i, sig_q, pos, cap, 2u * TEST_IN_RATE);

    feed_samples(sig_i, sig_q, slow_pos);
    get_text(before, sizeof(before));
    before_len = strlen(before);
    wpm_before = Sdr_CwDecoder_GetWpm();

    for (size_t off = slow_pos; off + TEST_BLOCK <= pos; off += TEST_BLOCK) {
        Sdr_IQ_Data iq = {
            .i = sig_i + off,
            .q = sig_q + off,
            .size = TEST_BLOCK,
        };
        float wpm_now;

        Sdr_CwDecoder_FeedIq(&iq);
        drain_events();
        wpm_now = Sdr_CwDecoder_GetWpm();
        if (fabsf(wpm_now - slow_wpm) > (float)slow_band) {
            last_out = (uint32_t)(off + TEST_BLOCK - slow_pos);
        }
    }
    retune_ms = 1000.0f * (float)last_out / (float)TEST_IN_RATE;

    get_text(after, sizeof(after));
    slow_part = (strlen(after) >= before_len) ? after + before_len : "";
    strip_spaces(slow_part, stripped, sizeof(stripped));
    strip_spaces(slow_text, expected, sizeof(expected));
    errors = edit_distance(stripped, expected);
    for (size_t i = 0u; expected[i] != '\0' && i < 4u; i++) {
        first4_chars++;
        if (stripped[i] != expected[i]) {
            first4_errors++;
        }
    }

    stats->trans_cases++;
    stats->trans_retune_ms_sum += retune_ms;
    stats->trans_expected_chars += (unsigned)strlen(expected);
    stats->trans_slow_errors += (unsigned)errors;
    stats->trans_first4_errors += (unsigned)first4_errors;
    stats->trans_first4_chars += (unsigned)first4_chars;
    printf("TRANSITION %-10s fast=%2.0f slow=%2.0f wpm_before=%.1f "
           "retune_ms=%.0f slow_cer=%.3f first4_err=%u/%u slow='%s'\n",
           name, (double)fast_wpm, (double)slow_wpm, (double)wpm_before,
           (double)retune_ms, (double)errors / (double)strlen(expected),
           (unsigned)first4_errors, (unsigned)first4_chars, slow_part);
}

static void metric_run(bool full) {
    static const MetricCase default_cases[] = {
        {10.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {30.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {40.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {50.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, -500.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, -300.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 300.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 500.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, -5.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 0.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 5.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 10.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 15.0f, 8.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 10.0f, 0.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 10.0f, 5.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 10.0f, 12.0f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 10.0f, 17.5f, 1.0f, 1.0f, 1.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.5f, 1.5f, "CQ DE TEST"},
        {20.0f, 0.0f, 20.0f, 8.0f, 1.0f, 2.0f, 2.0f, "CQ DE TEST"},
        {20.0f, 0.0f, 20.0f, 8.0f, 1.2f, 1.5f, 2.0f, "CQ DE TEST"},
    };
    static const MetricCase noise_cases[] = {
        {0.0f, 0.0f, 20.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0},
        {0.0f, 0.0f, 20.0f, 5.0f, 1.0f, 1.0f, 1.0f, 0},
        {0.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f, 0},
        {0.0f, 0.0f, 20.0f, 17.5f, 1.0f, 1.0f, 1.0f, 0},
    };
    static const MetricCase steady_cases[] = {
        {10.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f,
         "CQ CQ DE TEST TEST 599 73 TU CQ CQ DE TEST TEST 599 73 TU"},
        {10.0f, 0.0f, 0.0f, 8.0f, 1.0f, 1.0f, 1.0f,
         "CQ CQ DE TEST TEST 599 73 TU CQ CQ DE TEST TEST 599 73 TU"},
        {20.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f,
         "CQ CQ DE TEST TEST 599 73 TU CQ CQ DE TEST TEST 599 73 TU"},
        {30.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f,
         "CQ CQ DE TEST TEST 599 73 TU CQ CQ DE TEST TEST 599 73 TU"},
        {50.0f, 0.0f, 20.0f, 8.0f, 1.0f, 1.0f, 1.0f,
         "CQ CQ DE TEST TEST 599 73 TU CQ CQ DE TEST TEST 599 73 TU"},
    };
    MetricStats stats = {0};

    if (!full) {
        for (size_t i = 0u; i < sizeof(default_cases) / sizeof(default_cases[0]); i++) {
            run_metric_case(&default_cases[i], &stats);
        }
    } else {
        static const float wpms[] = {10.0f, 15.0f, 20.0f, 25.0f, 30.0f, 40.0f, 50.0f};
        static const float offsets[] = {-500.0f, -300.0f, 0.0f, 300.0f, 500.0f};
        static const float snrs[] = {-5.0f, 0.0f, 5.0f, 10.0f, 15.0f, 20.0f};

        for (size_t w = 0u; w < sizeof(wpms) / sizeof(wpms[0]); w++) {
            for (size_t o = 0u; o < sizeof(offsets) / sizeof(offsets[0]); o++) {
                for (size_t s = 0u; s < sizeof(snrs) / sizeof(snrs[0]); s++) {
                    MetricCase mc = {
                        wpms[w], offsets[o], snrs[s], 8.0f,
                        1.0f, 1.0f, 1.0f, "CQ DE TEST"
                    };
                    run_metric_case(&mc, &stats);
                }
            }
        }
    }
    for (size_t i = 0u; i < sizeof(steady_cases) / sizeof(steady_cases[0]); i++) {
        run_metric_case(&steady_cases[i], &stats);
    }
    for (size_t i = 0u; i < sizeof(noise_cases) / sizeof(noise_cases[0]); i++) {
        run_metric_case(&noise_cases[i], &stats);
    }
    run_transition_case("35_to_20", 35.0f, 20.0f, 20.0f, 8.0f,
                        "CQ DE TEST", &stats);
    run_transition_case("50_to_20", 50.0f, 20.0f, 20.0f, 8.0f,
                        "CQ DE TEST", &stats);
    run_transition_case("noise_to20", 0.0f, 20.0f, 20.0f, 0.0f,
                        "CQ DE TEST", &stats);
    printf("METRIC SUMMARY signal_cases=%u expected_chars=%u errors=%u "
           "cer=%.4f exact=%u/%u wpm_mae=%.2f noise_chars=%u\n",
           stats.signal_cases, stats.expected_chars, stats.errors,
           stats.expected_chars > 0u
               ? (double)stats.errors / (double)stats.expected_chars : 0.0,
           stats.exact, stats.signal_cases,
           stats.signal_cases > 0u
               ? (double)stats.wpm_abs_sum / (double)stats.signal_cases : 0.0,
           stats.noise_chars);
    printf("TRANSITION SUMMARY cases=%u retune_ms_avg=%.0f slow_cer=%.4f "
           "first4_err=%u/%u\n",
           stats.trans_cases,
           stats.trans_cases > 0u
               ? (double)stats.trans_retune_ms_sum / (double)stats.trans_cases
               : 0.0,
           stats.trans_expected_chars > 0u
               ? (double)stats.trans_slow_errors /
                     (double)stats.trans_expected_chars : 0.0,
           stats.trans_first4_errors, stats.trans_first4_chars);
}

static void test_passband_rejects_outside(void) {
    static float sig_i[TEST_SAMPLES_MAX];
    static float sig_q[TEST_SAMPLES_MAX];
    const float amp = 0.4f;
    const float dot_ms = 60.0f;
    size_t pos = 0u;
    const size_t cap = sizeof(sig_i) / sizeof(sig_i[0]);
    char text[64];

    s_seed = 1u;
    s_noise_amp = 0.02f;
    start_decoder(8.0f);
    Sdr_CwDecoder_SetPassband(-125, 125);
    pos = append_tone(sig_i, sig_q, pos, cap, 200.0f, 0.0f,
                      TEST_IN_RATE / 2u, false);
    for (unsigned n = 0u; n < 20u; n++) {
        pos = append_symbol(sig_i, sig_q, pos, cap, 200.0f, amp, dot_ms,
                            ".");
    }
    pos = append_symbol(sig_i, sig_q, pos, cap, 200.0f, amp, dot_ms, ".-");
    pos = append_symbol(sig_i, sig_q, pos, cap, 200.0f, amp, dot_ms, "-...");
    pos = append_symbol(sig_i, sig_q, pos, cap, 200.0f, amp, dot_ms, "-.-.");
    pos = append_tone(sig_i, sig_q, pos, cap, 200.0f, 0.0f,
                      3u * TEST_IN_RATE / 2u, false);
    feed_samples(sig_i, sig_q, pos);
    get_text(text, sizeof(text));
    CHECK(strstr(text, "ABC") == 0,
          "out-of-passband station decoded: '%s'", text);

    s_seed = 1u;
    start_decoder(8.0f);
    Sdr_CwDecoder_SetPassband(-125, 125);
    pos = 0u;
    pos = append_tone(sig_i, sig_q, pos, cap, 100.0f, 0.0f,
                      TEST_IN_RATE / 2u, false);
    for (unsigned n = 0u; n < 20u; n++) {
        pos = append_symbol(sig_i, sig_q, pos, cap, 100.0f, amp, dot_ms,
                            ".");
    }
    pos = append_symbol(sig_i, sig_q, pos, cap, 100.0f, amp, dot_ms, ".-");
    pos = append_symbol(sig_i, sig_q, pos, cap, 100.0f, amp, dot_ms, "-...");
    pos = append_symbol(sig_i, sig_q, pos, cap, 100.0f, amp, dot_ms, "-.-.");
    pos = append_tone(sig_i, sig_q, pos, cap, 100.0f, 0.0f,
                      3u * TEST_IN_RATE / 2u, false);
    feed_samples(sig_i, sig_q, pos);
    get_text(text, sizeof(text));
    CHECK(strstr(text, "ABC") != 0,
          "in-passband station not decoded: '%s'", text);
    Sdr_CwDecoder_SetPassband(-600, 600);
}

int main(int argc, char **argv) {
    if (argc > 1 && (strcmp(argv[1], "--metric") == 0 ||
                     strcmp(argv[1], "--full") == 0 ||
                     strcmp(argv[1], "--metric-full") == 0)) {
        metric_run(strcmp(argv[1], "--metric") != 0);
        return 0;
    }
    s_seed = 1u;
    s_noise_amp = 0.02f;
    test_frequencies_and_speed();
    test_rolling_buffer();
    test_clear_on_disable();
    test_passband_rejects_outside();
    if (failures != 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("cw decoder tests ok\n");
    return 0;
}
