#ifndef TX_INTERPOLATION_H
#define TX_INTERPOLATION_H

#include <stdbool.h>
#include <stdint.h>

/* Candidate CMSIS layout inherited from X6100. The X6200 kernel ABI and
 * interpolation factor must be verified before integrating this module. */
typedef struct {
    uint8_t factor;
    uint8_t padding;
    uint16_t phase_length;
    const float *coefficients;
    float *state;
} tx_interpolation_instance;

/* Each adapter owns independent I/Q histories; nothing is shared across ports. */
typedef struct {
    tx_interpolation_instance descriptor[2]; /* Q then I */
    float history[2][8];
} tx_interpolation_bank;

/* Explicit descriptor identities eliminate all OEM address assumptions. Both
 * identities must be non-null and distinct. Only known, active calls select a
 * private descriptor; inactive/unknown/ambiguous calls pass through unchanged.
 * The eventual adapter owns the voice-TX gate, ABI checks and serialization.
 * No target hooks call this function in the current research project. */
void tx_interpolation_init(tx_interpolation_bank *bank);
const void *tx_interpolation_select(tx_interpolation_bank *bank,
                                    const void *oem_instance, bool active,
                                    const void *oem_q, const void *oem_i);
void tx_interpolation_reset(tx_interpolation_bank *bank);

#endif
