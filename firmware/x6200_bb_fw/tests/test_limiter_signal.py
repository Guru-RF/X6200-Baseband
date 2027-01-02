#!/usr/bin/env python3
"""Peak and out-of-band check of the TX audio limiter at up to +12 dBFS.

Drives limiter_harness (the real sdr_limiter.c built for the host) with a
periodic, voice-tilted band-limited noise in 200..2900 Hz, amplitude-modulated
by an 8 Hz sine.  Three modulator-shaped stimuli are checked:

  AM        no pre-emphasis;
  NBFM 7k   DC block only (flat audio);
  NBFM 10k/15k  NBFM pre-emphasis then DC block, as in Sdr_NBFM_Mod.

The input peak is swept from 0 to +12 dBFS, where 0 dBFS = limiter threshold
1.0.  For each run the test checks:

  - the output never exceeds the threshold (with float tolerance) and starts
    with a silent 128-sample look-ahead line;
  - power in the stopband above 3 kHz stays under -45 dBc relative to the
    200..2900 Hz band and at least 15 dB below the same input hard-clipped at
    the threshold (for over-threshold levels).

The low stopband (<200 Hz) is printed as a diagnostic: slow gain modulation
of the limiter itself spreads energy across the passband edge.

    make -C tests run-limiter     (needs python3 with numpy)
"""
import os
import subprocess
import sys
import tempfile

import numpy as np

FS = 48000
BAND_LO = 200.0
BAND_HI = 2900.0
STOP_LO = 200.0
STOP_HI = 3000.0
MOD_HZ = 8.0
PERIOD_S = 2
N = FS * PERIOD_S
PERIODS = 3
THRESHOLD = 1.0
PEAK_TOL = 1.0e-4
MAX_OOB_DBC = -45.0
MIN_HARD_CLIP_MARGIN_DB = 15.0
LEVELS_DB = (0, 3, 6, 9, 12)
DELAY_SAMPLES = 128

# NBFM pre-emphasis from App/SDR/sdr_nbfm_filters.h (f_ref = 1 kHz).
PRE_B0 = 3.18737101
PRE_B1 = -3.06461358
PRE_A1 = -0.585038017
DC_BLOCK_HZ = 40.0


def voice_noise(seed=7):
    """Periodic band-limited noise with a pink (voice-like) tilt and a sine AM
    envelope.  The final band-pass runs after the envelope so the linear
    amplitude modulation adds no stopband energy of its own."""
    rng = np.random.default_rng(seed)
    t = np.arange(N) / FS
    f = np.fft.rfftfreq(N, 1.0 / FS)
    mask = (f >= BAND_LO) & (f <= BAND_HI)
    tilt = 1.0 / np.sqrt(np.maximum(f, 1.0))

    x = rng.standard_normal(N)
    spectrum = np.fft.rfft(x)
    x = np.fft.irfft(np.where(mask, spectrum * tilt, 0.0), N)
    x /= np.max(np.abs(x))
    x *= 0.5 * (1.0 + np.sin(2.0 * np.pi * MOD_HZ * t))
    spectrum = np.fft.rfft(x)
    x = np.fft.irfft(np.where(mask, spectrum, 0.0), N)
    return x / np.max(np.abs(x))


def shape(profile, x):
    """Apply the linear part of the modulator before the limiter."""
    if profile == 'AM':
        return x
    f = np.fft.rfftfreq(N, 1.0 / FS)
    z = np.exp(-2.0j * np.pi * f / FS)
    h = np.ones_like(z)
    if profile == 'NBFM 10k/15k':
        h *= (PRE_B0 + PRE_B1 * z) / (1.0 + PRE_A1 * z)
    alpha = 2.0 * np.pi * DC_BLOCK_HZ / FS
    h *= 1.0 - alpha / (1.0 - (1.0 - alpha) * z)
    y = np.fft.irfft(np.fft.rfft(x) * h, N)
    return y / np.max(np.abs(y))


def metrics(x):
    f = np.fft.rfftfreq(len(x), 1.0 / FS)
    power = np.abs(np.fft.rfft(x)) ** 2
    in_band = power[(f >= BAND_LO) & (f <= BAND_HI)].sum()
    high = power[f >= STOP_HI].sum()
    low = power[f < STOP_LO].sum()

    def dbc(p):
        return 10.0 * np.log10(p / in_band + 1.0e-30)

    return dict(high=dbc(high), low=dbc(low),
                peak=float(np.max(np.abs(x))))


def run_harness(exe, x):
    with tempfile.TemporaryDirectory(prefix='limiter_signal_') as d:
        pin = os.path.join(d, 'in.f32')
        pout = os.path.join(d, 'out.f32')
        x.astype(np.float32).tofile(pin)
        result = subprocess.run([exe, pin, pout], capture_output=True, text=True)
        if result.returncode != 0:
            raise RuntimeError(f'{exe}: {result.stderr}')
        return np.fromfile(pout, np.float32).astype(np.float64)


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else './limiter_harness'
    base = voice_noise()
    profiles = ('AM', 'NBFM 7k', 'NBFM 10k/15k')
    failures = []

    def check(ok, text):
        if not ok:
            failures.append(text)

    print(f'{"profile":15s} {"level":>6s} {"in pk":>6s} {"out max":>7s} '
          f'{"stop >3k":>9s} {"stop <200":>9s} {"hard >3k":>9s} {"margin":>7s}')
    for profile in profiles:
        y = shape(profile, base)
        for level in LEVELS_DB:
            x = y * (10.0 ** (level / 20.0))
            out = run_harness(exe, np.tile(x, PERIODS))
            last = out[-N:]
            m = metrics(last)
            clipped = np.clip(x, -THRESHOLD, THRESHOLD)
            m_hard = metrics(clipped)
            margin = m_hard['high'] - m['high']
            print(f'{profile:15s} {level:+4d}dB {20 * np.log10(np.max(np.abs(x))):6.2f} '
                  f'{np.max(np.abs(out)):7.4f} {m["high"]:9.1f} {m["low"]:9.1f} '
                  f'{m_hard["high"]:9.1f} {margin:7.1f}')

            label = f'{profile}, {level:+d} dBFS'
            max_out = float(np.max(np.abs(out)))
            check(max_out <= THRESHOLD + PEAK_TOL,
                  f'{label}: output peak {max_out:.5f} exceeds the threshold')
            check(np.max(np.abs(out[:DELAY_SAMPLES])) == 0.0,
                  f'{label}: look-ahead line is not silent at start')
            check(m['high'] < MAX_OOB_DBC,
                  f'{label}: stopband >{STOP_HI:.0f} Hz is {m["high"]:.1f} dBc '
                  f'(limit {MAX_OOB_DBC:.0f} dBc)')
            if level > 0:
                check(margin >= MIN_HARD_CLIP_MARGIN_DB,
                      f'{label}: stopband is only {margin:.1f} dB below hard '
                      f'clipping (need {MIN_HARD_CLIP_MARGIN_DB:.0f} dB)')

    if failures:
        print('\nFAIL')
        for text in failures:
            print('  ' + text)
        return 1
    print('\nPASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
