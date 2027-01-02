# Receive path

This document describes how a received signal travels from the antenna to the
speaker, which demodulations are supported, and what signal-processing
enhancements run on the way.

## Signal flow

```mermaid
flowchart LR
    ANT["Antenna"] --> FPGA["FPGA<br/>down-convert + decimate"]
    FPGA --> RING["Raw I/Q ring<br/>complex, Q1.31"]
    RING --> NB["Noise blanker"]
    NB --> DEC["Channel decimation<br/>and resampling"]
    DEC --> DEMOD["Demodulator<br/>per selected mode"]
    DEMOD --> CHAIN["Common audio chain<br/>24 kHz"]
    CHAIN --> EQ["Five-band equalizer<br/>24 kHz"]
    EQ --> EXTRA["Notch / noise reduction / AGC"]
    EXTRA --> SQ["Squelch"]
    SQ --> DAC["Audio codec<br/>speaker / headphones"]
    DEMOD --> WFMAF["WFM: de-emphasis and DC filter<br/>+ five-band equalizer, 48 kHz"]
    WFMAF --> SQ
    DEMOD --> RDS["WFM: RDS decoder<br/>clock time, station name"]
    RDS --> LINK["Host link"]
    DEC --> CWDEC["CW/CWR: Morse decoder<br/>text, speed"]
    CWDEC --> LINK
    DEMOD --> SM["Signal strength<br/>(S-meter)"]
    RING --> SPEC["Spectrum FFT<br/>512 / 1024 bins"]
    SPEC --> TEL["Host telemetry<br/>waterfall"]
```

The FPGA streams complex I/Q samples to the firmware, one set per 48 kHz audio
tick. The number of samples per tick is selected by a decimation setting
(`fftdec` 0..3), giving a baseband rate of 384, 192, 96 or 48 kHz. In CW/CWR the
host's spectrum zoom is folded into the same decimation budget: the FPGA takes
as much as it supports and the remainder runs in the spectrum decimation
cascade. The firmware reads the samples from a ring buffer, decimates and
resamples them to the rate the selected mode needs, demodulates, and finally
produces a 48 kHz audio block for the codec.

## Supported demodulations

| Mode | Description |
|---|---|
| LSB, LSB-D | Lower sideband. The `-D` (digital) variant is used for data and host-audio applications |
| USB, USB-D | Upper sideband. Same `-D` variant as above |
| CW, CWR | Morse reception; CWR is the reverse-sideband variant |
| AM, SAM | Amplitude modulation, and synchronous AM |
| NFM | Narrowband FM (voice); the host RX window width selects one of three bandwidth/deviation profiles: 15 / 10 / 7 kHz → 5 / 2.5 / 1 kHz |
| WFM | Wideband FM (broadcast), receive only |

All sideband modes (`LSB`/`USB`, including the `-D` variants) share the same
demodulator and channel filtering. The `-D` suffix matters mainly on transmit,
where it selects the USB line-in for data modes, or the host line-in when keyed by
the host.

NFM keeps three channel-filter profiles; the host's RX window width selects the
profile (15 / 10 / 7 kHz, i.e. 5 / 2.5 / 1 kHz deviation). The selected profile
also sets the transmit deviation, so there is no separate TX bandwidth setting.
The 7 kHz profile is flat in both directions (pre- and de-emphasis disabled).
Its S-meter and noise estimate use the selected band, while the squelch uses a
dedicated out-of-band noise metric from the discriminator.

WFM uses a higher baseband rate and requires the effective FPGA decimation to
stay within a range it can run. When the host requests a value outside that
range, the firmware lowers only the effective value for WFM and keeps the host
request stored, so leaving WFM restores the requested decimation without a new
host update.

