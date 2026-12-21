#!/usr/bin/env python3
"""
Generate SDR SSB channel filter coefficients (delay line plus Hilbert).

The filter is the analytic single-sideband filter built as a complex FIR:

    h[n] = delta[n - delay] + j * hilbert[n]

It is obtained by taking a real half-band low-pass prototype centered at fs/4
and modulating it by exp(j*2*pi*(fs/4)*n/fs) = j^n.  For an odd-length
prototype whose even-offset taps are zero, the modulation puts the center tap
on the real axis (a pure delay line) and the odd-offset taps on the imaginary
axis (the Hilbert transformer).  The prototype is designed with the Remez
exchange algorithm; the nominally-zero even-offset taps are cleared so the
delay line is exact.

Configuration:

  * fs_hz       - sample rate;
  * order       - prototype order N (num_taps = N + 1, must be 8*k + 1);
  * f_pass_hz   - lower passband edge (the transition spans 0 .. f_pass_hz
                  and fs/2 - f_pass_hz .. fs/2);
  * atten_db    - target mirror rejection (reporting only);
  * ripple_db   - target passband ripple, upper bound (reporting only).

Coefficients are stored compressed in natural order:

    sdr_ssb_coeffs[m] = Im(h)[2*m + 1]     (odd taps)

The complex gain is 2 on the selected sideband: the delay tap is 1 and the
Hilbert part has unit magnitude.
"""

from pathlib import Path

import numpy as np
import scipy.signal as sig

OUTPUT_PATH = Path(__file__).resolve().parent.parent / "App/SDR/sdr_channel_filters.h"

REMEZ_MAXITER = 5000
REMEZ_GRID_DENSITY = 32

FILTERS = [
    {
        "name": "sdr_ssb",
        "fs_hz": 12000,
        "order": 496,
        "shift_div": 4,
        "f_pass_hz": 57.0,
        "atten_db": 80.0,
        "ripple_db": 0.020,
        "note": "SSB analytic channel filter: delay line plus Hilbert",
    },
]


def validate_config(cfg: dict) -> int:
    """Return the prototype delay (num_taps - 1) / 2, checking the layout."""
    if cfg.get("shift_div", 4) != 4:
        raise ValueError(
            f"{cfg['name']}: shift_div must be 4 for alternating re/im taps"
        )

    order = int(cfg["order"])
    num_taps = order + 1
    if num_taps < 5 or num_taps % 2 == 0:
        raise ValueError(f"{cfg['name']}: num_taps must be odd and at least 5")

    delay = (num_taps - 1) // 2
    # The carrier j^n must be +1 at the center tap, and the Hilbert taps must
    # land on odd indices for the compressed storage layout.
    if delay % 4 != 0:
        raise ValueError(
            f"{cfg['name']}: delay {delay} must be a multiple of 4 "
            "(num_taps must be 8*k + 1)"
        )

    fs = float(cfg["fs_hz"])
    f_pass = float(cfg["f_pass_hz"])
    if not (0.0 < f_pass < 0.25 * fs):
        raise ValueError(
            f"{cfg['name']}: require 0 < f_pass_hz < fs/4 "
            f"(fs/4={0.25 * fs:g} Hz)"
        )

    return delay


def format_float(x: float) -> str:
    s = f"{float(x):.9g}"
    if "." not in s and "e" not in s and "E" not in s:
        s += ".0"
    return s + "f"


def format_array(values: np.ndarray, indent: str = "    ") -> str:
    return ",\n".join(indent + format_float(v) for v in values) + ","


def measure_analytic(cfg: dict, hc: np.ndarray) -> dict:
    fs = float(cfg["fs_hz"])
    f_pass = float(cfg["f_pass_hz"])
    w, h = sig.freqz(hc, 1.0, worN=262144, whole=True, fs=fs)
    w = w - 0.5 * fs
    h = np.fft.fftshift(h)
    mag = np.abs(h)

    pass_mask = (w >= f_pass) & (w <= 0.5 * fs - f_pass)
    pass_max = float(np.max(mag[pass_mask]))
    pass_min = float(np.min(mag[pass_mask]))
    pass_ripple_db = 20.0 * np.log10(pass_max / pass_min)

    # Negative frequencies that fold into the selected sideband.
    mirror_mask = (w <= -f_pass) & (w >= -0.5 * fs + f_pass)
    mirror_max = float(np.max(mag[mirror_mask]))
    mirror_atten_db = -20.0 * np.log10(mirror_max / pass_max)

    return {
        "pass_lo_hz": f_pass,
        "pass_hi_hz": 0.5 * fs - f_pass,
        "transition_hz": 2.0 * f_pass,
        "pass_max": pass_max,
        "pass_ripple_db": pass_ripple_db,
        "mirror_atten_db": mirror_atten_db,
    }


