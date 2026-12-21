#pragma once

#include <stdint.h>

/*
 * CoFi-Lite ERB projection tables for the NR front-end, tied to the exported
 * core artifact (24 kHz, 1024-point FFT, 1970..6000 Hz). Bins below the low
 * limit pass through; the rest are merged into the triangular bands below.
 *
 * The triangular bank is stored once, packed: band b's weights are the
 * contiguous slice [ErbOff[b], ErbOff[b+1]) of ErbW, mapping onto FFT bins
 * ErbBins[b-1] ... ErbBins[b+1]. The inverse expansion uses the same weights.
 */

#define SDR_NR_ERB_PASS_BINS 84u
#define SDR_NR_ERB_BANDS     45u
#define SDR_NR_ERB_HI_BINS   173u
#define SDR_NR_ERB_FEAT_BINS (SDR_NR_ERB_PASS_BINS + SDR_NR_ERB_BANDS)
#define SDR_NR_FREQ_BINS     (SDR_NR_ERB_PASS_BINS + SDR_NR_ERB_HI_BINS)
#define SDR_NR_LFB_BINS      85u

extern const float    Sdr_Nr_ErbW[];
extern const uint16_t Sdr_Nr_ErbOff[SDR_NR_ERB_BANDS + 1u];
extern const uint16_t Sdr_Nr_ErbBins[SDR_NR_ERB_BANDS];
