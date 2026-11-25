"""Independent digital metrics from the X6100 comparison suite.

No firmware, emulation or target addresses. Reconstruction estimates digital
sample peaks; it does not bound RF output or establish a X6200 sample scale.
"""
import numpy as np

THRESHOLD = 10 ** (1 / 20)  # inherited r13 nominal units, not X6200 calibration


def reconstructed_peak(samples, warmup=0):
    """Independent 8x windowed-sinc estimate, excluding unknown trailing data."""
    half = 32
    taps = np.arange(-half, half + 1)
    peak = 0.0
    for fraction in np.arange(8) / 8:
        h = np.sinc(taps + fraction) * np.kaiser(2 * half + 1, 8.6)
        h /= np.sum(h)
        values = np.convolve(samples, h)[half + warmup:half + len(samples) - half]
        peak = max(peak, float(np.max(np.abs(values))))
    return peak


def metrics(samples, warmup=128):
    def part(values):
        peak = float(np.max(np.abs(values)))
        rms = float(np.sqrt(np.mean(np.abs(values) ** 2)))
        return dict(peak=peak, rms=rms, papr_db=20 * np.log10(peak / rms),
                    peak_above_threshold_db=20 * np.log10(peak / THRESHOLD))
    return dict(full=part(samples), settled=part(samples[warmup:]),
                reconstructed_8x_full_peak=reconstructed_peak(samples),
                reconstructed_8x_settled_peak=reconstructed_peak(samples, warmup))
