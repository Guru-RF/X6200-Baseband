/* X6200 portable research adapter. No target hooks or OEM addresses.
 * Copyright (C) 2026 Guru-RF and the X6200-Baseband contributors.
 * GPL-3.0-or-later; retain attribution in NOTICE.
 */
#include "adapter.h"
#include <math.h>
#include <string.h>

_Static_assert(sizeof(float) == sizeof(uint32_t), "32-bit float serialization");
#if defined(__GNUC__)
_Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0),
               "configuration mailbox requires lock-free 32-bit atomics");
#endif

static uint32_t float_word(float value) {
    uint32_t word;
    memcpy(&word, &value, sizeof(word));
    return word;
}
static float word_float(uint32_t word) {
    float value;
    memcpy(&value, &word, sizeof(value));
    return value;
}

static void encode(const tx_dsp_config *c, uint32_t w[TX_PORT_CONFIG_WORDS]) {
    w[0] = float_word(c->sample_rate_hz);
    w[1] = float_word(c->filter_low_hz);
    w[2] = float_word(c->filter_high_hz);
    w[3] = c->compressor_on;
    w[4] = c->gate_on;
    w[5] = float_word(c->compressor_ratio);
    w[6] = float_word(c->threshold_db);
    w[7] = float_word(c->makeup_db);
    w[8] = c->cessb_on;
    w[9] = float_word(c->cessb_boost_db);
    w[10] = float_word(c->cessb_threshold);
    w[11] = (uint32_t)c->cessb_kind;
}
static bool decode(const uint32_t w[TX_PORT_CONFIG_WORDS], tx_dsp_config *c) {
    if (w[3] > 1 || w[4] > 1 || w[8] > 1 || w[11] > TX_DSP_CESSB_BBFW_12K) return false;
    *c = (tx_dsp_config){
        .sample_rate_hz = word_float(w[0]), .filter_low_hz = word_float(w[1]),
        .filter_high_hz = word_float(w[2]), .compressor_on = w[3] != 0,
        .gate_on = w[4] != 0, .compressor_ratio = word_float(w[5]),
        .threshold_db = word_float(w[6]), .makeup_db = word_float(w[7]),
        .cessb_on = w[8] != 0, .cessb_boost_db = word_float(w[9]),
        .cessb_threshold = word_float(w[10]),
        .cessb_kind = w[11] == TX_DSP_CESSB_BBFW_12K ? TX_DSP_CESSB_BBFW_12K : TX_DSP_CESSB_R13
    };
    return tx_dsp_valid_config(c);
}

static void reset(tx_port *p) {
    tx_dsp_reset(&p->dsp);
    tx_interpolation_reset(&p->interpolation);
}

bool tx_port_init(tx_port *p, const tx_dsp_config *baseline,
                  tx_port_filter_fn filter, void *context) {
    if (!p || !baseline || !filter || baseline->compressor_on || baseline->cessb_on ||
        !tx_dsp_valid_config(baseline)) return false;
    /* Initialization occurs before publication/processing starts. Atomic
     * objects are initialized explicitly rather than cleared with memset. */
    atomic_init(&p->pending.sequence, 0);
    for (unsigned n = 0; n < TX_PORT_CONFIG_WORDS; ++n)
        atomic_init(&p->pending.words[n], 0);
    if (!atomic_is_lock_free(&p->pending.sequence) ||
        !atomic_is_lock_free(&p->pending.words[0])) return false;
    p->baseline = *baseline;
    p->filter = filter;
    p->filter_context = context;
    p->block = (tx_port_block){0};
    p->consumed_sequence = p->applied = p->rejected = 0;
    p->lab_arm = 0;
    p->configured = p->customized_filter = p->have_block = false;
    tx_interpolation_init(&p->interpolation);
    return tx_dsp_configure(&p->dsp, baseline);
}

bool tx_port_publish(tx_port *p, const tx_dsp_config *c) {
    if (!p || !tx_dsp_valid_config(c)) return false;
    uint32_t words[TX_PORT_CONFIG_WORDS];
    encode(c, words);
    uint32_t sequence = atomic_load(&p->pending.sequence);
    if (sequence & 1u || sequence >= UINT32_MAX - 1u ||
        !atomic_compare_exchange_strong(&p->pending.sequence, &sequence, sequence + 1u))
        return false;
    for (unsigned n = 0; n < TX_PORT_CONFIG_WORDS; ++n)
        atomic_store(&p->pending.words[n], words[n]);
    atomic_store(&p->pending.sequence, sequence + 2u);
    return true;
}

