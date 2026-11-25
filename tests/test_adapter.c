/* Portable host integration at the X6200's observed 48kHz processing rate.
 * These checks exercise state/publication behavior, not target hook correctness
 * or equivalence of inherited fixed windows to X6100 DSP response. */
#include "adapter.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>

typedef struct {
    unsigned calls;
    float low, high;
    bool fail;
} filter_stub;

static bool set_filter(void *context, float low, float high) {
    filter_stub *f = context;
    ++f->calls;
    if (f->fail) return false;
    f->low = low;
    f->high = high;
    return true;
}

static tx_dsp_config baseline(void) {
    tx_dsp_config c = tx_dsp_defaults();
    c.sample_rate_hz = 48000.0f;
    c.filter_low_hz = 300.0f;
    return c;
}
static tx_dsp_config desired(void) {
    tx_dsp_config c = baseline();
    c.compressor_on = c.cessb_on = true;
    c.filter_low_hz = 200.0f;
    c.compressor_ratio = 4.0f;
    return c;
}
static bool same_config(const tx_dsp_config *a, const tx_dsp_config *b) {
    return a->sample_rate_hz == b->sample_rate_hz && a->filter_low_hz == b->filter_low_hz &&
        a->filter_high_hz == b->filter_high_hz && a->compressor_on == b->compressor_on &&
        a->gate_on == b->gate_on && a->compressor_ratio == b->compressor_ratio &&
        a->threshold_db == b->threshold_db && a->makeup_db == b->makeup_db &&
        a->cessb_on == b->cessb_on && a->cessb_boost_db == b->cessb_boost_db &&
        a->cessb_threshold == b->cessb_threshold;
}
static tx_port_block rx(void) {
    return (tx_port_block){.transmitting = false, .mode = TX_PORT_VOICE_USB,
        .sample_rate_hz = 48000.0f, .oem_compressor_bypassed = true};
}
static void assert_zero_histories(const tx_port *p) {
    for (unsigned n = 0; n < TX_DSP_FIR_TAPS; ++n)
        assert(p->dsp.correction_i[n] == 0 && p->dsp.correction_q[n] == 0);
    for (unsigned n = 0; n < TX_DSP_DELAY; ++n)
        assert(p->dsp.delay_i[n] == 0 && p->dsp.delay_q[n] == 0);
    for (unsigned n = 0; n < TX_DSP_COMP_WINDOW; ++n)
        assert(p->dsp.audio[n] == 0 && p->dsp.squares[n] == 0);
    for (unsigned n = 0; n < 8; ++n)
        assert(p->interpolation.history[0][n] == 0 && p->interpolation.history[1][n] == 0);
}

