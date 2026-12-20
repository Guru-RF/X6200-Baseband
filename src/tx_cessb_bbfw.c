/* Per-sample port of App/SDR/sdr_cessb.c from gdyuldin/x6200_bb_fw v1.1.1
 * (https://github.com/gdyuldin/x6200_bb_fw, commit
 * 5788664fa8727295f4b875f08e3e224925bf0492, git blob 0263ec0ea74ac277a283f266f789511cf61a66e0),
 * with the Sdr_Nco_Init/SetStep/Step and Sdr_Db2Lin arithmetic of
 * App/SDR/sdr_common.h (git blob 790ff5468041f8b1bccb81f5a93933025382c0b5) inline.
 * Upstream author: Georgy Dyuldin. Upstream license: GPL-3.0 (LICENSE.txt is
 * the GNU GPL version 3 text; no "or later" grant was found), so this file is
 * distributed under GPL version 3. See LICENSE and NOTICE.
 *
 * Modifications (C) 2026 Guru-RF and the X6200-Baseband contributors:
 *  - one sample per call; a mirrored history replaces the 16-sample CMSIS
 *    arm_fir_f32 blocks (same causal FIR, accumulated oldest to newest);
 *  - private caller-owned state: no event bus, IRQ masking, logging or CMSIS;
 *  - configuration is validated and rejected, never clamped: rate exactly
 *    12 kHz, width inside the bank (upstream bypasses below 2500 Hz), level
 *    0..6 dB; the caller supplies the clip threshold (the repository default
 *    is bit-identical to upstream's +1 dB, expf(0.1151292546f));
 *  - a sideband change clears history, as in the inherited r13 lane;
 *  - disabled by default and selected only via tx_dsp_config.cessb_kind.
 * Arithmetic otherwise follows upstream: level = expf(dB * 0.1151292546f),
 * shift = 2*pi*0.5*(low+high)/12000, correction = w*scale - w, NCO step sign
 * +sin for LSB / -sin for USB, renormalisation every 2048 samples.
 */
#include "tx_cessb_bbfw.h"
#include "tx_cessb_bbfw_bank.h"
#include <math.h>
#include <stddef.h>
#include <string.h>

#define PI_F 3.14159265358979323846f /* == (float)M_PI used upstream */

_Static_assert(TX_CESSB_BBFW_TAPS == TX_CESSB_BBFW_BANK_TAPS, "bank tap count");
_Static_assert(TX_CESSB_BBFW_ROWS == TX_CESSB_BBFW_BANK_ROWS, "bank row count");
_Static_assert(TX_CESSB_BBFW_DELAY * 2u + 1u == TX_CESSB_BBFW_TAPS,
               "delay must equal the linear-phase FIR group delay");

bool tx_cessb_bbfw_row(float width_hz, uint32_t *row) {
    if (!row || !(width_hz >= (float)TX_CESSB_BBFW_BANK_MIN_WIDTH_HZ)) return false;
    if (width_hz > (float)TX_CESSB_BBFW_BANK_MAX_WIDTH_HZ)
        width_hz = (float)TX_CESSB_BBFW_BANK_MAX_WIDTH_HZ;
    /* Rounding down keeps the row's stopband edge W_tab/2 inside W_req/2. */
    uint32_t index = (uint32_t)((width_hz - (float)TX_CESSB_BBFW_BANK_MIN_WIDTH_HZ) /
                                (float)TX_CESSB_BBFW_BANK_WIDTH_STEP_HZ);
    *row = index < TX_CESSB_BBFW_BANK_ROWS ? index : TX_CESSB_BBFW_BANK_ROWS - 1u;
    return true;
}

bool tx_cessb_bbfw_valid(float rate_hz, float low_hz, float high_hz,
                         float boost_db, float threshold) {
    uint32_t row;
    return rate_hz == TX_CESSB_BBFW_RATE_HZ &&
        isfinite(low_hz) && isfinite(high_hz) && low_hz >= 0.0f && high_hz > low_hz &&
        high_hz < 0.5f * TX_CESSB_BBFW_RATE_HZ && tx_cessb_bbfw_row(high_hz - low_hz, &row) &&
        isfinite(boost_db) && boost_db >= 0.0f && boost_db <= TX_CESSB_BBFW_MAX_BOOST_DB &&
        isfinite(threshold) && threshold > 0.0f;
}

