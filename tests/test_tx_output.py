"""Output regressions for the TX CESSB lanes (GH #1), through the production
portable adapter path (tx_port_*) via build/tx_output_fixture.so.

Plane and units: complex baseband samples at the CESSB stage output, before
interpolation, ALC, DAC and any analog stage. Amplitudes are the normalised
float units of the configured clip threshold (1.1220 = upstream's +1 dB).
dBc values are power ratios re the wanted band in that plane. Nothing here
measures or implies RF power, PEP, emissions or PA behaviour; the conducted
bench gate is a documented follow-up (RfCaptureGate below is never simulated).

Method: every stimulus is exactly periodic over N = 12000 samples (1 s at
12 kHz). Three periods are processed; the third is analysed, so settling is
one full second against a 193-sample lane memory. Every component then lies
on an exact 1 Hz bin and a rectangular (coherent) window has no leakage.
Peaks use the existing 8x Kaiser-windowed reconstruction in cessb_metrics.

Identical stimuli run through: OFF (cessb_on false), INEFFECTIVE (the bbfw
lane with an unreachable threshold: delay and boost only), R13 (inherited
lane, same 12 kHz plane, same boost and threshold) and BBFW (the candidate).
Each lane is checked against its own design; numbers are written to
build/reports/tx_output_metrics.json and printed.
"""
import ctypes
import importlib.util
import json
import os
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
REQUIRED = os.environ.get('X6200_REQUIRE_OUTPUT_TESTS') == '1'
FIXTURE = Path(os.environ.get('X6200_TX_OUTPUT_FIXTURE', ROOT / 'build' / 'tx_output_fixture.so'))
if not FIXTURE.is_absolute():
    FIXTURE = ROOT / FIXTURE
REPORT = ROOT / 'build' / 'reports' / 'tx_output_metrics.json'
HAVE_NUMPY = importlib.util.find_spec('numpy') is not None
if not HAVE_NUMPY:
    MISSING = 'numpy is not installed'
elif not FIXTURE.is_file():
    MISSING = f'{FIXTURE} is not built (run make test)'
else:
    MISSING = None
if HAVE_NUMPY:
    import numpy as np
    from cessb_metrics import (analytic_two_tone, band_limited, bin_power, check_containment,
                               check_inband_fidelity, check_peak_control, check_transition,
                               db, gain_fit, hard_clip, lag_estimate, metrics,
                               peak_fraction_removed, reconstructed_peak, sideband_report,
                               speech_like)

FS, N, PERIODS = 12000.0, 12000, 3
LOW, HIGH = 300.0, 3000.0          # 2700 Hz: bank row 2 (stopband edges at 300/3000 Hz)
BOOST_DB = 2.0                     # upstream default level
THRESHOLD = 1.1220184543           # repository default == upstream +1 dB clip (bit-exact)
DRIVES_DB = (-6.0, 6.0, 12.0)      # boosted envelope peak re threshold
MODES = {'usb': 2, 'lsb': 1, 'bypass': 0}

# Thresholds and their basis (measured values are in the report and docs).
# Bank design spec from the imported upstream header, re-verified by
# tests/test_cessb_bbfw.c: >= 55 dB stopband starting at the band edges. CESSB
# output outside the band is only the filtered clip correction, so it must sit
# that far below the same boosted signal's hard-clip splatter.
BANK_STOPBAND_DB = 55.0
CONTAINMENT_CEILING_DBC = -60.0    # absolute backstop; candidate worst case -74.7 dBc
# Effective peak control: remove at least 40% of the overdrive in dB. The OFF
# path (boost not applied) removes 33% at +6 dB, the candidate >= 44% (speech
# at +12 dB). Single-pass clip-and-filter leaves overshoot; see the docs.
MIN_PEAK_FRACTION = 0.40
MIN_PAPR_REDUCTION_DB = 2.0        # speech-like; candidate 2.6 (+6 dB), 3.4 (+12 dB)
# In the passband the lane equals the hard clip up to the bank's <= 0.1 dB
# ripple acting on the correction: 0.1 dB is a 1.16% (-38.7 dB) error.
RIPPLE_LIMITED_SDR_DB = 38.0
SDR_ALLOWANCE_DB = 1.0
LINEAR_SDR_DB = 100.0              # below threshold: delay, boost and rotation only
TONE_BALANCE_DB = 0.25
IM3_MATCH_DB = 1.0                 # in-band IM3 equals the hard clip's (same argument)

