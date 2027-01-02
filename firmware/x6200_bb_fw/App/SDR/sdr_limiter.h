#pragma once

#include <stdint.h>

/* Look-ahead peak limiter for the TX audio path. Runs in the audio ISR at
 * BOARD_AUDIO_SAMPLE_RATE_HZ, in place, on blocks of any size; one shared state
 * for the AM and NBFM modulators, reset on TX mode change and on leaving TX. */
void Sdr_Limiter_Init(void);
void Sdr_Limiter_Reset(void);
void Sdr_Limiter_Process(float *audio, uint32_t size);

/* Maximum |input| since the previous call, in dB; clears the accumulator.
 * Returns the dB floor when no peak was seen. */
float Sdr_Limiter_GetPeakHoldDb(void);