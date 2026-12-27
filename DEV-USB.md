# DEV-port USB receive silent on 1.2.4 (#10)

**The second line output (LOL) is driven with the receive audio.** On the bench
X6200 (hardware 1.0.1) the DEV-port capture was a flat floor while LOR, the
pin this tree calls "USB out", was unmuted. LOL was the only codec output the
firmware kept muted. With this change flashed, the same capture rose from
−71.9 dBFS to −17.9 dBFS.

Based on `25c11e7` (v1.2.4-rfg1). Paths are under `firmware/x6200_bb_fw/`.
This note adds to `USB-RX-10.md` in the `hard-usb-rx-10` worktree.

## The measurement

Taken on 2026-12-27 on `macstudio-lombardsijde`, on the radio's DEV cable. I
did not take it; it was supplied with the task.

- **Device:** USB `0d8c:0012`, C-Media, card 2. Capture is one mono channel,
  S16_LE, 48 kHz. The stream runs.
- **PC input:** capture switch on, volume 35 of 35 (+23 dB), auto gain on. The
  PC side is not muted.
- **Level over 4 seconds:** RMS −71.9 dBFS, peak −58.7 dBFS (38 counts). Every
  200 ms window was between −72.1 and −71.6 dBFS.
- **Reference:** the speaker path on the same radio was near −32 dBFS, about
  40 dB above this.

A level that flat is a noise floor, not receiver audio. The firmware drives
LOR with the same right-DAC samples as the speaker, so LOR does not reach the
C-Media capture on this radio.

## What was changed

| Page 1 register | Before | After |
|---|---|---|
| 0x0E, LOL routing | 0x08, left DAC | 0x10, right DAC negative terminal |
| 0x12, LOL driver gain | 0x4F, muted | same value as 0x13, unmuted |
| 0x0F, LOR routing | 0x08, right DAC | unchanged |
| 0x13, LOR driver gain | Line-out + 8 dB, at most +29 | unchanged |

- **Route.** Bit D4 of register 14 is the only route from the right DAC to
  LOL in TI SLAA557. It is the inverted terminal, so LOL is LOR with the sign
  flipped. The capture is mono, so the sign does not matter.
- **Gain.** One driver call, `Drv_Codec_SetUsbOutGain`, writes LOR then LOL
  with the same value. The calls that set one line output alone are gone, so
  neither pin can be left muted. `App/app_radio.c` uses it at init and when
  the host Line-out byte changes.
- **Microphone.** The left DAC carries the microphone during voice recording
  and sits 31 dB above the right DAC. LOL is off the left DAC in every mode,
  so it never carries the microphone. Before this change LOL was muted, so
  recording did not put the microphone there either.
- **Untouched.** Speaker and headphone (HPR), host out (HPL), LOR, the
  Line-out mapping, transmit, CESSB, ALC and PA bias.

On transmit LOL now carries the monitor audio and sidetone, as LOR already
does, because both follow the right DAC.

## What the flash showed

Flashed on 2026-12-27 as `dev-usb-lol.xgf` (the same change, still reporting
`1.2.4-rfg1`). The writer refused the name `x6200_bb_fw_dev-usb.xgf` because
that prefix is reserved for published base releases. The flash log ended
`END 0`.

The same Mac, the same card, capture still at +23 dB with auto gain on:

| | Before | After |
|---|---|---|
| RMS | −71.9 dBFS | −17.9 dBFS |
| Peak | −58.7 dBFS (38 counts) | −4.8 dBFS (18785 counts) |
| 200 ms windows | −72.1 to −71.6 | −18.2 to −17.4 |

The C-Media on this radio is on LOL. KD0QPC's Windows machine has not been
retested, so issue #10 stays open. The Line-out setting was not stepped.

## Tests

`make -C firmware/x6200_bb_fw/tests run`: exit 0, all six programs pass.

```
./test_nvram        all checks passed
./test_hm_key       all checks passed
./test_pca9535      pca9535 tests passed
./test_cobs         test_cobs OK
./test_compressor   test_compressor: all pass
./test_codec        test_codec: all pass
```

`tests/test_codec.c` is new. It builds the real `Devices/drv_codec.c` against
a mock I2C bus that keeps the codec registers. It checks the routing after
init, both line outputs at the gains for Line-out 0, 1, 15 and 36, that the
speaker and host gains do not move, and that a failed write on either pin is
reported.

I ran it against the old behaviour by reverting one line at a time:

| Reverted | Result |
|---|---|
| LOL routing back to 0x08 (left DAC) | 7 failures, exit 1 |
| LOL gain written muted | 10 failures, exit 1 |

The Release firmware also cross-compiles with the change (flash 75.7 % used).

## Background from the first pass

- **Xiegu 1.0.8 was not opened.** No copy is under
  `/home/ure/OpenX6X00-bench-images`, and the OpenX6X00 release list describes
  Xiegu's `.xgf` as encrypted.
- **GPIO and clocks.** The only audio pins are PH13 (output enable), PH15
  (speaker attenuator) and PG13 (external mic power). The three PCA9535
  expanders carry RF and ATU lines only. No pin is labelled for USB audio.
- **Upstream.** `gdyuldin/x6200_bb_fw` has nothing newer than `9c36bb4` and no
  issue about USB audio. Every tag from v1.0.0 to v1.2.4 mutes LOL.
- **Level on 1.2.4.** Upstream `bb36de0` put the speaker on the same DAC as
  the line outputs. The USB level is unchanged up to Line-out 21 and up to
  13 dB lower above it, and volume above 70 now raises it by up to 15 dB.
  This applies to LOL as well now.

## State of the branch

The codec change is `49dfe4b` on `ai/dev-usb`, on top of `25c11e7`. The
version string is `1.2.4-rfg3`. The bench radio ran the change before that
string was bumped, so it still answered `1.2.4-rfg1`.
