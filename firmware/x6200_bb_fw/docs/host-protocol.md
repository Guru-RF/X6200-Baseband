# Host protocol

The base board is an I2C slave to the radio's host application (the GUI). This
document describes the wire protocol, the register map, and how to add a new
control.

## Transport

The host link is I2C3, 7-bit address `0x72`. A transaction starts with the
register address, then the payload:

| Direction | Frame |
|---|---|
| write | `[0x72+W][reg 2 B big-endian][data]` |
| read | `[0x72+W][reg 2 B big-endian][Sr][0x72+R][data]` |

The register address is two bytes, big-endian. The payload is a raw
little-endian memory image: multi-byte fields are stored low byte first. A write
longer than one word auto-increments `reg`, so a whole block can be sent in one
transaction.

The write and read hooks run in the I2C interrupt, so they only copy bytes and
latch flags. Blocking work (saving calibration, power-off, entering the
bootloader) is deferred to the main loop through the scheduler.

An I2C receive frame is delivered only when it ends with a clean
acknowledge-failure (short master write ended by STOP). Frames with any other
bus error are discarded. A host frame that arrives after a protection or
host-silence forced RX does not clear the PTT latch; the held sources must be
released first.

The I2C link carries only control. The telemetry and the optional host audio
stream travel on a separate USART2 data link; see
[custom-audio-protocol.md](custom-audio-protocol.md).

## Base register map

### Read

