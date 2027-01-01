#!/usr/bin/env python3
"""
Generate the RDS decoder's filters for the x6200 SDR firmware.

RDS is a data signal on a suppressed 57 kHz subcarrier in the multiplex of an FM
broadcast station: 1187.5 bit/s, each bit sent as two opposite half-bit pulses
(biphase), shaped so that nothing is left beyond 2375 Hz from the subcarrier.

It writes App/SDR/sdr_rds_filters.h with:

  * sdr_rds_band_i/q_coeffs[]  complex band filter at 57 kHz, 192 -> 24 kHz.
    Real multiplex in, the subcarrier's baseband out. A low-pass moved up to
    57 kHz: only what the decimation by 8 would fold onto the data has to be
    stopped, the bands between are left to the symbol filter.
  * sdr_rds_turn_cos/sin[]     where 57 kHz stands at each 24 kHz sample, to turn
    the subcarrier back to 0 Hz. Each step is 3/8 of a turn, so it repeats after 8.
  * sdr_rds_symbol_coeffs[]    matched filter for one biphase bit, at 24 kHz. It
    also stops the stereo sidebands, whose upper edge is 4 kHz below the
    subcarrier.

All arrays run from the oldest sample to the newest.

Examples:

    python3 tools/gen_rds_filters.py
    python3 tools/gen_rds_filters.py --band-taps 40 --symbol-taps 60
"""

from __future__ import annotations

import argparse
from fractions import Fraction
from pathlib import Path

import numpy as np
from scipy import signal

TOOLS_DIR = Path(__file__).resolve().parent
ROOT_DIR = TOOLS_DIR.parent

FS_IN = 192000.0
DECIM = 8
FS_OUT = FS_IN / DECIM
SUBCARRIER_HZ = 57000.0
BIT_RATE = 1187.5
DATA_EDGE_HZ = 2.0 * BIT_RATE  # the shaping's null
STEREO_EDGE_HZ = 4000.0        # 57 kHz minus the 53 kHz top of the multiplex
TURN_SIZE = Fraction(int(SUBCARRIER_HZ), int(FS_OUT)).denominator


def format_float(value: float) -> str:
    """Format a float as a C float literal."""
    text = f"{float(value):.9g}"
    if "." not in text and "e" not in text and "E" not in text:
        text += ".0"
    return text + "f"


def format_array(values: np.ndarray, indent: str = "    ") -> str:
    """Format a numpy array as a C initializer list."""
    return ",\n".join(indent + format_float(v) for v in values) + ","


def response(coefficients: np.ndarray, freqs_hz: np.ndarray, fs_hz: float) -> np.ndarray:
    """Magnitude response at the given frequencies (negative ones included)."""
    n = np.arange(len(coefficients))
    return np.abs(np.exp(-2j * np.pi * np.outer(freqs_hz / fs_hz, n)) @ coefficients)


