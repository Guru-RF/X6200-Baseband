/* ctypes shim for tests/test_tx_output.py: runs a whole stimulus through the
 * production portable adapter path (tx_port_init/publish/begin_block/iq).
 * Copyright (C) 2026 Guru-RF and the X6200-Baseband contributors.
 * GPL-3.0-or-later; see LICENSE and NOTICE. Host test fixture only: it is not
 * part of the payload and implies no X6200 hook, register or hardware path.
 */
#include "adapter.h"
#include <stdint.h>

/* Deliberate faults the output checks must detect (negative controls). */
#define TX_OUTPUT_FAULT_STALE_PTT 1u      /* omit the key-up RX block between bursts */
#define TX_OUTPUT_FAULT_BLOCK_RESET 2u    /* lose DSP history at every block start */

enum {
    TX_OUTPUT_OK = 0,
    TX_OUTPUT_BAD_ARGUMENT = 1,
    TX_OUTPUT_INIT_FAILED = 2,
    TX_OUTPUT_PUBLISH_REJECTED = 3,
    TX_OUTPUT_NOT_APPLIED = 4
};

static tx_port port; /* about 9 KiB; kept off the caller's stack */

static bool accept_filter(void *context, float low_hz, float high_hz) {
    (void)context;
    return low_hz >= 0.0f && high_hz > low_hz;
}

/* Constants the Python checks compare measurements against. */
void tx_output_constants(uint32_t out[4]) {
    out[0] = TX_CESSB_BBFW_DELAY;
    out[1] = TX_DSP_DELAY;
    out[2] = TX_CESSB_BBFW_TAPS;
    out[3] = TX_DSP_FIR_TAPS;
}

/* settings: sample rate, filter low, filter high, cessb on (0/1), cessb kind,
 * boost dB, clip threshold. mode: tx_port_mode. Blocks are cut cyclically from
 * splits[]; with burst_length > 0 an RX (key-up) block separates bursts. */
int tx_output_run(const float settings[7], uint32_t mode, float block_rate_hz,
                  const uint32_t *splits, uint32_t n_splits, uint32_t burst_length,
                  uint32_t faults, const float *in_i, const float *in_q,
                  float *out_i, float *out_q, uint32_t n) {
    if (!settings || !splits || !n_splits || !in_i || !in_q || !out_i || !out_q ||
        mode > TX_PORT_VOICE_USB || (settings[4] != 0.0f && settings[4] != 1.0f))
        return TX_OUTPUT_BAD_ARGUMENT;
    for (uint32_t k = 0; k < n_splits; ++k)
        if (!splits[k]) return TX_OUTPUT_BAD_ARGUMENT;
    tx_dsp_config desired = tx_dsp_defaults();
    desired.sample_rate_hz = settings[0];
    desired.filter_low_hz = settings[1];
    desired.filter_high_hz = settings[2];
    desired.cessb_on = settings[3] != 0.0f;
    desired.cessb_kind = settings[4] != 0.0f ? TX_DSP_CESSB_BBFW_12K : TX_DSP_CESSB_R13;
    desired.cessb_boost_db = settings[5];
    desired.cessb_threshold = settings[6];
    tx_dsp_config baseline = desired;
    baseline.cessb_on = false;
    baseline.cessb_kind = TX_DSP_CESSB_R13;
    if (!tx_port_init(&port, &baseline, accept_filter, 0)) return TX_OUTPUT_INIT_FAILED;
    port.lab_arm = TX_PORT_LAB_COOKIE;
    if (!tx_port_publish(&port, &desired)) return TX_OUTPUT_PUBLISH_REJECTED;
    tx_port_block rx = {.transmitting = false, .mode = (tx_port_mode)mode,
                        .sample_rate_hz = desired.sample_rate_hz,
                        .oem_compressor_bypassed = true};
    if (tx_port_begin_block(&port, &rx) != TX_PORT_APPLIED) return TX_OUTPUT_NOT_APPLIED;
    tx_port_block tx = rx;
    tx.transmitting = true;
    tx.sample_rate_hz = block_rate_hz;
    rx.sample_rate_hz = block_rate_hz;
    uint32_t done = 0, split = 0;
    while (done < n) {
        uint32_t length = splits[split++ % n_splits];
        if (length > n - done) length = n - done;
        if (burst_length) {
            if (done && done % burst_length == 0 && !(faults & TX_OUTPUT_FAULT_STALE_PTT))
                (void)tx_port_begin_block(&port, &rx); /* key-up: hard reset */
            uint32_t to_boundary = burst_length - done % burst_length;
            if (length > to_boundary) length = to_boundary;
        }
        (void)tx_port_begin_block(&port, &tx);
        if (faults & TX_OUTPUT_FAULT_BLOCK_RESET) tx_dsp_reset(&port.dsp);
        for (uint32_t k = done; k < done + length; ++k) {
            out_i[k] = in_i[k];
            out_q[k] = in_q[k];
            tx_port_iq(&port, &out_i[k], &out_q[k]);
        }
        done += length;
    }
    return TX_OUTPUT_OK;
}
