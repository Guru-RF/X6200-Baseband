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


# ---------------------------------------------------------------------------
# Output-regression helpers (GH #1). Added by the X6200-Baseband contributors,
# GPL-3.0-or-later. Software plane only: complex baseband samples at the CESSB
# stage output, in the same normalised units as the configured clip threshold.
# They say nothing about RF power, PEP, emissions or PA behaviour.

def db(ratio):
    """Power ratio in dB; exact zero maps to -inf rather than an error."""
    return float(10 * np.log10(ratio)) if ratio > 0 else float('-inf')


def analytic_two_tone(fs, n, f1, f2, periods=1, lower=False):
    """Equal analytic tones with unit envelope peak; exactly n-periodic when
    f*n/fs is an integer. lower=True mirrors to negative frequencies (LSB)."""
    k = np.arange(n * periods)
    z = 0.5 * (np.exp(2j * np.pi * f1 * k / fs) + np.exp(2j * np.pi * f2 * k / fs))
    return np.conj(z) if lower else z


def speech_like(fs, n, low, high, periods=1, lower=False):
    """Deterministic speech-like analytic stimulus with unit peak and no RNG.

    Three gated syllables with different formant sets, a phase-coherent glottal
    harmonic series (aligned cosine phases: pulse-like, high crest factor) and
    an f0 glide 80..160 Hz that completes whole cycles per record, so the
    record is exactly n-periodic. An FFT mask band-limits it to [low, high] Hz
    as an analytic USB signal; lower=True mirrors it to LSB.
    """
    t = np.arange(n) / fs
    duration = n / fs
    f0 = 120.0 + 40.0 * np.sin(2 * np.pi * t / duration)
    phase = 2 * np.pi * np.cumsum(f0) / fs
    syllables = ((0.05, 0.30, 1.00, (700.0, 1200.0, 2600.0)),
                 (0.38, 0.62, 0.70, (300.0, 2300.0, 2900.0)),
                 (0.70, 0.92, 0.85, (350.0, 900.0, 2400.0)))
    edge = 0.03
    real = np.zeros(n)
    for start, stop, amplitude, formants in syllables:
        a, b = start * duration, stop * duration
        gate = np.where((t >= a) & (t <= b), amplitude, 0.0)
        rise = (t >= a) & (t < a + edge)
        fall = (t > b - edge) & (t <= b)
        gate[rise] = amplitude * 0.5 * (1 - np.cos(np.pi * (t[rise] - a) / edge))
        gate[fall] = amplitude * 0.5 * (1 - np.cos(np.pi * (b - t[fall]) / edge))
        voice = np.zeros(n)
        for harmonic in range(1, 41):
            f = harmonic * f0
            envelope = sum(1.0 / (1.0 + ((f - formant) / (30.0 + 0.03 * formant)) ** 2)
                           for formant in formants)
            voice += envelope / harmonic * np.cos(harmonic * phase)
        real += gate * voice
    freqs = np.fft.fftfreq(n, 1 / fs)
    spectrum = np.fft.fft(real)
    z = np.fft.ifft(np.where((freqs >= low) & (freqs <= high), 2 * spectrum, 0))
    z = np.tile(z / np.max(np.abs(z)), periods)
    return np.conj(z) if lower else z


def hard_clip(samples, gain, threshold):
    """Memoryless envelope clipper without correction filtering: the classic
    splatter source, used only as a reference and negative control."""
    w = samples * gain
    return w * np.minimum(1.0, threshold / np.maximum(np.abs(w), 1e-300))


def coherent_power(record, fs):
    """Rectangular-window power per bin. Valid without leakage only when the
    record holds whole periods of the (settled) signal."""
    freqs = np.fft.fftfreq(len(record), 1 / fs)
    return freqs, np.abs(np.fft.fft(record) / len(record)) ** 2


def wanted_masks(freqs, low, high, lower):
    sign = -1.0 if lower else 1.0
    wanted = (sign * freqs >= low) & (sign * freqs <= high)
    mirror = (-sign * freqs >= low) & (-sign * freqs <= high)
    return wanted, mirror


