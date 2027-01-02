# X6200-Baseband

Guru-RF's working copy of [gdyuldin/x6200_bb_fw](https://github.com/gdyuldin/x6200_bb_fw), Georgy Dyuldin's
replacement firmware for the Xiegu X6200 base board (STM32H725). We add fixes found on our bench, test them on a
real X6200, and offer every change upstream.

This repository is not affiliated with Xiegu. Flashing base firmware is at your own risk; read the disclaimer in
[firmware/x6200_bb_fw/README.md](firmware/x6200_bb_fw/README.md).

## What is here

| Path | What it is |
|---|---|
| `firmware/x6200_bb_fw/` | Georgy's firmware at commit `9c36bb4` (after v1.2.4), with its full history (a git subtree), plus the changes below |
| `tools/make_xgf.py` | Packages a build as an `.xgf` for Xiegu's bootloader; the key comes from a file and is not in this repo |
| [Architecture](https://guru-rf.github.io/X6200-Baseband/) | Archify of the current release. `tools/archify_release.py --publish` refreshes it after a release |
| branch `gdyuldin/v1.2.4` | The same firmware as a plain tree (the upstream layout), for pull requests to Georgy |
| tag `research-port-final` | Our earlier X6100-derived DSP research port, vendor-release tools and evidence, before this repo was refocused on Georgy's firmware |

## Our changes on top of v1.2.4

| Change | Why | Upstream |
|---|---|---|
| CESSB: two-stage overshoot control, lower ALC limits (Georgy's) | With speech, CESSB's overshoot made the ALC peak limiter splatter. Host test, speech at full drive: adjacent channel −40.4/−42.0 → −83.7/−59.1 dBc. Not measured on a radio yet. Replaces our two clip passes from [#9](https://github.com/gdyuldin/x6200_bb_fw/pull/9) | [#13](https://github.com/gdyuldin/x6200_bb_fw/pull/13) |
| TX level in both telemetry profiles (Georgy's meter, for SSB and digital sideband) | Shows the host how hot the signal is in front of CESSB, so a microphone that is set too loud can be seen. The OEM packet stays at 552 bytes. Profile 1 now uses 1064 bytes at version 0. Tested on the host only | part of [`e469534`](https://github.com/gdyuldin/x6200_bb_fw/commit/e469534f6e91b28e618e1bacb4753363ffc9f551) |
| Microphone: two-band compressor/expander (Georgy's, ahead of his merge) | Compresses the low and high voice bands separately, and its noise gate follows the room noise. In the host model it keeps loud speech out of the adjacent channels, but averages 6 to 7 dB less power than the old compressor. Not tried on our radio yet | [#14](https://github.com/gdyuldin/x6200_bb_fw/pull/14), open |
| Microphone: phase rotator before the compressor (Georgy's, ahead of his merge) | Evens out the positive and negative voice peaks. Always on for the microphone and the `TXIN` stream; the line inputs bypass it. Not tried on our radio yet | [#16](https://github.com/gdyuldin/x6200_bb_fw/pull/16), open |
| Microphone: new levels, equalizer after the compressor, no compressor in narrow FM (Georgy's) | 10.5 dB less gain in front of the compressor, with defaults to match. In the host model SSB keeps its average power within about 1 dB for voice peaks from −30 dBFS up. Narrow FM from the microphone gets much quieter: voice peaks at −20 dBFS gave 1.9 kHz of deviation, now 0.5 kHz. Not tried on our radio yet | [`2e6aec1`](https://github.com/gdyuldin/x6200_bb_fw/commit/2e6aec117d928fbb2269b9a902d96446471b999b), [`1432910`](https://github.com/gdyuldin/x6200_bb_fw/commit/1432910e3f86d9bd69b6c6694a738fa8ce27952a), [`5559b91`](https://github.com/gdyuldin/x6200_bb_fw/commit/5559b911068946e3fb19ec7826bc3f6368aa6fda) |
| Microphone: clean start of a transmission (Georgy's) | The first 5 ms are muted and the next 5 ms fade in, which keeps the click of the PTT button out. The compressor remembers the room noise and starts 20 dB down: in the host model the first syllable overshot by 6 to 8 dB, now by less than 1 dB. Not tried on our radio yet | [`e22896e`](https://github.com/gdyuldin/x6200_bb_fw/commit/e22896ec9a9d73ed39dc711defdc9bb334186354) |
| AM, SAM and narrow FM: look-ahead peak limiter (Georgy's) | Loud audio went past full scale. In the host model a 1 kHz tone 12 dB over it gave 7.0 kHz of deviation at the 2.5 kHz setting, now 2.5 kHz, and AM stays within 100 % depth. Not tried on our radio yet | [`66f53b4`](https://github.com/gdyuldin/x6200_bb_fw/commit/66f53b42457ffde34f332fc07e70668b6fa8a520) |
| CW decoder: text and speed for the host (Georgy's) | Decodes the strongest Morse signal inside the receive filter. Of the characters in his 26 test signals it gets 2.6 % wrong. OpenX6X00 does not read it yet, and switches it off with the value it writes to register 32. Host test; not tried on a radio yet | [`4e476cf`](https://github.com/gdyuldin/x6200_bb_fw/commit/4e476cfa24acc1c2413cd2e815b9e69e2f31e6a9), [`f91fa8d`](https://github.com/gdyuldin/x6200_bb_fw/commit/f91fa8d7f6f85c90bb081c18c491b5931ab94fbe), [`7b1c30e`](https://github.com/gdyuldin/x6200_bb_fw/commit/7b1c30e4dd8a5981e4726875753956d7a311fdd0), [`538dd71`](https://github.com/gdyuldin/x6200_bb_fw/commit/538dd714119bb22ab4e5ce0a1bf5eba1828d322f) |
| Host counts as gone after 1.2 s, was 3 s (Georgy's) | A transmission ends sooner when the host stops, and what the host had asked for is dropped. OpenX6X00 reports at least once a second, so the margin is small. Host test; not tried on a radio yet | [`7fc007d`](https://github.com/gdyuldin/x6200_bb_fw/commit/7fc007d3b43feb1c4b6f9d548ee524fd9a520b9a) |
| Telemetry: ADC overload in flag bit 8 (Georgy's) | Shows the host that the receiver is overloaded. Both packets keep their size. Host test; not tried on a radio yet | [`6aa8f56`](https://github.com/gdyuldin/x6200_bb_fw/commit/6aa8f56ccc92e8768cf0e6ba7c2e0d0224f0bb17) |
| Interrupts, start-up and bootloader (Georgy's) | Long work no longer holds off the audio and the FPGA tick, and the ADC monitor recovers from a DMA fault. TX stays blocked until start-up has succeeded, and the timers stop before the jump to the bootloader. Not tried on a radio yet | [`1caf7c2`](https://github.com/gdyuldin/x6200_bb_fw/commit/1caf7c201a6c305f8075c05929a868073577b02e), [`60f4034`](https://github.com/gdyuldin/x6200_bb_fw/commit/60f40344507d6217bc2de3f3d86fe4ca33099b17), [`e23cab5`](https://github.com/gdyuldin/x6200_bb_fw/commit/e23cab5fa71ed9d0c789316613819ed3fb527891), [`c70c075`](https://github.com/gdyuldin/x6200_bb_fw/commit/c70c075ffa7f30035f2cb73cd96344db27183e23), [`b918f96`](https://github.com/gdyuldin/x6200_bb_fw/commit/b918f9624a2bb2d80c798bc0e37df13bf7ed5586), [`fa2f676`](https://github.com/gdyuldin/x6200_bb_fw/commit/fa2f6768ecb8ca97950d01c3754e287e27ea9add), [`2b9527d`](https://github.com/gdyuldin/x6200_bb_fw/commit/2b9527d1746deb5d50f2cf0b5f9da7847d80293d) |
| hostlink_ext: received words start at "not sent" | Writing only the CESSB word applied zeros to the TX filter, CW peak and the other words | [#9](https://github.com/gdyuldin/x6200_bb_fw/pull/9), test from [#17](https://github.com/gdyuldin/x6200_bb_fw/pull/17) |
| Compressor: RMS sum rebuilt once a window | Float round-off stayed in the sum: silence read −58 dB after 30 s of loud audio, −51 dB after 2 min | [#10](https://github.com/gdyuldin/x6200_bb_fw/pull/10) |
| Compressor: limits on the noise threshold | Digital silence on `TXIN` drove the threshold down without end: after 10 s of zeros faint hiss came out 57 dB louder, in the next transmission too. A steady −20 dBFS tone on the voice path lost 26 dB in a minute, now 1 dB. Host test; not tried on a radio yet | not offered yet |
| AGC off: fixed gain 80 dB, was 70 | At OpenX6X00's default RF gain an idle band was 24 dB quieter than with the AGC on. Now 14 dB, as on Xiegu's firmware. Host test; not tried on a radio yet | not offered yet |
| A/B switch applies the new VFO's AGC mode | The AGC stayed in the mode of the VFO you left. Host test; not tried on a radio yet | not offered yet |
| Wide FM: RDS clock time and station name for the host | FM stations send the time and their name on 57 kHz, which the base filtered out before the host saw anything. It now decodes them and reports both over the host link, so OpenX6X00 can set its clock. Runs with the FPGA at 192 kHz, all OpenX6X00 uses in wide FM; off at 384 kHz, where spare processor time is not proven. Host test; not tried on a radio yet | not offered yet |
| CI workflow, test ignores | Build and host tests on every push and pull request | [#11](https://github.com/gdyuldin/x6200_bb_fw/pull/11) |

Each change has a host test in `firmware/x6200_bb_fw/tests/`, except the phase rotator, the interrupt changes and the
timer stop before the bootloader. CESSB comes with a TX-chain harness (`make -C tests run-tx`), built from the real TX
sources, which checks that its output stays under the ALC ceiling and out of the adjacent channels. It also prints how
far loud noise fills a notch in its own spectrum: that is the cost of CESSB, not a fault. It drives the line input, not
the microphone path. `make -C tests run-limiter` checks the AM/FM limiter and `make -C tests run-cw-metric` prints how
well the CW decoder reads.

## Releases

[GitHub releases](https://github.com/Guru-RF/X6200-Baseband/releases) are named after Georgy's version with our
own count after it: `v1.2.4-rfg0` is his 1.2.4 with our first set of fixes, and `-rfg1`, `-rfg2` … are later fixes on
the same upstream version. When Georgy releases a new version, the count starts again at `-rfg0` on top of it. The
base reports the full name (for example `1.2.4-rfg0`), so the radio shows which build it runs.

Each release is bench-tested on an X6200 before it is published. It carries:
- the `.xgf`;
- the plain `.bin` and `.elf`;
- `SHA256SUMS`.

OpenX6X00's base updater recognises our releases by these sums (from the OpenX6X00 release that brings X6200 base-firmware support).

## Bench results (X6200, dummy load, Red Pitaya on a coupler)

Measured with the fixes released as `v1.2.4-rfg0`, where CESSB was our two clip passes. What came from Georgy after
that has not been measured on our radio: the two-stage CESSB, the lower ALC limits, the two-band compressor, the phase
rotator, and the changes ported from his 1.3.0.

- The firmware with these fixes flashes and runs: the base comes back in 4 s and keeps its PA-bias calibration.
- CESSB adjacent channel, speech-like at full drive: −46.3/−47.1 dBc, the capture floor (v1.2.4: −38.7/−41.6).
- CESSB level, speech-like at full drive on 20 m, average power against CESSB off at the same peak power: +1.4 dB at
  2.0 dB (the default then; it is 0 dB now), +3.3 dB at 5.0 dB, +3.9 dB at 6.0 dB. The adjacent channel stays at the
  floor at every level.
- Trade-off of the two clip passes: they clip about 2 dB earlier. A 1500/1800 Hz two-tone at −12 dBFS a tone has
  in-band IMD3 of −27.5 dBc (v1.2.4: −38.7); out-of-band is unchanged.
- Output per mode at 1 W and 3 W settings: CW and FM reach the setting; the AM carrier is a quarter of it (the
  setting is peak power). The low CW/AM/FM power of upstream issue #4 does not occur on v1.2.4. 5 W was not tested.

Bench write-ups: [issue #1](https://github.com/Guru-RF/X6200-Baseband/issues/1),
[PR #3](https://github.com/Guru-RF/X6200-Baseband/pull/3) (closed; its change is in `main`).
The procedure for driving the radio is [docs/BENCH-SKILL.md](docs/BENCH-SKILL.md).

## Build

Requirements: CMake 3.22+, Ninja, `arm-none-eabi-gcc` with newlib. Built here with GCC 13.2 (Ubuntu, CI) and 16.2.

```sh
cd firmware/x6200_bb_fw
cmake --preset Release && cmake --build build/Release   # build/Release/x6200_bb_fw.bin
make -C tests run                                       # host tests
make -C tests run-tx PYTHON="python3"                   # TX-chain splatter and notch tests (needs numpy)
```

## Package and install

```sh
python3 tools/make_xgf.py --key-file /path/outside/the/repo/xiegu.key \
    --check-against x6200_bb_fw_1.2.4.xgf \
    firmware/x6200_bb_fw/build/Release/x6200_bb_fw.bin x6200_bb_fw_1.2.4-guru.xgf
```

- `make_xgf.py` needs PyCryptodome.
- The key is Xiegu's public bootloader key, AES-256, given as 32 raw bytes or 64 hex digits. Keep it out of this
  repository.
- `--check-against` decrypts Georgy's release with the same key, so a wrong key is caught before anything is
  written.

Install the `.xgf` the way Georgy describes: copy it to `/usr/firmware` on the radio and select it in
`SYSTEM -> FIRMWARE UPGRADE`. With OpenX6X00, you can also use its `x6x00-base-flash` instead. Keep Georgy's
release `.xgf` and Xiegu's own on the radio as a way back.

## Keeping up with upstream

```sh
git subtree pull --prefix=firmware/x6200_bb_fw https://github.com/gdyuldin/x6200_bb_fw.git main
```

His commits up to 1.3.0 (`2bdb137`) are in the tree already, ported one by one. A pull over them conflicts in the files
where ours differs; keep our side there. Changes for upstream are made on branch
`gdyuldin/v1.2.4` (or a branch from it) and offered from the fork
[Guru-RF/x6200_bb_fw](https://github.com/Guru-RF/x6200_bb_fw).

## License

The firmware is Georgy Dyuldin's under GPL-3.0; see
[firmware/x6200_bb_fw/LICENSE.txt](firmware/x6200_bb_fw/LICENSE.txt). Our changes to it are under the same licence.
`tools/make_xgf.py` is GPL-3.0-or-later; see [LICENSE](LICENSE) and [NOTICE](NOTICE).