In WFM the firmware also decodes RDS and reports the station's clock time and name
to the host (see [host-protocol.md](host-protocol.md#rds-report)). The decoder
takes the phase from the FM demodulator, before the audio filters remove the
57 kHz subcarrier, and leaves the sound as it is. It runs when the FPGA delivers
192 kHz (`fftdec` 1 and higher) and rests at 384 kHz, where the firmware does the
first decimation itself and spare processor time for a decoder is not proven.

In CW and CWR the firmware also decodes Morse and reports the text and the speed to
the host (see [host-protocol.md](host-protocol.md#cw-decoder)). The decoder takes
the 12 kHz I/Q in front of the demodulator, so the sidetone pitch, the AGC and the
volume do not touch it. The audio interrupt only brings the signal down to 1.5 kHz
and queues it; the decoding runs in the main loop.

## Audio processing chain

After demodulation, the audio passes through a set of shared blocks. FM modes
bypass the AGC and the spectral enhancement blocks, which are intended for
voice/CW signals:

- **Noise blanker** — suppresses impulse noise (for example ignition or
  switching noise) on the raw I/Q before channel decimation. Off by default;
  width and threshold follow the host settings.
- **Notch filter** — removes a narrow interfering tone; can be set manually or
  track automatically.
- **Equalizer** — five-band peaking tone control. The receive profile runs on
  the common 24 kHz chain for every non-WFM mode, including NFM. WFM has its own
  profile, applied at 48 kHz after the demodulator's de-emphasis and DC filter.
  Off or flat by default; the host sends the per-band gains and the enable flag.
- **CW peak** — a narrow resonator on the demodulated CW audio, centred on the
  key tone. It is enabled by default and controlled from the extended host page.
  The S-meter tap stays before this filter, so its gain does not change the
  reported signal strength.
- **Spectral noise reduction** — reduces steady background noise on the audio.
  Off by default; the threshold comes from the host.
- **AGC** — automatic gain control that holds the audio level steady for the
  voice and CW modes. Off, it applies a fixed 80 dB, and RF gain and volume set
  the level: an idle band is about 14 dB quieter than with the AGC on, and
  strong signals can clip the host line until RF gain is turned down.
- **Squelch** — mutes the audio when no signal is present, with hysteresis and a
  smooth gain ramp so mute/unmute does not click.

When the optional host audio stream is enabled (see
[custom-audio-protocol.md](custom-audio-protocol.md)), the demodulated 24 kHz
audio is carried to the host as a `DEMOD` frame, and a host `PLAY` frame can
drive the speaker in place of the local audio. The `DEMOD` tap point is
selectable: raw, before these voice-oriented blocks, or processed, after them
(for recording the received audio). WFM, which runs at 48 kHz outside the common
chain, is not tapped.

## Signal strength

The signal-strength value reported to the host depends on the mode group:
sideband and CW modes read the in-band power from their demodulator, while
AM/SAM and FM modes use the in-band power from the spectrum. In CW the power is
measured before the CW peak filter, so the peaking gain does not affect the
reported value. The value is held while transmitting.

## Spectrum and waterfall

A separate spectrum path runs alongside the audio chain: the firmware computes
an FFT of the received I/Q and streams it to the host as part of the telemetry
packet, producing the waterfall display. The FFT size is chosen by the telemetry
packet format. For CW/CWR reception the spectrum can be zoomed (decimated) so a
narrow span is shown in more detail. Zoom stages beyond the FPGA decimation
budget run in the spectrum's own decimation cascade, keeping the total span
consistent with the combined `fftdec` and zoom setting; the zoom is ignored in
transmit and in other demodulation modes.

Without spectrum zoom the raw sample rate is at least the audio rate, so one FFT
window fits into the telemetry period. The firmware captures only the samples
of that window per frame and leaves the stream idle between frames; consecutive
frames do not overlap. With zoom active the decimation cascade runs continuously
on the 48 kHz stream and each frame takes the newest window from the ring, so
consecutive frames overlap when the effective rate is below one window per
period. The frame cadence stays fixed regardless of the selected span. While
the ring has not yet filled a full window, the leading part of the frame is
zeroed and the frame is still sent to the display; the S-meter and the noise
estimate are updated only on full windows, so warm-up frames do not bias the AGC
or the squelch. Any change of rate, zoom or retune starts a fresh window.
