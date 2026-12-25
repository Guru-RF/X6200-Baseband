# Calibration modes

The firmware provides a serial console with a few factory/service calibration
modes. They are used to trim the PA bias, the transmit level and the microphone
audio compressor, typically while watching an external instrument (for example
an ammeter for the bias currents).

The console is part of the Debug build only. Release firmware does not start
reception on the debug serial port, so stray bytes cannot switch the device into
a calibration mode. Every mode entry and exit is reported in the log.

## Reaching the console

The console runs on the debug serial port. In normal operation that port belongs
to the GUI application, which uses it for CAT control, so the console cannot be
reached until the GUI is stopped from owning the port. On the host, one known way
to do this is to hold the port-select line low:

```sh
watch -n 0.2 "echo 0 | tee /sys/class/gpio/gpio138/value > /dev/null"
```

Run this on the host, then open the serial port with a terminal program. Other
ways to release the port from the GUI are possible. Stop the command above when
you are done so the GUI can take the port back.

The console is key-driven: every key gives an immediate status line. The active
mode's data is only printed while that mode is entered, so leaving a mode also
silences its periodic output.

## Global keys

| Key | Action |
|---|---|
| `?` | Show the list of modes, or the active mode's keys |
| `q` or `Esc` | Leave the current mode |
| `o` | Enter the PA bias mode |
| `a` | Enter the ALC (transmit level) mode |
| `c` | Enter the microphone audio compressor mode |
| `m` | Enter the tandem-match ADC calibration mode |
| `u` | Enter the CPU usage mode |

## PA bias mode (`o`)

| Key | Action |
|---|---|
| `d` / `f` | Select the drive or the final channel |
| `+` / `-` | Change the selected channel by one step (10 DAC codes) |
| `0` | Toggle the selected channel off |
| `t` | Toggle transmission with no signal (PA keyed, no modulation) |
| `s` | Save the current values to NVRAM |
| `p` | Print the current status |
| `q` | Leave the mode |

The starting values are read from the calibration data in NVRAM. Adjust them
against an external ammeter, keying the PA with `t` (the transmitter is driven
without a signal). The values are volatile until saved with `s`; saving writes
them to NVRAM.

The calibration copy loaded from NVRAM and all host/calibration updates map the
unset marker `0xFFFF` in a bias field to zero. Bias fields in the host
calibration area are accepted only as complete 16-bit fields. While a driven TX
is active, bias value and off-bit updates are refused; they remain allowed in RX
and in signal-inhibited calibration TX.

## ALC (transmit level) mode (`a`)

| Key | Action |
|---|---|
| `+` / `-` | Change the band level by 0.1 dB |
| `0` | Restore the factory level for the current band |
| `>` / `<` | Change the meter correction by 0.1 dB |
| `=` | Restore the factory meter correction for the current band |
| `p` | Print the current status |
| `q` | Leave the mode |

While transmitting, the mode prints the level, the learned transfer and slow
gain, the measured forward power, the setpoint and the PA temperature once per
second. The level adjusts the per-band drive; the meter correction compensates
the frequency response of the tandem-match detector in the voltage domain so the
displayed power matches the true power. The correction is referenced to the 40 m detector
response (40 m is zero): a band that reads slightly high carries a small
negative correction, and the high bands carry a positive one.

## Microphone audio compressor mode (`c`)

| Key | Action |
|---|---|
| `+` / `-` | Change the compressor threshold by 1 dB |
| `e` | Enable or disable the compressor |
| `0` | Restore the default threshold |
| `p` | Print the current status |
| `q` | Leave the mode |

While transmitting, the mode prints the input and output RMS levels, the applied
gain and the threshold once per second. The compressor and voice clipper apply
only to the microphone input; host and USB audio bypass them.

## Tandem-match ADC calibration mode (`m`)

| Key | Action |
|---|---|
| `t` | Toggle transmission |
| `+` / `-` | Change the calibration carrier level by one step |
| `p` | Print the current status |
| `q` | Leave the mode |

This mode verifies the forward detector calibration of the tandem match. The
transmit branch generates a level-controlled unmodulated carrier, and the ALC is
held open-loop for the duration, so the commanded level reaches the PA exactly.
While transmitting, the mode prints the raw forward detector code a few times per
second, to compare with an oscilloscope RMS reading. The level is set in dB below
full scale.

## CPU usage mode (`u`)

Prints the overall CPU and idle load, interrupt load and per-slot usage once per
second. `p` prints the current window, `r` resets it and `q` leaves the mode.

## Safety notes

- Calibration transmissions key the PA. Always use a dummy load or a suitable
  antenna, and mind RF exposure.
- Bias and level changes are held in RAM until saved. Only the bias mode has its
  own save key (`s`); the ALC level and meter correction stay in RAM and are
  persisted through the host's calibration save path.
- Host-provided ATU network changes and ATU on/off switches are performed under
  a TX mute hold when keyed; emergency RF kill always bypasses that hold.
- Saving writes to the board EEPROM. A save that is already running completes
  before the power-off sequence continues, and a new save is refused once
  power-off has been requested.