def design_hilbert(cfg: dict) -> dict:
    fs = float(cfg["fs_hz"])
    delay = validate_config(cfg)
    order = int(cfg["order"])
    num_taps = order + 1
    f_pass = float(cfg["f_pass_hz"])

    try:
        h_hilbert = sig.remez(
            num_taps,
            [f_pass, 0.5 * fs - f_pass],
            [1.0],
            type="hilbert",
            fs=fs,
            maxiter=REMEZ_MAXITER,
            grid_density=REMEZ_GRID_DENSITY,
        )
    except Exception as exc:
        raise ValueError(
            f"{cfg['name']}: hilbert remez design failed: {exc}"
        ) from exc

    n = np.arange(num_taps)
    h_hilbert[(n - delay) % 2 == 0] = 0.0

    # Analytic filter h = delta[n - delay] - j * h_hilbert: positive
    # frequencies are passed with gain 2, negative frequencies are rejected.
    hc_imag = -h_hilbert
    coeffs = hc_imag[1::2].astype(np.float32)

    hc = np.zeros(num_taps, dtype=np.complex128)
    hc[delay] = 1.0
    hc[1::2] = 1j * coeffs.astype(np.float64)

    metrics = measure_analytic(cfg, hc)
    hilbert_taps = int(coeffs.size)

    return {
        "cfg": cfg,
        "method": f"remez-hilbert (order={order})",
        "num_taps": num_taps,
        "delay": delay,
        "hilbert_taps": hilbert_taps,
        "coeffs": coeffs,
        "metrics": metrics,
    }


def build_header(results: list[dict]) -> str:
    lines = [
        "#pragma once",
        "",
        "#include <arm_math.h>",
        "",
        "/*",
        " * SDR SSB channel filter: analytic FIR built as a delay line plus a",
        " * Hilbert transformer. Generated by tools/gen_sdr_channel_filters.py.",
        " * Do not edit by hand.",
        " *",
        " * Hilbert taps are non-zero only at odd indices; stored compressed in",
        " * natural order: sdr_ssb_coeffs[m] = Im(h)[2*m + 1].",
        " *",
        " * RX: y[n] = i[n - SDR_SSB_DELAY] -/+ sum(coeffs[m]*q[n - 2*m - 1])",
        " *     (USB uses '-', LSB uses '+').",
        " * TX: i[n] = a[n - SDR_SSB_DELAY],",
        " *     q[n] = +/- sum(coeffs[m]*a[n - 2*m - 1])",
        " *     (USB uses '+', LSB uses '-').",
        " */",
        "",
    ]

    for res in results:
        cfg = res["cfg"]
        name = cfg["name"]
        num_taps = res["num_taps"]
        delay = res["delay"]
        hilbert_taps = res["hilbert_taps"]

        lines.extend([
            f"#define {name.upper()}_NUM_TAPS {num_taps}u",
            f"#define {name.upper()}_DELAY {delay}u",
            f"#define {name.upper()}_HILBERT_TAPS {hilbert_taps}u",
            "",
            f"static const float32_t {name}_coeffs[{name.upper()}_HILBERT_TAPS] = {{",
            format_array(res["coeffs"]),
            "};",
            "",
        ])

    return "\n".join(lines)


def report(cfg: dict, res: dict) -> None:
    metrics = res["metrics"]
    delay = res["delay"]
    fs = float(cfg["fs_hz"])
    delay_ms = 1000.0 * delay / fs

    print(f"{cfg['name']}: {cfg['fs_hz']} Hz, {res['method']}")
    print(f"  taps     : {res['num_taps']} total, delay {delay}, "
          f"{res['hilbert_taps']} hilbert")
    print(f"  passband : {metrics['pass_lo_hz']:g} .. "
          f"{metrics['pass_hi_hz']:g} Hz")
    print(f"  transition: {metrics['transition_hz']:g} Hz total around DC")
    print(f"  pass ripple : {metrics['pass_ripple_db']:.4f} dB "
          f"(target <= {float(cfg['ripple_db']):g} dB)")
    print(f"  mirror rej  : {metrics['mirror_atten_db']:.1f} dB "
          f"(target >= {float(cfg['atten_db']):g} dB)")
    print(f"  delay       : {delay} samples ({delay_ms:.3f} ms)")
    print(f"  gain        : passband max {metrics['pass_max']:.4f}")


def main() -> int:
    results = []
    for cfg in FILTERS:
        try:
            res = design_hilbert(cfg)
        except ValueError as exc:
            print(f"ERROR: {exc}")
            return 1

        results.append(res)
        report(cfg, res)
        print()

    header = build_header(results)
    OUTPUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    OUTPUT_PATH.write_text(header, encoding="utf-8")
    print(f"Wrote {OUTPUT_PATH}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