| Range | Size | Contents |
|---|---|---|
| `0x0000..0x0080` | 129 B | identity strings (see below) |
| `0x0100..0x02FA` | 507 B | calibration block |
| `0x2000` | 1 B | ready flag, reads `1` |
| `0x3000..0x303F` | 64 B | decoded CW text ([CW decoder](#cw-decoder)) |
| `0x3040..0x3043` | 4 B | decoded CW speed |
| other | 1 B | one zero byte |

The identity block (`0x0000..0x0080`) holds zero-terminated strings, each up to
32 bytes: hardware version at `+0x01`, FPGA version at `+0x21`, firmware version
at `+0x41`, firmware date at `+0x61`.

Byte `0x0000` is the start-up fault mask: `0` when TX is available, otherwise one
bit per start-up step that failed. TX stays refused for as long as any bit is set,
until the next start. Bit 0 is the calibration block, 1 the FPGA, 2 the I/O
expander, 3 the ADC monitor, 4 the PA bias DAC, 5 a hardware revision without PA
bias support and 6 the protection tick.

### Write

| Range | Contents |
|---|---|
| `0x0000..0x00D7` | command block, one 32-bit word per command at `index*4` |
| `0xF000..0xF1FA` | calibration block, wraps modulo its size |
| `0xFFFE` | host command, 16-bit code (see below) |

Address `0x0000` is direction-dependent: a write is the command block, a read is
the identity block. The meaning of each command word is defined by the handlers
and index enum at the top of `App/app_hostlink.c`.

Both command blocks accept writes only as complete aligned 32-bit words inside
the block; partial, unaligned or out-of-range writes are ignored. Calibration
writes keep byte granularity, except the bias fields, which update only as
complete 16-bit fields.

### Bias command word

Index 41 (`0x00A4`) carries the PA bias calibration values: drive bias in bits
0..15 and final bias in bits 16..31. `0xFFFF` in either field is the unset
marker and maps to zero; there is no plausibility window, and the DAC driver
limits the applied value to its register span. Changes are applied in RX and in
signal-inhibited calibration TX; in a driven TX they are refused without
changing the calibration copy or the DACs. The same guard applies to the bias
off bits in word 12.

### Equalizer command words

The host GUI sends the three five-band equalizers in fixed base-block words:

| Index | Address | Profile |
|---|---|---|
| 35 | `0x008C` | receive audio |
| 36 | `0x0090` | WFM audio |
| 37 | `0x0094` | microphone (transmit) |

Each word packs one signed gain field per band plus an enable bit:

| Bits | Field |
|---|---|
| `0..4` | band 1 gain |
| `5..9` | band 2 gain |
| `10..14` | band 3 gain |
| `15..19` | band 4 gain |
| `20..24` | band 5 gain |
| `25` | enable |
| `26..31` | reserved |

A gain field is a 5-bit two's complement value in whole dB: bit 4 is the sign,
not an offset. The band centres and Q are fixed in firmware; the host only
supplies the gains. An all-ones word (`0xFFFFFFFF`) is the never-written
sentinel of the command block, so it disables that profile instead of being
decoded as enabled with a negative gain.

### CW keyer command word

Index 33 (`0x0084`) carries the CW keyer settings:

| Bits | Field |
|---|---|
| `0..7` | key speed in WPM (clamped to 5..50) |
| `8..9` | key mode: 0 = straight, 1 = dual-paddle left (tip = dit), 2 = dual-paddle right (tip = dah) |
| `10..11` | paddle mode: 0 = iambic A, 1 = iambic B, 2 = ultimatic |
| `12..22` | sidetone tone in Hz |
| `23..28` | sidetone volume (0 = silent, 30 = 0 dB, 1 dB per step) |
| `29` | training mode |

With both paddles squeezed, iambic A/B alternate the dit/dah sequence, while
ultimatic repeats the last-pressed paddle without alternation. Index 34
(`0x0088`) carries the QSK hold-off and the dah/dot duration ratio; the hold-off
is clamped between the minimum safe value and the maximum protocol value.

### CW decoder

In CW and CWR the firmware decodes the strongest Morse signal inside the receive
filter, at most 600 Hz from the tuned frequency. Index 32 (`0x0080`) controls it:

| Bits | Field |
|---|---|
| `0..7` | detection threshold over the noise, 0..50: 7 dB plus 0.5 dB per step, so 7..32 dB; a higher value counts as 50 |
| `8` | enable |

The decoder is on, with `0x23` (24.5 dB) as threshold, until the host writes this
word. A value without bit 8 switches it off, also when the host only meant to set
the threshold.

| Address | Type | Contents |
|---|---|---|
| `0x3000` | 64 B | the last 63 characters, zero-terminated; once it is full, the oldest one drops out at the front |
| `0x3040` | f32 | speed in WPM, IEEE 754, little-endian; 0 when nothing has been decoded yet |

- Prosigns read as `<SK>`, `<AR>` and so on, a sign that is not Morse as `<ERR>`.
- Retuning, a filter change, a transmission and a change between CW and CWR keep
  the text and the speed. Switching the decoder on or off and entering or leaving
  CW clear both.

### ATU network command word

Index 17 (`0x0044`) carries an explicit ATU network selection:

| Bits | Field |
|---|---|
| `0..7` | C (capacitor) code |
| `8..15` | L (inductor) code |
| `16` | SW (0/1) |

C and L are six-bit codes; out-of-range values are clamped. The network is
applied in C, L, SW order. While the ATU is enabled outside a tune, the network
is applied in place even during keyed TX, under a short TX mute hold spanning
the relay sequence and its lead/settle windows. During a graceful TX exit it is
applied after the RX commit. The request is ignored only while a tune owns the
network. The same packing is used for the ATU parameters in the telemetry
packet. The all-ones word is the never-written sentinel and is ignored.

### Host commands (`0xFFFE`)

| Code | Action |
|---|---|
| `0x8002` | reset AGC statistics |
| `0x8003` | dump calibration summary to the log |
| `0x8004` | start an ATU tune (only from RX with no TX source active) |
| `0x8005` | save the calibration block (ignored while transmitting) |
| `0x8009` | power off |
| `0x800A` | enter the bootloader (IAP), with TX lines forced safe first |

When no hostlink frame has arrived for 1.2 s the host counts as gone. Reads and
writes both count as host activity. TX is then forced to RX, a running ATU tune
is aborted, and the host's own requests in command word 12 (`0x0030`: the three
PTT bits, SWR scan and calibration TX) are cleared. A PTT on the radio itself
stays latched off until it is released. A host that comes back and writes the
word with a request still set keys TX again, so send the block at least once a
second while transmitting. The same silence arms the auto-off countdown.

## Extended page

The base map has no spare room for new controls, so the firmware adds a separate
page for commands the base protocol does not carry. The command area is
**write-only**; a small read-only info block sits at the front of the page, and a
read-only RDS report behind the commands.
It lives outside the base ranges so the two never collide.

| Range | Contents |
|---|---|
| `0x4000..0x4007` | magic string `R2RFE_FW` (8 bytes), opens the page |
| `0x4008..0x4013` | read-only info block, readable with the page closed |
| `0x4100..0x41FF` | command block, one 32-bit word per command at `index*4` |
| `0x4200..0x421B` | read-only [RDS report](#rds-report), readable with the page closed |

The info block is three 32-bit words, always readable and not gated by the
magic:

| Address | Contents |
|---|---|
| `0x4008` | layout version |
| `0x400C` | host audio sample rate (Hz) |
| `0x4010` | host audio samples per frame |

The layout version is the single compatibility gate: it is advertised by the
firmware and read by the host, never written. An unmapped address (the base map
answers a zero byte) reads as `0`, which a host reads as "no extended page".
See [custom-audio-protocol.md](custom-audio-protocol.md) for how a host uses it.

Current extended-page commands:

| Address | Contents |
|---|---|
| `0x4100` | TX filter: bits 31..16 = HPF edge (Hz), bits 15..0 = LPF edge (Hz), same packing as the base-block RX filter |
| `0x4104` | CESSB: bit 0 = enable, bits 8..15 = level in 0.1 dB (0..60, clamped) |
| `0x4108` | CW peak: bit 0 = enable, bits 8..15 = Q in 0.1 (10..100, clamped). Default: enabled, Q = 2 |
| `0x410C` | stream framing: 0 = default, 1 = custom (host audio stream) |
| `0x4110` | host audio routes: bit mask of `DEMOD`/`PLAY`/`MIC`/`TXIN` |
| `0x4114` | demod stream tap: 0 = raw demodulated audio (before the voice blocks), 1 = processed audio (after the voice blocks) |
| `0x4118` | telemetry profile: 0 = OEM packet (default), 1 = new packet; profile 1 requires custom stream framing |
| `0x411C` | AGC: bits 0..7 = noise threshold delta in dB (0..50, clamped); the remaining bits are reserved for future AGC settings |

The TX filter is valid for `50..5900 Hz` edges with at least `50 Hz` between them.
An invalid word, and the `0xFFFFFFFF` "not sent" sentinel, is ignored and the
previous setting stays; a sentinel word is not stored. The CW peak Q is clamped
to its valid range. These values are not persisted: the host sends them again
after each boot.

The stream framing and telemetry profile form a pair: profile 1 requires custom
framing. Both words may be written in one transaction, in which case the pair is
applied together. If only an invalid pair is requested (profile 1 with default
framing), it is held and the previous working setting stays in effect until a
valid companion word arrives: after profile 1, write custom framing; after
switching back to profile 0, default framing can be requested again. Returning
to profile 0 does not change the stream framing by itself. A host can tell which
telemetry packet format is active from the packets it receives.

The page opens as soon as the eight-byte magic matches `0x4000..0x4007` and stays
open; partial magic writes are rejected. Command words written while the page is
closed are ignored and not remembered. Extended command words follow the same
aligned whole-word write rule as the base command block.

TX power in the base command block is expressed in tenths of a watt; zero maps
to the smallest supported power step, so zero-watt transmission is not a mode.

The magic is compared byte by byte, so it is independent of the payload's
endianness. The layout version word records the page revision; increment it on a
release of a host/firmware pair, so a host can tell the layouts apart.

### TX level

While the radio transmits LSB, USB, LSB-D or USB-D, both telemetry profiles
report the peak of the I/Q envelope between the modulator and CESSB since the
previous packet. The level is a signed byte.

- The 552-byte OEM packet carries the level at `0x216`, in a byte the OEM
  layout reserves.
- Profile 1 (version 0) now uses 1064 bytes. The level is at `0x420`, just
  after `hkey`. Three reserved bytes at `0x421..0x423` are zero. The CRC at
  `0x424` covers all preceding bytes, including the level and reserved bytes.

| Value | Meaning |
|---|---|
| `-128` | not measured: on receive, in any other mode, or when no audio was processed since the previous packet |
| `-30..90` | the level in steps of 0.2 dB, -6 to +18 dB; a level beyond either end reads as that end |

- In LSB and USB, CESSB starts to clip at 0 dB with its level setting at 0 dB, the
  default. Each dB of that setting brings this point down by one. LSB-D and USB-D
  have no CESSB: there the ALC limits a signal above 0 dB.
- On the microphone and `TXIN` the compressor and the voice clipper come first and
  hold a hot signal down. In the host model, synthetic speech that just reaches the
  full scale of the microphone's ADC reads up to +7.5 dB without the compressor and
  up to +5 dB with it, the default. So a reading above 0 dB shows that the
  microphone is hot, not by how much. The line inputs read true up to 0 dB, where
  their ADC starts to clip.
- Older firmware without the meter sends `0` at `0x216` in the OEM packet,
  even on receive. Firmware with the meter sends `-128` on receive.

### ADC overload

Bit 8 of the flag word, at `0x204` in the OEM packet and at `0x404` in profile 1,
says that the receive ADC reached full scale. The firmware looks at the lowest and
the highest sample of each FPGA status read, so a peak shorter than the time
between two reads counts too. The bit is off again once a read stayed below full
scale. Older firmware always sends 0.

### RDS report

In WFM the firmware decodes RDS, the data signal that broadcast stations send at
57 kHz beside the sound. The report holds what the tuned station has sent so far:
its clock time and its name. It is 28 bytes, little-endian:

| Address | Type | Contents |
|---|---|---|
| `0x4200` | u8 | report layout, `1` |
| `0x4201` | u8 | bit 0 = clock time known, bit 1 = programme name known |
| `0x4202` | u16 | PI code, the station's identification |
| `0x4204` | u32 | complete RDS groups received since the station was tuned |
| `0x4208` | u32 | milliseconds since the clock time was true |
| `0x420C` | u16 | year, UTC |
| `0x420E` | u8 | month, 1..12 |
| `0x420F` | u8 | day, 1..31 |
| `0x4210` | u8 | hour |
| `0x4211` | u8 | minute |
| `0x4212` | s8 | the station's local time minus UTC, in half hours |
| `0x4213` | u8 | clock times received since the station was tuned, stops at 255 |
| `0x4214` | 8 B | programme name as sent, padded with spaces, not terminated |

**Read the byte at `0x4200` alone first, and the report only when it is `1`.** A
base without the report has a single zero byte there, and a read that asks for
more bytes than the base has hangs the link: the base holds the clock line low.
Then read the report in one transaction, so that all of it is from one moment. A
field is zero while it is not known.

- The time now is the clock time plus `0x4208`. A station sends its time once a
  minute, in a group that ends within 0.1 s of the start of that minute.
- `0x4213` goes up with every clock time received. A host can use it to tell a new
  time from the one it already has, and to wait for a second one that agrees: the
  station's own clock can be wrong.
- Only groups received without a bit error are used, and nothing is corrected. A
  date before 2026 is dropped as a clock that is not set.
- Some stations scroll text through the name, so it is reported once all eight
  characters came twice. Letters without accents and digits are ASCII; the rest
  follows the RDS character set.
- The report is emptied when the receive frequency changes, when the radio leaves
  WFM and when another station takes over the frequency. A clock time is dropped
  after a day.
- The decoder runs when the FPGA delivers 192 kHz, `fftdec` 1 and higher. At 0 the
  report stays empty.

## Adding a control

A control is one 32-bit word in the extended command block. The base command
block in `App/app_hostlink.c` implements the same pattern (a word-index enum, a
handler table, and a shadow diff in the main-loop task) and is a good reference.

1. **Reserve a word.** Pick the next free index in the extended command block and
   fix its address at `0x4100 + index*4`. The block holds
   `HOSTLINK_EXT_CMD_WORDS` words.
2. **Write a handler.** Add a `static void cmd_xxx(uint32_t value)` in
   `App/app_hostlink_ext.c` and unpack the word into fields with explicit masks
   and shifts, in the same style as the existing handlers.
3. **Register it.** Put the handler in the matching slot of the handler table
   `s_knob_handlers` at that index. Unused slots stay `0` and are skipped.
4. **Apply the setting.** Call the subsystem that owns the value. For a radio
   setting, write through the `App_RadioState_*` setters; for a value that must
   survive a power cycle, route it through the matching `App_Nvram_*` call. A
   control with its own main-loop state (for example the TX filter and CESSB)
   may call the owning subsystem directly when the staged
   `App_RadioState_Begin/Apply` transaction cannot safely be used from a second
   task. The transport layer is not touched.
5. **Drive it from the host.** Send the magic once, then write the word — either
   on its own by addressing it, or together with the rest of the block from
   `0x4100`.
6. **Build.**

The command block is dispatched from the main loop, not the interrupt: the write
hook only records the changed word.

## Conventions

- One 32-bit word per control. Pack fields low-to-high: the lowest bit field
  occupies the lowest bits. Document the masks next to the handler.
- Keep the extended page additive. The layout version is bumped only when a
  host/firmware pair is released, not on every change.
- A control added to the extended page never affects the base host GUI: without
  the magic the page stays closed, and until then the base protocol behaves
  exactly as before.
