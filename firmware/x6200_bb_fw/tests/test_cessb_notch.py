#!/usr/bin/env python3
"""Notched noise through CESSB: a diagnostic of its in-band cost.

Runs after test_tx_splatter.py in `make -C tests run-tx`, through the same
harness and helpers; the section numbers follow on from its five.  CESSB clips
the envelope and filters what the clipping adds, but the products inside the
passband stay: that is the price of its lower crest and higher average power.  A
signal that stays loud, such as noise, then fills an empty part of its own band.
That fill is printed and never fails the test.

What the checks protect: the adjacent channels stay clean, the ALC has nothing
to limit, noise and speech both get their crest reduction and power, and a
transmission does not depend on the one before it.

Section 6 is G. Dyuldin's notched-noise method (Guru-RF/X6200-Baseband#1,
2026-12-22): noise over 300..2700 Hz with nothing in 1200..1800 Hz, at one input
level, with CESSB off (the reference), with CESSB on, and with CESSB at 2 dB but
its correction left out (tx_chain_harness_nocorr, see cessb_nocorr.c).

Section 7 sends the same noise, and speech, through the line-in model of
test_tx_splatter.py section 3 at the 0.1 W USB settings.  There 0 dBFS is the
source level in front of the ADC, which then limits the audio.

Baseband I/Q on the host, with a linear PA.  His PA comparison at 4 W is a bench
measurement and is not this test.
"""
import sys

import numpy as np

from test_tx_splatter import (BENCH_GAIN_DB, FS, FS_IN, HEADER, N_IN, Harness,
                              measure, row, speech_like, two_tone, upsample2)

NOTCH_BAND_HZ = (300.0, 2700.0)
NOTCH_HZ = (1200.0, 1800.0)
# At 0 dBFS the reference (CESSB off) peaks at the setpoint without the ALC
# limiting, as the method's reference drives the PA to a set power.
NOTCH_LEVEL_DBFS = 0
# CESSB levels: the default, and the top of the range.
CESSB_LEVELS_DB = (0.0, 2.0, 6.0)
# With CESSB off the notch must be at least this empty.  Otherwise the rest of
# the chain fills it, and the fill with CESSB on says nothing about CESSB.
REFERENCE_NOTCH_DB = -30.0
# How far CESSB's correction must bring the adjacent power down.
CORRECTION_MARGIN_DB = 20.0
# What CESSB must do for a signal, by level: least crest reduction and least gain
# in average power, in dB, against CESSB off.  Noise gets its gain too: nothing
# may turn the drive down because a signal stays loud.
GAIN_DB = {'noise': {0.0: (1.5, -0.5), 2.0: (3.0, 1.0), 6.0: (4.5, 2.5)},
           'speech': {2.0: (2.0, 1.0), 6.0: (3.5, 3.0)}}

NOTCH_HEADER = (HEADER.split('\n')[0] + f' {"notch":>7s}\n'
                + HEADER.split('\n')[1] + f' {"dB":>7s}')


def notched_noise(fs, n, band, notch, seed=1):
    """Deterministic noise with unit peak, exactly n-periodic.

    Every FFT bin in the band and outside the notch has the same amplitude and
    a random phase (fixed seed); every other bin is zero.  The notch is empty
    at the input, so whatever the chain leaves in it, the chain made.
    """
    freqs = np.fft.rfftfreq(n, 1 / fs)
    loaded = (((freqs >= band[0]) & (freqs < notch[0])) |
              ((freqs > notch[1]) & (freqs <= band[1])))
    phase = np.random.default_rng(seed).random(freqs.size)
    x = np.fft.irfft(np.where(loaded, np.exp(2j * np.pi * phase), 0), n)
    return x / np.max(np.abs(x))


def notch_db(z, fs):
    """Power per Hz in the notch relative to the loaded part of the band (USB)."""
    freqs = np.fft.fftfreq(len(z), 1 / fs)
    power = np.abs(np.fft.fft(z)) ** 2
    (low, high), (n_low, n_high) = NOTCH_BAND_HZ, NOTCH_HZ
    notch = (freqs >= n_low) & (freqs <= n_high)
    loaded = (((freqs >= low) & (freqs < n_low)) |
              ((freqs > n_high) & (freqs <= high)))
    return 10 * np.log10(power[notch].mean() / power[loaded].mean() + 1e-30)


