/* Opt-in x6200_bb_fw v1.1.1 12 kHz CESSB lane (src/tx_cessb_bbfw.c).
 * Copyright (C) 2026 Guru-RF and the X6200-Baseband contributors.
 * GPL-3.0-or-later for this test file; see LICENSE and NOTICE.
 *
 * Software-plane checks only (12 kHz complex baseband, pre-interpolation and
 * pre-ALC/DAC, normalised float units): imported bank against its documented
 * design, rate/width/level rules, an independent double-precision whole-signal
 * model, latency, resets and the portable adapter path. No RF claim.
 */
#include "adapter.h"
#include "tx_cessb_bbfw.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define PI 3.14159265358979323846
#define FS 12000.0
#define N_SIGNAL 12000u

static tx_dsp_config bbfw_config(void) {
    tx_dsp_config c = tx_dsp_defaults();
    c.sample_rate_hz = 12000.0f;
    c.filter_low_hz = 300.0f;
    c.filter_high_hz = 3000.0f;
    c.cessb_on = true;
    c.cessb_kind = TX_DSP_CESSB_BBFW_12K;
    c.cessb_boost_db = 2.0f; /* upstream default level */
    return c;
}

/* Two equal analytic tones (700/1900 Hz USB, mirrored for LSB). The boosted
 * envelope peak is placed `over_db` above the clip threshold. */
static void two_tone(bool lsb, double over_db, float *i, float *q, unsigned n) {
    const tx_dsp_config c = bbfw_config();
    double boost = pow(10.0, c.cessb_boost_db / 20.0);
    double a = c.cessb_threshold * pow(10.0, over_db / 20.0) / (2.0 * boost);
    double sign = lsb ? -1.0 : 1.0;
    for (unsigned k = 0; k < n; ++k) {
        double p1 = sign * 2 * PI * 700.0 * k / FS, p2 = sign * 2 * PI * 1900.0 * k / FS;
        i[k] = (float)(a * (cos(p1) + cos(p2)));
        q[k] = (float)(a * (sin(p1) + sin(p2)));
    }
}

static void bank_integrity(void) {
    double worst_ripple = 0, worst_stop = 1e9, worst_dc = 0;
    for (uint32_t row = 0; row < TX_CESSB_BBFW_ROWS; ++row) {
        const float *b = tx_cessb_bbfw_bank_row(row);
        assert(b);
        double sum = 0;
        for (unsigned k = 0; k < TX_CESSB_BBFW_TAPS; ++k) {
            assert(isfinite(b[k]));
            /* Exact symmetry: CMSIS time-reversed order == row order. */
            assert(memcmp(&b[k], &b[TX_CESSB_BBFW_TAPS - 1 - k], sizeof(float)) == 0);
            sum += b[k];
        }
        if (fabs(sum - 1) > worst_dc) worst_dc = fabs(sum - 1);
        double width = 2500.0 + 100.0 * row, pass_edge = width / 2 - 250, stop_edge = width / 2;
        double pass_max = 0, pass_min = 1e9, stop_max = 0, peak = 0;
        /* Zero-phase amplitude on a 0.5 Hz grid, 0..fs/2. */
        for (unsigned step = 0; step <= 12000; ++step) {
            double f = step * 0.5, amplitude = b[TX_CESSB_BBFW_DELAY];
            for (unsigned k = 1; k <= TX_CESSB_BBFW_DELAY; ++k)
                amplitude += 2.0 * b[TX_CESSB_BBFW_DELAY - k] * cos(2 * PI * f * k / FS);
            amplitude = fabs(amplitude);
            if (amplitude > peak) peak = amplitude;
            if (f <= pass_edge) {
                if (amplitude > pass_max) pass_max = amplitude;
                if (amplitude < pass_min) pass_min = amplitude;
            }
            if (f >= stop_edge && amplitude > stop_max) stop_max = amplitude;
        }
        double ripple = 20 * log10(pass_max / pass_min), stop = -20 * log10(stop_max / peak);
        if (ripple > worst_ripple) worst_ripple = ripple;
        if (stop < worst_stop) worst_stop = stop;
        /* Documented upstream design: ripple <= 0.1 dB, stopband >= 55 dB. */
        assert(ripple <= 0.1 && stop >= 55.0);
    }
    assert(worst_dc < 1e-6);
    assert(!tx_cessb_bbfw_bank_row(TX_CESSB_BBFW_ROWS));
    printf("BBFW bank: 21x129 symmetric rows, max |DC-1| %.3g, worst ripple %.4f dB, "
           "worst stopband %.2f dB (spec 0.1/55)\n", worst_dc, worst_ripple, worst_stop);
}

