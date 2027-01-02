#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdr_common.h"

/* CW decoder working on complex IQ near DC.  Text is a NUL-terminated string
 * in a fixed rolling buffer: once full, the oldest character is dropped and
 * the new one appended.  Threshold is in dB relative to the noise estimate. */
#define SDR_CW_DECODER_TEXT_SIZE 64u

void Sdr_CwDecoder_Init(void);
void Sdr_CwDecoder_SetEnabled(bool enabled);
void Sdr_CwDecoder_SetThresholdDb(float db);
void Sdr_CwDecoder_SetMode(SdrModulation mode);

/* Limit frequency search and tracking to the selected RX passband, in Hz
 * relative to the tuned carrier (DC). */
void Sdr_CwDecoder_SetPassband(int32_t low_hz, int32_t high_hz);

/* RX config changed (filter/fftdec/zoom): reset tracker, keep text/WPM. */
void Sdr_CwDecoder_NotifyConfigChanged(void);

/* Hardware ISR path: decimate one 12 kHz IQ block to 1.5 kHz and queue it. */
void Sdr_CwDecoder_FeedIq(const Sdr_IQ_Data *iq);

/* Reset the tracker/timing after a retune; text and learned speed are kept. */
void Sdr_CwDecoder_NotifyRetune(void);

float Sdr_CwDecoder_GetWpm(void);

/* Copy bytes from the 64-byte text window at `offset`; returns bytes copied. */
size_t Sdr_CwDecoder_ReadText(uint16_t offset, uint8_t *dst, size_t cap);