def sideband_report(record, fs, low, high, lower):
    """Unwanted-sideband and out-of-passband power, dB re the wanted band
    power (dBc); single-bin maxima are dB re the largest wanted-band bin."""
    freqs, power = coherent_power(record, fs)
    wanted, mirror = wanted_masks(freqs, low, high, lower)
    other = ~(wanted | mirror)
    total = power[wanted].sum()
    strongest = power[wanted].max()
    return dict(mirror_dbc=db(power[mirror].sum() / total),
                oob_dbc=db(power[other].sum() / total),
                max_mirror_bin_dbc=db(power[mirror].max() / strongest),
                max_oob_bin_dbc=db(power[other].max() / strongest))


def band_limited(record, fs, low, high, lower):
    """Wanted-band part of a periodic record (FFT mask)."""
    freqs = np.fft.fftfreq(len(record), 1 / fs)
    wanted, _ = wanted_masks(freqs, low, high, lower)
    return np.fft.ifft(np.where(wanted, np.fft.fft(record), 0))


def gain_fit(output, reference):
    """Least-squares complex gain g (output ~ g*reference) and the
    signal-to-residual ratio in dB after removing that gain."""
    g = np.vdot(reference, output) / np.vdot(reference, reference)
    residual = output - g * reference
    return g, db(np.vdot(g * reference, g * reference).real / np.vdot(residual, residual).real)


def lag_estimate(output, reference, max_lag):
    """Integer lag maximising the normalised cross-correlation. Needs a
    stimulus whose period exceeds max_lag (the speech-like record does)."""
    def score(lag):
        a, b = reference[:len(reference) - lag], output[lag:]
        return abs(np.vdot(a, b)) / np.sqrt(np.vdot(a, a).real * np.vdot(b, b).real + 1e-300)
    return max(range(max_lag + 1), key=score)


def bin_power(record, fs, frequency, lower=False):
    freqs, power = coherent_power(record, fs)
    target = -frequency if lower else frequency
    return float(power[int(np.argmin(np.abs(freqs - target)))])


def peak_fraction_removed(out_peak_db, uncontrolled_peak_db):
    """Share of the overdrive (dB re threshold) removed; 0 = no peak control,
    1 = output peak at the threshold."""
    return (uncontrolled_peak_db - out_peak_db) / uncontrolled_peak_db


# Checks return a list of failure strings: empty means pass. Candidate output
# and negative controls go through the same functions.

def check_peak_control(out_peak_db, uncontrolled_peak_db, min_fraction):
    fraction = peak_fraction_removed(out_peak_db, uncontrolled_peak_db)
    if fraction < min_fraction:
        return [f'peak control: removed {fraction:.2f} of {uncontrolled_peak_db:.2f} dB '
                f'overdrive (< {min_fraction:.2f})']
    return []


def check_containment(report, clip_report, stopband_db, ceiling_dbc):
    failures = []
    for key, name in (('oob_dbc', 'out-of-passband'), ('mirror_dbc', 'unwanted sideband')):
        limit = min(clip_report[key] - stopband_db, ceiling_dbc)
        if report[key] > limit:
            failures.append(f'{name}: {report[key]:.2f} dBc > {limit:.2f} dBc '
                            f'(hard clip {clip_report[key]:.2f} dBc - {stopband_db:g} dB, '
                            f'ceiling {ceiling_dbc:g} dBc)')
    return failures


def check_inband_fidelity(sdr_db, clip_sdr_db, ripple_limit_db, allowance_db):
    limit = min(clip_sdr_db, ripple_limit_db) - allowance_db
    if not sdr_db >= limit:
        return [f'in-band signal: SDR {sdr_db:.2f} dB < {limit:.2f} dB']
    return []


def check_transition(after_key_up, fresh, quiet_samples):
    """A burst after a hard PTT reset must equal a freshly initialised run;
    its first quiet_samples (silent input) must be exactly zero."""
    failures = []
    if np.any(after_key_up[:quiet_samples] != 0):
        peak = float(np.max(np.abs(after_key_up[:quiet_samples])))
        failures.append(f'transition: {peak:.4f} leftover amplitude in the silent lead-in')
    difference = np.vdot(after_key_up - fresh, after_key_up - fresh).real
    if difference:
        failures.append(f'transition: {db(difference / np.vdot(fresh, fresh).real):.2f} dB '
                        'leftover energy relative to a fresh run')
    return failures