static void row_selection_and_validation(void) {
    const struct { float width; bool ok; uint32_t row; } rows[] = {
        {2499.0f, false, 0}, {2499.9f, false, 0}, {NAN, false, 0}, {2500.0f, true, 0},
        {2599.0f, true, 0}, {2600.0f, true, 1}, {2700.0f, true, 2}, {2720.0f, true, 2},
        {4499.0f, true, 19}, {4500.0f, true, 20}, {5000.0f, true, 20}, {5800.0f, true, 20},
    };
    for (unsigned n = 0; n < sizeof(rows) / sizeof(rows[0]); ++n) {
        uint32_t row = 99;
        assert(tx_cessb_bbfw_row(rows[n].width, &row) == rows[n].ok);
        if (rows[n].ok) assert(row == rows[n].row);
    }
    assert(!tx_cessb_bbfw_row(3000.0f, NULL));
    tx_dsp_config c = bbfw_config();
    assert(tx_dsp_valid_config(&c));
    /* The bank is designed at exactly 12 kHz: never accept another rate. */
    const float rates[] = {8000, 11999, 12000.5f, 12500, 24000, 48000, 96000, 192000};
    for (unsigned n = 0; n < sizeof(rates) / sizeof(rates[0]); ++n) {
        c = bbfw_config(); c.sample_rate_hz = rates[n];
        assert(!tx_dsp_valid_config(&c));
        c.cessb_kind = TX_DSP_CESSB_R13; /* the inherited lane keeps its range */
        if (rates[n] >= 8000 && c.filter_high_hz <= rates[n] / 2 - 100) assert(tx_dsp_valid_config(&c));
    }
    c = bbfw_config(); c.filter_low_hz = 600.0f; /* 2400 Hz < bank minimum */
    assert(!tx_dsp_valid_config(&c));
    c.cessb_kind = TX_DSP_CESSB_R13; assert(tx_dsp_valid_config(&c));
    c = bbfw_config(); c.filter_low_hz = 50.0f; c.filter_high_hz = 5900.0f; /* clamps to row 20 */
    assert(tx_dsp_valid_config(&c));
    c = bbfw_config(); c.cessb_boost_db = 6.01f; assert(!tx_dsp_valid_config(&c));
    c.cessb_boost_db = 6.0f; assert(tx_dsp_valid_config(&c));
    c.cessb_boost_db = -0.01f; assert(!tx_dsp_valid_config(&c));
    c = bbfw_config(); c.cessb_kind = (tx_dsp_cessb_kind)2; assert(!tx_dsp_valid_config(&c));
    c = bbfw_config(); c.cessb_on = false; c.sample_rate_hz = 48000; /* kind still binds rate */
    assert(!tx_dsp_valid_config(&c));
    /* The repository default threshold is upstream's +1 dB bit-for-bit. */
    float upstream_threshold = expf(1.0f * 0.1151292546f);
    assert(memcmp(&upstream_threshold, &c.cessb_threshold, sizeof(float)) == 0);
    tx_dsp_state s;
    tx_dsp_config r13 = tx_dsp_defaults();
    assert(tx_dsp_configure(&s, &r13));
    tx_dsp_state before = s;
    c = bbfw_config(); c.sample_rate_hz = 48000;
    assert(!tx_dsp_configure(&s, &c) && memcmp(&s, &before, sizeof(s)) == 0);
    tx_cessb_bbfw_state lane, lane_before;
    tx_cessb_bbfw_clear(&lane); lane_before = lane;
    assert(!tx_cessb_bbfw_prepare(&lane, 48000, 300, 3000, 2, 1.1220184543f));
    assert(memcmp(&lane, &lane_before, sizeof(lane)) == 0);
    float i = 1, q = 2; tx_cessb_bbfw_process(&lane, false, &i, &q); /* unprepared: no-op */
    assert(i == 1 && q == 2);
}

