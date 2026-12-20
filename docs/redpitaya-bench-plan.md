# X6200 baseband bench: wiring and preparation to-do

This is the hardware and automation behind gates G2 (receive) and G3
(transmit into a dummy load) of `merged-firmware-test-plan.md`. Nothing here
is run until GR (recovery) has passed, and every key-down is started by the
operator.

Instruments: Red Pitaya STEMlab 125-14 on Ethernet (SCPI, port 5000),
Mini-Circuits ZFDC-15-6+ directional coupler, tinySA ULTRA+, attenuators,
band filters, dummy load, bench PC.

## 1. Limits that decide the wiring

| Item | Value | Consequence |
|---|---|---|
| X6200 output | up to about 8 W (+39 dBm) | |
| **ZFDC-15-6+ max input** | **4.0 W** (datasheet) | **All runs through the coupler at 3 W or less.** Higher power only on wiring D (power attenuator, no coupler) |
| ZFDC-15-6+ frequency range | 0.03-35 MHz | Covers 160-10 m. **6 m (50 MHz) is outside**: use wiring D |
| ZFDC-15-6+ coupling | 15.0 dB +/- 0.5 (typ. 14.97 dB at 3 MHz, 15.07 dB at 26 MHz) | Calibrate per band anyway (H5) |
| ZFDC-15-6+ directivity | typ. 50 dB at 3 MHz, 39 dB at 11 MHz, 30 dB at 26 MHz; min. 20 dB at 17.5-35 MHz | Reflected-power readings above 20 m are coarse |
| ZFDC-15-6+ ports | 1 IN, 2 OUT, 3 CPL (forward only; isolated port terminated inside) | Reflected power needs the coupler reversed or a second one |
| Red Pitaya input (LV) | +/-1 V full scale, 1 Mohm | 50 ohm feed-through on every input; 1 V peak into 50 ohm is +10 dBm. Target at most -5 dBm peak |
| Red Pitaya sampling | 125 MS/s, 14 bit, about 50 MHz bandwidth, **no sharp anti-alias filter** | Put a low-pass (cutoff about 40-50 MHz) before IN1, otherwise harmonics above 62.5 MHz fold into the band |
| Red Pitaya output | +/-1 V open circuit, 50 ohm: about +4 dBm into 50 ohm | Enough for receive tests via the coupled port |
| tinySA ULTRA+ input | keep at or below 0 dBm (+10 dBm absolute) | 20 dB minimum on its input |

Coupler level budget at 3 W (+34.8 dBm): CPL port +19.8 dBm (95 mW). The
first attenuator after CPL must take at least 0.5 W.

## 2. Wiring

### A. Transmit measurements (G3: TX0-TX7 at 3 W or less, 160-10 m)

```
                       ZFDC-15-6+
 X6200 ANT ======== [1 IN    2 OUT] ======== DUMMY LOAD (>= 10 W)
 (<= 3 W)                [3 CPL]
                            |
                     ATT 20 dB (>= 0.5 W)
                            |
                     ATT 10 dB              <- TX0: add +10 dB here
                            |
                     LPF ~40-50 MHz         (anti-alias for the Red Pitaya)
                            |
                  50 ohm feed-through
                            |
                     Red Pitaya IN1 (LV jumper)
```

Level at IN1 at 3 W: 34.8 - 15 - 30 = about -10 dBm (PEP for two-tone).
That leaves about 20 dB headroom to full scale, and the 14-bit ADC gives
enough range for IMD3/IMD5 and splatter down to about -60 dBc.

### B. Receive measurements (G2: RX3, sensitivity, AGC, S-meter)

Same coupler and dummy load. The signal is injected backwards through the
coupled port, which couples to IN (the radio side):

```
 X6200 ANT ======== [1 IN    2 OUT] ======== DUMMY LOAD
 (TX inhibited)          [3 CPL]
                            |
                     ATT 30 dB  (guard pad, always in place)
                            |
                     STEP ATT 0-70 dB
                            |
                     Red Pitaya OUT1
```

- Level at the radio: OUT1 (about +4 dBm max) - 30 - 15 - step. Step 0
  gives about -41 dBm; S9 (-73 dBm) needs about 32 dB of step.