def main():
    if len(sys.argv) != 3:
        print(f'usage: {sys.argv[0]} <tx_chain_harness> <tx_chain_harness_nocorr>')
        return 2
    harness = Harness(sys.argv[1])
    harness_nocorr = Harness(sys.argv[2])
    failures = []

    def check(ok, text):
        if not ok:
            failures.append(text)

    noise = notched_noise(FS_IN, N_IN, NOTCH_BAND_HZ, NOTCH_HZ)
    speech = speech_like(FS_IN, N_IN, 300, 3000)

    # 6. The notch at one input level, and what the correction is worth.
    print(f'6. Notched noise {NOTCH_BAND_HZ[0]:.0f}..{NOTCH_BAND_HZ[1]:.0f} Hz, '
          f'notch {NOTCH_HZ[0]:.0f}..{NOTCH_HZ[1]:.0f} Hz, {NOTCH_LEVEL_DBFS:+d} dBFS, '
          f'after the ALC\n   notch: power per Hz left in the notch, re the band; '
          f'with CESSB on reported, not checked')
    print(NOTCH_HEADER)
    cases = [('CESSB off (reference)', harness, dict(cessb=0))]
    cases += [(f'CESSB on, {lv:g} dB', harness, dict(cessb=1, level=lv))
              for lv in CESSB_LEVELS_DB]
    cases += [('CESSB 2 dB, correction off', harness_nocorr, dict(cessb=1, level=2.0))]
    adjacent = {}
    for label, runner, keys in cases:
        taps = runner.run_periodic(noise, NOTCH_LEVEL_DBFS, alc=1, **keys)
        post = measure(taps['alc48'], FS)
        depth = notch_db(taps['alc48'], FS)
        adjacent[label] = post
        print(row(label, post, taps['gain']) + f' {depth:7.1f}')
        if not keys['cessb']:
            check(depth <= REFERENCE_NOTCH_DB,
                  f'notched noise, {label}: {depth:.1f} dB in the notch')
        if runner is harness_nocorr or not keys['cessb']:
            continue
        label = f'notched noise, {label}'
        check(taps['gain'].min() > 0.995,
              f'{label}: ALC limited by {20 * np.log10(taps["gain"].min()):.2f} dB')
        check(post['opp'] < -65 and post['up'] < -60,
              f'{label}: adjacent power {post["opp"]:.1f} / {post["up"]:.1f} dBc')
    on, bare = adjacent['CESSB on, 2 dB'], adjacent['CESSB 2 dB, correction off']
    check(on['opp'] <= bare['opp'] - CORRECTION_MARGIN_DB and
          on['up'] <= bare['up'] - CORRECTION_MARGIN_DB,
          f'notched noise, CESSB on, 2 dB: adjacent power {on["opp"]:.1f} / '
          f'{on["up"]:.1f} dBc, less than {CORRECTION_MARGIN_DB:.0f} dB under the run '
          f'without the correction ({bare["opp"]:.1f} / {bare["up"]:.1f} dBc)')

    # 7. The line input can hit the ADC rails before the modulator.
    print(f'\n7. Host line-in, 0 dBFS +{BENCH_GAIN_DB} dB, ADC limiting, '
          '14.1 MHz USB, 100..2900 Hz, 0.1 W\n'
          '   Last 2 s of 6 s.  Opposite, upper, PAPR and average after the ALC; '
          'the notch at each I/Q tap,\n   with CESSB on reported, not checked')
    print(f'{"":28s} {"opp":>7s} {"upper":>7s} {"PAPR":>6s} {"avg":>7s}'
          f' {"iq12":>7s} {"iq48":>7s} {"alc48":>7s}')
    line_in = dict(low=100, high=2900, freq=14100000, power=0.1, alc=1)
    for name, stimulus in (('noise', noise), ('speech', speech)):
        reference = None
        for lv in (None, *CESSB_LEVELS_DB):          # None: CESSB off
            taps = harness.run_periodic(stimulus, BENCH_GAIN_DB, adc_clip=True,
                                        cessb=int(lv is not None), level=lv or 0.0,
                                        **line_in)
            post = measure(taps['alc48'], FS)
            label = f'{name}, CESSB ' + ('off' if lv is None else f'{lv:+g} dB')
            line = (f'{label:28s} {post["opp"]:7.1f} {post["up"]:7.1f}'
                    f' {post["papr"]:6.2f} {post["avg"]:7.2f}')
            if name == 'noise':
                depths = [notch_db(taps[tap], rate) for tap, rate in
                          (('iq12', 12000), ('iq48', FS), ('alc48', FS))]
                line += ''.join(f' {depth:7.1f}' for depth in depths)
                check(lv is not None or max(depths) <= REFERENCE_NOTCH_DB,
                      f'line-in {label}: {max(depths):.1f} dB in the notch')
            print(line)
            if lv is None:
                reference = post
                continue
            # At 0.1 W the model stays at its cold calibration gain.  Check for
            # gain modulation instead of comparing that gain to unity.
            check(np.ptp(taps['gain']) < 0.001, f'line-in {label}: ALC gain varied')
            check(post['opp'] < -65 and post['up'] < (-60 if name == 'noise' else -55),
                  f'line-in {label}: adjacent power {post["opp"]:.1f} / '
                  f'{post["up"]:.1f} dBc')
            if lv in GAIN_DB[name]:
                crest, gain = GAIN_DB[name][lv]
                check(reference['papr'] - post['papr'] > crest,
                      f'line-in {label}: crest only '
                      f'{reference["papr"] - post["papr"]:.2f} dB lower')
                check(post['avg'] - reference['avg'] > gain,
                      f'line-in {label}: average power only '
                      f'{post["avg"] - reference["avg"]:+.2f} dB')

    # The same quiet signal must come out the same from a cold start and right
    # after a loud transmission.
    loud = np.clip(upsample2(noise) * 10 ** (BENCH_GAIN_DB / 20), -1, 1)
    quiet = 0.2 * upsample2(two_tone(700, 1900))[:FS]
    fresh = harness.run(quiet, level=6, **line_in)['iq12']
    keyed = harness.run(np.concatenate((loud, quiet)), level=6,
                        rekey=len(loud) / FS, **line_in)['iq12'][-len(fresh):]
    difference = np.max(np.abs(keyed - fresh))
    print(f'   quiet two-tone after loud noise, against a cold start: '
          f'largest difference {difference:.1e}')
    check(difference < 1e-5, f'line-in: a loud transmission changes the next one '
          f'by {difference:.1e}')

    if failures:
        print('\nFAIL')
        for text in failures:
            print('  ' + text)
        return 1
    print('\nPASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