/* Independent whole-signal model in double precision: direct phase instead of
 * the recursive oscillator, arrays instead of rings, plain causal convolution
 * instead of the mirrored history. No 16-sample block structure exists in the
 * mathematics, so agreement also covers upstream's block processing. */
static double reference_error(bool lsb, double over_db, double *peak_in, double *peak_out) {
    static float i[N_SIGNAL], q[N_SIGNAL];
    static double wi[N_SIGNAL], wq[N_SIGNAL], ci[N_SIGNAL], cq[N_SIGNAL];
    tx_dsp_config c = bbfw_config();
    tx_dsp_state s;
    assert(tx_dsp_configure(&s, &c));
    two_tone(lsb, over_db, i, q, N_SIGNAL);
    const float *b = tx_cessb_bbfw_bank_row(2); /* 300..3000 Hz is 2700 Hz wide */
    double sign = lsb ? 1.0 : -1.0, angle = 2 * PI * 1650.0 / FS;
    double power_up = pow(10.0, c.cessb_boost_db / 20.0), th = c.cessb_threshold;
    double max_error = 0;
    *peak_in = *peak_out = 0;
    for (unsigned n = 0; n < N_SIGNAL; ++n) {
        double re = cos(sign * angle * n), im = sin(sign * angle * n);
        wi[n] = (i[n] * re - q[n] * im) * power_up;
        wq[n] = (i[n] * im + q[n] * re) * power_up;
        double magnitude = hypot(wi[n], wq[n]);
        double correction = magnitude > th ? th / magnitude - 1 : 0;
        ci[n] = wi[n] * correction; cq[n] = wq[n] * correction;
        double oi = n >= TX_CESSB_BBFW_DELAY ? wi[n - TX_CESSB_BBFW_DELAY] : 0;
        double oq = n >= TX_CESSB_BBFW_DELAY ? wq[n - TX_CESSB_BBFW_DELAY] : 0;
        for (unsigned k = 0; k < TX_CESSB_BBFW_TAPS && k <= n; ++k) {
            oi += b[k] * ci[n - k];
            oq += b[k] * cq[n - k];
        }
        double expected_i = oi * re + oq * im, expected_q = oq * re - oi * im;
        float out_i = i[n], out_q = q[n];
        tx_dsp_cessb(&s, lsb, &out_i, &out_q);
        assert(isfinite(out_i) && isfinite(out_q));
        double error = hypot(out_i - expected_i, out_q - expected_q);
        if (error > max_error) max_error = error;
        if (n > 1000) {
            if (magnitude > *peak_in) *peak_in = magnitude;
            if (hypot(out_i, out_q) > *peak_out) *peak_out = hypot(out_i, out_q);
        }
    }
    return max_error;
}

static void reference_model(void) {
    const double levels[] = {-6.0, 3.0, 6.0, 12.0};
    for (unsigned lsb = 0; lsb < 2; ++lsb) {
        for (unsigned level = 0; level < 4; ++level) {
            double peak_in, peak_out;
            double error = reference_error(lsb != 0, levels[level], &peak_in, &peak_out);
            printf("BBFW %s two-tone %+5.1f dB re threshold: reference max error %.3g; "
                   "boosted peak %.5f -> CESSB peak %.5f (threshold %.5f)\n",
                   lsb ? "LSB" : "USB", levels[level], error, peak_in, peak_out,
                   (double)bbfw_config().cessb_threshold);
            /* Float NCO recursion over 12000 samples against exact phase; the
             * same bound the inherited r13 reference test uses. */
            assert(error < 2e-4);
            if (levels[level] > 0) assert(peak_out < peak_in * 0.9);
            else assert(fabs(peak_out - peak_in) < 1e-4); /* linear region */
        }
    }
}