CONFIGS = {
    'off': dict(cessb_on=0, kind=0),
    'ineffective': dict(cessb_on=1, kind=1, threshold=1000.0),
    'r13': dict(cessb_on=1, kind=0),
    'bbfw': dict(cessb_on=1, kind=1),
}
PUBLISH_REJECTED = 3
QUIET = 400


class FixtureError(RuntimeError):
    def __init__(self, code):
        super().__init__(f'tx_output_run returned {code}')
        self.code = code


class Fixture:
    def __init__(self, path):
        self.lib = ctypes.CDLL(str(path))
        f, u = ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_uint32)
        self.lib.tx_output_run.argtypes = [f, ctypes.c_uint32, ctypes.c_float, u, ctypes.c_uint32,
                                           ctypes.c_uint32, ctypes.c_uint32, f, f, f, f,
                                           ctypes.c_uint32]
        self.lib.tx_output_run.restype = ctypes.c_int
        self.lib.tx_output_constants.argtypes = [u]
        values = (ctypes.c_uint32 * 4)()
        self.lib.tx_output_constants(values)
        self.latency = {'off': 0, 'ineffective': values[0], 'bbfw': values[0], 'r13': values[1]}

    def run(self, stimulus, cessb_on, kind, mode='usb', rate=FS, threshold=THRESHOLD,
            block_rate=None, splits=(192,), burst=0, faults=0):
        settings = np.array([rate, LOW, HIGH, cessb_on, kind, BOOST_DB, threshold], np.float32)
        i = np.ascontiguousarray(stimulus.real, np.float32)
        q = np.ascontiguousarray(stimulus.imag, np.float32)
        out_i, out_q = np.empty_like(i), np.empty_like(q)
        blocks = np.array(splits, np.uint32)
        f, u = ctypes.POINTER(ctypes.c_float), ctypes.POINTER(ctypes.c_uint32)
        code = self.lib.tx_output_run(
            settings.ctypes.data_as(f), MODES[mode], rate if block_rate is None else block_rate,
            blocks.ctypes.data_as(u), len(blocks), burst, faults, i.ctypes.data_as(f),
            q.ctypes.data_as(f), out_i.ctypes.data_as(f), out_q.ctypes.data_as(f), len(i))
        if code:
            raise FixtureError(code)
        return out_i.astype(np.float64) + 1j * out_q.astype(np.float64)


def stimulus(name, drive_db, lower=False, fs=FS, n=N):
    if name == 'speech-like':
        unit = speech_like(fs, n, LOW, HIGH, PERIODS, lower)
    else:
        f1, f2 = TONES[name]
        unit = analytic_two_tone(fs, n, f1, f2, PERIODS, lower)
    scaled = unit * (THRESHOLD * 10 ** (drive_db / 20) / 10 ** (BOOST_DB / 20))
    # Exactly the float32 samples the production path receives, so pass-through
    # and every reference below compare against the same input bits.
    return scaled.astype(np.complex64).astype(np.complex128)


TONES = {'two-tone 700/1900 Hz': (700.0, 1900.0), 'two-tone 1500/1800 Hz': (1500.0, 1800.0)}
STIMULI = ('two-tone 700/1900 Hz', 'two-tone 1500/1800 Hz', 'speech-like')


