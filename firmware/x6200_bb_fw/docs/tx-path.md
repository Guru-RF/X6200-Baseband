# Transmit path

This document describes how microphone, host or USB audio becomes a
radio-frequency signal: the supported transmit modes, the automatic level
control, the PA chain and the special tune carriers used for tuning and SWR
scanning.

## Signal flow

```mermaid
flowchart LR
    MIC["Microphone<br/>audio codec"] --> MICAF["Mic conditioning"]
    MICAF --> SELECT["TX audio input select"]
    USB["USB line-in<br/>audio codec"] --> SELECT
    HOST["Host line-in<br/>audio codec"] --> SELECT
    SELECT --> VOICE{"Microphone input?"}
    VOICE -->|yes| ROT["Phase rotator"]
    ROT --> COMP["Compressor → five-band equalizer<br/>+ voice clipper"]
    VOICE -->|no| AF["TX audio filter<br/>+ resampling"]
    COMP --> AF
    AF --> MOD["Modulator<br/>per mode"]
    MOD --> CESSB["CESSB<br/>SSB only, 12 kHz"]
    CESSB --> IQ["Baseband I/Q<br/>48 kHz"]
    IQ --> ALC["ALC scaling<br/>level + gain limits"]
    ALC --> STAGE["TX staging ring<br/>Q1.31"]
    STAGE --> FPGA["FPGA<br/>up-convert + DAC"]
    FPGA --> PA["PA<br/>+ temperature-compensated bias"]
    PA --> FLT["Band filters"]
    FLT --> ANT["Antenna / ATU"]
    PA --> DET["Forward / reflected<br/>power detectors"]
    DET --> ALC
```

The modulator produces complex baseband I/Q at 48 kHz. The automatic level
control scales it, the result is queued in the FPGA's transmit staging ring, and
the FPGA up-converts and drives the DAC. Forward and reflected power are
measured after the PA and fed back into the level control and the protections.
The forward detector reading is converted to RMS volts with a characteristic
calibrated on the 40 m band; the residual frequency response of the tandem match
is trimmed per band.

## Supported transmit modes

| Mode | Description |
|---|---|
| LSB, USB | Lower/upper sideband voice |
| LSB-D, USB-D | Sideband data modes; take the USB line-in, or the host line-in when keyed by the host |
| CW, CWR | Morse transmission from the internal keyer |
| AM, SAM | Amplitude modulation |
| NFM | Narrowband FM voice. Deviation follows the selected RX bandwidth profile (15 / 10 / 7 kHz → 5 / 2.5 / 1 kHz); the 7 kHz profile is flat, without pre-emphasis |

WFM is receive-only. A transmit request for a mode without a modulator is
refused. NFM has no separate transmit bandwidth setting: its deviation follows
the bandwidth profile selected for receive.

## Audio input routing

The transmit audio source depends on the active mode and the PTT source. Exactly
one input is used; the inputs are not mixed.

- Host-keyed transmissions (`MTX`) use the host line-in for voice and digital
  modes. CW ignores the host key flag.
- `CIVPTT` from the external computer over USB uses the USB line-in for voice and
  digital modes. CW/CWR use no audio input.
- Digital (`-D`) sideband modes use the USB line-in for all keying sources except
  the host; tune and scan carriers use no audio.
- Voice and FM modes use the microphone when keyed by the microphone PTT, hand
  PTT, CW key or a calibration request.
- CW and CWR use no audio input; the internal keyer generates the signal.
- ATU tune and SWR scan use no audio input; they generate an unmodulated carrier.

The routing follows the winning TX source. A change of the TX modulation while
keyed does not re-select the audio input on the fly: it forces RX and latches
held PTT sources. The microphone pre-conditioning and equalizer apply only to
the microphone input; the host and USB line-ins bypass them.

When a transmission starts, the first 5.3 ms from the microphone are muted and the
next 5.3 ms fade in: the PTT button sits in the same housing, and its click would
go out. The `MIC` frames to the host have the same gap; `TXIN` and the line-ins
start at once.

When the optional host audio stream is enabled (see
[custom-audio-protocol.md](custom-audio-protocol.md)), a host `TXIN` frame
replaces the modulator audio for any source that carries it, and the microphone
is carried to the host as a `MIC` frame before the transmit preamp and
compressor. In transmit the `MIC` frame is raw; on receive (voice recording) it
includes the microphone equalizer.

## Microphone equalizer