/* Below threshold the stage is a pure 64-sample delay with the boost and a
 * constant rotation exp(-j*s*w_c*64); the first 64 outputs are exactly zero. */
static void linear_latency(void) {
    static float i[N_SIGNAL], q[N_SIGNAL];
    for (unsigned lsb = 0; lsb < 2; ++lsb) {
        tx_dsp_config c = bbfw_config();
        tx_dsp_state s;
        assert(tx_dsp_configure(&s, &c));
        two_tone(lsb != 0, -6.0, i, q, N_SIGNAL);
        double sign = lsb ? 1.0 : -1.0, rotation = -sign * 2 * PI * 1650.0 / FS * TX_CESSB_BBFW_DELAY;
        double gain = pow(10.0, c.cessb_boost_db / 20.0), max_relative = 0;
        for (unsigned n = 0; n < N_SIGNAL; ++n) {
            float out_i = i[n], out_q = q[n];
            tx_dsp_cessb(&s, lsb != 0, &out_i, &out_q);
            if (n < TX_CESSB_BBFW_DELAY) { assert(out_i == 0 && out_q == 0); continue; }
            double xi = i[n - TX_CESSB_BBFW_DELAY], xq = q[n - TX_CESSB_BBFW_DELAY];
            double ei = gain * (xi * cos(rotation) - xq * sin(rotation));
            double eq = gain * (xi * sin(rotation) + xq * cos(rotation));
            double relative = hypot(out_i - ei, out_q - eq) / hypot(ei, eq);
            if (relative > max_relative) max_relative = relative;
        }
        printf("BBFW %s linear region: latency 64 samples (5.333 ms), max relative error %.3g\n",
               lsb ? "LSB" : "USB", max_relative);
        assert(max_relative < 1e-4);
    }
}

static bool zero_lane(const tx_cessb_bbfw_state *s) {
    for (unsigned n = 0; n < 2 * TX_CESSB_BBFW_TAPS; ++n)
        if (s->history_i[n] != 0 || s->history_q[n] != 0) return false;
    for (unsigned n = 0; n < TX_CESSB_BBFW_DELAY; ++n)
        if (s->delay_i[n] != 0 || s->delay_q[n] != 0) return false;
    return s->nco_re == 1 && s->nco_im == 0 && s->sideband == 0 &&
           s->history_pos == 0 && s->delay_pos == 0 && s->nco_count == 0;
}

static void resets(void) {
    static float i[2000], q[2000];
    tx_dsp_config c = bbfw_config();
    tx_dsp_state s;
    assert(tx_dsp_configure(&s, &c));
    assert(zero_lane(&s.bbfw) && s.bbfw.coeffs && s.bbfw.row == 2);
    two_tone(false, 6.0, i, q, 2000);
    for (unsigned n = 0; n < 2000; ++n) tx_dsp_cessb(&s, false, &i[n], &q[n]);
    assert(!zero_lane(&s.bbfw));
    /* A sideband change must not emit the previous USB tail. */
    for (unsigned n = 0; n < 300; ++n) {
        float a = 0, b = 0; tx_dsp_cessb(&s, true, &a, &b); assert(a == 0 && b == 0);
    }
    two_tone(true, 6.0, i, q, 2000);
    for (unsigned n = 0; n < 2000; ++n) tx_dsp_cessb(&s, true, &i[n], &q[n]);
    tx_dsp_reset(&s);
    assert(zero_lane(&s.bbfw));
    two_tone(true, 6.0, i, q, 500);
    for (unsigned n = 0; n < 500; ++n) tx_dsp_cessb(&s, true, &i[n], &q[n]);
    float a = NAN, b = 0;
    tx_dsp_cessb(&s, true, &a, &b);
    assert(a == 0 && b == 0 && zero_lane(&s.bbfw));
    /* Disabled lane is a bit-exact pass-through. */
    c.cessb_on = false; assert(tx_dsp_configure(&s, &c));
    a = 1.5f; b = -2.25f; tx_dsp_cessb(&s, false, &a, &b); assert(a == 1.5f && b == -2.25f);
    /* Selecting R13 holds the opt-in lane unprepared. */
    c = bbfw_config(); c.cessb_kind = TX_DSP_CESSB_R13; assert(tx_dsp_configure(&s, &c));
    assert(!s.bbfw.coeffs && zero_lane(&s.bbfw));
}

