# GH #1: x6200_bb_fw TX work, slice 1 (CESSB)

Issue: <https://github.com/Guru-RF/X6200-Baseband/issues/1>. This slice ports the
CESSB stage of Georgy Dyuldin's open X6200 baseband firmware into this
repository's portable TX path as an opt-in research lane. It adds output
regression tests to `make test`. Nothing here is RF-validated, nothing is
installable, and `release.json` keeps installation and capabilities disabled.

## Status

| Item | State |
| --- | --- |
| Lane | `src/tx_cessb_bbfw.c`, selected by `tx_dsp_config.cessb_kind = TX_DSP_CESSB_BBFW_12K`. The default stays `TX_DSP_CESSB_R13`, so behavior is unchanged unless the lane is selected. |
| Seam | The existing portable adapter: `tx_port_iq()` after SSB generation and before any output gain, ALC or DAC. Exactly one CESSB stage runs per sample. |
| Rate | Exactly 12000 Hz, upstream's SSB-modulator rate. Publications at any other rate are rejected, and 48 kHz blocks pass through untouched. |
| X6200 OEM hook | None. The analysed OEM TX path runs 48 kHz, 192-sample blocks, and no OEM stage carrying 12 kHz analytic SSB I/Q has been identified. |
| Output evidence | Software plane only: 12 kHz complex baseband at the CESSB output, before interpolation, ALC and DAC. |
| RF evidence | None. The conducted bench gate below is a follow-up, and its test is always reported as a skip. |
| License | The upstream material is GPL version 3 (see NOTICE). The separate r13 permission issue is unchanged. |

## Inputs and provenance

- Upstream: <https://github.com/gdyuldin/x6200_bb_fw>, lightweight tag `v1.1.1`,
  commit `5788664fa8727295f4b875f08e3e224925bf0492` (`git ls-remote` showed the
  same commit for the tag and for `main`). The commit was fetched into a separate
  bare scratch repository and exported with `git archive`. Upstream was handled
  as data only; none of its code or scripts were executed.
- Ported: `App/SDR/sdr_cessb.c` (blob `0263ec0ea74ac277a283f266f789511cf61a66e0`)
  and `App/SDR/sdr_cessb.h` (blob `fe5da5ea23a4f59dce73ca6bd9a8eee8e9e9195f`),
  plus the oscillator and dB helpers it calls (`Sdr_Nco_Init/SetStep/Step`,
  `Sdr_Db2Lin`) from `App/SDR/sdr_common.h` (blob
  `790ff5468041f8b1bccb81f5a93933025382c0b5`), written inline.
  Commit history: 5d5216d "Add CESSB" and 5d8a72d "Update CESSB filtering".
  Author: Georgy Dyuldin.
- Imported: `App/SDR/sdr_cessb_filters.h` (blob
  `3078b54aa12c6f52d8b99a4c98b46e4e9c06b1ff`, sha256
  `1d30314184ea21358b52e05563bf550c75fd906ae519b8061e91a47f153edd7a`, added in
  8cebf18). `tools/import_cessb_bank.py` refuses any other bytes, copies the
  2709 coefficient tokens and the row table verbatim, and pins their digest.
  `--verify-header` (run in `make test`) checks the committed header against
  that digest without needing the upstream input.
- Derivation check: upstream `tools/gen_cessb_filters.py` (blob
  `6601bd023e38b8a07bef471c9d1f2f2ac8764402`) was read but not run. An
  independent Remez re-derivation from its documented parameters (fs 12000 Hz,
  widths 2500..4500 Hz in 100 Hz steps, 250 Hz transition, 0.1 dB ripple,
  55 dB stopband, N = 129) used scipy 1.18.1 and numpy 2.5.5 in an existing
  local venv. It reproduced all 2709 float32 coefficients bit-for-bit. Rows are
  exactly symmetric; worst passband ripple 0.0962 dB, worst stopband 55.34 dB,
  max |DC gain - 1| 6.1e-8. `tests/test_cessb_bbfw.c` re-checks the rows
  against the 0.1 dB / 55 dB specification on every `make test`.
- License: upstream `LICENSE.txt` (blob `f288702d2fa16d3cdf0035b15a9fcbc552cd88e7`)
  matches the SPDX GPL-3.0 text word for word except for the final URL. The
  upstream README says "distributed under the GNU General Public License v3.0".
  No "or later" grant and no per-file notices exist, so the material is used as
  GPL-3.0-only. Combined builds are GPL version 3. The r13 permission blocker
  (gdyuldin/x6100_base_patch `644ac675…`) is unchanged.