static void test_processing_and_transitions(void) {
    tx_port p;
    tx_dsp_config base = baseline(), config = desired();
    filter_stub f = {0};
    assert(tx_port_init(&p, &base, set_filter, &f));
    tx_port_block b = rx();
    assert(tx_port_publish(&p, &config));
    assert(p.lab_arm == 0 && !p.configured && p.applied == 0);
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE);
    assert(!p.configured && f.calls == 0);
    p.lab_arm = TX_PORT_LAB_COOKIE;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_APPLIED);
    assert(same_config(&p.dsp.config, &config) && f.calls == 1);
    assert(f.low == config.filter_low_hz && f.high == config.filter_high_hz);
    b.transmitting = true;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE);
    tx_dsp_state reference;
    assert(tx_dsp_configure(&reference, &config));
    for (unsigned n = 0; n < 2048; ++n) {
        float t = (float)n / 48000.0f;
        float audio = .004f * sinf(2.0f * 3.14159265f * 700.0f * t);
        float expected_audio = tx_dsp_compress(&reference, audio);
        tx_port_audio(&p, &audio);
        assert(audio == expected_audio);
        float i = 1.3f * cosf(2.0f * 3.14159265f * 1300.0f * t);
        float q = 1.3f * sinf(2.0f * 3.14159265f * 1300.0f * t);
        float expected_i = i, expected_q = q;
        tx_dsp_cessb(&reference, false, &expected_i, &expected_q);
        tx_port_iq(&p, &i, &q);
        assert(isfinite(i) && isfinite(q) && i == expected_i && q == expected_q);
    }
    const unsigned oem_q = 1, oem_i = 2;
    /* Even lab-armed CESSB TX never selects inherited 8x interpolation unless
     * the caller separately asserts the specific interpolation contract. */
    assert(tx_port_interpolator(&p, &oem_q, &oem_q, &oem_i) == &oem_q);
    b.interpolation_contract_verified = true; /* synthetic host contract only */
    tx_port_begin_block(&p, &b);
    const tx_interpolation_instance *private_q = tx_port_interpolator(&p, &oem_q, &oem_q, &oem_i);
    assert((const void *)private_q != &oem_q);
    private_q->state[0] = 5;

    tx_dsp_config changed = config;
    changed.filter_high_hz = 3300.0f;
    changed.compressor_ratio = 8.0f;
    assert(tx_port_publish(&p, &changed));
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE);
    assert(same_config(&p.dsp.config, &config) && p.applied == 1 && f.calls == 1);
    b.mode = TX_PORT_BYPASS; /* DATA/CW/AM/FM must be translated to bypass */
    tx_port_begin_block(&p, &b);
    assert_zero_histories(&p);
    float audio = .25f, i = 2, q = 3;
    tx_port_audio(&p, &audio); tx_port_iq(&p, &i, &q);
    assert(audio == .25f && i == 2 && q == 3);
    assert(tx_port_interpolator(&p, &oem_q, &oem_q, &oem_i) == &oem_q);
    b.mode = TX_PORT_VOICE_LSB;
    tx_port_begin_block(&p, &b);
    assert(tx_dsp_configure(&reference, &config));
    i = 2; q = 3;
    float expected_i = i, expected_q = q;
    tx_dsp_cessb(&reference, true, &expected_i, &expected_q);
    tx_port_iq(&p, &i, &q);
    assert(i == expected_i && q == expected_q);
    b.oem_compressor_bypassed = false;
    tx_port_begin_block(&p, &b);
    audio = .25f; tx_port_audio(&p, &audio); assert(audio == .25f);
    b.transmitting = false;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_APPLIED);
    assert(same_config(&p.dsp.config, &changed) && p.applied == 2 && f.calls == 2);
    assert_zero_histories(&p);

    b.transmitting = true;
    tx_port_begin_block(&p, &b);
    p.interpolation.history[1][0] = 9;
    p.lab_arm = 0; /* live interlock bypasses without waiting for next block */
    i = 2; q = 3; tx_port_iq(&p, &i, &q);
    assert(i == 2 && q == 3 && !p.configured);
    assert_zero_histories(&p);
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE && f.calls == 2);
    b.transmitting = false;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_RESTORED);
    assert(f.calls == 3 && f.low == base.filter_low_hz && f.high == base.filter_high_hz);
    assert(!p.configured && !p.customized_filter);
    p.lab_arm = TX_PORT_LAB_COOKIE;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_APPLIED);
    assert(same_config(&p.dsp.config, &changed) && f.calls == 4);
    b.transmitting = true; b.oem_compressor_bypassed = true;
    tx_port_begin_block(&p, &b);
    p.interpolation.history[0][0] = 10;
    audio = NAN; tx_port_audio(&p, &audio);
    assert(audio == 0); assert_zero_histories(&p);
    p.interpolation.history[1][0] = 20;
    i = 1; q = INFINITY; tx_port_iq(&p, &i, &q);
    assert(i == 0 && q == 0); assert_zero_histories(&p);
    p.interpolation.history[1][0] = 30;
    i = 1.0e11f; q = 0; tx_port_iq(&p, &i, &q);
    assert(i == 0 && q == 0); assert_zero_histories(&p);
    p.lab_arm = 0;
    b.transmitting = false; b.sample_rate_hz = 96000;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE && f.calls == 4);
    b.sample_rate_hz = 48000;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_RESTORED && f.calls == 5);
}

