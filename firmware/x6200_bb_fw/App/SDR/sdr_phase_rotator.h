#pragma once

#include <stdint.h>

/*
 * Voice phase rotator: four cascaded first-order all-pass sections at fixed
 * frequencies.  Runs in the TX audio ISR on a 48 kHz block, in place; the
 * caller resets the filter state between transmissions.
 */
void Sdr_PhaseRotator_Init(void);
void Sdr_PhaseRotator_Reset(void);
void Sdr_PhaseRotator_Process(float *audio, uint32_t size);