void tx_cessb_bbfw_reset(tx_cessb_bbfw_state *s) {
    memset(s->history_i, 0, sizeof(s->history_i));
    memset(s->history_q, 0, sizeof(s->history_q));
    memset(s->delay_i, 0, sizeof(s->delay_i));
    memset(s->delay_q, 0, sizeof(s->delay_q));
    s->history_pos = s->delay_pos = s->nco_count = 0;
    s->nco_re = 1.0f;
    s->nco_im = 0.0f;
    s->sideband = 0;
}

void tx_cessb_bbfw_clear(tx_cessb_bbfw_state *s) {
    memset(s, 0, sizeof(*s));
    s->coeffs = NULL;
    tx_cessb_bbfw_reset(s);
}

bool tx_cessb_bbfw_prepare(tx_cessb_bbfw_state *s, float rate_hz, float low_hz,
                           float high_hz, float boost_db, float threshold) {
    uint32_t row;
    if (!s || !tx_cessb_bbfw_valid(rate_hz, low_hz, high_hz, boost_db, threshold) ||
        !tx_cessb_bbfw_row(high_hz - low_hz, &row)) return false;
    float shift_hz = 0.5f * (low_hz + high_hz);
    float angle = 2.0f * PI_F * shift_hz / TX_CESSB_BBFW_RATE_HZ;
    tx_cessb_bbfw_clear(s); /* deterministic bytes, padding included */
    s->coeffs = tx_cessb_bbfw_coeffs[row];
    s->row = row;
    s->band_cos = cosf(angle);
    s->band_sin = sinf(angle);
    s->power_up = expf(boost_db * 0.1151292546f);
    s->threshold = threshold;
    tx_cessb_bbfw_reset(s);
    return true;
}

const float *tx_cessb_bbfw_bank_row(uint32_t row) {
    return row < TX_CESSB_BBFW_BANK_ROWS ? tx_cessb_bbfw_coeffs[row] : NULL;
}

void tx_cessb_bbfw_process(tx_cessb_bbfw_state *s, bool lower_sideband, float *i, float *q) {
    if (!s->coeffs) return;
    int sideband = lower_sideband ? 1 : -1;
    if (s->sideband != sideband) {
        if (s->sideband != 0) tx_cessb_bbfw_reset(s); /* no other sideband's tail */
        s->sideband = sideband;
    }
    float re = s->nco_re, im = s->nco_im;
    float zi = *i, zq = *q;
    /* Shift the passband centre to DC and apply the level. */
    float wi = (zi * re - zq * im) * s->power_up;
    float wq = (zi * im + zq * re) * s->power_up;
    /* The delay line carries the scaled signal the correction is added to. */
    uint32_t d = s->delay_pos;
    float delayed_i = s->delay_i[d], delayed_q = s->delay_q[d];
    s->delay_i[d] = wi;
    s->delay_q[d] = wq;
    s->delay_pos = d + 1u == TX_CESSB_BBFW_DELAY ? 0u : d + 1u;
    float magnitude = sqrtf(wi * wi + wq * wq);
    float scale = magnitude > s->threshold ? s->threshold / magnitude : 1.0f;
    uint32_t h = s->history_pos;
    s->history_i[h] = s->history_i[h + TX_CESSB_BBFW_TAPS] = wi * scale - wi;
    s->history_q[h] = s->history_q[h + TX_CESSB_BBFW_TAPS] = wq * scale - wq;
    s->history_pos = h + 1u == TX_CESSB_BBFW_TAPS ? 0u : h + 1u;
    /* Newest TAPS correction samples, oldest first. Rows are exactly
     * symmetric (tested), so CMSIS's time-reversed order equals the row. */
    const float *b = s->coeffs;
    const float *xi = s->history_i + h + 1u, *xq = s->history_q + h + 1u;
    float fi = 0.0f, fq = 0.0f;
    for (uint32_t k = 0; k < TX_CESSB_BBFW_TAPS; ++k) {
        fi += b[k] * xi[k];
        fq += b[k] * xq[k];
    }
    float oi = delayed_i + fi, oq = delayed_q + fq;
    /* Shift back with the same oscillator sample (conjugate). */
    *i = oi * re + oq * im;
    *q = oq * re - oi * im;
    float step_re = s->band_cos;
    float step_im = lower_sideband ? s->band_sin : -s->band_sin;
    float next_re = re * step_re - im * step_im;
    s->nco_im = re * step_im + im * step_re;
    s->nco_re = next_re;
    s->nco_count = (s->nco_count + 1u) & (2048u - 1u);
    if (s->nco_count == 0u) {
        float inverse = 1.0f / sqrtf(s->nco_re * s->nco_re + s->nco_im * s->nco_im);
        s->nco_re *= inverse;
        s->nco_im *= inverse;
    }
}