- Issue context, recorded and not interpreted: the contributor said the tandem
  match was calibrated with a DSO (forward branch only) and that 0 dBFS is used
  as "max output power". The maintainer asked whether an analyzer or Red Pitaya
  was used; that question was unanswered at the time of writing. This slice
  does not depend on any RF result from either side.

## Tree comparison and seam

| | This repository | x6200_bb_fw v1.1.1 |
| --- | --- | --- |
| Nature | Portable research port for a future OEM patch; no verified hooks | Complete replacement firmware (STM32H725 + FPGA) |
| TX order | caller SSB I/Q, then `tx_port_iq` (CESSB), then OEM gain/ALC (unverified) | 48 kHz audio, TX HPF, mic only (LPF1, compressor, soft clipper 1.26/1.41), LPF2, decimate by 4 (sample picking), SSB modulator at 12 kHz, **CESSB at 12 kHz**, interpolation 12→24→48 kHz, ALC (gain at the FPGA boundary), Q1.31 staging |
| CESSB rate and blocks | Any accepted rate, per sample (r13); X6200 analysis at 48 kHz | 12000 Hz in 16-sample blocks (64-frame codec block / 4) |
| Correction filter | 65-tap Hamming windowed sinc, cutoff at the band edge, 32-sample delay | 129-tap Remez, stopband edge at the band edge, 64-sample delay |
| Modes | Voice LSB/USB only; everything else is bit-exact bypass | LSB, LSB-D, USB, USB-D (data too); AM/NFM/CW/tune/calibration bypass |
| Control | Typed local mailbox (not an I2C layout) | Extended page word `0x4104` (bit 0 enable, bits 8..15 level in 0.1 dB, clamped 0..60) |
| Resets | Every PTT, mode, rate or configuration change (adapter) | TX-mode change, off→on, passband change; **not at PTT** (see below) |

Chosen seam: keep the adapter's post-SSB, pre-gain position and select the
correction source per configuration. The adapter already provides
configuration freeze in TX, RX-boundary publication, the lab interlock,
voice-only gating and PTT resets, and the tests reuse all of them. Rejected
alternatives:

- Replacing r13 globally would change default behavior and existing tests.
- Running the 12 kHz bank at 48 kHz would scale every band edge by 4 and put
  the stopband shelf far outside the passband.
- Wrapping the lane in our own 48→12→48 kHz resampling would invent an
  unverified rate-conversion chain and an OEM hookup. That is upstream's
  architecture and belongs in a native lane.
- Running the lane after r13 would stack two CESSB stages.
- Reusing protocol registers: register 36 already collides with X6200 WFM RX
  EQ, and upstream's `0x4104` belongs to its own extended page. The lane is
  selected only through the typed mailbox's new local word 11. The
  `src/tx_protocol.c` decoder is untouched.

The inherited X6100 8x interpolation candidate is never selected with this
lane. Upstream interpolates 12→48 kHz with its own filters.

## Upstream conventions and how the port follows them

| Topic | Upstream v1.1.1 (code) | Port |
| --- | --- | --- |
| Rate | `SDR_CESSB_RATE_HZ 12000` | Required exactly; other rates rejected |
| Shift | NCO at the band centre 0.5(low+high); step (cos d, lower ? +sin d : −sin d), d = 2π·centre/12000; renormalised every 2048 samples | Same arithmetic, float32, PI literal equal to `(float)M_PI` |
| Level | `power_up = expf(dB·0.1151292546)`, default 2 dB, clamped 0..6 | Same formula; 0..6 dB accepted, values outside rejected (not clamped) |
| Clip | `clipping_th = expf(1·0.1151292546)` (+1 dB) | From `cessb_threshold`; its default `1.1220184543f` is bit-identical (0x3f8f9e4d) |
| Correction | `corr = w·scale − w`, `scale = th/|w|` if `|w| > th` | Same |
| Filter | CMSIS `arm_fir_f32`, causal, blocks of 16 | Per-sample direct form over a mirrored history; same causal sum oldest→newest. Rows are exactly symmetric (tested), so tap order matches. |
| Delay | 64-sample delay of the boosted shifted signal | Same; the un-mix uses the same, pre-step NCO sample |
| Row | floor((W−2500)/100); W > 4500 → row 20 (code: "narrower than the band: safe"); W < 2500 → silent bypass | Same rows; W < 2500 rejected. Upstream `docs/tx-path.md` says a wider width "uses the narrowest row"; the code uses the widest row (4500 Hz), which is still narrower than the band. The port follows the code. |
| Invalid input | No NaN guard | Inherited adapter/core guard: reset and output zero |
| Sideband change | Reset via TX-mode notification | Reset when the per-call sideband flips |
| PTT | No CESSB reset (see below) | Full reset at every PTT transition |
| Units | Contributor: 0 dBFS = maximum output power | Not assumed. Outputs are normalised software samples, and the peak exceeds 1.0 under overdrive (up to 2.43 recorded below). |

