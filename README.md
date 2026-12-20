# X6200 baseband TX DSP port

Portable CESSB, compressor/gate and TX-filter configuration work adapted from
[Guru-RF/X6100-Baseband](https://github.com/Guru-RF/X6100-Baseband), with independent
analysis of the five supplied X6200 vendor releases. **Native X6200 integration is
incomplete. There is no installable firmware.**

The current build produces a relocatable Cortex-M7 analysis object. It has no
target placement, startup hook or live I2C connection. Do not send it to the radio
updater. [release.json](release.json) keeps installation and advertised
capabilities disabled.

## Implemented and tested

- CESSB clipping-error correction, adjustable boost and passband-dependent
  correction coefficients.
- Compressor/gate with ratio, threshold and makeup controls.
- Typed, atomic configuration publication; complete configurations are accepted
  at RX block boundaries and frozen during TX.
- Voice LSB/USB gating, an initially disarmed laboratory interlock and private
  history resets on PTT/mode/rate changes.
- A TX-filter callback contract with failure handling and baseline restoration.
  The native X6200 filter callback still needs implementation and verification.
- An opt-in, experimental 12 kHz CESSB lane ported from
  [gdyuldin/x6200_bb_fw](https://github.com/gdyuldin/x6200_bb_fw) v1.1.1, with its
  129-tap Remez correction bank (`cessb_kind = TX_DSP_CESSB_BBFW_12K`; GH #1). It
  replaces the inherited correction only when selected, and only at exactly
  12000 Hz (upstream's SSB-modulator rate). It is never applied at 48 kHz, and no
  X6200 OEM stage carrying 12 kHz SSB I/Q has been identified. See
  [docs/gh1-tx-integration.md](docs/gh1-tx-integration.md) for the seam, recorded
  output numbers and the native/bench follow-ups.

The added compressor requires the caller to establish that OEM compression is
bypassed at the chosen hook. No OEM calibration, power scaling, ALC, charger,
codec or telemetry code is transplanted from the X6100.

The inherited 65-tap CESSB filter, 32-sample delay and 60-sample compressor window
are exercised at 48 kHz in adapter tests. Their time and frequency responses
differ from the X6100's 12.5 kHz implementation. These tests establish software
behavior, not equivalent RF performance or overshoot bounds. CESSB reduces
overshoot; it is not a hard envelope limiter.

The inherited 8x interpolation coefficient bank is retained for comparison and
has independent per-adapter state. Its selector defaults to pass-through and
requires a separate explicit validation flag. No matching X6200 interpolation
contract has been established.

## Build and verification

Host requirements: C11 compiler, Python 3 and POSIX threads. Optional NumPy runs
the independent reconstruction/metric tests and the TX output regressions
(`tests/test_tx_output.py`). Without NumPy they are reported as skips; `make test
REQUIRE_OUTPUT_TESTS=1` (as CI runs it) turns a missing prerequisite into a
failure. The conducted-RF gate is always reported as a skip: no RF capture is
simulated. Read-only SD extraction tests additionally use `debugfs` and `mke2fs`
from e2fsprogs.

```sh
make test

# GNU Arm compiler with headers for Cortex-M7 hard float:
make payload
make payload CROSS=/path/to/toolchain/bin/arm-none-eabi-

# Optional actual ARM instruction checks (unicorn + pyelftools):
make test-arm CROSS=/path/to/toolchain/bin/arm-none-eabi- PYTHON=/path/to/venv/bin/python
```

`build/tx-port.o` is an ELF **REL** object with unresolved math-library symbols.
It contains no flash or RAM allocation. The build checks that configuration
atomics do not introduce runtime atomic helpers. Tests cover 48 kHz core/adapter
agreement, bypass, resets, TX configuration freeze, filter failures and concurrent
configuration publication. The X6100 compatibility decoder is tested separately
and excluded from the ARM payload.

`test-arm` links a separate test ELF at arbitrary emulator addresses, then
executes the actual compiled adapter, DSP and math library under Unicorn's
Cortex-M7 CPU in Thumb mode. It checks 2,048 audio and 2,048 I/Q samples at
48 kHz against a host build, plus atomic publication and transition behavior.
Unicorn's MCLASS frontend rejects the selected double-precision math-library
instructions, so this synchronous test uses its ordinary Thumb frontend. It
does not model ISR execution, caches, deadlines or the radio's signal units.
The test ELF is never a target firmware artifact.

The TX output regressions drive the production adapter through
`build/tx_output_fixture.so` with identical coherent two-tone and speech-like
stimuli. They compare OFF, the inherited lane and the 12 kHz lane, check negative
controls and write `build/reports/tx_output_metrics.json`. These are
software-plane (pre-ALC, pre-DAC) observations, not RF measurements.
`tools/import_cessb_bank.py` regenerates or checks the imported bank from a
pinned upstream checkout (`--upstream DIR --check`), or checks only the pinned
token digest (`--verify-header`); `make test` runs that check through
`tests/test_cessb_bank.py`.

All downloaded inputs and generated reports stay under ignored `build/`.
`make clean` removes that directory, including downloaded dependencies.

## Vendor releases

[firmware/vendor-releases.json](firmware/vendor-releases.json) pins the archive
identities, SD-image hashes and embedded baseband hashes.
[firmware/release-evidence.json](firmware/release-evidence.json) records decoded
application identities. A GUI archive version is not a portable patch profile.
Only the newest application is being mapped; older versions are inventory
references.

[firmware/v108-evidence.json](firmware/v108-evidence.json) records the static
memory, DSP and command observations with exact byte guards.
[firmware/update-evidence.json](firmware/update-evidence.json) records the GUI
update transport, bootloader transition and located external EEPROM calibration
record. The GUI uses XMODEM1K; the MCU bootloader's erase and image-integrity
rules remain unknown.

| Archive | Embedded baseband file | Encrypted bytes |
| --- | --- | ---: |
| 1.0.8 | `x6200_mcu_20260820141208.xgf` | 524,288 |
| 1.0.6 | `x6200_mcu_20250111134652.xgf` | 524,288 |
| 1.0.3 | `x6200_mcu_20240924203603.xgf` | 524,288 |
| 1.0.1 | `x6200_mcu_20240726140156.xgf` | 524,288 |
| 1.0.0 | `x6200_mcu_v1.00_2024052901.xgf` | 267,312 |

The archives contain full SD-card images rather than loose baseband files. The
fetcher uses HTTP ranges to inspect ZIP directories and fetch small documents.
Extracting the baseband requires downloading/decompressing the SD image. The
extractor copies its Linux partition to a temporary regular file and uses
read-only `debugfs`; it does not mount images or access a radio or block device.

```sh
# Small release documents and ZIP inventory only:
python3 tools/fetch_vendor.py

# Baseband extraction, one release or all five (omit --release):
python3 tools/fetch_vendor.py --release 1.0.8 --extract-baseband --discard-sdcard

# An already downloaded SD image:
python3 tools/extract_baseband.py /path/to/sdcard.img --destination build/vendor/local
```

All five SD-image members passed ZIP CRC verification. Images 1.0.1, 1.0.3 and
1.0.6 match the SHA-256 in their bundled release notes. The supplied 1.0.8 archive
contains an SD image with SHA-256
`a968d2786d5003012bcc8485d287fcde93739e018b22aeb93a89dbc695d0bc3f`,
while its note states
`29620674020e748ffd70173f0b2920dc0174d2733232d92a2a512111e5228698`.
The reason is unknown. The catalog records both; its reproducibility pin is the
observed image hash. The extracted 1.0.8 XGF matches the existing local backup
SHA-256 `9a19f97a5ad9e141a3663d222f984073bf0b18b38d4662604372a0036f9daa23`.

To inspect caller-supplied plaintext, or decode a local XGF with an external key:

```sh
python3 tools/inspect_firmware.py /path/to/plaintext.bin --output build/reports/image.json

# Optional decoding dependency: pycryptodome. No key is supplied by this repo.
python3 tools/inspect_firmware.py /path/to/firmware.xgf \
    --key-file /path/to/private-key-file \
    --plaintext-output build/vendor/local-analysis.bin \
    --output build/reports/image.json
```

The inspector rejects X6100-style RAM vectors and malformed/truncated images.
Plausible vectors alone do not authenticate a version or validate hooks. Use
`--evidence firmware/v108-evidence.json` with the exact newest plaintext to check
its SHA-256, size and recorded instruction/data observations.

## Why X6100 hooks cannot be reused

The X6200 uses AXI RAM with initial stack `0x24050000`; its application enables
caches and contains double-precision FPU instructions. Native processing includes
192-sample blocks, 48 kHz constants and DF2-transposed biquads. The X6100's M4
addresses, CCM reservation, DF1 filter ABI and interpolation call sites do not
describe this firmware.

The native command layout also differs. In X6200Control v0.1.1, register 36 is
WFM receive EQ, which conflicts directly with the X6100 CESSB register. Register
25's enable bit has ordinary ON semantics, while the X6100 patched protocol uses
it as bypass. The legacy decoder in `src/tx_protocol.c` is a reference only.
Neither it nor the typed mailbox defines an approved X6200 I2C extension.

## Work required for native feature parity

1. Prove the processing direction, signal rate, I/Q convention and amplitude at
   native compressor and post-SSB hook sites. Candidate routines are static
   observations, not validated hooks.
2. Implement the native TX filter callback, validate its response and establish
   how added compression interacts with OEM processing, power control and ALC.
3. Validate CESSB filter length, delay, compressor window and overshoot at the
   actual injection rate. Preserve RX and all bypass modes.
4. Reserve flash/RAM from the X6200 memory map, audit cache/DMA ownership and
   wrapper ABI, and measure full ISR deadlines and nested stack use on target.
5. Define collision-free, versioned configuration/capability/acknowledgement
   transport and integrate it with OpenX6X00. The typed mailbox solves local
   publication only; it is not an I2C protocol.
6. Verify bootloader erasure, image integrity, calibration preservation,
   interrupted updates and rollback, then validate RF power and spectrum.

Vendor firmware and decryption keys are external dependencies. No firmware was
flashed and no radio settings or calibration were changed.

## License and provenance

The portable core originates from X6100-Baseband commit
`04c5b3aa70a1e5d0594d4d6ef1356e4caf5bdc18`. Our original contributions use
GPL-3.0-or-later with the attribution term in [NOTICE](NOTICE); see
[LICENSE](LICENSE). NOTICE retains the required X6100 attribution and describes
unresolved permission for the underlying r13 DSP-derived material. Our GPL grant
does not grant rights in that upstream material or in vendor firmware.

The opt-in 12 kHz CESSB lane (`src/tx_cessb_bbfw.c`, `src/tx_cessb_bbfw.h`,
`src/tx_cessb_bbfw_bank.h`) is derived from x6200_bb_fw v1.1.1 by Georgy Dyuldin,
which is distributed under GPL version 3 (no "or later" grant was found). Exact
paths and hashes are in NOTICE. Adding that material does not resolve the
separate r13 permission issue.