def design_band(taps: int) -> np.ndarray:
    """Low-pass prototype: flat over the data, closed where decimation folds."""
    bands = [0.0, DATA_EDGE_HZ]
    for k in range(1, DECIM // 2 + 1):
        bands += [k * FS_OUT - DATA_EDGE_HZ, min(k * FS_OUT + DATA_EDGE_HZ, FS_IN / 2)]
    stops = DECIM // 2
    return signal.remez(taps, bands, [1.0] + [0.0] * stops,
                        weight=[1.0] + [20.0] * stops, fs=FS_IN, maxiter=200)


def band_alias_db(prototype: np.ndarray) -> float:
    """Worst leak of a folding band, in dB below the data."""
    worst = 0.0
    for k in range(1, DECIM // 2 + 1):
        f = np.linspace(k * FS_OUT - DATA_EDGE_HZ,
                        min(k * FS_OUT + DATA_EDGE_HZ, FS_IN / 2), 481)
        worst = max(worst, response(prototype, f, FS_IN).max())
    return 20.0 * np.log10(worst / response(prototype, np.array([0.0]), FS_IN)[0])


def symbol_target(f_hz: np.ndarray) -> np.ndarray:
    """Spectrum of one shaped biphase bit, peak near 1."""
    shaping = np.cos(np.pi * f_hz / (4.0 * BIT_RATE))
    biphase = np.sin(np.pi * f_hz / (2.0 * BIT_RATE))
    return np.where(f_hz <= DATA_EDGE_HZ, shaping * biphase, 0.0)


def design_symbol(taps: int) -> np.ndarray:
    """Odd-symmetric least-squares fit of the matched filter."""
    grid = (
        (np.linspace(0.0, DATA_EDGE_HZ, 300), 1.0),
        (np.linspace(DATA_EDGE_HZ, STEREO_EDGE_HZ, 120)[1:], 0.3),
        (np.linspace(STEREO_EDGE_HZ, FS_OUT / 2, 700), 12.0),
    )
    f = np.concatenate([g[0] for g in grid])
    w = np.concatenate([np.full(len(g[0]), g[1]) for g in grid])
    t = np.arange(taps // 2) + 0.5
    basis = 2.0 * np.sin(2.0 * np.pi * np.outer(f / FS_OUT, t))
    half, *_ = np.linalg.lstsq(basis * w[:, None], symbol_target(f) * w, rcond=None)
    return np.concatenate([-half[::-1], half])


def symbol_stop_db(symbol: np.ndarray) -> float:
    """Worst leak beyond the stereo edge, in dB below the filter's peak."""
    f = np.linspace(0.0, FS_OUT / 2, 4801)
    mag = response(symbol, f, FS_OUT)
    return 20.0 * np.log10(mag[f >= STEREO_EDGE_HZ].max() / mag.max())


def symbol_loss_db(symbol: np.ndarray) -> float:
    """Loss against the ideal matched filter in white noise."""
    f = np.linspace(0.0, FS_OUT / 2, 4801)
    want = symbol_target(f)
    mag = response(symbol, f, FS_OUT)
    gain = np.sum(want * mag) ** 2 / (np.sum(want ** 2) * np.sum(mag ** 2))
    return -10.0 * np.log10(gain)


def build_header(prototype: np.ndarray, symbol: np.ndarray) -> str:
    """Build the C header contents."""
    taps = len(prototype)
    angle = 2.0 * np.pi * SUBCARRIER_HZ / FS_IN * (np.arange(taps) - (taps - 1) / 2.0)
    turn = 2.0 * np.pi * SUBCARRIER_HZ / FS_OUT * np.arange(TURN_SIZE)

    def array(name: str, size: str, values: np.ndarray) -> list[str]:
        values = np.where(np.abs(values) < 1e-12, 0.0, values)
        return [f"static const float {name}[{size}] = {{", format_array(values), "};", ""]

    lines = [
        "#pragma once",
        "",
        "/*",
        " * RDS decoder filters: the 57 kHz data subcarrier of an FM broadcast station.",
        " * Generated by tools/gen_rds_filters.py. Do not edit by hand.",
        " *",
        f" * Band filter     : {taps} taps at {FS_IN:g} Hz, out at {FS_OUT:g} Hz,",
        f" *                   folding bands {band_alias_db(prototype):.1f} dB",
        f" * Symbol filter   : {len(symbol)} taps at {FS_OUT:g} Hz,",
        f" *                   beyond {STEREO_EDGE_HZ:g} Hz {symbol_stop_db(symbol):.1f} dB,",
        f" *                   {symbol_loss_db(symbol):.3f} dB off the ideal matched filter",
        " *",
        " * All arrays run from the oldest sample to the newest.",
        " */",
        "",
        f"#define SDR_RDS_DECIM       {DECIM}u",
        f"#define SDR_RDS_TURN_SIZE   {TURN_SIZE}u",
        f"#define SDR_RDS_BAND_TAPS   {taps}u",
        f"#define SDR_RDS_SYMBOL_TAPS {len(symbol)}u",
        "",
        "/* 57 kHz band filter, real part and imaginary part. */",
        *array("sdr_rds_band_i_coeffs", "SDR_RDS_BAND_TAPS", prototype * np.cos(angle)),
        *array("sdr_rds_band_q_coeffs", "SDR_RDS_BAND_TAPS", -prototype * np.sin(angle)),
        "/* Where 57 kHz stands at each band filter output. */",
        *array("sdr_rds_turn_cos", "SDR_RDS_TURN_SIZE", np.cos(turn)),
        *array("sdr_rds_turn_sin", "SDR_RDS_TURN_SIZE", np.sin(turn)),
        "/* Matched filter for one biphase bit. */",
        *array("sdr_rds_symbol_coeffs", "SDR_RDS_SYMBOL_TAPS", symbol),
    ]
    return "\n".join(lines[:-1]) + "\n"


def main() -> None:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--band-taps", type=int, default=32)
    parser.add_argument("--symbol-taps", type=int, default=48)
    parser.add_argument("-o", "--output", type=Path,
                        default=ROOT_DIR / "App/SDR/sdr_rds_filters.h")
    args = parser.parse_args()

    if args.band_taps <= DECIM:
        raise ValueError("--band-taps must be greater than the decimation")
    if args.symbol_taps < 2 or args.symbol_taps % 2:
        raise ValueError("--symbol-taps must be even")

    prototype = design_band(args.band_taps)
    symbol = design_symbol(args.symbol_taps)
    print("RDS filter parameters:")
    print(f"  Band filter     : {args.band_taps} taps, "
          f"folding bands {band_alias_db(prototype):.1f} dB")
    print(f"  Symbol filter   : {args.symbol_taps} taps, "
          f"beyond {STEREO_EDGE_HZ:g} Hz {symbol_stop_db(symbol):.1f} dB, "
          f"{symbol_loss_db(symbol):.3f} dB off the ideal matched filter")
    args.output.write_text(build_header(prototype, symbol), encoding="utf-8")
    print(f"Wrote {args.output}")


if __name__ == "__main__":
    main()