static bool snapshot(tx_port *p, uint32_t *generation, tx_dsp_config *c) {
    uint32_t before = atomic_load(&p->pending.sequence);
    if (!before || before & 1u || before == p->consumed_sequence) return false;
    uint32_t words[TX_PORT_CONFIG_WORDS];
    for (unsigned n = 0; n < TX_PORT_CONFIG_WORDS; ++n)
        words[n] = atomic_load(&p->pending.words[n]);
    if (atomic_load(&p->pending.sequence) != before) return false;
    *generation = before;
    if (!decode(words, c)) {
        /* All public publications validate first. Detect corrupt mailbox data
         * without passing nonfinite/out-of-range values to an OEM callback. */
        p->consumed_sequence = before;
        ++p->rejected;
        return false;
    }
    return true;
}

tx_port_result tx_port_begin_block(tx_port *p, const tx_port_block *b) {
    if (!p || !b) return TX_PORT_REJECTED;
    if (!p->have_block || b->transmitting != p->block.transmitting ||
        b->mode != p->block.mode || b->sample_rate_hz != p->block.sample_rate_hz ||
        b->oem_compressor_bypassed != p->block.oem_compressor_bypassed ||
        b->interpolation_contract_verified != p->block.interpolation_contract_verified)
        reset(p);
    p->block = *b;
    p->have_block = true;
    if (p->lab_arm != TX_PORT_LAB_COOKIE) {
        if (p->configured) reset(p);
        p->configured = false;
        p->consumed_sequence = 0;
        if (!b->transmitting && p->customized_filter &&
            b->sample_rate_hz == p->baseline.sample_rate_hz) {
            if (!p->filter(p->filter_context, p->baseline.filter_low_hz,
                           p->baseline.filter_high_hz)) return TX_PORT_FILTER_FAILED;
            p->customized_filter = false;
            (void)tx_dsp_reconfigure(&p->dsp, &p->baseline);
            return TX_PORT_RESTORED;
        }
        return TX_PORT_IDLE;
    }
    if (b->transmitting) return TX_PORT_IDLE;
    uint32_t generation = 0;
    tx_dsp_config candidate;
    uint32_t rejected_before = p->rejected;
    if (!snapshot(p, &generation, &candidate))
        return p->rejected != rejected_before ? TX_PORT_REJECTED : TX_PORT_IDLE;
    /* Consume failed configurations once; the publisher can explicitly retry.
     * A transient rate mismatch waits for a matching RX block without consuming. */
    if (candidate.sample_rate_hz != b->sample_rate_hz) return TX_PORT_IDLE;
    p->consumed_sequence = generation;
    bool edges_changed = candidate.filter_low_hz != p->dsp.config.filter_low_hz ||
                         candidate.filter_high_hz != p->dsp.config.filter_high_hz;
    if (edges_changed && !p->filter(p->filter_context, candidate.filter_low_hz,
                                  candidate.filter_high_hz)) {
        ++p->rejected;
        return TX_PORT_FILTER_FAILED;
    }
    (void)tx_dsp_reconfigure(&p->dsp, &candidate); /* already validated */
    tx_interpolation_reset(&p->interpolation);
    p->customized_filter = candidate.filter_low_hz != p->baseline.filter_low_hz ||
                           candidate.filter_high_hz != p->baseline.filter_high_hz;
    p->configured = true;
    ++p->applied;
    return TX_PORT_APPLIED;
}

static bool voice_tx(tx_port *p) {
    if (!p) return false;
    if (p->lab_arm != TX_PORT_LAB_COOKIE) {
        if (p->configured) reset(p);
        p->configured = false;
        p->consumed_sequence = 0;
        return false;
    }
    return p->configured && p->have_block &&
        p->block.transmitting && p->block.sample_rate_hz == p->dsp.config.sample_rate_hz &&
        (p->block.mode == TX_PORT_VOICE_LSB || p->block.mode == TX_PORT_VOICE_USB);
}

void tx_port_audio(tx_port *p, float *sample) {
    if (sample && voice_tx(p) && p->block.oem_compressor_bypassed) {
        if (p->dsp.config.compressor_on &&
            (!isfinite(*sample) || fabsf(*sample) > 1.0e10f)) {
            reset(p); *sample = 0.0f; return;
        }
        *sample = tx_dsp_compress(&p->dsp, *sample);
    }
}
void tx_port_iq(tx_port *p, float *i, float *q) {
    if (i && q && voice_tx(p)) {
        if (p->dsp.config.cessb_on &&
            (!isfinite(*i) || !isfinite(*q) || fabsf(*i) > 1.0e10f || fabsf(*q) > 1.0e10f)) {
            reset(p); *i = *q = 0.0f; return;
        }
        tx_dsp_cessb(&p->dsp, p->block.mode == TX_PORT_VOICE_LSB, i, q);
    }
}
const void *tx_port_interpolator(tx_port *p, const void *oem_instance,
                                const void *oem_q, const void *oem_i) {
    if (!p) return oem_instance;
    return tx_interpolation_select(&p->interpolation, oem_instance,
                                   voice_tx(p) && p->dsp.config.cessb_on &&
                                   p->dsp.config.cessb_kind == TX_DSP_CESSB_R13 &&
                                   p->block.interpolation_contract_verified, oem_q, oem_i);
}
