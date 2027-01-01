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
| CESSB: sustained-peak limiter in front of Georgy's two stages | Loud continuous signals kept the clipper working, which filled the gaps in their own spectrum. Host test, noise with a notch at line-in level: −26.0 dB left in the notch at the default level, −19.0 dB at +2 dB and −12.3 dB at +6 dB, now −31.1 dB at all three. Speech power is unchanged; loud continuous signals lose about 1 dB at the default level and up to 4 dB at +6 dB. Not run on a radio yet | not offered yet |
| TX level in the telemetry packet (Georgy's meter, for SSB and digital sideband) | Shows the host how hot the signal is in front of CESSB, so a microphone that is set too loud can be seen. The packet keeps its size. Host test; not tried on a radio yet | part of [`e469534`](https://github.com/gdyuldin/x6200_bb_fw/commit/e469534f6e91b28e618e1bacb4753363ffc9f551) |
| Microphone: two-band compressor/expander (Georgy's, ahead of his merge) | Compresses the low and high voice bands separately, and its noise gate follows the room noise. In the host model it keeps loud speech out of the adjacent channels, but averages 6 to 7 dB less power than the old compressor. Not tried on our radio yet | [#14](https://github.com/gdyuldin/x6200_bb_fw/pull/14), open |
| Microphone: phase rotator before the compressor (Georgy's, ahead of his merge) | Evens out the positive and negative voice peaks. Always on for the microphone and the `TXIN` stream; the line inputs bypass it. Not tried on our radio yet | [#16](https://github.com/gdyuldin/x6200_bb_fw/pull/16), open |
| hostlink_ext: received words start at "not sent" | Writing only the CESSB word applied zeros to the TX filter, CW peak and the other words | [#9](https://github.com/gdyuldin/x6200_bb_fw/pull/9), test from [#17](https://github.com/gdyuldin/x6200_bb_fw/pull/17) |
| Compressor: RMS sum rebuilt once a window | Float round-off stayed in the sum: silence read −58 dB after 30 s of loud audio, −51 dB after 2 min | [#10](https://github.com/gdyuldin/x6200_bb_fw/pull/10) |
| Compressor: limits on the noise threshold | Digital silence on `TXIN` drove the threshold down without end: after 10 s of zeros faint hiss came out 57 dB louder, in the next transmission too. A steady −20 dBFS tone on the voice path lost 26 dB in a minute, now 1 dB. Host test; not tried on a radio yet | not offered yet |
| AGC off: fixed gain 80 dB, was 70 | At OpenX6X00's default RF gain an idle band was 24 dB quieter than with the AGC on. Now 14 dB, as on Xiegu's firmware. Host test; not tried on a radio yet | not offered yet |
| A/B switch applies the new VFO's AGC mode | The AGC stayed in the mode of the VFO you left. Host test; not tried on a radio yet | not offered yet |
| Wide FM: RDS clock time and station name for the host | FM stations send the time and their name on 57 kHz, which the base filtered out before the host saw anything. It now decodes them and reports both over the host link, so OpenX6X00 can set its clock. Runs with the FPGA at 192 kHz, all OpenX6X00 uses in wide FM; off at 384 kHz, where spare processor time is not proven. Host test; not tried on a radio yet | not offered yet |
| CI workflow, test ignores | Build and host tests on every push and pull request | [#11](https://github.com/gdyuldin/x6200_bb_fw/pull/11) |

Each change has a host test in `firmware/x6200_bb_fw/tests/`, except the phase rotator. The CESSB changes come with a
TX-chain harness (`make -C tests run-tx`), built from the real TX sources, which checks that CESSB's output stays under
the ALC ceiling and out of the adjacent channels, and that loud noise does not fill a notch in its own spectrum. It
drives the line input, not the microphone path.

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

Measured with the fixes released as `v1.2.4-rfg0`, where CESSB was our two clip passes. The two-stage CESSB, our limiter
in front of it, the lower ALC limits, the two-band compressor and the phase rotator now in the tree have not been
measured on our radio.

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

Once Georgy merges a fix, the pull brings it back without a conflict. Changes for upstream are made on branch
`gdyuldin/v1.2.4` (or a branch from it) and offered from the fork
[Guru-RF/x6200_bb_fw](https://github.com/Guru-RF/x6200_bb_fw).

## License

The firmware is Georgy Dyuldin's under GPL-3.0; see
[firmware/x6200_bb_fw/LICENSE.txt](firmware/x6200_bb_fw/LICENSE.txt). Our changes to it are under the same licence.
`tools/make_xgf.py` is GPL-3.0-or-later; see [LICENSE](LICENSE) and [NOTICE](NOTICE).