/* ---- Portable adapter path at 12 kHz ---------------------------------- */

static bool accept_filter(void *context, float low, float high) {
    unsigned *calls = context;
    ++*calls;
    return low >= 0 && high > low;
}

static tx_port_block block(bool transmitting, tx_port_mode mode, float rate) {
    return (tx_port_block){.transmitting = transmitting, .mode = mode,
                           .sample_rate_hz = rate, .oem_compressor_bypassed = true};
}

static void armed_port(tx_port *p, unsigned *calls, const tx_dsp_config *c) {
    tx_dsp_config base = *c;
    base.cessb_on = false; base.cessb_kind = TX_DSP_CESSB_R13;
    *calls = 0;
    assert(tx_port_init(p, &base, accept_filter, calls));
    p->lab_arm = TX_PORT_LAB_COOKIE;
    assert(tx_port_publish(p, c));
    tx_port_block rx = block(false, TX_PORT_VOICE_USB, 12000.0f);
    assert(tx_port_begin_block(p, &rx) == TX_PORT_APPLIED);
}

/* Feed n samples as consecutive TX blocks of the given lengths (cyclic). */
static void run_tx(tx_port *p, tx_port_mode mode, const unsigned *splits, unsigned n_splits,
                   float *i, float *q, unsigned n) {
    unsigned done = 0, split = 0;
    while (done < n) {
        unsigned length = splits[split++ % n_splits];
        if (length > n - done) length = n - done;
        tx_port_block tx = block(true, mode, 12000.0f);
        tx_port_begin_block(p, &tx);
        for (unsigned k = 0; k < length; ++k) tx_port_iq(p, &i[done + k], &q[done + k]);
        done += length;
    }
}

