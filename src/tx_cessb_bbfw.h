#ifndef X6200_TX_CESSB_BBFW_H
#define X6200_TX_CESSB_BBFW_H

/* Opt-in experimental 12 kHz CESSB lane: a per-sample port of App/SDR/sdr_cessb.c
 * from gdyuldin/x6200_bb_fw v1.1.1 (commit 5788664fa8727295f4b875f08e3e224925bf0492)
 * with its generated correction bank. Upstream material: GPL-3.0; see NOTICE.
 *
 * Upstream ordering: TX audio filter/compressor/clipper at 48 kHz, decimation
 * to 12 kHz, SSB modulator, THIS STAGE at 12 kHz, 12->24->48 kHz interpolation,
 * then the ALC at the FPGA boundary. The bank rows are designed at exactly
 * 12000 Hz, so every other rate is rejected rather than scaled. No X6200 OEM
 * stage carrying 12 kHz analytic SSB I/Q has been identified: a caller must
 * prove rate, sideband convention and amplitude units before using the lane.
 * Selected only through tx_dsp_config.cessb_kind; disabled by default.
 */
#include <stdbool.h>
#include <stdint.h>

#define TX_CESSB_BBFW_RATE_HZ 12000.0f
#define TX_CESSB_BBFW_TAPS 129u
#define TX_CESSB_BBFW_ROWS 21u            /* widths 2500..4500 Hz, 100 Hz steps */
#define TX_CESSB_BBFW_DELAY 64u           /* (TAPS - 1) / 2, the FIR group delay */
#define TX_CESSB_BBFW_MAX_BOOST_DB 6.0f   /* upstream level range 0..6 dB */

typedef struct {
    const float *coeffs;                  /* selected bank row; NULL if unprepared */
    /* Each correction sample is stored twice, TAPS apart, so the newest TAPS
     * samples are always contiguous (oldest first) without index wrapping. */
    float history_i[2u * TX_CESSB_BBFW_TAPS], history_q[2u * TX_CESSB_BBFW_TAPS];
    float delay_i[TX_CESSB_BBFW_DELAY], delay_q[TX_CESSB_BBFW_DELAY];
    uint32_t history_pos, delay_pos, nco_count, row;
    float nco_re, nco_im, band_cos, band_sin;
    float power_up, threshold;
    int sideband;                         /* 0 clean, 1 LSB, -1 USB */
} tx_cessb_bbfw_state;

/* Bank row for a passband width. Like upstream, the row width never exceeds
 * the request (floor) and a width above the bank uses its widest (4500 Hz)
 * row. Below 2500 Hz upstream silently bypasses; here this returns false and
 * such a configuration is rejected instead. */
bool tx_cessb_bbfw_row(float width_hz, uint32_t *row);
/* Rate exactly 12000 Hz, 0 <= low < high < 6000 Hz with a bank row, level
 * 0..6 dB (rejected, never clamped) and a finite positive clip threshold. */
bool tx_cessb_bbfw_valid(float rate_hz, float low_hz, float high_hz,
                         float boost_db, float threshold);
/* Select row, band-centre shift and level; resets all history. Invalid
 * arguments leave the state untouched and return false. */
bool tx_cessb_bbfw_prepare(tx_cessb_bbfw_state *state, float rate_hz,
                           float low_hz, float high_hz, float boost_db,
                           float threshold);
/* Deterministic unprepared state (processing is then a no-op). */
void tx_cessb_bbfw_clear(tx_cessb_bbfw_state *state);
/* Clear delay line, correction history, oscillator and sideband. */
void tx_cessb_bbfw_reset(tx_cessb_bbfw_state *state);
/* One complex sample in place. lower_sideband selects the negative-frequency
 * (LSB) convention shared with tx_dsp_cessb. Callers validate finiteness. */
void tx_cessb_bbfw_process(tx_cessb_bbfw_state *state, bool lower_sideband,
                           float *i, float *q);
/* Read-only bank row for verification; NULL when out of range. */
const float *tx_cessb_bbfw_bank_row(uint32_t row);

#endif
