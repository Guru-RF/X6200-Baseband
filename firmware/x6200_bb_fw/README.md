# X6200 base-band firmware

**English** | [Русский](README.ru.md)

## Disclaimer

This is an independent, unofficial firmware project for the base-band board of
the X6200 transceiver. It is **not affiliated with, authorized by, endorsed by,
or connected to Xiegu** in any way. "Xiegu" and "X6200" are trademarks of their
respective owners and are used here only to describe hardware compatibility.

Flashing or running this firmware is done **entirely at your own risk**. The
software is provided **"as is", without warranty of any kind**, express or
implied. The authors and contributors accept **no liability** for any damage to
your radio or other hardware, for data loss, or for any legal or regulatory
consequences.

You are solely responsible for operating within the radio regulations of your
country, including transmit privileges, band plans and power limits. Use a dummy
load or a suitable antenna, and mind RF exposure.

## What is this

A from-scratch replacement for the original base-band firmware of the X6200 base
board (an STM32H725 microcontroller with an FPGA in the RF path). It runs the
receive and transmit signal chains, the power and temperature protections, the
automatic antenna tuner control, and the interface to the host (the Linux side
of the transceiver).

The FPGA is treated as a black box: the firmware streams baseband I/Q to and
from it and configures tuning and sample rate over a parallel bus. The RF
down-conversion, up-conversion and sample-rate decimation happen inside the FPGA.

## How the pieces fit together

The X6200 is a single unit built from two cooperating parts:

- **The base board** (the firmware for it lives in this repository) is the
  radio itself. The antenna, external microphone and speaker connect to it; it
  has no screen or controls of its own. Its firmware does all receive and
  transmit signal processing, including modulation/demodulation and audio
  processing, controls the antenna tuner and battery charger, manages the
  RX/TX path and analog filters, generates the CW signal, and reports status
  to the Linux side.
- **The Linux side** (the "host" in this repository) is the part the user
  sees: a non-touchscreen display, buttons and three tuning knobs, running the
  GUI application distributed as an operating system image for the
  transceiver. It controls the base board — changing modulation, frequency and
  filters much like external CAT control — and displays the waterfall/spectrum,
  battery charge, output power and SWR. It also stores user settings such as
  volume, per-band frequencies and CW speed.

Community projects distribute alternative GUI applications as alternative
firmware for the Linux side. The base-board firmware keeps the original
I2C/UART interface, so it works with both the original Linux-side firmware and
alternative ones.

## Features

- **RX**: LSB, USB (including digital voice modes), CW/CWR, AM/SAM, NFM (with
  selectable 15 / 10 / 7 kHz bandwidth profiles) and WFM demodulation, with
  channel filtering, noise blanker, spectral noise reduction (a CoFi-Lite
  derivative, see Credits), notch, five-band equalizer, AGC and squelch, plus a
  Morse decoder that reports text and speed, and a spectrum/waterfall stream for
  the host.
- **TX**: SSB (with CESSB), CW, AM/SAM and NFM modulation, a two-band microphone
  audio compressor/expander, a five-band microphone equalizer, automatic level
  control (per-band level, a ramp-anchored slow trim, fast peak protection,
  reflected-power clamp and external-ALC back-off), PA bias temperature
  compensation, and host-driven tune carriers for the antenna tuner and SWR scan.
  NFM deviation follows the selected RX bandwidth profile; the 7 kHz profile
  transmits flat, without pre-emphasis.
- **Protections**: battery and PA temperature, cell/pack voltage and
  state-of-charge, VSWR/reflected power, and a portable power-management and
  safe-shutdown sequence.
- **Control**: I2C command interface from the GUI application and a UART
  telemetry/waterfall link back to it.
- **Service**: a serial console with calibration modes for PA bias, TX level and
  the tandem-match forward detector (Debug builds only).

## Not implemented yet

This is a technical preview. A few settings the host GUI can send are accepted
over the control interface but are currently ignored by the firmware:

- **VOX** — voice-operated transmit settings (gain, anti-vox, delay, enable).
  VOX does not key the transmitter.
- **AGC fine settings** — AGC knee, slope, hang and time constant. Only the AGC
  speed selection is used; the extended host page can also retune the noise
  threshold delta.
