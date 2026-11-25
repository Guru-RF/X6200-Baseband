/* Private descriptor selection must never alter OEM state or share histories. */
#include "tx_interpolation.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

int main(void) {
    const unsigned q_oem = 1, i_oem = 2, unknown = 3;
    tx_interpolation_bank bank, other;
    tx_interpolation_init(&bank);
    tx_interpolation_init(&other);
    const tx_interpolation_instance *q = tx_interpolation_select(&bank, &q_oem, true, &q_oem, &i_oem);
    const tx_interpolation_instance *i = tx_interpolation_select(&bank, &i_oem, true, &q_oem, &i_oem);
    assert((const void *)q != &q_oem && (const void *)i != &i_oem);
    assert(q != i && q->state != i->state && q->coefficients == i->coefficients);
    assert(q->factor == 8 && i->factor == 8 && q->phase_length == 8 && i->phase_length == 8);
    assert(tx_interpolation_select(&bank, &q_oem, false, &q_oem, &i_oem) == &q_oem);
    assert(tx_interpolation_select(&bank, &unknown, true, &q_oem, &i_oem) == &unknown);
    assert(tx_interpolation_select(&bank, &q_oem, true, NULL, &i_oem) == &q_oem);
    assert(tx_interpolation_select(&bank, &q_oem, true, &q_oem, NULL) == &q_oem);
    assert(tx_interpolation_select(&bank, &q_oem, true, &q_oem, &q_oem) == &q_oem);
    assert(tx_interpolation_select(&bank, NULL, true, NULL, &i_oem) == NULL);
    assert(tx_interpolation_select(NULL, &q_oem, true, &q_oem, &i_oem) == &q_oem);
    for (unsigned n = 0; n < 64; ++n) {
        assert(isfinite(q->coefficients[n]));
        assert(q->coefficients[n] == q->coefficients[63 - n]);
    }
    for (unsigned n = 0; n < 8; ++n) {
        q->state[n] = (float)(n + 1);
        assert(i->state[n] == 0.0f);
        i->state[n] = -(float)(n + 1);
        assert(other.history[0][n] == 0.0f && other.history[1][n] == 0.0f);
    }
    tx_interpolation_reset(&bank);
    for (unsigned n = 0; n < 8; ++n) assert(q->state[n] == 0.0f && i->state[n] == 0.0f);
    assert(q_oem == 1 && i_oem == 2 && unknown == 3);
    puts("Private interpolation selection/reset tests passed (no target ABI assumed).");
    return 0;
}