def measure(output, stimulus_in, latency, lower, name, fs=FS, n=N):
    """Metrics on the third (settled) period, aligned by the design latency."""
    out = output[2 * n:3 * n]
    ref = stimulus_in[2 * n - latency:3 * n - latency]
    settled = metrics(output[n:], warmup=n)['settled']
    rec_peak = reconstructed_peak(output[n:], warmup=n)
    g, sdr = gain_fit(out, ref)
    _, sdr_inband = gain_fit(band_limited(out, fs, LOW, HIGH, lower),
                             band_limited(ref, fs, LOW, HIGH, lower))
    result = dict(rec8_peak_db=20 * np.log10(rec_peak / THRESHOLD),
                  sample_peak_db=20 * np.log10(settled['peak'] / THRESHOLD),
                  papr_db=settled['papr_db'], rms_db=20 * np.log10(settled['rms'] / THRESHOLD),
                  gain_db=20 * np.log10(abs(g)), sdr_db=sdr, sdr_inband_db=sdr_inband,
                  finite=bool(np.all(np.isfinite(output))),
                  max_abs=float(np.max(np.abs(output))),
                  # Key-down transient: the first period starts from reset.
                  startup_peak_db=20 * np.log10(np.max(np.abs(output[:n])) / THRESHOLD),
                  startup_peak_sample=int(np.argmax(np.abs(output[:n]))))
    result.update(sideband_report(out, fs, LOW, HIGH, lower))
    if name in TONES:
        f1, f2 = TONES[name]
        tone = [db(bin_power(out, fs, f, lower) / bin_power(ref, fs, f, lower)) for f in (f1, f2)]
        reference = 0.5 * (bin_power(out, fs, f1, lower) + bin_power(out, fs, f2, lower))
        result['tone_gain_db'] = tone
        result['im3_dbc'] = max(db(bin_power(out, fs, f, lower) / reference)
                                for f in (2 * f1 - f2, 2 * f2 - f1))
    return {k: float(v) if isinstance(v, (np.floating, float)) else v for k, v in result.items()}