- **Guard:** if the radio keys by mistake at 8 W, OUT1 sees 39 - 15 - 30 =
  about -6 dBm. That is survivable, but TX must still be inhibited (CAT and
  the radio's TX-inhibit setting) for every receive run.
- Optional: a resistive power splitter at the 30 dB pad, so that IN1
  monitors the injected level during receive runs and the cable at CPL
  never needs to be moved.

### C. Reflected power and SWR (optional)

The coupler only samples forward power. For reflected power, turn it round
(OUT towards the radio, IN towards the load) and repeat the run, or put a
second ZFDC-15-6+ in reverse after the first:

```
 X6200 ===[ZFDC#1 IN>OUT]===[ZFDC#2 OUT<IN]=== LOAD (or antenna)
               CPL -> chain as A -> IN1        CPL -> same chain -> IN2
```

Use it only for the tandem-match cross-check (Georgy's
`analysis/tandem_match`) and the SWR-protection test.

### D. High power, 6 m and harmonics (TX7 high power, TX8)

```
 X6200 ANT ==== POWER ATT 30 dB (>= 10 W CW, rated to >= 200 MHz) ==== ATT 10 dB ====+
                                                                                     |
            +------------------------------------------------------------------------+
            |
            +--> [band filter: high-pass or notch for the fundamental] --> ATT 0-10 dB --> tinySA ULTRA+
            +--> (or) LPF ~45 MHz --> feed-through --> Red Pitaya IN1   (fundamental/IMD only)
```

- 8 W (+39 dBm) - 40 dB = -1 dBm at the instrument.
- Harmonics: measure with the tinySA. Notch or high-pass the fundamental so
  the tinySA does not make its own harmonics. Check with TX0 (+10 dB, all
  products drop 10 dB).
- The Red Pitaya is not used for harmonics: anything above 62.5 MHz aliases.

### E. Audio, control and network

```
 Bench PC --USB--> X6200 USB audio + CAT   (stimuli S1-S4, keying with max key-down)
 Bench PC --USB--> X6200 dev port (BASE console: CPU load 'u', IAP recovery menu)
 Bench PC --Eth--> switch <--Eth-- Red Pitaya (rp-xxxxxx.local, SCPI :5000)
 Bench PC --USB--> tinySA ULTRA+
 Optional: Red Pitaya OUT2 --> divider --> X6200 line input (analog audio path)
```

## 3. Preparation to-do (before any power-up)

| # | Task | Done when |
|---|---|---|
| P1 | Write the Red Pitaya image to an SD card (8 GB or more); boot on Ethernet; change the root password | `*IDN?` answers on port 5000 |
| P2 | Inventory with part numbers: ZFDC-15-6+ (count, connector: BNC/SMA/N), attenuators (dB, power rating, frequency range), LPF ~40-50 MHz, band filters/notches per band, step attenuator, power attenuator >= 10 W, dummy load >= 10 W, 50 ohm feed-throughs, adapters | Filled-in table in the bench log |
| P3 | Measure every attenuator and filter with the Red Pitaya or tinySA (insertion loss per band) | Table per band, repeat < 0.2 dB |
| P4 | Label cables and pads; build fixed harnesses for A, B and D so wiring is not changed between runs | Photo of each harness in the log |
| P5 | Coupler calibration per band (H5): coupling and, for C, directivity | Calibration file stored |
| P6 | Red Pitaya level calibration per band with a known source (OUT1 -> pads -> IN1 loopback, then a reference) | Correction table stored |
| P7 | Bench PC: Python venv with numpy/scipy (no system packages); SCPI client; capture and analysis script; results as files with hashes | The same capture file gives the same numbers twice |
| P8 | Keying script: CAT key-down with a hard maximum (10 s), unkey on any error, Ctrl-C or lost connection; power set to <= 3 W for wiring A/B/C before keying | Test: killing the script unkeys the radio |
| P9 | Backup before any flash: calibration EEPROM dump and, if possible, a full flash dump; record the stock firmware version | Files stored with hashes (gate GR, RC5) |
| P10 | IAP recovery rehearsal on the radio set aside for it (gate GR, RC6) | Written step list, done once |

## 4. Run order

1. G2 on wiring B (receive only), then RX2 for at least 2 h at the 384 kHz
   span. This also covers finding C2 (receive stops after about 93 min).
2. TX0 on wiring A at 1 W, then TX1-TX6 at 3 W or less, 80/40/20/10 m.
3. TX7 high power and 6 m on wiring D.
4. TX8 harmonics on wiring D with the tinySA.

Every run records: firmware build hash, stimulus hash, wiring (A-E), the
attenuation per band, the Red Pitaya OS version and the calibration files.

## 5. Red Pitaya image

This is the official Red Pitaya OS 3.00-57 stable image. Its MD5
`930574230e45249e1cd23d735e93ca3a` matches Red Pitaya's published value.
Offline changes:

- `redpitaya_scpi` enabled at boot, `redpitaya_nginx` (web apps) disabled.
  To undo: `systemctl disable redpitaya_scpi; systemctl enable
  redpitaya_nginx`.
- Hostname and network left at the default: DHCP, `rp-xxxxxx.local`
  (xxxxxx is the end of the MAC address on the Ethernet sticker). SCPI
  listens on TCP port 5000.

File (not in git, 7.8 GB):
`/home/ure/.cache/redpitaya/build-x6200-bench/RedPitaya_OS_3.00-57_x6200-bench-scpi.img`,
SHA-256 `5e971b2a4ad61a0554fc53eb5c4d5b6de19a4e0d634eaa61f1a4b28792b2a839`.
Only the `multi-user.target.wants` links on the root partition differ. The
boot partition and the partition table are byte-identical, and `e2fsck -fn`
passes. It has not been booted on hardware yet. Default login `root`/`root`:
change it at first boot and keep the board on the lab network.