static void test_publication_failures(void) {
    tx_port p;
    tx_dsp_config base = baseline(), c = desired();
    filter_stub f = {0};
    assert(!tx_port_init(NULL, &base, set_filter, &f));
    assert(!tx_port_init(&p, &c, set_filter, &f));
    assert(tx_port_init(&p, &base, set_filter, &f));
    assert(!tx_port_publish(&p, NULL));
    c.filter_high_hz = NAN;
    assert(!tx_port_publish(&p, &c));
    assert(atomic_load(&p.pending.sequence) == 0);
    c = desired();
    assert(tx_port_publish(&p, &c));
    tx_port_block b = rx();
    p.lab_arm = TX_PORT_LAB_COOKIE;
    b.sample_rate_hz = 12500;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE && !p.configured && f.calls == 0);
    b.sample_rate_hz = 48000;
    /* An in-progress transaction cannot change the DSP or invoke a callback. */
    atomic_store(&p.pending.sequence, 3);
    assert(!tx_port_publish(&p, &c));
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE && !p.configured && f.calls == 0);
    atomic_store(&p.pending.sequence, 4);
    f.fail = true;
    assert(tx_port_begin_block(&p, &b) == TX_PORT_FILTER_FAILED && !p.configured);
    assert(f.calls == 1 && p.rejected == 1);
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE && f.calls == 1);
    f.fail = false;
    assert(tx_port_publish(&p, &c));
    assert(tx_port_begin_block(&p, &b) == TX_PORT_APPLIED);
    assert(p.applied == 1 && f.calls == 2);
    b.transmitting = true; b.sample_rate_hz = 96000;
    tx_port_begin_block(&p, &b);
    float i = 2, q = 3, audio = .2f;
    tx_port_audio(&p, &audio); tx_port_iq(&p, &i, &q);
    assert(i == 2 && q == 3 && audio == .2f);
    /* Corrupt boolean encoding is rejected before any OEM operation. */
    b = rx();
    atomic_store(&p.pending.words[3], 2);
    atomic_store(&p.pending.sequence, 8);
    assert(tx_port_begin_block(&p, &b) == TX_PORT_REJECTED && f.calls == 2);
    assert(tx_port_begin_block(&p, &b) == TX_PORT_IDLE && f.calls == 2);
    assert(p.rejected == 2);
    atomic_store(&p.pending.sequence, UINT32_MAX - 1u);
    assert(!tx_port_publish(&p, &c));
}

typedef struct {
    tx_port *port;
    tx_dsp_config choices[2];
    _Atomic bool done;
} publisher;
static void *publish_many(void *context) {
    publisher *pub = context;
    for (unsigned n = 0; n < 10000; ++n)
        assert(tx_port_publish(pub->port, &pub->choices[n & 1u]));
    atomic_store(&pub->done, true);
    return NULL;
}
static void test_concurrent_publication(void) {
    tx_port p;
    tx_dsp_config base = baseline();
    filter_stub f = {0};
    assert(tx_port_init(&p, &base, set_filter, &f));
    p.lab_arm = TX_PORT_LAB_COOKIE;
    publisher pub = {.port = &p, .choices = {desired(), desired()}};
    atomic_init(&pub.done, false);
    pub.choices[1].filter_low_hz = 250;
    pub.choices[1].filter_high_hz = 3200;
    pub.choices[1].compressor_ratio = 7;
    pub.choices[1].threshold_db = -61;
    pub.choices[1].makeup_db = 8;
    pub.choices[1].cessb_boost_db = 2;
    pub.choices[1].gate_on = false;
    pthread_t thread;
    assert(pthread_create(&thread, NULL, publish_many, &pub) == 0);
    tx_port_block b = rx();
    do {
        tx_port_result result = tx_port_begin_block(&p, &b);
        if (result == TX_PORT_APPLIED)
            assert(same_config(&p.dsp.config, &pub.choices[0]) ||
                   same_config(&p.dsp.config, &pub.choices[1]));
    } while (!atomic_load(&pub.done));
    assert(pthread_join(thread, NULL) == 0);
    tx_port_begin_block(&p, &b);
    assert(p.configured && same_config(&p.dsp.config, &pub.choices[1]));
    assert(p.rejected == 0);
}

int main(void) {
    test_processing_and_transitions();
    test_publication_failures();
    test_concurrent_publication();
    puts("Portable 48kHz adapter/publication/transition tests passed; target hooks unconnected.");
    return 0;
}
