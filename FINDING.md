# X6200 USB notch fill under sustained CESSB drive

> Written for our earlier CESSB, the two clip passes in `v1.2.4-rfg1` and `-rfg3`. The figures, files and line numbers
> below are from that version. The limiter it led to has been removed: Georgy's two-stage CESSB runs as he designed it,
> and the fill is accepted as its cost. `firmware/x6200_bb_fw/tests/test_cessb_notch.py` still prints it.

**The host test understated the drive into the envelope clipper.** The extra
drive in the existing line-in model reproduces the RF symptom in the original
12 kHz baseband. The correction FIR rejects out-of-band clipping products
while passing products inside the hole. This explains how the skirts can
stay clean as the hole fills.

## Reproduction before changing the DSP

On `0ef6ff4`, I added the line-in case first. Section 5 still passed at
−35.1 dB. The added case failed the same −30 dB floor at **−21.1 dB** for
+2 and **−14.5 dB** for +6. A further 0.5 dB of input drive gave −19.9 dB
at +2. All host results below use the same seed-1 noise and the same ratio
of mean power per Hz in 1200–1800 Hz to the loaded 300–2700 Hz bins.

| Original DSP, notch after ALC (dB) | Off | +2 | +6 |
|---|---:|---:|---:|
| Section 5, 180–2900 Hz, 1 W, unity input | −115.6 | −35.1 | −19.9 |
| 100–2900 Hz, 14.1 MHz, 0.1 W, unity input | −115.3 | −34.4 | −20.0 |
| Same settings, +3.5 dB drive, no ADC limit | −55.5 | −21.2 | −14.5 |
| Same settings, +3.5 dB drive, ADC limited | −37.5 | −21.1 | −14.5 |
| Sensitivity check, +4 dB drive, ADC limited | −34.7 | −19.9 | −14.0 |
| Supplied 0.1 W RF measurement | −31.0 | −20.4 | −14.1 |

Paths below are relative to `firmware/x6200_bb_fw/` and line numbers refer
to the patched tree unless marked otherwise.

- `tests/test_tx_splatter.py:63–68,183–197,313–315,348–365` distinguishes
  source full scale from ADC full scale. Section 3 already models 0 dBFS
  from the host as +3.5 dB at the ADC, limited to ±1. Section 5 directly
  supplies unity-peak audio without that model. The +3.5 dB is a prior
  line-in fit. The supplied RF data alone cannot establish the exact gain
  or input route. The model also misses the RF off floor and absolute skirts.
- `App/app_radio.c:648–666,711–776,883–888` routes MTX through the right
  ADC unless TXIN overrides it. The host line bypasses the mic processing
  in `App/SDR/sdr_tx.c:280–307`. Raising the drive without imposing ADC
  clipping reproduces the enabled results to 0.1 dB. ADC clipping contributes
  to the off floor but explains little of the extra fill when CESSB is on.

## Where the energy enters

1. **Modulation and rate.** `App/SDR/sdr_tx.c:29–35,47–51,221,298–306,331–334`
   selects USB, decimates 48 kHz audio by four, then runs the USB modulator
   **before** CESSB. The 12 kHz rate matches `App/SDR/sdr_cessb.h:8–10` and
   the coefficient bank. Changing the filter and power alone moves the +2
   result by only 0.7 dB.
2. **Clip error.** On `0ef6ff4`, `App/SDR/sdr_cessb.c:39–40,357–374,391–399`
   applies the requested gain and adds the filtered magnitude-clipping error
   in two passes at −1 and −0.5 dB. At +2 the first pass clips input
   magnitudes above `10^((-1-2)/20) = 0.708`. In the CESSB-off 12 kHz tap,
   244 of 24,000 samples cross that threshold at unity drive versus 3,147
   with the line model (1.0% versus 13.1%). At +6 the latter rises to 44.9%.
3. **Correction bandwidth.** `App/SDR/sdr_cessb.c:110–140,298–309,339–348,459–460`
   selects row 3 for 2800 Hz and shifts USB down by 1500 Hz. The hole becomes
   ±300 Hz. Row 3 passes through ±1150 Hz and reaches 55.48 dB rejection at
   the stopband starting at ±1400 Hz (`App/SDR/sdr_cessb_filters.h:9–29`).
   Its 129 taps give 64 samples of delay per pass. The FIR passes almost all
   the in-hole error. Omitting only the correction in the original host
   control leaves −37.6 dB at 12 kHz for +2, but the post-ALC skirts rise
   from −80.1/−72.1 to −46.0/−46.1 dBc. Disabling correction loses protection.
4. **Downstream.** The original +2 result is −21.09 dB at 12 kHz, −21.10
   after interpolation and −21.10 after ALC (`tests/tx_chain_harness.c:392–419`).
   The two ×2 interpolators are in `App/SDR/sdr_resample.c:367–372,390–396`.
   At 0.1 W the model retains a constant cold calibration gain of 0.6486 on
   the enabled rows. The radio applies ALC, converts to Q1.31 and stages I/Q
   for the FPGA (`App/app_radio.c:512–517,534–566`, `Devices/drv_fpga.c:365–371,650–678`).
   The codec DAC carries monitor audio (`App/app_radio.c:892–905`). The
   FPGA, RF DAC and PA are outside this harness. The fill is present before
   any of those stages.

## Change and limits

The smallest operational change is to reduce source drive before the ADC.
In this model a −3.5 dB source trim at +2 restores −34.4 dB on the original
DSP, with crest falling from 9.84 to 8.04 dB at that same trimmed input.
A fixed cut also costs speech level.

The firmware change confines the backoff to sustained drive in CESSB
(`App/SDR/sdr_cessb.c:46–50,143–151,391–438`). It measures unboosted I/Q
peaks over 40 ms, smooths them per sample with 750 ms rise and 100 ms fall,
and caps gain at the first threshold divided by the sustained peak. The
existing two passes handle excursions. Reset clears the tracker. No extra
signal delay, frequency-specific notch, coefficient changes or ALC changes
are needed.

| Patched line model, final 2 s of 6 s | Noise notch (dB) | Noise crest (dB) | Speech crest (dB) | Speech average vs off (dB) |
|---|---:|---:|---:|---:|
| Off | −37.5 | 8.86 | 10.32 | 0 |
| +2 | −33.7 | 8.10 | 7.94 | +1.36 |
| +6 | −33.7 | 8.10 | 6.33 | +3.47 |

**Tradeoff.** The guard can attenuate below unity. Both settings converge on
continuous loud noise, losing 1.73 dB of average power relative to off.
The first 2 s after keying still measure −23.3 dB at +2 and −18.0 dB at +6,
including startup transients. Both reach −33.6 dB in seconds 2–4. This is
a steady-state mitigation. Short bursts can still fill the hole. At +6,
speech retains 3.99 dB crest reduction versus 4.06 dB before the change.

## Verification

Run from `firmware/x6200_bb_fw/` with NumPy available.

```sh
make -C tests run
make -C tests run-tx
```

Both passed from a clean host build. Section 5 retains the −30 dB floor and
20 dB correction margin and now reads −36.5 dB at +2. Section 6
(`tests/test_tx_splatter.py:397–455`) adds the line model, all three taps,
speech and noise power and crest checks, settling and re-key recovery.
Rerunning the finished tests with both harness binaries built against
`sdr_cessb.c` from `0ef6ff4` failed at all three taps as expected.
Additional USB and mirrored LSB sweeps over seeds 1–10 gave worst settled notches of
−32.2 dB at +3.5 dB drive and −30.3 dB at +4 dB drive for both settings.
These are host results. RF performance after the change remains unverified.