The microphone transmit path has a five-band peaking equalizer. It runs after
the two-band compressor/expander and before the voice soft clipper, so the tone
is shaped after level control and the clipper limits the resulting peaks. Host
line-in, USB line-in, digital modes and CW/CWR are left untouched. On the
receive side the same profile shapes the microphone for voice recording and the
host `MIC` tap. The profile is off or flat by default; the host supplies the
per-band gains and the enable flag.

## Microphone phase rotation and compression

The microphone input first passes through a fixed all-pass phase rotator, then a
two-band voice compressor/expander, the five-band microphone equalizer and a
voice soft clipper before modulation. The rotator shifts the phase across the
voice band so the waveform peaks become more symmetric around DC before
compression. The compressor splits the signal at a fixed crossover, raises the
average loudness of voice for a given peak level, and expands quiet passages so
background noise is gated. Each band has its own level detector, gain smoothing
and threshold, and the expander threshold follows the measured background noise
floor so the gate adapts to the room without a manual adjustment. A steady tone
looks like noise too, so the threshold may rise at most 6 dB above its default,
which keeps a tone at -20 dBFS or louder within 6 dB of its level; it may fall
at most 21 dB below. During digital silence, such as a pause in the host's
`TXIN` stream, it returns to the default. The measured noise floor carries over
from one transmission to the next. Each transmission starts with both bands
turned down by 20 dB and opens in 5 to 35 ms, so its first syllable does not
overshoot. The host can enable or disable the compressor and select the
compression ratio. Host and USB line-in audio bypass the rotator, the
compressor, the microphone equalizer and the voice clipper; `TXIN` passes
through them in every mode, `-D` modes included. Narrow FM leaves the compressor
out, for the microphone and for `TXIN`, so there the level at the microphone
sets the deviation. The voice clipper is the only peak control in front of
CESSB, which shapes the envelope itself.

## Peak limiter for AM and FM

AM, SAM and narrow FM end in a look-ahead peak limiter: in AM in front of the
modulator, in FM after pre-emphasis and the DC block, where the peaks grow back.
It sees a peak 2.7 ms before it has to pass it on, lowers the gain over 2 ms,
holds it for 50 ms and lets it up over 100 ms, so neither the AM depth nor the FM
deviation goes past full scale and the limiting stays out of the neighbouring
channels. It works for every source: microphone, line-ins and `TXIN`. It does not
run in SSB.

## Controlled-envelope SSB (CESSB)

The LSB/USB modulators feed a two-stage controlled-envelope stage before the
IQ is interpolated to 48 kHz. It shifts the sideband to zero and scales it by
the level setting, magnitude-clips it at 0 dBFS, and adds the low-pass-filtered
clipping correction to the delayed signal. A second stage measures the
stage-1 envelope over a short window and divides out residual overshoot
through the next filter row, then the result is shifted back. Both correction
filters come from a bank of Remez low-pass filters generated by
`tools/gen_cessb_filters.py` and indexed by passband width, so the correction
stopband shelf sits at the real passband edge; the band shift follows the
passband center. A width below the bank range bypasses the stage, and a width
above the range uses the narrowest row, which is then narrower than the real
passband edge. The stage is enabled by default at 0 dB; its state resets when
the TX mode or passband changes, when enabled after being disabled, and at the
end of transmission. AM, NFM, CW and the tune and calibration carriers bypass
it.

The correction removes what the clipping puts outside the passband. What falls
inside it stays, and that is the price of the higher average power: a signal
that stays loud, such as noise, fills the empty parts of its own band, more so
at a higher level setting. The drive is not turned down for it.
`make -C tests run-tx` prints this fill for noise with a notch, as a diagnostic.

