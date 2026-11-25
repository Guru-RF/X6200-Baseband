/* Test-only helpers for host/ARM comparison. Never linked into the port object.
 * The synthetic ELF has no target hooks, vector table or X6200 memory map. */
#include "adapter.h"
#include <string.h>

static tx_port port;
static unsigned filter_calls;

static bool filter(void *context, float low, float high) {
    (void)context;
    ++filter_calls;
    return low >= 0 && high > low;
}

unsigned arm_test_init(void) {
    tx_dsp_config c = tx_dsp_defaults();
    c.sample_rate_hz = 48000;
    c.filter_low_hz = 300;
    filter_calls = 0;
    return tx_port_init(&port, &c, filter, 0);
}
void arm_test_arm(unsigned cookie) { port.lab_arm = cookie; }
unsigned arm_test_publish(unsigned variant) {
    tx_dsp_config c = tx_dsp_defaults();
    c.sample_rate_hz = 48000;
    c.filter_low_hz = variant ? 250 : 200;
    c.filter_high_hz = variant ? 3300 : 3000;
    c.compressor_on = c.cessb_on = true;
    c.compressor_ratio = variant ? 8 : 4;
    return tx_port_publish(&port, &c);
}
unsigned arm_test_begin(unsigned flags) {
    tx_port_block b = {
        .transmitting = (flags & 1) != 0,
        .mode = (flags & 4) ? TX_PORT_BYPASS : (flags & 2) ? TX_PORT_VOICE_LSB : TX_PORT_VOICE_USB,
        .sample_rate_hz = (flags & 8) ? 96000 : 48000,
        .oem_compressor_bypassed = (flags & 16) != 0
    };
    return tx_port_begin_block(&port, &b);
}
void arm_test_audio(float *sample) { tx_port_audio(&port, sample); }
void arm_test_iq(float *i, float *q) { tx_port_iq(&port, i, q); }
unsigned arm_test_read(unsigned field) {
    switch (field) {
    case 0: return port.configured;
    case 1: return port.applied;
    case 2: return port.rejected;
    case 3: return atomic_load(&port.pending.sequence);
    case 4: return filter_calls;
    case 5: return port.consumed_sequence;
    default: return 0;
    }
}
void arm_test_hold_publication(void) {
    atomic_fetch_or(&port.pending.sequence, 1u);
}
void arm_test_commit_publication(void) {
    uint32_t sequence = atomic_load(&port.pending.sequence);
    atomic_store(&port.pending.sequence, (sequence | 1u) + 1u);
}