- **Per-mode RX filter presets** — the firmware stores a single RX filter
  window and applies the edges the host sends; it does not keep separate
  SSB/CW/AM/WFM windows. For NFM the window width selects the bandwidth profile
  (see the RX features).

Everything else the host can set — VFOs, mode, AGC speed, RF gain, TX power,
volume, RX filter window, squelch, noise blanker, noise reduction, notch,
equalizer, microphone compressor, keyer (straight, dual-paddle, iambic A/B and
ultimatic), RIT/XIT, ATU, PA bias, split, voice recorder, SWR scan and charger
— is supported.

## Documentation

| Document | Contents |
|---|---|
| [docs/hardware.md](docs/hardware.md) | Board overview and the blocks that matter for the RF path |
| [docs/rx-path.md](docs/rx-path.md) | Receive branch: supported demodulations and the DSP chain |
| [docs/tx-path.md](docs/tx-path.md) | Transmit branch: modes, ALC, PA and tune carriers |
| [docs/protection.md](docs/protection.md) | Temperature, voltage, VSWR and power protections |
| [docs/calibration.md](docs/calibration.md) | Console calibration modes and how to run them |
| [docs/host-protocol.md](docs/host-protocol.md) | Host I2C protocol, register map and how to add a control |
| [docs/custom-audio-protocol.md](docs/custom-audio-protocol.md) | Optional host audio stream over the telemetry UART |
| [docs/developer.md](docs/developer.md) | Repository layout, building and where to extend |
| [docs/design-notes.md](docs/design-notes.md) | Why the firmware is built this way: decisions and their reasoning |
| [docs/roadmap.md](docs/roadmap.md) | Future ideas and proposals open to contributors |

## Releases

Pre-built firmware binaries are published on the GitHub [Releases](https://github.com/gdyuldin/x6200_bb_fw/releases) page.

### Updating the base firmware

Updating the base firmware from an `.xgf` file completely replaces the
application firmware stored in the base-board MCU.

Each release provides two files:

- `x6200_bb_fw_*.xgf` — the base-board firmware;
- `update_base_*.*.*.img.zip` — a bootable SD card image that copies the
  firmware into the right place on the transceiver and powers it off.

To update with the bootable image:

1. Write the `update_base_*.*.*.img.zip` image to an SD card with Rufus or
   balenaEtcher.
2. Insert the card into the transceiver and turn it on. After the image boots
   and copies the firmware, the transceiver powers itself off.
3. Remove the SD card and turn the transceiver on.
4. Open `SYSTEM -> FIRMWARE UPGRADE` in the menu and select the file whose name
   starts with `x6200_bb_fw`.

The original firmware file is not deleted from the transceiver's file system:
it stays there and can still be selected in the same menu to return to the
original firmware.

If you later run a vendor firmware update, the `x6200_bb_fw` file is removed
from the transceiver's file system, but the installed firmware stays in the
MCU: the file is only needed when the update is started from the menu.

#### Another way to update

You can copy `x6200_bb_fw_*.xgf` directly into `/usr/firmware` on the
transceiver, for example over Wi-Fi with FileZilla or WinSCP, and then select
it in `SYSTEM -> FIRMWARE UPGRADE`.

PA bias, and therefore transmit, is enabled on board revisions 0 and 1; on later
revisions the firmware is receive-only by default.

## Credits

The spectral noise reduction is an adapted derivative of **CoFi-Lite**, an
ultra-lightweight speech-enhancement model, ported to run on the MCU in this
firmware. The model, its training code and the paper are by
Leyan Yang, Dahan Wang, Xiaobin Rong, Jiadong Zhao and Jing Lu:

- Original repository: <https://github.com/Acceleration123/CoFi-Lite>
- Paper: *CoFi-Lite: Pushing the Limits of Ultra-Lightweight Speech Enhancement*,
  IEEE Signal Processing Letters, 2026.

## Building

Requires the `arm-none-eabi` toolchain, CMake and Ninja:

```sh
cmake --preset Debug
cmake --build build/Debug
```

Use `--preset Release` for the release build. See
[docs/developer.md](docs/developer.md) for the repository layout and where to
extend the firmware.

## License

This project is distributed under the GNU General Public License v3.0. See
[LICENSE.txt](LICENSE.txt).