Too much input is shown, not corrected. The peak of the modulator output, in
front of CESSB, goes to the host as the TX level (see
[host-protocol.md](host-protocol.md#tx-level)). Nothing in the base acts on it:
the microphone gain is the host's to set.

The ALC remains downstream of CESSB and works on the envelope-linear IQ, so the
resulting PEP gain for a given level is confirmed on hardware.

## Automatic level control (ALC)

The ALC keeps the transmit power at the operator's setpoint and protects the PA.
It works in a normalized domain and applies its result at the boundary to the
FPGA as a gain factor. Its layers are all *absolute limits* — they only ever
attenuate, never boost, and they never stack on top of each other:

- **Per-band level** — a calibrated drive offset per frequency band, applied to
  the published IQ.
- **Slow trim** — corrects the residual transfer error toward the measured
  average output. It is independent of the setpoint and the input level.
- **Ramp anchor** — the RX→TX soft-start ramp doubles as a transfer measurement;
  the resulting per-band estimate bounds the slow trim.
- **Fast peak limiter** — limits a single block whose peak exceeds the setpoint
  by a fixed margin.
- **Fast clamp** — an absolute ceiling on the applied gain, as a hard protection.
- **SWR clamp** — winds the gain down when the reflected power is high (a
  mismatched antenna).
- **External ALC back-off** — a command from an external amplifier over the
  EXT ALC line that can only reduce power. It is tracked even outside transmit.

The learned transfer and the gain state are kept across key-down. The transfer
is cached per band: returning to a tuned band restores its working point instead
of starting open-loop. The RX→TX soft-start ramp is interpolated per sample
inside each audio block so the ramp is continuous, not a block-rate staircase.

## TX entry and exit

A normal TX exit ramps the output of every source down to zero, stops publishing
new staging samples, waits for the staging ring to drain, waits the measured
FPGA transport delay, and only then performs the RX commit. A new TX request
during the exit cancels it before the RX commit and returns the ramp to full
level. Emergency paths (protections, force RX, power-off, IAP, fault guards)
bypass the ramp and use the immediate safe-line kill. While the exit is in
progress the radio still reports TX.

## PA bias and temperature compensation

The PA has two bias channels (a drive stage and a final stage), set from
calibration. On top of that, an open-loop temperature compensation lowers the
bias as the PA heats up, on both channels. This is a thermal correction, not part
of the ALC, and it never raises the bias above the calibrated value.

The bias DACs are driven only on board revisions whose calibration is known to
this firmware (revisions 0 and 1). On any other revision, or if the bias DAC
fails to start, the firmware refuses transmission and leaves the PA unbiased
until that revision is verified. The detected revision is reported to the host
as `1.0.<rev>` in the base-info response. Host bias value and off-bit changes
are refused during driven TX and allowed only in RX or signal-inhibited
calibration TX; the unset bias marker maps to zero.

## Tune carriers

For the automatic antenna tuner and for SWR scanning, the transmit branch can
generate a steady, unmodulated carrier with a smooth ramp instead of the
modulator:

- **ATU tune** — the tuner starts only from receive with no TX source active,
  keys the carrier for each measurement and blanks it while its relays switch,
  so the antenna network is never switched under RF. A tune aborts on a source
  change, TX inhibit or loss, relay fault, timeout, or a host disable.
- **SWR scan** — the host sweeps the frequency while the firmware holds a low
  unmodulated carrier, letting the host GUI read the SWR across the band. The
  carrier is gated by the calibration transmit ranges: outside them the sweep
  stays keyed but emits no carrier.

Host-provided ATU network changes and ATU on/off switches are applied in place
under a TX mute hold that spans the whole relay sequence and its lead/settle
windows; TX is not dropped. During a graceful TX exit they wait for the RX
commit. Emergency RF kill always bypasses the hold.

During tuning, the SWR trip and the SWR gain clamp are disabled so they do not
fight the tuner, while the temperature and PA protections remain active.

CW QSK hold-off has a minimum that covers the PIN diode release and the TX exit
drain; the host value is clamped to that minimum.

## Frequency limits and band filters

Transmission is refused above the maximum transmit frequency (54 MHz). Below it,
the firmware switches the appropriate band filters and applies the band-specific
level offset. The receive and transmit signal paths use different FPGA tuning
branches, and the firmware folds in any split, RIT or XIT offset before setting
the transmit frequency.

Changing the TX band filters, band-voltage range or TX modulation while keyed
forces RX and latches every held PTT source. An in-band retune remains keyed
only if the new frequency is permitted for the active source; the SWR scan may
cross bands. Stale staged TX samples are dropped after an allowed retune.

## PTT sources

Several independent sources can request transmission: the microphone PTT, a
foot or hand switch, a CAT command from the host, the CW key, a calibration
request, and the tuner/scan carriers. An arbiter picks a deterministic winner
among the active sources (tune, calibration sources, voice/host PTT, CW, then
SWR scan) and recomputes it whenever the flags or TX mode change, so the audio
input follows the active source. The transmission is held until every source is
released. After a protection forces the radio back to receive, a still-held
source cannot immediately re-enter transmit until it is released.
