# Merged X6200 baseband firmware: controlled test plan

Status: **draft, nothing in this plan has been run on a radio.** Goal: one
X6200 baseband firmware that combines Georgy Dyuldin's
[x6200_bb_fw](https://github.com/gdyuldin/x6200_bb_fw) v1.1.1 (`5788664f`) with
the work in this repository, released only after every gate below has passed.

## 1. What gets merged

Proposed base: x6200_bb_fw v1.1.1, with its history and authorship kept. It is a
complete firmware; this repository has no bootable image.

| Area | From | Action |
| --- | --- | --- |
| Boot, drivers, RX, CW, AM/FM, ALC, protections, ATU, telemetry | x6200_bb_fw | Keep as is |
| CESSB filter bank and 12 kHz stage | x6200_bb_fw | Keep; it contains out-of-band products better than ours |
| CESSB state cleared at every PTT | this repository | Add (M1) |
| TX output regression tests and negative controls | this repository | Add, run against the merged sources (M2) |
| Compressor threshold, makeup and gate as host settings | this repository | Add to the existing compressor (M3). Theirs takes ratio and on/off from the host; threshold is console-only |
| Settings published atomically and frozen during TX | this repository | Compare with their block-boundary updates first; add only if a test shows a gap (M4) |
| CESSB, CW peak and TX filter controls | x6200_bb_fw extended page | Keep the page; add the OpenX6X00 side (M5, separate repository) |
| Our older CESSB and 8x interpolation table | this repository | Do not merge |

Before M3: our compressor derives from x6100_base_patch r13, which has no
license grant we could find. It needs permission from its authors, or a clean
implementation inside the x6200_bb_fw compressor.

## 2. Rules that keep the tests controlled

1. **One change at a time.** M1 to M5 are separate commits, each with a build
   before and after it.
2. **Every audio change can be switched off** at run time, so A and B use the
   same build. M1 is a fix without a switch; compare its before/after builds.
3. **Known build.** Record commit, toolchain, image SHA-256 and board revision
   with every result. No result counts without them.
4. **Known signal.** Use the fixed stimuli in section 3, not live speech.
5. **One variable.** Band, power, supply, temperature window, filter and level
   stay fixed within an A/B pair. Run A-B-A; if the two A runs differ by more
   than the agreed repeatability, discard the set.
6. **Limits are written down before the B run.**
7. **A failed test stops that change**, not the whole merge. Fix or drop it,
   then repeat its tests from gate G1.

## 3. Stimuli

| ID | Signal | Used for |
| --- | --- | --- |
| S1 | Two-tone 700/1900 Hz | IMD that falls outside the passband |
| S2 | Two-tone 1500/1800 Hz | IMD inside the passband |
| S3 | Deterministic speech-like signal, 300-3000 Hz | Peak, crest factor, splatter |
| S4 | Full-level burst, key-up, then silence at the next key-down | Leftover audio |
| S5 | CW dits at several speeds | Key shape, regression |
| S6 | Built-in two-tone (Debug build, ALC bypassed) | PA linearity only: it does not pass through CESSB |

S1 to S4 enter through the USB or host line input, which bypasses the microphone
compressor and voice clipper. Compressor tests (M3) need the microphone path.

## 4. Gates

### G0: agree (no code)

- Base, license and the M1 to M5 list.
- Meaning of 0 dBFS, CESSB level and clip threshold; which stage owns the final peak limit.
- Extended-page addresses and layout version.

### G1: software, automated on every commit

| ID | Test | Pass |
| --- | --- | --- |
| SW1 | Merged tree builds Debug and Release | No errors; image fits flash and RAM |
| SW2 | Existing tests of both projects | All pass, no unexpected skips |
| SW3 | S1-S3, LSB and USB, CESSB on | Out-of-passband and unwanted sideband at or below -60 dBc at the CESSB output |
| SW4 | S1-S3 after CESSB plus peak limiter | Peak within the limit agreed in G0 |
| SW5 | S4 for each TX stage with memory | Silence in gives exactly zero out |
| SW6 | CESSB off; CW, AM, FM | Bit-identical to v1.1.1 |
| SW7 | Invalid, out-of-range and mid-TX settings | Rejected, clamped or deferred as documented |
| SW8 | Each deliberate defect (no filter, no reset, wrong sideband) | Test fails |

SW3, SW5 and SW8 exist here for our CESSB port. They still have to be connected
to the merged sources. SW4 is new: the ALC closes its loop through hardware, so
only its I/Q peak limiting can be tested in software.

### GR: recovery from a dead baseband (hard stop before G2)

No merged build is flashed until every row is answered with evidence. "It went
back to the previous firmware" is not enough: that uses a working baseband.

The normal update asks the **running** baseband to enter its bootloader (host
command `0x800A`). If the baseband does not run, that route may be gone.

| ID | Question | Pass |
| --- | --- | --- |
| RC1 | Which flash range does the Xiegu bootloader (`0x08000000`) erase and write? | Known; it never erases itself. The merged image is linked at `0x08020000` or above and fits the accepted length |
| RC2 | Does it check the image before starting it? | Behavior with a truncated or corrupt image is known |
| RC3 | Can the bootloader be entered without a working application? | A documented way exists (key, serial or debug port), including how the Linux side gets power |
| RC4 | What happens after an interrupted update? | The update can be started again |
| RC5 | Is calibration kept? | Backed up first; identical after recovery |
| RC6 | Recovery rehearsal | On a radio or board set aside for this, with a debug probe or another independent recovery route ready: an image that does not start is replaced by the previous firmware, following the written steps |

Start with documentation and existing experience (RC1-RC5). RC6 can leave a radio
unusable, so it needs its own explicit approval. If RC3 has no answer, stop: do
not flash.

This concerns the baseband chip's bootloader. U-Boot belongs to the Linux side
and is not changed by this merge; X6200 cards that do not start are tracked in
[OpenX6X00 #47](https://github.com/Guru-RF/OpenX6X00/issues/47). Use a card and
radio that start reliably for these tests.

### G2: radio on the bench, receive only

Needs GR passed and explicit approval to flash.

| ID | Test | Pass |
| --- | --- | --- |
| RX1 | Return to the previous firmware | Proven first, on this radio, with calibration backed up and unchanged afterwards |
| RX2 | Boot, power off, 2 h run | No reset, fault or lost I2C/telemetry |
| RX3 | RX level and audio in all modes against v1.1.1 | Within repeatability |
| RX4 | CPU load (console mode `u`) | Below the margin agreed in G0 |
| RX5 | OpenX6X00 reads and sets each control; also with stock firmware | Correct value applied; controls hidden when unsupported |

### G3: transmit into a dummy load

Needs explicit approval to transmit. Radio, then power-rated 50 ohm load or
attenuator, then calibrated attenuation, then analyzer or Red Pitaya. Never an
antenna. Start at the lowest power on one band.

| ID | Test | Pass |
| --- | --- | --- |
| TX0 | Measurement check: add 10 dB attenuation | Every product drops 10 dB +/- 0.5 dB, otherwise the receiver is overloaded |
| TX1 | Protections: temperature reading, TX timeout/PTT release | Transmission always ends on command |
| TX2 | S6, PA baseline | Recorded, no limit |
| TX3 | S1-S3, CESSB off/on at the same PEP | Splatter, unwanted sideband and out-of-band IMD no worse than off, within repeatability |
| TX4 | Same runs: average power | Recorded; CESSB should raise it at equal PEP |
| TX5 | S4, zero-span at key-down and key-up | No trace of the previous burst; no peak above the agreed PEP limit |
| TX6 | S5 and tune carrier against v1.1.1 | No change |
| TX7 | Repeat TX3-TX5 per band, then at higher power | Same limits |
| TX8 | Harmonics and spurious per band | Within the applicable emission limits |

**Stop at once** if PTT does not release, power exceeds the setpoint, the PA
temperature or supply current is abnormal, or a protection trips.

### G4: release decision

- G0, G1, GR, G2 and G3 passed on every board revision named in the release. Untested
  revisions stay receive-only.
- Raw captures, settings and build hashes are stored with the report.
- Return to the previous firmware is proven with the final image.
- Both maintainers sign off.

## 5. Automation

One script per bench run: set the radio, play the stimulus, key, capture, unkey,
measure, compare with the stored limits, write a JSON report. It needs a maximum
key-down time, and it must unkey on any error. It runs only when started by an
operator at the bench, never from CI. CI runs G1 only.

## 6. Open decisions

| Decision | Owner |
| --- | --- |
| x6200_bb_fw v1.1.1 as the base of the merged tree | Both |
| Permission for the r13-derived compressor code | Georgy and other r13 authors |
| Final peak limit, CPU margin, repeatability limits | Both, after the first baseline |
| Bands, power steps and applicable emission limits | Guru-RF |
| Recovery route from a baseband that does not start | Georgy, if known; otherwise to be established |
| Who has which board revision and instrument | Both |