static void adapter_path(void) {
    static float in_i[N_SIGNAL], in_q[N_SIGNAL], ref_i[N_SIGNAL], ref_q[N_SIGNAL];
    static float out_i[N_SIGNAL], out_q[N_SIGNAL];
    static tx_port p;
    unsigned calls;
    tx_dsp_config c = bbfw_config();
    /* Equality with the direct core and invariance to block partitioning. */
    const unsigned whole[] = {N_SIGNAL}, upstream_blocks[] = {16}, oem_blocks[] = {192},
                   odd[] = {1, 7, 64, 3, 191, 16, 500, 2};
    const unsigned *splits[] = {whole, upstream_blocks, oem_blocks, odd};
    const unsigned counts[] = {1, 1, 1, 8};
    for (unsigned lsb = 0; lsb < 2; ++lsb) {
        tx_port_mode mode = lsb ? TX_PORT_VOICE_LSB : TX_PORT_VOICE_USB;
        two_tone(lsb != 0, 6.0, in_i, in_q, N_SIGNAL);
        tx_dsp_state s;
        assert(tx_dsp_configure(&s, &c));
        memcpy(ref_i, in_i, sizeof(ref_i)); memcpy(ref_q, in_q, sizeof(ref_q));
        for (unsigned n = 0; n < N_SIGNAL; ++n) tx_dsp_cessb(&s, lsb != 0, &ref_i[n], &ref_q[n]);
        for (unsigned variant = 0; variant < 4; ++variant) {
            armed_port(&p, &calls, &c);
            memcpy(out_i, in_i, sizeof(out_i)); memcpy(out_q, in_q, sizeof(out_q));
            run_tx(&p, mode, splits[variant], counts[variant], out_i, out_q, N_SIGNAL);
            assert(memcmp(out_i, ref_i, sizeof(out_i)) == 0 && memcmp(out_q, ref_q, sizeof(out_q)) == 0);
        }
    }
    /* Enable/disable toggles at RX boundaries: OFF burst bit-exact, ON burst
     * equal to a freshly configured lane, OFF again bit-exact. */
    {
        tx_dsp_config off = c; off.cessb_on = false;
        two_tone(false, 6.0, in_i, in_q, 2000);
        tx_dsp_state s;
        assert(tx_dsp_configure(&s, &c));
        memcpy(ref_i, in_i, 2000 * sizeof(float)); memcpy(ref_q, in_q, 2000 * sizeof(float));
        for (unsigned n = 0; n < 2000; ++n) tx_dsp_cessb(&s, false, &ref_i[n], &ref_q[n]);
        armed_port(&p, &calls, &off);
        tx_port_block rx = block(false, TX_PORT_VOICE_USB, 12000.0f);
        for (unsigned burst = 0; burst < 3; ++burst) {
            if (burst) {
                assert(tx_port_publish(&p, burst == 1 ? &c : &off));
                assert(tx_port_begin_block(&p, &rx) == TX_PORT_APPLIED);
            }
            memcpy(out_i, in_i, 2000 * sizeof(float)); memcpy(out_q, in_q, 2000 * sizeof(float));
            run_tx(&p, TX_PORT_VOICE_USB, oem_blocks, 1, out_i, out_q, 2000);
            const float *want_i = burst == 1 ? ref_i : in_i, *want_q = burst == 1 ? ref_q : in_q;
            assert(memcmp(out_i, want_i, 2000 * sizeof(float)) == 0);
            assert(memcmp(out_q, want_q, 2000 * sizeof(float)) == 0);
            assert(tx_port_begin_block(&p, &rx) == TX_PORT_IDLE); /* key-up */
        }
    }
    /* Hard PTT reset: TX burst A, one RX block, burst B equals a fresh B. */
    two_tone(false, 12.0, in_i, in_q, N_SIGNAL);
    armed_port(&p, &calls, &c);
    memcpy(out_i, in_i, sizeof(out_i)); memcpy(out_q, in_q, sizeof(out_q));
    run_tx(&p, TX_PORT_VOICE_USB, whole, 1, out_i, out_q, 3000);
    assert(!zero_lane(&p.dsp.bbfw));
    tx_port_block rx = block(false, TX_PORT_VOICE_USB, 12000.0f);
    assert(tx_port_begin_block(&p, &rx) == TX_PORT_IDLE);
    assert(zero_lane(&p.dsp.bbfw));
    run_tx(&p, TX_PORT_VOICE_USB, whole, 1, out_i + 3000, out_q + 3000, 3000);
    armed_port(&p, &calls, &c);
    memcpy(ref_i, in_i + 3000, 3000 * sizeof(float)); memcpy(ref_q, in_q + 3000, 3000 * sizeof(float));
    run_tx(&p, TX_PORT_VOICE_USB, whole, 1, ref_i, ref_q, 3000);
    assert(memcmp(out_i + 3000, ref_i, 3000 * sizeof(float)) == 0);
    assert(memcmp(out_q + 3000, ref_q, 3000 * sizeof(float)) == 0);
    /* Non-voice modes, a disarmed interlock and a disabled lane: bit-exact. */
    armed_port(&p, &calls, &c);
    float i = 1.75f, q = -0.5f;
    tx_port_block tx = block(true, TX_PORT_BYPASS, 12000.0f);
    tx_port_begin_block(&p, &tx);
    for (unsigned n = 0; n < 500; ++n) { tx_port_iq(&p, &i, &q); assert(i == 1.75f && q == -0.5f); }
    tx = block(true, TX_PORT_VOICE_USB, 12000.0f);
    tx_port_begin_block(&p, &tx);
    for (unsigned n = 0; n < 200; ++n) { float a = 2, b = 1; tx_port_iq(&p, &a, &b); }
    p.lab_arm = 0; /* live interlock: bypass on the next sample */
    i = 2; q = 1; tx_port_iq(&p, &i, &q);
    assert(i == 2 && q == 1 && !p.configured && zero_lane(&p.dsp.bbfw));
    tx_dsp_config off = c; off.cessb_on = false;
    armed_port(&p, &calls, &off);
    tx_port_begin_block(&p, &tx);
    i = 2; q = 1; tx_port_iq(&p, &i, &q); assert(i == 2 && q == 1);
    /* Never at 48 kHz: rejected publication, and a 12 kHz lane ignores 48 kHz blocks. */
    tx_dsp_config wrong = c; wrong.sample_rate_hz = 48000;
    assert(!tx_port_publish(&p, &wrong));
    armed_port(&p, &calls, &c);
    tx = block(true, TX_PORT_VOICE_USB, 48000.0f);
    tx_port_begin_block(&p, &tx);
    i = 2; q = 1; tx_port_iq(&p, &i, &q); assert(i == 2 && q == 1);
    /* Configuration is frozen during TX; the 12 kHz lane waits for a 12 kHz RX block. */
    armed_port(&p, &calls, &c);
    tx = block(true, TX_PORT_VOICE_USB, 12000.0f);
    tx_port_begin_block(&p, &tx);
    assert(tx_port_publish(&p, &off));
    assert(tx_port_begin_block(&p, &tx) == TX_PORT_IDLE && p.dsp.config.cessb_on);
    rx = block(false, TX_PORT_VOICE_USB, 48000.0f);
    assert(tx_port_begin_block(&p, &rx) == TX_PORT_IDLE && p.dsp.config.cessb_on);
    rx = block(false, TX_PORT_VOICE_USB, 12000.0f);
    assert(tx_port_begin_block(&p, &rx) == TX_PORT_APPLIED && !p.dsp.config.cessb_on);
    /* Typed mailbox: an out-of-range kind word is rejected before any callback. */
    armed_port(&p, &calls, &c);
    unsigned calls_before = calls;
    atomic_store(&p.pending.words[11], 2u);
    atomic_store(&p.pending.sequence, atomic_load(&p.pending.sequence) + 2u);
    assert(tx_port_begin_block(&p, &rx) == TX_PORT_REJECTED && calls == calls_before);
    /* The inherited X6100 8x interpolation candidate never pairs with this lane. */
    armed_port(&p, &calls, &c);
    const unsigned oem_q = 1, oem_i = 2;
    tx = block(true, TX_PORT_VOICE_USB, 12000.0f);
    tx.interpolation_contract_verified = true;
    tx_port_begin_block(&p, &tx);
    assert(tx_port_interpolator(&p, &oem_q, &oem_q, &oem_i) == &oem_q);
    assert(tx_port_interpolator(&p, &oem_i, &oem_q, &oem_i) == &oem_i);
    /* Kind switch at an RX boundary: impulse latency 64 (BBFW) vs 32 (R13). */
    for (unsigned kind = 0; kind < 2; ++kind) {
        tx_dsp_config k = c;
        k.cessb_kind = kind ? TX_DSP_CESSB_BBFW_12K : TX_DSP_CESSB_R13;
        armed_port(&p, &calls, &k);
        tx_port_begin_block(&p, &tx);
        int first = -1;
        for (unsigned n = 0; n < 200; ++n) {
            float a = n == 0 ? 0.1f : 0.0f, b = 0;
            tx_port_iq(&p, &a, &b);
            if (first < 0 && hypot(a, b) > 0.02) first = (int)n;
        }
        assert(first == (kind ? 64 : 32));
    }
    puts("BBFW adapter path at 12 kHz: core equality, block splits {whole,16,192,odd}, "
         "OFF->ON->OFF toggles, PTT reset, bypass/interlock/off, 48 kHz refusal, TX freeze, "
         "mailbox, interpolator gate.");
}

int main(void) {
    bank_integrity();
    row_selection_and_validation();
    reference_model();
    linear_latency();
    resets();
    adapter_path();
    printf("BBFW lane tests passed; tx_dsp_state %zu bytes (lane %zu). Software plane only.\n",
           sizeof(tx_dsp_state), sizeof(tx_cessb_bbfw_state));
    return 0;
}
