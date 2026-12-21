#!/usr/bin/env python3
"""Generate the CoFi-Lite ERB/iERB projection tables for the NR front-end.

The model operates on a 24 kHz, 1024-point FFT with ``low_lim``/``high_lim``
from the exported artifact (``core_int8_v10_1970``).  Bins below ``low_lim``
pass through unchanged; the remaining bins are merged into ``erb_subband_2``
triangular ERB bands.  Only the non-zero triangular taps are stored, packed per
band; the transpose needed to expand the network's mask back to FFT bins reuses
the same weights.

The C tables land in ``App/SDR/sdr_nr_tables.{c,h}`` as ``const`` flash data.
"""

import argparse
import os

import numpy as np

LOW_LIM = 1970
HIGH_LIM = 6000
NFFT = 1024
FS = 24000.0
ERB_SUBBAND_NUM = 129


def hz2erb(freq_hz):
    return 21.4 * np.log10(0.00437 * freq_hz + 1.0)


def erb2hz(erb_f):
    return (10.0 ** (erb_f / 21.4) - 1.0) / 0.00437


def build():
    erb_subband_1 = round(LOW_LIM / FS * NFFT)
    erb_subband_2 = ERB_SUBBAND_NUM - erb_subband_1
    n_freq = NFFT // 2 + 1
    n_bins = min(n_freq, round(HIGH_LIM * NFFT / FS) + 1)

    erb_low = hz2erb(LOW_LIM)
    erb_high = hz2erb(HIGH_LIM)
    erb_points = np.linspace(erb_low, erb_high, erb_subband_2)
    bins = np.round(erb2hz(erb_points) / FS * NFFT).astype(np.int32)

    erb_filters = np.zeros([erb_subband_2, n_bins], dtype=np.float32)
    erb_filters[0, bins[0]:bins[1]] = \
        (bins[1] - np.arange(bins[0], bins[1]) + 1e-12) / (bins[1] - bins[0] + 1e-12)
    for i in range(erb_subband_2 - 2):
        erb_filters[i + 1, bins[i]:bins[i + 1]] = \
            (np.arange(bins[i], bins[i + 1]) - bins[i] + 1e-12) / (bins[i + 1] - bins[i] + 1e-12)
        erb_filters[i + 1, bins[i + 1]:bins[i + 2]] = \
            (bins[i + 2] - np.arange(bins[i + 1], bins[i + 2]) + 1e-12) / (bins[i + 2] - bins[i + 1] + 1e-12)
    erb_filters[-1, bins[-2]:bins[-1] + 1] = \
        1.0 - erb_filters[-2, bins[-2]:bins[-1] + 1]

    erb_fb = np.abs(erb_filters[:, erb_subband_1:]).astype(np.float32)
    ierb = erb_fb.T.copy()

    return erb_subband_1, erb_subband_2, n_bins, bins, erb_fb, ierb


def float_literal(v):
    s = f"{v:.9g}"
    if "." not in s and "e" not in s and "E" not in s:
        s += ".0"
    return s + "f"


def emit_flat_floats(f, name, vec):
    f.write(f"const float {name}[{len(vec)}] = {{\n")
    vals = [float_literal(v) for v in vec]
    for i in range(0, len(vals), 8):
        f.write("    " + ", ".join(vals[i:i + 8]) + ",\n")
    f.write("};\n\n")


def emit_u16(f, name, vec):
    f.write(f"const uint16_t {name}[{len(vec)}] = {{\n    ")
    f.write(", ".join(f"{int(v)}u" for v in vec))
    f.write("\n};\n\n")


def pack_bands(erb_fb, bins, sub1):
    """Pack each band's triangular support contiguously: the weights for band
    ``b`` occupy ``[off[b], off[b+1])`` and map to bins ``bins[b-1] ... bins[b+1]``
    (the first band starts at the low limit, the last ends at the high limit).
    The transpose used for the inverse needs no separate copy."""
    rel = bins - sub1
    bands, cols = erb_fb.shape
    weights = []
    off = [0]
    for b in range(bands):
        lo = int(rel[b - 1]) if b > 0 else 0
        hi = int(rel[b + 1]) if b + 1 < bands else cols
        weights.extend(erb_fb[b, lo:hi])
        off.append(len(weights))
    return np.asarray(weights, dtype=np.float32), np.asarray(off, dtype=np.uint16)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--outdir", default=os.path.join(
        os.path.dirname(__file__), "..", "App", "SDR"))
    args = ap.parse_args()

    sub1, sub2, n_bins, bins, erb_fb, ierb = build()

    assert sub1 == 84, sub1
    assert sub2 == 45, sub2
    assert n_bins == 257, n_bins
    assert bins[0] == 84 and bins[-1] == 256, (bins[0], bins[-1])
    assert erb_fb.shape == (45, 173), erb_fb.shape

    erb_w, erb_off = pack_bands(erb_fb, bins, sub1)
    assert int(erb_off[-1]) == len(erb_w)
    assert np.array_equal(erb_fb.T, ierb)

    h_path = os.path.join(args.outdir, "sdr_nr_tables.h")
    c_path = os.path.join(args.outdir, "sdr_nr_tables.c")

    with open(h_path, "w") as f:
        f.write("""#pragma once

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

#define SDR_NR_ERB_PASS_BINS %du
#define SDR_NR_ERB_BANDS     %du
#define SDR_NR_ERB_HI_BINS   %du
#define SDR_NR_ERB_FEAT_BINS (SDR_NR_ERB_PASS_BINS + SDR_NR_ERB_BANDS)
#define SDR_NR_FREQ_BINS     (SDR_NR_ERB_PASS_BINS + SDR_NR_ERB_HI_BINS)
#define SDR_NR_LFB_BINS      85u

extern const float    Sdr_Nr_ErbW[];
extern const uint16_t Sdr_Nr_ErbOff[SDR_NR_ERB_BANDS + 1u];
extern const uint16_t Sdr_Nr_ErbBins[SDR_NR_ERB_BANDS];
""" % (sub1, sub2, erb_fb.shape[1]))

    with open(c_path, "w") as f:
        f.write("/* Generated by tools/gen_nr_tables.py, do not edit. */\n")
        f.write('#include "sdr_nr_tables.h"\n\n')
        emit_flat_floats(f, "Sdr_Nr_ErbW", erb_w)
        emit_u16(f, "Sdr_Nr_ErbOff", erb_off)
        emit_u16(f, "Sdr_Nr_ErbBins", bins)

    print(f"wrote {h_path} and {c_path}")
    print(f"pass={sub1} bands={sub2} bins={n_bins} erb_fb={erb_fb.shape} "
          f"packed={len(erb_w)} floats")
    print("bins:", " ".join(str(int(b)) for b in bins))


if __name__ == "__main__":
    main()