@unittest.skipIf(MISSING, f'OUTPUT REGRESSIONS NOT RUN: {MISSING}')
class TxOutputRegressions(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.fx = Fixture(FIXTURE)
        cls.inputs, cls.outputs, cls.results, cls.clip = {}, {}, {}, {}
        for name in STIMULI:
            for drive in DRIVES_DB:
                for side in ('usb', 'lsb'):
                    lower = side == 'lsb'
                    x = stimulus(name, drive, lower)
                    cls.inputs[name, drive, side] = x
                    clipped = hard_clip(x, 10 ** (BOOST_DB / 20), THRESHOLD)
                    cls.clip[name, drive, side] = measure(clipped, x, 0, lower, name)
                    for config, options in CONFIGS.items():
                        y = cls.fx.run(x, mode=side, **options)
                        cls.outputs[name, drive, side, config] = y
                        cls.results[name, drive, side, config] = measure(
                            y, x, cls.fx.latency[config], lower, name)
        cls.report = dict(
            plane='12 kHz complex baseband at the CESSB stage output; pre-interpolation, '
                  'pre-ALC, pre-DAC software samples. Not RF.',
            units='normalised float; clip threshold 1.1220184543 (+1 dB re 1.0); dB re threshold; '
                  'dBc re wanted-band power in this plane',
            sample_rate_hz=FS, band_hz=[LOW, HIGH], boost_db=BOOST_DB, record=N,
            periods=PERIODS, analysed='third period, rectangular coherent window',
            latency_samples=cls.fx.latency,
            thresholds=dict(bank_stopband_db=BANK_STOPBAND_DB,
                            containment_ceiling_dbc=CONTAINMENT_CEILING_DBC,
                            min_peak_fraction=MIN_PEAK_FRACTION,
                            min_papr_reduction_db=MIN_PAPR_REDUCTION_DB,
                            ripple_limited_sdr_db=RIPPLE_LIMITED_SDR_DB,
                            sdr_allowance_db=SDR_ALLOWANCE_DB, linear_sdr_db=LINEAR_SDR_DB,
                            tone_balance_db=TONE_BALANCE_DB, im3_match_db=IM3_MATCH_DB),
            runs={f'{k[0]} | {k[1]:+.0f} dB | {k[2]} | {k[3]}': v for k, v in cls.results.items()},
            hard_clip_reference={f'{k[0]} | {k[1]:+.0f} dB | {k[2]}': v
                                 for k, v in cls.clip.items()},
            negative_controls={}, transitions={}, r13_48k_baseline={})
        print('\nTX output plane: 12 kHz CESSB output, software samples (not RF); '
              'peaks dB re threshold, spectra dBc re wanted band (USB shown; LSB is bitwise conj)')
        print(f"{'stimulus':<22}{'drive':>6} {'config':<12}{'rec8 pk':>8}{'PAPR':>7}{'OOB':>9}"
              f"{'mirror':>9}{'SDRin':>8}{'IM3':>8}")
        for name in STIMULI:
            for drive in DRIVES_DB:
                rows = [(c, cls.results[name, drive, 'usb', c]) for c in CONFIGS]
                rows.append(('hard-clip', cls.clip[name, drive, 'usb']))
                for config, r in rows:
                    im3 = f"{r['im3_dbc']:8.2f}" if 'im3_dbc' in r else ' ' * 8
                    print(f"{name:<22}{drive:+6.0f} {config:<12}{r['rec8_peak_db']:8.2f}"
                          f"{r['papr_db']:7.2f}{r['oob_dbc']:9.2f}{r['mirror_dbc']:9.2f}"
                          f"{r['sdr_inband_db']:8.2f}{im3}")

    @classmethod
    def tearDownClass(cls):
        if REPORT.parent.parent.is_dir():
            REPORT.parent.mkdir(exist_ok=True)
            temporary = REPORT.with_suffix('.tmp')
            temporary.write_text(json.dumps(cls.report, indent=1, sort_keys=True) + '\n')
            os.replace(temporary, REPORT)

    def overdriven(self):
        return [(name, drive, side) for name in STIMULI for drive in DRIVES_DB if drive > 0
                for side in ('usb', 'lsb')]

    def test_linear_region_is_delay_and_boost_only(self):
        for name in STIMULI:
            for side in ('usb', 'lsb'):
                x = self.inputs[name, -6.0, side]
                self.assertTrue(np.array_equal(self.outputs[name, -6.0, side, 'off'], x))
                for config in ('bbfw', 'r13', 'ineffective'):
                    r = self.results[name, -6.0, side, config]
                    self.assertGreater(r['sdr_db'], LINEAR_SDR_DB, (name, side, config))
                    self.assertAlmostEqual(r['gain_db'], BOOST_DB, delta=1e-3)
                    lag = self.fx.latency[config]
                    self.assertTrue(np.all(self.outputs[name, -6.0, side, config][:lag] == 0))

    def test_latency_matches_design(self):
        for drive in (-6.0, 6.0):
            x = self.inputs['speech-like', drive, 'usb']
            for config, expected in self.fx.latency.items():
                y = self.outputs['speech-like', drive, 'usb', config]
                self.assertEqual(lag_estimate(y[N:2 * N], x[N:2 * N], 200), expected, config)
        self.assertEqual(self.fx.latency['bbfw'], 64)  # 5.333 ms at 12 kHz, as upstream

    def test_bbfw_peak_control(self):
        for name, drive, side in self.overdriven():
            uncontrolled = self.results[name, drive, side, 'ineffective']['rec8_peak_db']
            r = self.results[name, drive, side, 'bbfw']
            self.assertEqual(check_peak_control(r['rec8_peak_db'], uncontrolled,
                                                MIN_PEAK_FRACTION), [], (name, drive, side))
            if name == 'speech-like':
                reduction = self.results[name, drive, side, 'ineffective']['papr_db'] - r['papr_db']
                self.assertGreaterEqual(reduction, MIN_PAPR_REDUCTION_DB)

    def test_bbfw_spectral_containment(self):
        for name, drive, side in self.overdriven():
            r = self.results[name, drive, side, 'bbfw']
            self.assertEqual(check_containment(r, self.clip[name, drive, side], BANK_STOPBAND_DB,
                                               CONTAINMENT_CEILING_DBC), [], (name, drive, side))

    def test_bbfw_intended_signal_present(self):
        for name, drive, side in self.overdriven():
            r = self.results[name, drive, side, 'bbfw']
            clip = self.clip[name, drive, side]
            self.assertEqual(check_inband_fidelity(r['sdr_inband_db'], clip['sdr_inband_db'],
                                                   RIPPLE_LIMITED_SDR_DB, SDR_ALLOWANCE_DB), [])
            if name in TONES:
                low_tone, high_tone = r['tone_gain_db']
                self.assertLess(abs(low_tone - high_tone), TONE_BALANCE_DB, (name, drive))
                self.assertLess(abs(low_tone - r['gain_db']), TONE_BALANCE_DB)
            if name == 'two-tone 1500/1800 Hz':  # IM3 at 1200/2100 Hz: inside the band
                self.assertLess(abs(r['im3_dbc'] - clip['im3_dbc']), IM3_MATCH_DB)

    def test_lsb_is_bitwise_mirror_of_usb(self):
        for name in STIMULI:
            for drive in DRIVES_DB:
                for config in CONFIGS:
                    usb = self.outputs[name, drive, 'usb', config]
                    lsb = self.outputs[name, drive, 'lsb', config]
                    self.assertTrue(np.array_equal(lsb, np.conj(usb)), (name, drive, config))

    def test_block_splits_do_not_change_output(self):
        x = self.inputs['speech-like', 12.0, 'usb']
        for config in ('bbfw', 'r13'):
            reference = self.fx.run(x, splits=(len(x),), **CONFIGS[config])
            for splits in ((1,), (16,), (64,), (192,), (1, 7, 64, 3, 191, 16, 500, 2)):
                self.assertTrue(np.array_equal(self.fx.run(x, splits=splits, **CONFIGS[config]),
                                               reference), (config, splits))

    def test_hard_ptt_reset_leaves_no_state(self):
        loud = self.inputs['speech-like', 12.0, 'usb']
        burst_a = loud[N:2 * N].copy()
        burst_a[-200:] = loud[N + 3000:N + 3200]     # key-up in the middle of a syllable
        burst_b = loud[N:2 * N].copy()
        burst_b[:QUIET] = 0                           # key-down into silence
        both = np.concatenate([burst_a, burst_b])
        for config in ('bbfw', 'r13'):
            options = CONFIGS[config]
            fresh = self.fx.run(burst_b, **options)
            keyed = self.fx.run(both, burst=N, **options)
            self.assertEqual(check_transition(keyed[N:], fresh, QUIET), [], config)
            stale = self.fx.run(both, burst=N, faults=1, **options)  # no key-up reset
            failures = check_transition(stale[N:], fresh, QUIET)
            self.assertTrue(failures, config)
            self.report['transitions'][config] = dict(
                after_key_up='bit-identical to a fresh run; lead-in exactly zero',
                negative_control_stale_state=failures)

    def test_nonvoice_bypass_and_rate_mismatch_are_bit_exact(self):
        x = self.inputs['speech-like', 12.0, 'usb']
        for config in ('bbfw', 'r13'):
            self.assertTrue(np.array_equal(self.fx.run(x, mode='bypass', **CONFIGS[config]), x))
        # 12 kHz configuration, 48 kHz blocks: never processed.
        self.assertTrue(np.array_equal(self.fx.run(x, block_rate=48000.0, **CONFIGS['bbfw']), x))

    def test_bbfw_runs_only_at_12_khz(self):
        x = self.inputs['two-tone 700/1900 Hz', 6.0, 'usb'][:2048]
        for rate in (8000.0, 11999.0, 12500.0, 24000.0, 48000.0, 96000.0):
            with self.assertRaises(FixtureError) as error:
                self.fx.run(x, rate=rate, **CONFIGS['bbfw'])
            self.assertEqual(error.exception.code, PUBLISH_REJECTED, rate)
            if rate >= 8000.0 and HIGH <= rate / 2 - 100:
                self.fx.run(x, rate=rate, **CONFIGS['r13'])  # inherited lane still accepts

    def test_outputs_finite_and_bounded(self):
        for key, r in self.results.items():
            self.assertTrue(r['finite'], key)
            x = self.inputs[key[:3]]
            self.assertLessEqual(r['max_abs'], np.max(np.abs(x)) * 10 ** (BOOST_DB / 20) * (1 + 1e-6))

    # ---- negative controls: the same checks must reject these --------------
    def record(self, name, failures):
        self.assertTrue(failures, f'negative control {name} was not detected')
        self.report['negative_controls'][name] = failures

    def test_negative_ineffective_and_off_fail_peak_control(self):
        for name, drive, side in self.overdriven():
            uncontrolled = self.results[name, drive, side, 'ineffective']['rec8_peak_db']
            for config in ('ineffective', 'off'):
                r = self.results[name, drive, side, config]
                failures = check_peak_control(r['rec8_peak_db'], uncontrolled, MIN_PEAK_FRACTION)
                self.record(f'{config} as CESSB: {name} {drive:+.0f} dB {side}', failures)
                if name == 'speech-like':  # nor does either lower the crest factor
                    reduction = (self.results[name, drive, side, 'ineffective']['papr_db'] -
                                 r['papr_db'])
                    self.assertLess(reduction, MIN_PAPR_REDUCTION_DB, config)

    def test_negative_hard_clip_fails_containment(self):
        for name, drive, side in self.overdriven():
            clip = self.clip[name, drive, side]
            self.record(f'hard clip: {name} {drive:+.0f} dB {side}',
                        check_containment(clip, clip, BANK_STOPBAND_DB, CONTAINMENT_CEILING_DBC))
            self.assertGreater(clip['oob_dbc'], CONTAINMENT_CEILING_DBC)

    def test_negative_wrong_sideband_fails(self):
        for drive in (6.0, 12.0):
            x = self.inputs['speech-like', drive, 'usb']
            y = self.fx.run(x, mode='lsb', **CONFIGS['bbfw'])   # USB audio in an LSB block
            r = measure(y, x, 64, False, 'speech-like')
            uncontrolled = self.results['speech-like', drive, 'usb', 'ineffective']['rec8_peak_db']
            self.record(f'wrong sideband: speech-like {drive:+.0f} dB',
                        check_peak_control(r['rec8_peak_db'], uncontrolled, MIN_PEAK_FRACTION) +
                        check_containment(r, self.clip['speech-like', drive, 'usb'],
                                          BANK_STOPBAND_DB, CONTAINMENT_CEILING_DBC))

    def test_negative_block_reset_fault_contaminates(self):
        x = self.inputs['speech-like', 6.0, 'usb']
        y = self.fx.run(x, splits=(192,), faults=2, **CONFIGS['bbfw'])
        self.assertFalse(np.array_equal(y, self.outputs['speech-like', 6.0, 'usb', 'bbfw']))
        r = measure(y, x, 64, False, 'speech-like')
        clip = self.clip['speech-like', 6.0, 'usb']
        self.record('history lost at each 192-sample block: speech-like +6 dB',
                    check_containment(r, clip, BANK_STOPBAND_DB, CONTAINMENT_CEILING_DBC) +
                    check_inband_fidelity(r['sdr_inband_db'], clip['sdr_inband_db'],
                                          RIPPLE_LIMITED_SDR_DB, SDR_ALLOWANCE_DB))

    def test_negative_misplaced_signal_fails_fidelity(self):
        # Shift back with the wrong sign (+3300 Hz): the signal leaves the band.
        x = self.inputs['speech-like', 6.0, 'usb']
        y = self.outputs['speech-like', 6.0, 'usb', 'bbfw']
        shifted = y * np.exp(2j * np.pi * 3300.0 * np.arange(len(y)) / FS)
        r = measure(shifted, x, 64, False, 'speech-like')
        clip = self.clip['speech-like', 6.0, 'usb']
        self.record('signal shifted by 3300 Hz: speech-like +6 dB',
                    check_inband_fidelity(r['sdr_inband_db'], clip['sdr_inband_db'],
                                          RIPPLE_LIMITED_SDR_DB, SDR_ALLOWANCE_DB) +
                    check_containment(r, clip, BANK_STOPBAND_DB, CONTAINMENT_CEILING_DBC))

    def test_r13_baseline_at_48_khz_recorded(self):
        """The inherited lane at the X6200 analysis rate (48 kHz), same stimuli
        and band: recorded for comparison, not asserted beyond sanity."""
        fs, n = 48000.0, 48000
        for name in ('two-tone 700/1900 Hz', 'speech-like'):
            for drive in (6.0, 12.0):
                x = stimulus(name, drive, False, fs, n)
                y = self.fx.run(x, rate=fs, **CONFIGS['r13'])
                r = measure(y, x, self.fx.latency['r13'], False, name, fs, n)
                clip = measure(hard_clip(x, 10 ** (BOOST_DB / 20), THRESHOLD), x, 0, False,
                               name, fs, n)
                self.assertTrue(r['finite'])
                self.report['r13_48k_baseline'][f'{name} | {drive:+.0f} dB | usb'] = dict(
                    r13=r, hard_clip=clip)


class RfCaptureGate(unittest.TestCase):
    def test_conducted_rf_capture(self):
        self.skipTest('HARDWARE OUTPUT NOT VERIFIED: no conducted RF capture exists for this '
                      'slice and none is simulated; see docs/gh1-tx-integration.md bench gate')


class OutputTestPrerequisites(unittest.TestCase):
    @unittest.skipUnless(REQUIRED, 'X6200_REQUIRE_OUTPUT_TESTS is not 1')
    def test_output_regressions_can_run(self):
        self.assertIsNone(MISSING, 'output regressions are required but cannot run')


if __name__ == '__main__':
    unittest.main()