**PTT observation (code reading only).** In v1.1.1, `on_rx_tx()` in
`App/SDR/sdr_tx.c` clears only the audio HPF/LPF1/LPF2 states when leaving TX.
CESSB state is cleared by `cessb_reset()` only through a TX-mode change, an
off→on enable or a passband change. `Sdr_Tx_SetFilterFreq()` returns early for
an unchanged band and is only called from the host-link TX-filter word.
`s_tx_signal_inhibit` applies only to the calibration PTT source. So a voice
key-down appears to start with up to 64 delayed samples (5.3 ms) and up to 128
samples of correction-filter history from the previous transmission. Whether
the ALC soft-start ramp, FPGA reset or T/R sequencing hides this on hardware
has not been checked. The port resets on every PTT. The stale-state fault
injection below shows that the transition check rejects that behavior
(−22.8 dB leftover energy, 1.74 peak amplitude in a silent lead-in). This may
be worth raising with the contributor; this slice wrote nothing to the issue.

## Verification

Plane and units, used everywhere below:
- Samples are the 12 kHz complex baseband at the CESSB output (pre-interpolation,
  pre-ALC, pre-DAC), in the normalised float units of the configured clip
  threshold (1.1220 = +1 dB re 1.0).
- "dB re th" is relative to that threshold. "dBc" is a power ratio re the
  wanted-band power in the same plane.
- None of these numbers are RF power, PEP, emission or PA measurements.

Tests added to `make test`:

- `tests/test_cessb_bbfw.c` (C, no dependencies):
  - Bank integrity and spec: symmetry, DC, ripple ≤ 0.1 dB, stopband ≥ 55 dB.
  - Row selection, and rate, width and level validation, including rejection
    at 8, 11.999, 12.0005, 12.5, 24, 48, 96 and 192 kHz.
  - An independent double-precision whole-signal model with direct NCO phase
    and plain convolution, for LSB and USB at −6, +3, +6 and +12 dB
    (max error 2.03e-6; the test bound is 2e-4).
  - Linear-region exact 64-sample latency and constant rotation.
  - Reset, NaN and sideband-change clears.
  - Through the adapter: equality with the core, invariance to block splits
    {whole, 16, 192, mixed}, OFF→ON→OFF toggles at RX boundaries, hard PTT
    reset to a fresh-run equivalent, BYPASS/interlock/OFF bit-exactness,
    48 kHz refusal, TX freeze, corrupt mailbox word, the interpolator gate, and
    impulse latency (64 vs r13's 32).
- `tests/test_tx_output.py` (numpy): identical stimuli through the production
  adapter via `build/tx_output_fixture.so`, test-only and never in the payload.
  - Paths: OFF; "boost only" (the bbfw lane with an unreachable threshold);
    r13 at the same 12 kHz plane; and bbfw.
  - Each stimulus is exactly 12000-periodic. Three periods run and the third is
    analysed with a rectangular coherent window, so every component sits on an
    exact 1 Hz bin. Settling is 1 s against a 193-sample memory.
  - Stimuli: coherent two-tones 700/1900 Hz (all IMD out of band) and
    1500/1800 Hz (IM3 in band), plus a deterministic speech-like signal. The
    speech-like signal has three gated syllables, a coherent glottal harmonic
    series, an 80–160 Hz f0 glide, formants, and an FFT-exact 300–3000 Hz
    analytic band. PAPR is 12.24 dB.
  - Drives: −6, +6 and +12 dB boosted peak re threshold, in both LSB and USB.
  - Peaks use the existing `reconstructed_peak` (8x Kaiser sinc).
  - Results go to `build/reports/tx_output_metrics.json` and the console.
- `tests/test_cessb_bank.py`: committed bank tokens equal the pinned upstream
  digest, in the canonical layout. Mutating any token is detected.

Asserted criteria for the candidate (all at +6 and +12 dB, LSB and USB, every
stimulus), with their basis:

| Check | Criterion | Basis |
| --- | --- | --- |
| Containment | out-of-passband and unwanted-sideband power ≤ (same signal's hard-clip value − 55 dB) and ≤ −60 dBc | Outside the band, the lane's output is only the filtered clip correction, and the bank's stopband starts at the band edges with ≥ 55 dB (spec, re-verified). The ceiling is a backstop. |
| Peak control | ≥ 40 % of the overdrive (dB) removed, vs the boost-only path | The strongest negative control (OFF at +6 dB) removes 33 %; the candidate removes ≥ 44 % |
| Crest | speech-like PAPR ≥ 2 dB below boost-only | Measured 2.57 / 3.44 dB |
| Intended signal | in-band SDR (after LS gain) ≥ min(hard-clip in-band SDR, 38 dB) − 1 dB; tone balance < 0.25 dB; in-band IM3 within 1 dB of the hard clip's | In the passband, CESSB equals the clip up to the ≤ 0.1 dB ripple on the correction, i.e. a 1.16 % (−38.7 dB) error |
| Linear region | −6 dB: SDR > 100 dB vs delayed input with exactly +2.00 dB gain; first 64 samples exactly zero | Pure delay, boost and rotation |
| Latency | measured lag equals design (OFF 0, r13 32, bbfw 64) | Constants exported by the fixture |
| Sidebands | LSB output is bitwise `conj(USB)` for OFF, r13 and bbfw | Exact symmetry of the arithmetic |
| Splits | bitwise identical for {whole, 1, 16, 64, 192, mixed} blocks | Per-sample state |
| PTT | burst after key-up bit-identical to a fresh run; silent lead-in exactly zero (bbfw and r13) | Adapter reset |
| Non-voice and bypass | BYPASS mode, 48 kHz blocks with a 12 kHz configuration, OFF: bit-exact | Existing policy kept |
| Bounds | finite; max |y| ≤ boosted input peak | No gain beyond the configured level |

Negative controls go through the same checks, and each must fail:

| Control | Rejected by |
| --- | --- |
| Boost only (ineffective CESSB), 12 cases | peak control (0.00 of the overdrive removed) |
| OFF presented as CESSB, 12 cases | peak control (0.33 at +6 dB, 0.17 at +12 dB) |
| Hard clip (no correction filter), 12 cases | containment, e.g. speech +6 dB: −22.58 dBc vs a −77.58 dBc limit |
| USB audio in an LSB block (wrong sideband) | peak control (0.06 / 0.02) and unwanted sideband (−26.4 dBc) |
| History lost at every 192-sample block (fixture fault) | containment (−10.48 dBc) and in-band fidelity |
| Output shifted by 3300 Hz (wrong un-mix sign) | in-band fidelity (SDR −43.1 dB) and containment |
| No reset at key-up (fixture fault), bbfw and r13 | transition: 1.74 / 1.60 leftover amplitude; −22.76 / −23.63 dB leftover energy |

Mutation check: real code defects, one at a time, in a scratch copy of the
tree. Each row shows the whole `make test REQUIRE_OUTPUT_TESTS=1` result (it
stops at the first failing C test) and the output layer run alone
(`tests/test_tx_output.py` against a fixture built from the mutated sources).
An unmutated control copy passes both.

| Defect | `make test` | Output layer alone |
| --- | --- | --- |
| NCO step sign swapped | red (C reference model) | red: intended signal, peak control, containment, wrong-sideband control, bounds |
| Correction sign flipped | red (C reference model) | red: intended signal, peak control, bounds |
| Widest bank row always used | red (C reference model) | red: containment |
| Un-mix one oscillator step late | red (C reference model) | green: a constant output phase rotation is not observable in these metrics (or at RF); only the reference model catches it |
| Level ignored (`power_up = 1`) | red (C reference model) | red: intended signal, peak control, linear region |
| Threshold ignored (fixed 1.0) | red (C reference model) | red: intended signal, peak control, containment, ineffective-control check |
| Rate check relaxed to ≥ 12 kHz | red (C validation table) | red: 12 kHz-only check |
| No reset on a sideband flip | red (C reset test) | green: the adapter resets on every mode change, so this state is unreachable through it |
| Lane not cleared by `tx_dsp_reset` | red (C reset test) | red: hard PTT reset, block-reset control |
| Dispatch removed (r13 runs instead) | red (C reference model) | red: intended signal, containment, latency, linear region |
| Mailbox word 11 ignored | red (C adapter test) | red: intended signal, containment, latency, linear region |
| Interpolator kind gate removed | red (C adapter test) | green: the output layer does not use the interpolator |
| Bank row 2 centre tap × 1.01 | red (C bank spec); `test_cessb_bank` and `--verify-header` are also red | red: containment |

## Recorded numbers (baseline vs candidate)

Generated from `build/reports/tx_output_metrics.json`. The table columns are:

- **Peak** is the 8x-reconstructed settled peak.
- **PAPR** is the settled peak-to-RMS ratio.
- **Gain** is the least-squares gain vs the unboosted input.
- **In-band SDR** is measured after that gain, 300–3000 Hz.
- **Out-of-passband** is power outside both sidebands' 300–3000 Hz bands;
  **unwanted sideband** is −3000…−300 Hz for USB.

**two-tone 700/1900 Hz** (USB; LSB output is the bitwise conjugate, identical metrics)

| drive / path | peak (8x) dB re th | PAPR dB | RMS dB re th | gain dB | in-band SDR dB | out-of-passband dBc | unwanted sideband dBc | IM3 dBc |
|---|---|---|---|---|---|---|---|---|
| -6 dB OFF | -8.00 | 3.01 | -11.01 | +0.00 | inf | -156.8 | -162.0 | -166.5 |
| -6 dB boost only (control) | -6.00 | 3.01 | -9.01 | +2.00 | 141.7 | -145.5 | -151.0 | -159.9 |
| -6 dB r13 (baseline) | -6.00 | 3.01 | -9.01 | +2.00 | 115.8 | -133.5 | -137.6 | -162.2 |
| -6 dB **bbfw (candidate)** | -6.00 | 3.01 | -9.01 | +2.00 | 141.7 | -145.5 | -151.0 | -159.9 |
| -6 dB hard clip (control) | -6.00 | 3.01 | -9.01 | +2.00 | 275.6 | -156.8 | -162.0 | -166.5 |
| +6 dB OFF | +4.00 | 3.01 | +0.99 | +0.00 | inf | -155.7 | -159.0 | -165.4 |
| +6 dB boost only (control) | +6.00 | 3.01 | +2.99 | +2.00 | 140.6 | -144.0 | -151.3 | -153.3 |
| +6 dB r13 (baseline) | +1.47 | 2.78 | -1.31 | -2.30 | 61.9 | -28.8 | -75.8 | -25.8 |
| +6 dB **bbfw (candidate)** | +1.72 | 3.01 | -1.29 | -2.28 | 54.5 | -80.4 | -82.2 | -78.0 |
| +6 dB hard clip (control) | +0.29 | 1.10 | -1.10 | -2.31 | 169.4 | -15.9 | -16.0 | -13.1 |
| +12 dB OFF | +10.00 | 3.01 | +6.99 | +0.00 | inf | -154.9 | -164.4 | -163.0 |
| +12 dB boost only (control) | +12.00 | 3.01 | +8.99 | +2.00 | 142.3 | -143.5 | -149.0 | -154.9 |
| +12 dB r13 (baseline) | +1.72 | 2.68 | -0.96 | -7.96 | 51.4 | -25.8 | -72.4 | -22.8 |
| +12 dB **bbfw (candidate)** | +2.11 | 3.01 | -0.90 | -7.89 | 44.0 | -74.7 | -74.8 | -75.1 |
| +12 dB hard clip (control) | +0.75 | 0.46 | -0.46 | -7.97 | 165.6 | -11.9 | -11.9 | -10.1 |

**two-tone 1500/1800 Hz** (USB; LSB output is the bitwise conjugate, identical metrics)

| drive / path | peak (8x) dB re th | PAPR dB | RMS dB re th | gain dB | in-band SDR dB | out-of-passband dBc | unwanted sideband dBc | IM3 dBc |
|---|---|---|---|---|---|---|---|---|
| -6 dB OFF | -8.00 | 3.01 | -11.01 | -0.00 | inf | -154.8 | -159.6 | -164.9 |
| -6 dB boost only (control) | -6.00 | 3.01 | -9.01 | +2.00 | 142.0 | -145.9 | -147.6 | -143.3 |
| -6 dB r13 (baseline) | -6.00 | 3.01 | -9.01 | +2.00 | 115.8 | -135.3 | -139.2 | -160.9 |
| -6 dB **bbfw (candidate)** | -6.00 | 3.01 | -9.01 | +2.00 | 142.0 | -145.9 | -147.6 | -143.3 |
| -6 dB hard clip (control) | -6.00 | 3.01 | -9.01 | +2.00 | 267.8 | -154.8 | -159.6 | -164.9 |
| +6 dB OFF | +4.00 | 3.01 | +0.99 | +0.00 | inf | -154.1 | -157.3 | -165.8 |
| +6 dB boost only (control) | +6.00 | 3.01 | +2.99 | +2.00 | 141.9 | -147.1 | -149.0 | -143.6 |
| +6 dB r13 (baseline) | +0.21 | 1.26 | -1.07 | -2.28 | 12.8 | -89.7 | -102.2 | -12.9 |
| +6 dB **bbfw (candidate)** | +0.27 | 1.33 | -1.06 | -2.27 | 12.8 | -97.7 | -103.5 | -13.0 |
| +6 dB hard clip (control) | +0.06 | 1.07 | -1.07 | -2.29 | 12.7 | -39.2 | -42.3 | -12.9 |
| +12 dB OFF | +10.00 | 3.01 | +6.99 | +0.00 | inf | -157.1 | -156.4 | -171.2 |
| +12 dB boost only (control) | +12.00 | 3.01 | +8.99 | +2.00 | 143.0 | -147.8 | -149.3 | -144.0 |
| +12 dB r13 (baseline) | +0.47 | 0.92 | -0.47 | -7.96 | 9.1 | -86.1 | -97.9 | -10.3 |
| +12 dB **bbfw (candidate)** | +0.61 | 1.06 | -0.45 | -7.93 | 9.2 | -92.4 | -95.7 | -10.4 |
| +12 dB hard clip (control) | +0.06 | 0.49 | -0.49 | -8.00 | 9.1 | -34.4 | -36.8 | -10.3 |

**speech-like** (USB; LSB output is the bitwise conjugate, identical metrics)

| drive / path | peak (8x) dB re th | PAPR dB | RMS dB re th | gain dB | in-band SDR dB | out-of-passband dBc | unwanted sideband dBc |
|---|---|---|---|---|---|---|---|
| -6 dB OFF | -7.93 | 12.24 | -20.24 | +0.00 | inf | -154.6 | -158.4 |
| -6 dB boost only (control) | -5.93 | 12.24 | -18.24 | +2.00 | 142.9 | -144.1 | -148.7 |
| -6 dB r13 (baseline) | -5.93 | 12.24 | -18.24 | +2.00 | 116.6 | -123.3 | -135.8 |
| -6 dB **bbfw (candidate)** | -5.93 | 12.24 | -18.24 | +2.00 | 142.9 | -144.1 | -148.7 |
| -6 dB hard clip (control) | -5.93 | 12.24 | -18.24 | +2.00 | 287.4 | -154.6 | -158.4 |
| +6 dB OFF | +4.07 | 12.24 | -8.24 | +0.00 | inf | -154.6 | -158.5 |
| +6 dB boost only (control) | +6.07 | 12.24 | -6.24 | +2.00 | 142.9 | -144.1 | -148.6 |
| +6 dB r13 (baseline) | +2.31 | 9.22 | -6.90 | +1.26 | 17.5 | -36.1 | -85.5 |
| +6 dB **bbfw (candidate)** | +2.88 | 9.67 | -6.79 | +1.38 | 17.6 | -81.3 | -84.2 |
| +6 dB hard clip (control) | +0.35 | 6.94 | -6.94 | +1.19 | 17.4 | -22.6 | -24.9 |
| +12 dB OFF | +10.07 | 12.24 | -2.24 | +0.00 | inf | -154.7 | -158.4 |
| +12 dB boost only (control) | +12.07 | 12.24 | -0.24 | +2.00 | 142.9 | -144.0 | -148.4 |
| +12 dB r13 (baseline) | +4.52 | 7.64 | -3.14 | -1.31 | 10.0 | -27.5 | -83.1 |
| +12 dB **bbfw (candidate)** | +6.73 | 8.80 | -2.09 | -0.32 | 9.3 | -76.5 | -81.6 |
| +12 dB hard clip (control) | +0.97 | 3.73 | -3.73 | -2.07 | 9.8 | -15.5 | -20.8 |

**Inherited r13 lane at 48 kHz** (the repository's X6200 analysis rate), same band, boost and threshold

| stimulus / drive | peak (8x) dB re th | PAPR dB | RMS dB re th | gain dB | in-band SDR dB | out-of-passband dBc | unwanted sideband dBc | tone gains dB |
|---|---|---|---|---|---|---|---|---|
| speech-like +12 dB | +5.71 | 8.41 | -2.70 | -0.67 | 12.0 | -25.4 | -53.7 | - |
| speech-like +12 dB hard clip | +0.20 | 3.75 | -3.75 | -2.02 | 9.9 | -15.6 | -20.8 | - |
| speech-like +6 dB | +2.65 | 9.50 | -6.85 | +1.40 | 18.8 | -32.2 | -51.3 | - |
| speech-like +6 dB hard clip | +0.10 | 6.99 | -6.99 | +1.20 | 17.5 | -22.7 | -25.0 | - |
| two-tone 700/1900 Hz +12 dB | +3.50 | 2.30 | +1.20 | -5.97 | 14.5 | -22.9 | -39.3 | -4.46, -7.79 |
| two-tone 700/1900 Hz +12 dB hard clip | +0.03 | 0.49 | -0.49 | -8.00 | 170.2 | -12.0 | -12.1 | - |
| two-tone 700/1900 Hz +6 dB | +1.90 | 2.52 | -0.61 | -1.64 | 23.7 | -24.0 | -40.4 | -1.09, -2.23 |
| two-tone 700/1900 Hz +6 dB hard clip | +0.06 | 1.07 | -1.07 | -2.29 | 176.6 | -15.6 | -15.8 | - |

Reading the numbers:

- **Containment.** At the same 12 kHz plane, boost and threshold, the bbfw lane
  holds out-of-passband products 45–52 dB lower than r13 for the wide two-tone
  and speech-like stimuli. Speech at +6 dB is −81.3 vs −36.1 dBc; the
  700/1900 Hz IM3 is −78.0 vs −25.8 dBc. r13's correction filter is −6 dB at
  the band edges. The bbfw bank's stopband starts there.
- **Overshoot.** The price is more residual overshoot. Speech-like is +2.88 vs
  +2.31 dB re threshold at +6 dB, and +6.73 vs +4.52 dB at +12 dB. A single
  clip-and-filter pass is not a hard envelope limiter. Upstream relies on its
  downstream ALC (peak limiter and look-ahead delay) for the remainder. This
  repository has no such stage, so a native integration must budget that
  headroom: settled speech-like samples reach 2.43 (+6.7 dB re threshold) at
  +12 dB overdrive.
- **Key-down transient (both lanes).** An abrupt full-amplitude onset is not
  limited at first. The delayed signal arrives while the correction history is
  still empty, so the output peaks exactly at the lane delay:
  - 700/1900 Hz at +12 dB: bbfw +7.42 dB re threshold at sample 64 (settled
    +2.11 dB); r13 +7.15 dB at sample 32 (settled +1.72 dB).
  - At +6 dB: +3.57 and +3.40 dB.
  - The gated speech-like onset shows no excess over its settled peak.
  - The first-period peak is recorded per run (`startup_peak_db`). Upstream
    precedes this stage with a soft-start ALC ramp; whether that covers the
    transient is a native-lane check (see the ALC slice below).
- **The 700/1900 Hz two-tone.** Every clip product falls outside the band, so
  the lane removes them and the output stays a clean, compressed two-tone
  (PAPR 3.01 dB unchanged). Its peak reduction here is gain compression, not
  crest reduction. The 1500/1800 Hz pair and the speech-like signal show crest
  reduction with inherent in-band IMD (IM3 −13 dBc at +6 dB, equal to the hard
  clip's).
- **r13 at 48 kHz.** The inherited lane is worse there: tone gains −1.09 vs
  −2.23 dB at +6 dB, out-of-passband −24 dBc. This is why the bbfw lane is
  not offered at 48 kHz.

Other recorded figures:

- Payload (`make payload`, Cortex-M7 hard-float, `-Os`): text grows from 4728
  to 16802 bytes, of which 10836 bytes are the bank's read-only data. One new
  libm dependency: `expf`.
- `tx_dsp_state` grows from 1620 to 4256 bytes, even when the lane is unused.

## Other v1.1.1 TX changes: separate slices for the native lane

None of these are implemented here. Each one needs hardware the portable tree
does not model (ALC detector, FPGA, keyer GPIO, PA bias DACs). Simulating
those registers or analog paths would not be production integration. The
software analogue of the FPGA flush, a hard reset at PTT, is already covered
above.

1. **ALC update (543afba).** Adds a ramp probe that turns the 32-scan RX→TX
   soft-start into a transfer measurement, a slow trim bounded by that
   estimate, and a per-band K cache recalled on band change. A leaky,
   confidence-weighted window is reset on band change and on tune entry/exit,
   and `App_Alc_NotifyTxStop()` is called at TX→RX.
   - Native lane only: it depends on forward-power ADC scans, the tandem-match
     calibration and drive-to-detector transport delay (6 blocks, "measured on
     hardware").
   - Automated output fixture needed: a recorded or hardware-in-the-loop
     sequence of TX bursts that logs, per block, the published I/Q peak, the
     applied ALC gain and the forward-power reading.
   - Assertions: monotone ramp to the setpoint within the ramp length; no gain
     overshoot above the setpoint at key-down; per-band K recalled after a band
     round trip (second key-down starts at the cached working point, within a
     tolerance set from a measured baseline); no window reset leaking across
     tune entry/exit; TX→RX notification precedes the next ramp.
   - Bursts must include short CW elements (ramp inside one element), voice
     with pauses, and a long tail at key-up.
2. **FPGA TX reset on TX→RX (34708ec).** `Drv_Fpga_TxReset()` stops the FPGA
   replaying its last sample block, "a rectangular burst", at the next key-down.
   - Native lane only (FPGA register).
   - Automated output test: capture the FPGA-bound sample stream (or the
     conducted output) across key-up/key-down pairs where the previous burst
     ends at full amplitude, and require the first post-key-down block to
     contain only new-burst samples. A known marker in the last pre-key-up
     block must not reappear.
   - This repository's equivalent at its own seam is the adapter's hard PTT
     reset, tested above for both lanes.
3. **Straight key keys from the tip only (abcf03a).** One condition in the
   keyer debounce (`sdr_cw.c`). This repository has no keyer or CW path, and
   the brief excludes CW changes.
   - Native test: drive tip and ring inputs through the debounce with a
     scripted GPIO trace in straight-key mode, and assert keying (TX request
     and CW envelope) follows only the tip. Iambic modes must be unchanged.
4. **PA bias on board revision ≤ 1 (40340a0, Dave Stewart, merged a7a3f5f).**
   Enables the bias DACs on revision 1 using the same calibration fields.
   Upstream's comment cites one revision-1 board: 5 W into a dummy load at
   SWR 1.0 on 40/20 m, and full power into a matched antenna.
   - Hardware gating only.
   - Native test: per-revision board-detect fixtures asserting the bias DAC
     stays disabled above revision 1 and is written only from calibrated
     fields. Then a bench bias-current check on each revision before enabling
     it.

## Conducted bench gate (follow-up only; not performed)

No radio was contacted and nothing was transmitted. A future A/B gate for
this lane, once a native 12 kHz lane exists, would be:

- **Output plane.** Antenna connector into a 50 Ω dummy load rated above the
  transmitter's maximum, via a calibrated high-power attenuator chain to the
  analyzer or Red Pitaya input. Record the total attenuation and its frequency
  response per band. Report levels referred to the antenna port, as the
  analyzer measures them.
- **Overload exclusion.** Before any CESSB comparison, step the attenuation by
  10 dB and confirm every reported product moves by exactly 10 dB (±0.5 dB).
  Also confirm the instrument's own IMD floor with a two-tone from a clean
  source at the same input level. Readings that fail either check are
  discarded.
- **Settings.**
  - Low power first (≤ 5 W), then the operating powers, on 80/40/20/10 m.
  - Identical TX filter (300–3000 Hz), level, mic or line source, and ALC
    settings; only the CESSB enable differs between A and B.
  - Repeat the two-tone runs at fixed drive levels matching the software runs.
  - The ALC stays in the loop because it is part of the real chain. A second,
    open-loop two-tone calibration source run isolates the PA.
- **A/B measurements.** Two-tone IMD3/IMD5 re PEP, adjacent-channel and
  wideband spectrum in a stated RBW and detector, PEP and average power on the
  same instrument, and peak-to-average via a 99.99 % CCDF point.
  Key-down/key-up spectra (zero-span envelope and swept spectrum) cover:
  - the CW element ramp;
  - voice key-down into silence;
  - key-up during speech.
- **Thresholds.** Taken from the measured CESSB-off baseline of the same radio
  and setup, plus the applicable regulatory or band-plan limits for the
  operator's licence (as published, not invented here). CESSB-on must not
  raise any product above the baseline beyond the instrument's repeatability,
  and key-down must not show the previous burst's content.
- **Before trusting any result.** The software-plane predictions above (for
  example out-of-passband −81 dBc vs −36 dBc at +6 dB speech) must not be
  assumed to survive the interpolator, ALC, DAC and PA. Only measured A/B
  differences count.

## Rerun

```sh
make test                         # C tests, output regressions, bank provenance
make test REQUIRE_OUTPUT_TESTS=1  # fail instead of skipping without numpy
make payload CROSS=/path/to/arm-none-eabi-
python3 tools/import_cessb_bank.py --upstream /path/to/x6200_bb_fw-v1.1.1 --check
```
