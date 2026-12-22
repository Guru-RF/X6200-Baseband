# BENCH-SKILL: driving a bench radio unattended

How to run OpenX6X00 bench checks on the owner's X6100/X6200 end to end from this PC, without handing steps to the
operator. Written 2026-11-27 after the X6200 level-4 session (`BENCH_OBSERVATIONS_2026-11-27.md`); the method is the
one the 2026-10-31 remote bench used (thinkstation memory `openx6x00-x6200-bench-2026-10-31`).

## 0. The operator's part is two things only
1. **Which radio** is powered and on the network (X6100 or X6200).
2. **Antenna or dummy load** on its antenna port.

Everything else is automated from here: finding the radio, proving its build, opening apps, keys and knobs,
screenshots, decodes, meters, timing, the notes. Do not hand the operator steps, and do not ask again which radio or
which build it is: measure it (section 1). Ask only when a check needs hands or ears that nothing here can replace
(a cable, the speaker heard in the room, another computer's WSJT-X), or for a decision that is theirs (a
persistent setting, a reboot or flash). Batch those asks into one line at the end of a block, not one per check.

### Session flow
```
operator: "X6200, antenna"      -> section 1 (find + identity) -> section 1b (verify antenna) -> receive-only list
operator: "dummy load now"      -> section 1b (verify dummy)    -> transmit list (section 2b), lowest power first
operator: "X6100 now"           -> section 1 again (new name, new identity), restart from its pending list
```
The pending list per radio is `docs/radio_bench_tests.md` (repo) and the manifest's "Bench checks still needed"
(`BENCH_MANIFEST.md`). Order: what the owner prioritised, then receive-only checks that need no setting change,
then those that change a setting (and put it back), then transmit checks on the dummy.

### 1b. Antenna or dummy: measured, not assumed
The operator's word decides what may happen; the measurement must agree before anything transmits.
- With the Panel observer (`panel_observe.py`) on a busy band (40 m FT8 7.074 USB-D, AGC auto, PRE/ATT off):
  record 2 slots (30 s): S-meter `m` median and spread, and FT8 decodes (`summarize.py`).
- **Antenna**: decodes > 0 and the S-meter median well above the dummy floor (2026-11-27 antenna, 40 m, 14:00 UTC:
  median 22 decodes a slot, Panel `m` median -84 dB, p5 -105, p95 -79; section 6c). **Dummy**: 0 decodes in 2 busy slots and the
  S-meter at the receiver floor. Keep each radio's floor in the notes as the reference for the next session.
- They disagree (operator says dummy, decodes appear): **no transmit**; say what was measured and wait.

## 1. Find the radio and prove what it is
- The IP changes: find it by name, `x6200.local` / `x6100.local` (`getent hosts x6200.local`). Never reuse an IP
  from older notes. **SSH to the resolved IP**: `known_hosts` holds the radio's key under its IP, so strict checking
  refuses the `.local` name (2026-11-28); never add the key to make the name work. If the IP changed and its key is
  not known, stop and ask. **Exception (2026-11-28): both radios get the same DHCP IP.** The X6100's key is pinned
  under `x6100.local`, the IP entry holds the X6200's key: for the X6100 SSH by the hostname, never the IP; for the
  X6200 the IP. Whichever key strict checking accepts is the proof of which radio answered. The radios do not advertise `_ssh._tcp`; mDNS name resolution works. Never scan port 22.
- SSH as root with key auth, **`-o StrictHostKeyChecking=yes -o BatchMode=yes`** (the repo's `drive.py`/`grab.py`
  turn checking off; do not copy that). If the key is not in `known_hosts`, stop and ask. Do not read key or secret
  files on either side.
- Identity in one call: `cat /etc/openx6x00-image` (model, card level, version), `/proc/device-tree/model`, `uname -a`,
  `uptime`, `md5sum /usr/sbin/x6100_gui`. Compare that MD5 with the build tree's
  `../Aether<MODEL>Buildroot/build/target/usr/sbin/x6100_gui` (or the bench tree under `~/OpenX6X00-bench-br/`):
  that is the proof the change under test is what runs.
- **Fresh card: the First start guide** ("First start 1/6") covers the main screen. Every way out (Skip, Next to
  the end, ESC twice, GEN, another app) saves `first_start_done`, its steps save language/station: do not touch it
  without the owner's OK (and wake the screen saver with a key that is swallowed: check a shot first). Main-screen
  and Settings checks are blocked until then. With the OK: GEN leaves it and saves only `first_start_done 1`
  (verified 2026-11-28); Next/Skip would walk the steps (language, station).
- Clock (FT8, WSPR, JS8): busybox `date` has no `%N`. Use a persistent `python -u` echo loop over one SSH session,
  12 round trips, take the lowest-RTT offset against this NTP-synced PC (2026-11-27: -0.001 s, RTT 3 ms).

## 2. Safety rules (on the antenna: receive-only)
- **Never key on the antenna**: no PTT, TUNE, ATU, tuner, SWR scan, CQ, auto-call, replies, MSG/voice/CW messages,
  beacons, WSPR TX. Transmit checks wait for a measured dummy load (sections 1b, 2b).
- Before opening any app that can transmit, prove RX-only from the code and the live state:
  - FT8/FT4/FT2: saved `ft8_auto` = 0 (`sqlite3 -readonly /mnt/params.db "select name,val from params where name
    in (...)"`, named keys only), TX CQ is forced off at each open (`ft8_window.c` `construct_cb`), and with Auto off
    a QSO starts only from a row tap or CQ. `ft8_protocol`: 0 FT4, 1 FT8, 2 FT2: the 2026-10-27 slip was an FT2
    burst from an app left on FT2. The Modi grid has separate FT8/FT4/FT2 tiles.
  - Confirm after opening with the Panel feed's `ft8 {...}`: `open 1, cq 0, auto 0, sending 0` (`tx` there is
    only the TX Call switch).
- Nobody else may key it: the Panel's `ctl` says who holds control (`local` is right); `netstat -tn` shows no TCI
  (50001) or Panel (50002) client; Pat idle in `http` mode with no ARDOP/Mercury; no btcat/rigctl client.
- **Keys through the guard only** (`bench-tools/safe_drive.py`): it refuses PTT, ATU, MSG, KEY, POWER, every long or
  held press (long-press actions are user-assignable, e.g. TUNE or frequency entry) and F1..F5 unless `--allow-f`.
  Give `--allow-f` only for one step, right after a screenshot showed that page's F-key labels. Examples of what an
  F-key can be: the APP grid's F3 is **SWR-scan, which transmits**; FT8's page 1 has TX CQ and TX Call.
- No reboot, poweroff, flashing, PMIC writes or `x6100-update` without asking (a `reboot` on the X6200 is a full PMIC
  power cycle and once left it dark for hours). A GUI restart is allowed but avoid it in receive-only runs.
- Volume 0 at night (it is in the house); it stays 0 after a GUI restart. Read `vol` from params to check.
- Persistent settings (language, theme, Open where tuned, band memories) only with the owner's OK, and put them back.
  Opening an app also saves the app/frequency as last used: say so in the report and restore when asked.
- No GitHub writes, no commits; notes stay local.

## 2b. Transmit checks: dummy load only
Only after 1b measured a dummy load in this session (re-check after any operator change), and only for checks in
the pending list that need TX (#90 H-22 tone, #192 sidetone, #53 power/timing, #109 dits, #377 tuner switching).
- Power: start at the lowest setting (0.5-1 W), raise only as the check needs, never above the radio's rating
  (X6200: 8 W external supply, 5 W battery). Read the setting back from the Panel `state.pwr` before keying.
- Keying is always time-limited and released by something that does not depend on this session staying up:
  - the Panel's PTT **lease** (`key PTT 1 HOLD` renewed every 1 s; the radio unkeys 3 s after the last renewal, and
    after 3 min in any case): needs a paired operate session. Pair by `pair?` (the code shows on the radio's screen:
    read it from a screenshot), `pair CODE claude-bench`, then `control take`; at the end `control release` and
    `unpair` (the session is stored: leaving it is a persistent change).
  - `x6drive.py` `down PTT` / `up PTT` holds are let go by its `finally` on exit, hangup or error, but nothing in
    the GUI ends a held PTT: use only with a `sleep` of a few seconds between, never open-ended.
  - App TX (FT8 CQ, CW/voice messages, TUNE): one transmission, then stop it, read `state.tx` back to 0.
- During every TX: the Panel's `t <W> <SWR> <ALC>` lines logged; abort (unkey) if SWR > 2 or power above the set
  level: a high SWR means the dummy is not what is on the port.
- After the block: `state.tx 0`, power back to its earlier value, CQ/Auto off, session unpaired.

## 3. Privacy: on-air data stays here
Decoded calls, messages, RX audio and the GUI log are received data: keep raw files under `bench-logs/` on this PC,
and print only aggregates (counts, SNR stats, rates, error counts, tone levels) into the conversation and the notes.
Prefer the Panel's JSON for state. Screenshots you look at go through a redaction first:
- `redact_list.py` pixelates the whole app area (FT8 list, JS8 board): layout and the amber selection survive.
- `redact_gps.py` blacks out GPS/Klok's Position and Grid rows (the owner's location).
- Button bars (`crop 0,418,800,480`) and the top/frequency bars (`crop 0,0,800,118`) are safe to view as they are.
- Layout first from a 100x60 thumbnail (unreadable), then crop what you need. Measure text by pixels, not by
  reading it (`text_fill.py`, the line-band colour measure used for JS8 #345).
Do not open apps that send the owner's position to outside services (Flights, weather, maps) without asking.

## 4. Tools (`~/OpenX6X00-bench-images/bench-tools/`)
| Tool | What it does |
|---|---|
| `safe_drive.py HOST OUTDIR [--allow-f] [--allow-key] [--allow-pages] < script` | the guard around the repo's `tools/screenshots/x6drive.py` (copied to the radio's `/tmp`): `key NAME`, `mfk N`, `main N`, `inner N`, `sleep S`, `shot NAME` (SIGUSR1 dump -> PNG in OUTDIR) |
| `panel_observe.py HOST SECONDS OUT.jsonl` | Panel WebSocket (port 50002) as an **unpaired view client**: sends only `screen 0`, `panel 1` and `ping N`; answers pings. Gets `state` (on change only), `ft8`, `ft8r` (decodes; `x` starts with the slot's `HH:MM:SS`), `js8`, `js8r`, `wefax` (open, auto, fax, rows, gen, saves, freq, tx), `cw`, `m` (S-meter dB, 10/s), `t` (TX meters), `spots`. View cannot `set`, key or work apps (`allowed()` in `remote_server.c`) |
| `summarize.py OUT.jsonl [T0] [--slots]` | aggregates: radio state, FT8 flags, decode counts, SNR histogram, per-slot table (decodes arrive 13.8-15.4 s into their own slot) |
| `radio_sampler.sh HOST SECONDS OUT` | every 30 s: load, GUI CPU ticks, log lines, counts of `FT8 wf is full`, `GUI queue stayed full`, LDPC/CRC |
| `rx_audio_capture.py HOST SECONDS OUT.raw` | the radio's RX audio as the GUI's apps get it (`parec` on `alsa_input.platform-sound.stereo-fallback`, a third reader, PulseAudio `--system`, `PULSE_SERVER=/var/run/pulse/native`), 12 kHz mono s16le to local disk; real time, no loss over 8 min |
| `ft8_ref_compare.py AUDIO.raw T0 PANEL.jsonl DECODE_FT8` | per UTC slot: GUI rows vs ft8_lib's `decode_ft8` on the same audio (build it from `build-host/deps/src/ft8_lib` in the scratchpad: `make decode_ft8`); counts only. Its "snr" is a score, not an SNR |
| `tone_levels.py AUDIO.raw TONES REFS` | Goertzel level of tones over reference tones (time-station markers 1000/1250 Hz, SITOR-B 915/1085 Hz at dial 517.0) |
| `navtex_run.c` | the GUI's SITOR-B decoder over a recording: `cc -O2 -I $REPO/src/navtex -o navtex_run navtex_run.c $REPO/src/navtex/sitorb.c -lm`, `./navtex_run AUDIO.raw > out.txt` (resamples 12 kHz to the decoder's 11025). Same decode as the radio's screen. NAVTEX text is a public broadcast: the owner allows reading it |
| `wsjtx_compare.py AUDIO.raw T0 PANEL.jsonl WORKDIR` | calibrated FT8: GUI rows vs WSJT-X's `jt9 -8 -d 3` on the same audio. Per slot counts; **sparse** slots (GUI/WSJT-X ratio under half the run's median ratio, WSJT-X >= 10) listed apart and kept out of the SNR stats; matched-message GUI-WSJT-X SNR by level (5 dB), by audio frequency (300 Hz, raw and after the level fit), level x frequency, linear fit, frequency error. `WORKDIR/matched.csv` (no messages). Exits if no GUI row falls in the audio's window (wrong T0). Needs the image `bench-wsjtx` (`FROM debian:bookworm-slim` + `apt-get install wsjtx`; no sudo, no USB audio); about 1.5 s a slot |
| `ft8_guard.py HOST PANEL.jsonl SECONDS OUTDIR` | watchdog for unattended FT8: follows the Panel capture; on state tx/tune, ft8 cq/auto/sending, app not FT8, dial moved, FT8 closed, or the capture silent 20 s: APP, APP through the guard (closes FT8) and stops |
| `ft8_scout.py HOST SLOTS OUTDIR DIAL...` | density gate before a long FT8 run: cfg `tune` USB-D, SLOTS whole slots of RX audio, WSJT-X decodes per slot and median; opens no app (tuning writes the band memory: snapshot and restore it) |
| `cfg_tune.py HOST HZ MODE` | one cfg-socket tune (JSON through stdin, no quoting trouble); used to put dial and band memories back |
| `thread_cpu.sh SECONDS` | on the radio (`scp` to `/tmp`): x6100_gui CPU per thread (main, DSP, `wf_3d`, ...) without a Panel client; compare builds/settings in 20 s windows |
| `tone_find.py HOST DIAL MODE [S]` | tune, S s of audio, the strongest steady tones (1.2 Hz bins): measure a carrier's real frequency (RWM 14.996: dial 14.995 USB) before a CW alignment check |
| `cfg_cmd.py HOST JSON` | one cfg-socket command, reply printed (`disp_get`: display/waterfall settings incl. `wf_3d*`; `radio_get`); refuses `pos_get` |
| `rig4532_poll.py HOST [N] [S]` | read-only poll of the GUI's rigctld for Pat (127.0.0.1:4532, `winlink.c`): `f` N times, `t`, `\chk_vfo`. Not the CI-V path of `cat.cpp` |
| `catbridge.py` (radio `/tmp`) + `cat_poll.py HOST PTY OUTDIR STEP HZ:MODE:HAMLIBMODE...` + `cat_analyze.py DIR` | CI-V CAT (`cat.cpp`) without a cable: see 6g. The bridge passes reads only (echo+NAK for every write, PTT and tuner included); `cat_poll` runs one Hamlib `rigctl -m 3087` (probe, then f/m/v each second) while tuning through the cfg socket, with a `radio_get` tx guard; `cat_analyze` gives per-field counts, mismatches, lag and the frames per phase |
| `clock_offset.py HOST` | radio clock minus this NTP PC, lowest of 12 round trips over one SSH session |
| `knob_timing.py KNOB N INTERVAL_MS REPEATS` | on the radio: the GUI's main (LVGL) thread in 50 ms windows: CPU per detent and busy time after the last detent. `grid_sel.py` reads the APP grid's selected tile from a shot (accuracy, coasting) |
| `dual_capture.py`, `crackle_run.sh NAME [HZ MODE]`, `crackle.py` | #368-type audio checks: RX input + SoC output monitor at 44.1 kHz, clicks as high-passed (9-20 kHz) outliers, dropouts, 32 ms block lock. Run numpy tools with `uv run -q --with numpy python3 ...` |
| `rtty_scan.py HOST DIAL...` | finds RTTY (170/450 Hz pairs) and its level: DWD 7646 (dial 7644.5) is a steady weak one here, 10100.8 medium, 4583 strong |
| `activity.py SECONDS LABEL` | on the radio: IRQ rates and GUI thread CPU, to compare radio states |
| `text_fill.py SHOT.png [box]` | how much text an app area holds, by glyph pixels |
| `redact_list.py`, `redact_gps.py` | screenshot redaction (section 3) |
The cfg socket `/tmp/x6100_cfg.sock` (one JSON command per connection): `disp_get` (display settings and the
hideable apps) and `radio_get` read; `tune {"hz":..,"mode":"USB"}` sets frequency/mode only (refused while
transmitting): the way to put the dial on a far frequency (7878.5, 518 kHz) without hundreds of knob detents.
Saved settings: `sqlite3 -readonly /mnt/params.db "select name,val from params where name in ('a','b')"`, named keys
only (never `select *`: it holds keys and passwords).

## 5. Driving the GUI
- **Screensaver**: on after a few minutes idle; the dump then shows the rain (count green-dominant pixels to detect
  it). It swallows the first key. Wake with a key that is harmless if it is not swallowed: **APP** on the main screen
  and in JS8; **F1** (next page) in FT8, WeFax and NavTex. Then read the page/bar before anything else.
- APP grid: the MFK moves, an MFK press opens ("MFK: kiezen - drukken: openen"); APP or ESC closes. The grid and
  each submenu start on the tile chosen last. Main grid: Modi, Cluster, Veldwerk, Banden / Propagatie, Kanalen,
  Scanner, **SWR-scan (transmits)** / Recorder, CW-trainer, CW-toetsenbord, Mail / GPS-Klok, Schermopname, Walkie,
  Birdie-kal. / ... Modi: RTTY, JTTY, PSK31, PSK63, FT8 / FT4, FT2, WSPR, Olivia, JS8 / SSTV, WeFax, NavTex, RADE.
- **APP pressed inside an app closes that app** (FT8, 2026-11-28 build: the APP grid then opens; a second APP closes
  it, and the GEN bar may come back on another page: GEN cycles it), and an app puts the radio back (frequency, mode) as it was when it
  opened. With Settings > Apps > Open where tuned on (`app_open_here`), an app without a list opens on the dial, an
  app with a list on its channel of the dial's amateur band (outside the bands: its memory).
- After every move: screenshot (or Panel `state.app`) to confirm before the next press.
- The UI language may not be English (this bench: Dutch). Read labels as such.
- **APP on the main screen steps the APP bar page** while that group is shown (X6200 bench-final `01ed8019`,
  verified 2026-12-05). From VOL, APP opens the grid on APP 1:6. With APP 1:6 shown, APP opens the grid *and* steps
  to APP 2:6. The APP that closes the grid does not step. One GEN brought back VOL 1:2. Note the bar page found and
  put it back.
- Driving keys makes the Panel's `ctl` **local** (`front_keys.c` calls `ctl_local_input()`). Only a browser or TCI
  claim, or a GUI restart, ends it. A baseline `ctl none 0` ends as `ctl local 0`: expected, record it.

### Apps: what each F-key does, and what to never press (X6200, 2026-11-27 build)
| App | Safe | Never on the antenna | Notes |
|---|---|---|---|
| FT8 (5 pages, F1 = next page on each) | F1; page 5 F5 Clear list | p1 F2 **TX CQ**, p1 F3 TX Call, p2 F2 Auto, p4 F5 **Ext. tuner (TX)**, any row tap / MFK press on a row (reply) | Auto saved off; TX CQ off at each open; `ft8_protocol` 1 = FT8 |
| JS8 | nothing: wake with APP, close with APP | every F-key, MFK press (Reply) | opening forces AUTO/HB/HB-ACK/auto-CQ off; answers are only offered; caps power at 7 W if higher |
| WeFax (FAX 1:4) | F1, p1 F5 Sluiten (close) | p1 F2 Auto-plan (saved param), Save | opens in Auto: a finished fax is saved to `/mnt/wefax` - close before a fax ends; closing saves nothing; TX has no caller; decoder centre 1500 Hz: DDK3 7880 kHz = dial 7878.5 USB |
| NavTex (1:2) | F1, F2 Freq. (list; MFK press tunes the row), F4 Leegmaken | p2 F2 Save (writes a file) | receive only (NAVTEX, DSC) |
| Settings | F1 (pages), section F-keys, MFK turn | MFK press on anything but the control you mean (saved changes); TX-kal. section | check the focused control on a shot before each press |
| Main screen GEN | GEN cycles VOL 1:2, VOL 2:2, MFK 1:4..; MFK 1 F4 Spectrum zoom (binds the MFK, not saved), MFK 2 F2 AGC (4 states, a 4th press is back) | VOL 2 F5 ATU, MFK 2 F5 VOX | zoom and AGC are saved per band/mode: put them back |
| RTTY | F1 (pages) | page 2 F2 Zenden, F3 Stop TX; macros | closing restores the dial |
| GPS / Klok | F1 Station (not saved), F2 Listen (tunes, restored on close) | F3 Auto-sync (saved param, may step the clock) | Position/Grid rows: redact |
| APP grid | MFK turn/press on a checked tile | SWR-scan tile / its F-key | |
| Mail (X6200 bench-final, verified 2026-12-05) | MAIL 1:3 F4 Verbinden (gateway list: Pat `/api/rmslist`, may download it), F5 Sluiten; VERBINDEN 1:2 F5 Terug | VERBINDEN 1:2 **F3 Naar freq./Verbinden (tunes, then calls: TX)**, F4 Verbinding, MFK press on a row; MAIL 2:3 Winlink on/off, Modem (restarts Pat), Password; MAIL 3:3 Listen | grid tile 11 (11 MFK detents from Modi); row 0 is highlighted by itself (no action); Terug/Sluiten without Naar freq. leave the dial alone |
| Main screen KEY pages (X6100 code, 0.3.13) | KEY taps (`--allow-key`): page_key_1 -> page_key_2 -> page_cw_1 (F5 Log QSO) -> page_cw_2 | KEY hold (user-assignable) | knob buttons only, no TX |
| Quick Log box (main screen) | the keyboard's close key (cancel); MFK turns move the key highlight | ✓ and Enter: log the QSO (Wavelog may upload) | empty text logs nothing; check the highlighted key on a crop before every press |

## 6. Pitfalls met (and fixed in the tools)
- The Panel server drops a client silent for 30 s (`IDLE_MS`): send `ping N` every 5 s and answer op 9 with op 10.
- Write the capture line-buffered, or a long run shows 0 bytes until it ends.
- `pkill -f PATTERN` / `ps | grep PATTERN | kill` from a shell whose own command line contains PATTERN kills that
  shell (exit 144). Kill by the PID you saved when starting. A collector started in a `( ... &)` subshell survives
  its parent's failure: list them before starting another, or two write the same file.
- Background runs: start with `run_in_background`, wait for the notification; do not poll with sleep. A foreground
  command over 120 s is moved to the background anyway.
- FT8 decodes arrive 13.8-15.4 s into their own slot: bucket by `(t - 10) // 15`, or better by the row's slot time.
- The GUI log `/tmp/x6100_log.txt` is block-buffered: counts lag; use the Panel feed for timing.
- The radio's busybox has no `pgrep` and no `timeout` (end a capture with `| head -c BYTES`); its Python has no `zlib`.
- On the X6200 the RX audio reaches the speaker from the base, not through the SoC (its output monitor is silent):
  a speaker-only sound can't be recorded here; the Recorder and our captures see the base's line audio.
- `params.db` runs in WAL mode: back it up with `sqlite3 /mnt/params.db ".backup FILE"`, never `cp`.
- Any `pat` command run by hand on the radio, even `pat version`, creates empty XDG dirs under `/root`
  (`.config/pat`, `.local/share/pat`, `.local/state/pat`). Check a Pat binary by its hash only, or `rmdir` them
  (2026-12-05).
- The Winlink supervisor empties `/run/winlink/pat-own.log` at each Pat start. `/run/winlink/pat.log` is appended
  (tmpfs). Read a test Pat's log counts before you restore the original.
- A version comparison: the signed release bundle (`gh release download vX -p '*x6200*update*'`), settings
  snapshot, `x6100-update install`, measure, `x6100-update rollback`, check the GUI's MD5. Older versions' cfg
  socket may lack `tune`.
- `/dev/fb0` is not what the GUI shows (DRM): it never changes. Use SIGUSR1 shots or main-thread CPU.
- A Panel client (even our unpaired view observer, spectrum ~10 frames/s) costs the GUI 25-35 % of a core, half on
  the GUI thread (2026-11-28: 33-46 ticks/s without, 70 with). Say so in any CPU or #228 result.
- Whole-process CPU is noisy (DSP, waterfall threads): measure `/proc/PID/task/PID` (the main thread) only.
- Settings (APP grid page 2 F2): the MFK moves focus between controls (a value changes only after a press);
  a dropdown opens on a press, the knob moves its highlight, the next press applies. Settings reopens on the
  section and control used last. Language: Scherm > INTERFACE > Taal (English, then codes sorted).

## 6a+. Baseband (MCU) firmware on the X6200 (flash and TX verified 2026-12-20: X6200, OpenX6X00 0.3.15, base gdyuldin 1.2.4)
- Third-party base firmware (gdyuldin x6200_bb_fw) installs as an `.xgf` copied into `/usr/firmware`, then
  SYSTEM > FIRMWARE UPGRADE selects it; the original Xiegu file stays there as the way back. Hash the release file
  against GitHub's asset digest first.
- Owner's go is required, and before it: record the running base version, keep the original `.xgf` (hash it), and have
  the IAP recovery ready (dev-port USB console, Enter within ~2 s of power-on, bootmenu "2. Start IAP").
  Calibration lives in the base EEPROM, not on the SD card: a Linux-side backup does not cover it.
- 2026-12-20: x6200.local answered with host keys that match no pinned entry: stopped before any command.
- On an OpenX6X00 card the writer is `x6x00-base-flash` (tools/base_update, files in `/mnt/base_update`), not
  `/usr/firmware` (that is Xiegu's eMMC system). `--check FILE` and `--identify FILE` are read-only. It refuses any
  unknown file over 512 KiB: gdyuldin v1.2.4 (679344 bytes) is refused (verified 2026-12-20, X6200 0.3.15, base 1.0.8).
- A fresh card gets new SSH host keys: pin them in a session file after the owner confirms, not in `~/.ssh/known_hosts`.
- Own base builds (verified 2026-12-21): `cmake --preset Release && cmake --build build/Release` (arm-none-eabi-gcc
  16.2), then X6200-Baseband `tools/make_xgf.py --key-file KEY --check-against <Georgy's release .xgf> BIN OUT.xgf`
  (Xiegu's public key: OpenG7250 prepare_firmware.py; keep it out of repos and logs), copy to `/tmp/base_update` and
  `/mnt/base_update`, `base_flash --check FILE --unknown-ok`, then detached
  `setsid /tmp/base_update/run_on_radio.sh /tmp/base_update FILE --unknown-ok` and follow `flash.log` to `END 0`.
  Every write so far: 39 s, base back in 4 s, PA bias kept.
- Per-mode output (verified 2026-12-21, X6200, x6200_bb_fw 1.2.4 + fixes): `rp_carrier.py CAPTURE.npy [--fc HZ]`
  gives the key-down level of any mode (SSB tone, CW, AM, FM) from an `RP_DEC=16` capture; 40 m folds to about
  712395 Hz. CW key-down via `--cw TTTTTTTT --wpm 5` (600-720 ms dahs). On this firmware AM's carrier is 1/4 of the
  power setting (the setting is PEP): -6.0 dB against CW/FM is correct, not a fault.
- VERIFIED 2026-12-20: v1.2.4 written with a writer whose unknown-file limit is per model (X6200 896 KiB, branch
  `ai/base-flash-large-xgf` of OpenX6X00, not merged): 39 s, base answers "1.2.4", calibration (PA bias) kept.
- CESSB in gdyuldin's base is ON by default (+2.0 dB). OpenX6X00's X6200 backend cannot switch it (HW_CESSB returns
  false). It is switched through the base's extended I2C page (RAM only, back to on at power-off), bus 0, address 0x72:
  read-only check `i2ctransfer -y 0 w2@0x72 0x40 0x08 r12` (layout 1, 24000 Hz, 64 samples a frame); open the page
  with the magic `w10@0x72 0x40 0x00` + "R2RFE_FW"; then write words 0..7 (32 bytes at 0x4100; the block has 64
  words but only 0..7 have handlers) with 0xffffffff ("not sent") in every word but word 1 (CESSB: byte0 bit0 on,
  byte1 level in 0.1 dB). On 1.2.4 a partial write leaves zeros in the other words and the base applies them (TX
  filter, CW peak off, audio routes off): fix in Guru-RF/X6200-Baseband#2. Verified:
  off lowers a two-tone's power by 2.2 dB, on restores it exactly.

### Dummy-load TX with the Red Pitaya (verified 2026-12-20, wiring A of X6200-Baseband docs/redpitaya-bench-plan.md)
- Tools in `bench-tools/`: `panel_tx.py` (pairing, state, unpair; carrier TX with the Panel PTT lease),
  `tci_tx.py` (TCI audio TX: two-tone, speech-like, silence, bursts; CW text through `cw_macros` in CW mode),
  `rp_capture.py` (Red Pitaya deep memory, `RP_DEC` env for decimation), `rp_analyze.py` (two-tone IMD, opposite
  sideband, carrier), `rp_env.py` (in-channel/adjacent power, PAPR), `rp_zspan.py` (power against time from key
  command), `rp_cw.py` (dit length, rise/fall, skirts), `tx_series.sh`, `tx_band.sh`, `tx_table.sh`.
  Limits in the tools: 3 W, 10 s, abort on SWR > 2 or power over 1.5x setting + 0.3 W, unkey in a finally.
- Pairing: wake the screen first (any key; APP opens the Apps menu if the screen was already on: close it with APP),
  then `ask`, screenshot at once, `pair CODE`. The token file is 0600 and never printed; delete it after `unpair`
  (the radio then answers "unknown session"). `set mode` sent in the same breath as `control take` can be lost:
  wait for `ctl browser ... 1` first.
- TCI TX audio: auth with the paired token (`auth:TOKEN;`), `audio_samplerate:24000;`, `trx:0,true,tci;`, then one
  float32 mono frame per TX_CHRONO. The greeting already holds `trx:0,false;`: watch only replies after the key.
  RF appears about 340 ms after the key command.
- Red Pitaya: 8388608 samples at /1 = 67 ms (two-tones); /16 = 1.07 s (speech, zero span; 14.1 MHz folds to
  1.5248 MHz with its sidebands mirrored, level -19.5 dB from the averaging). RP clock is about +14.8 ppm against the
  radio (dial 14.100000 reads 14.100209). Unwindowed FFTs of a 67 ms record leak to -35 dBc: window (Tukey/BH).
- Check the coupler's direction first (IN to the radio, OUT to the load). On 2026-12-20 it was swapped: -32 dBm at
  IN1 for 1 W and a 4 dB/octave slope. Corrected: +4.0 dBm at 1 W on 20 m (+6.7 on 160 m, -1.3 on 10 m), so 3 W
  clips the Red Pitaya's LV input. Run 1 W (0.5 W on 160-40 m) or add 10 dB, and check every capture's raw peak
  (< 8100).
- Panel sets: wait for `ctl browser ... 1` after `control take`; set the frequency before the mode (a band change
  applies the band's mode); wait for the state before keying (tci_tx.py does all three).
- FFT-based zero span wraps the end of the record onto its start: check key-down edges in the time domain. The first
  ms of a deep-memory capture can hold old buffer content.

## 6b. Tuner / match state (record it for every check)
The X6200's ATU on/off is the saved global param `atu` (Panel `state.atu`): the ATU key toggles it (short, a saved
change) or runs a tune cycle (long: **transmits**). A stored match cannot be selected for receive without that saved
change, so on receive-only sessions leave the ATU as found and write "ATU bypassed (atu 0), left as found" (or what
was found) in each result. Never TUNE, never the ATU key, never the Ext. tuner buttons (FT8 page 4 F5).

## 6c. Reference values (X6200, antenna, 2026-11-27)
40 m FT8 Friday 14:00 UTC: 22 decodes a slot (2..30), SNR -24..+22 median -2 (#378 build), S-meter median -84 dB
(p5 -105, p95 -79), decoder DT +0.13..+0.17 s with NTP within 1 ms, GUI 17-30 % of a core, load 1.3-1.8. 40 m JS8
7.078: ~10 messages in 6 min. DWD 7880 kHz WeFax (dial 7878.5): clean chart at 14:45. NAVTEX 518 kHz (dial 517.0):
Oostende T on schedule 15:10:06-15:17:06, SITOR-B tones +8..+17 dB over noise, 11 messages complete; noise outside
its slots (T: every 4 h from 03:10 UTC).
EBC 4998/15006: only Mon-Fri 10:00-10:25 and 10:30-10:55 UTC. 4998 USB carries the 5 MHz stations' second ticks.
40 m FT8 Saturday 00:20-00:50 UTC: thin (WSJT-X median 6 even / 11 odd a slot), S-meter median -105 dB (p5 -109,
p95 -100); too thin for #228 (no sparse slot), fine for SNR deltas. 01:12-01:15 UTC scout: 40 m median 7.5, 80 m 12.5.
Busy-band windows: 40 m 13-16 UTC (Friday 14:21: ~38 WSJT-X decodes a slot). 20 m day: not measured yet.
Dummy-load floor (X6200, 14.100 LSB, 2026-12-20, OpenX6X00 0.3.15, base 1.2.4): S-meter median -93.8 dB (p5 -94.8, p95 -92.8).

## 6d. Leave it as found
At the end: back to the app, band, frequency and mode found at the start (cfg `tune` then the app: with Open where
tuned on it opens there), read the saved params back (named keys) and compare with the start, `state.tx 0`, control
`local`. Opening apps changes `/mnt/app_freqs` (last used): say so in the report.

## 6e. Unattended FT8 vs WSJT-X run (#378 SNR, #228 sparse slots), verified 2026-11-28
0. **Density gate first**: `ft8_scout.py HOST 4 DIR 7074000 3573000` (and 14074000 by day). Start the 30 min run
   only if a band shows a median >= 20 WSJT-X decodes a slot; a thin band gives SNR deltas but cannot test #228
   (missed slots show with decode load). Otherwise restore and report the densities and the next window.
   Before tuning, copy `band_params` and `mode_params` (`select bands_id,name,val from band_params order by 1,2`)
   locally; after, put each touched band back by tuning to its old freq/mode with `cfg_tune.py` and diff.
1. Identity (section 1), `clock_offset.py HOST`, baseline: Panel state line (`panel_observe.py HOST 8 base.jsonl`),
   named params (`ft8_auto atu vol app_open_here js8_auto language`), a shot of the bar. Record `atu` as found.
2. Open FT8 from the grid with a shot after each move (APP; `grid_sel.py` on Modi; MFK; Modi is 5 wide: RTTY..FT8
   is 4 detents from RTTY; check the FT8 tile on a crop; MFK). Panel: `ft8 open 1, proto 1, cq 0, auto 0, sending 0`.
3. Start together in one background command, PIDs saved: `panel_observe.py HOST 1850 run.jsonl`, after 3 s
   `ft8_guard.py HOST run.jsonl 1840 SHOTDIR`, `rx_audio_capture.py HOST 1830 run.raw` (prints `first_sample_utc`
   = T0), `radio_sampler.sh HOST 1830 run.sampler`. Check once after ~3 min (row count, guard file empty).
4. `wsjtx_compare.py run.raw T0 run.jsonl WORKDIR > run.wsjtx.txt` (~3 min for 121 slots). Report the sparse
   slots and the band-thin count first: a 0-sparse result on a thin band does not clear #228.
5. Close FT8 (shot first: if the screen saver is on, the first APP only wakes), APP again to close the grid, GEN to
   the bar page found, Panel state diffed against the baseline line, params read back, `/tmp/x6drive.py` and
   `/tmp/shots` removed on the radio, `ps` shows no `parec`.

**X6200 release bench, verified 2026-12-04 (GUI `01ed8019`)**: FT8 opens on its own last channel (`/mnt/app_freqs`),
not the dial's band, even with Open where tuned: step with BAND UP (FT8 channels per band) and read `radio_get`.
Changing band in an app rewrites both bands' memories: tune the old values back with `cfg_tune.py` (old band first,
start dial last) and diff. First start is due only without a callsign (`first_start_due()`): check the `callsign`
row's length, not `first_start_done`. Themes: cfg `disp_set {"text":"theme","theme":NAME}`. Walkie in and out
without keys: cfg `disp_set walkie 1/0` (from a non-digital mode: it forces USB/LSB). A slot with 0 GUI rows right
after `rx_audio_capture` attached (16:02:30): start the capture a slot before the counted window.

### 6e+. Overnight runner (multi-hour FT8 RX, X6200, prepared 2026-12-01; live run PENDING)
`~/.hermes/cache/scratch/openx-ft8-80m-overnight/run-80m.sh` wraps 6e for hours: `--preflight` (read-only),
`--live --accept-txcall-armed-idle`, `--status`, `--stop`, `--dry-run`, `--self-test` (fake radio), `--archive-check`.
Its `PLAN.md` has the semantics. What is verified so far:
- **Verified on the X6200 (read-only, 2026-12-01 ~00:45 UTC, GUI `15fbfd06`)**: the runner's preflight and its
  sampler shell loop (one SSH session, `sh -s` from stdin, a line every N s: GUI pid/ticks, established connections by
  local port, rfcomm, modem/parec pids, log counts, exe hash). Found FT8 already open on 3.573 USB-D, `atu 1`.
- **Verified off-radio**: the analysis reproduces the depth study on both archived captures (same 4 sparse slots on
  `ft8-ref`, the 00:20:30 2.0 s step on `ft8w30`, the matched-SNR figures). Slot cutting by the capture's arrival
  envelope (min of arrival - bytes/24000 per 60 s) catches lost samples and drift before the DT alignment.
- Pitfalls: FT8 `tx` in the Panel feed is TX Call and is **created on** (`ft8_window.c` "TX Call as it was left"); it
  only sends a queued message, so the RX-only predicate is `cq auto sending qso hound rep 0` + `next` empty (never
  log `next`: it holds calls). Panel `state`/`ft8` lines come on change only: a watchdog must judge staleness from
  the `m` lines/pongs, not from them. No Panel option drops the spectrum frames (the observer's GUI cost stays).
- Pending on hardware: the 9 h capture itself, the guard's APP close, the open path's Modi-menu tile check (5 wide,
  from this guide, not yet measured on a shot).

## 6f. Candidate test builds (verified 2026-11-28, X6100)
- Start from what the radio runs: match its GUI SHA-256 to a build tree (`~/OpenX6X00-bench-br/Aether<MODEL>Buildroot`),
  and that tree's package site (`x6100_gui.mk` `_SITE`) to its source worktree; check no source file is newer than
  the binary.
- Scratch: `git -C OpenX6X00 worktree add --detach ../OpenX6X00-scratch-<what> <base>` (no branch), lvgl inited
  offline (memory `worktree-host-build`). Import the bench diff + untracked sources (no ELF/build dirs); `git add -A`
  in the scratch (its own index) before each `git apply --3way` (it needs the index to match). Candidates: an
  uncommitted worktree `git diff --binary [HEAD]`, a PR `git diff BASE HEAD_OID` with the head checked against
  `gh pr view N --json headRefOid`. Never commit, never touch the candidates. `rerere` may record a conflict in
  the shared `.git` (say so).
- Build tree: `cp -a --reflink=always` of the bench buildroot tree (btrfs, 13 s, no space), mounted in the
  container **at the original's path** (`-v COPY:/brs/Aether<MODEL>Buildroot` after `-v ~/OpenX6X00-bench-br:/brs`):
  buildroot's absolute paths stay valid and the original stays the radio's reference. With `UPDATE_KEY=/nonexistent`
  the bundle is unsigned. A GUI-only change rebuilt in ~1 min here.
- Check: GUI objects compiled from the scratch (`Building ... closeup_view.c.o` etc.), the binary's new strings,
  bundle manifest vs the running bench bundle (what really changes), host build + the candidates' tests on the
  merged tree. Write `MANIFEST.md` with hashes and the install/rollback plan; install only on the owner's go.
- **Reproduce first, then the PR alone** (X6200, verified 2026-12-05, PR #420): in one reflink copy, first build the
  radio's exact source tree. It must give the radio's GUI hash: bench-final `8a1b792b` gave `01ed8019`, in 55 s.
  - Then build the candidate tree (that tree + only the PR's production files) next, in the same copy.
  - Hash the package's `.o` files before and after: only the PR's objects may change. make may recompile others by
    timestamp; their bytes stay the same.
  - Prove equivalence with the prospective merge: the PR object's depfile inputs (paths relative to `src/`) must have
    the same blobs in the merge tree. Write merge trees into a private bare repo that has alternates, not into the
    shared `.git`.
  - Scripts: `~/.hermes/cache/scratch/pr420-x6200-build.jnl2jq/bin/build_job.sh` and `obj_inputs.py`.
  - Read the shared trees' git state with `GIT_OPTIONAL_LOCKS=0`: a plain `git status` there takes an `index.lock`.
  - Host tests on a `git archive` snapshot need lvgl extracted into it. `msg_box.h` includes `lvgl/lvgl.h` through
    `-I $(TOP)`, so `LVGL=` alone fails.

### Installing a test bundle (verified 2026-11-28, X6100)
Owner's go first. `sqlite3 /mnt/params.db ".backup /mnt/params.db.pre-<what>"`; `x6100-update status` (nothing
pending); GUI sha256; `scp` the bundle to `/mnt/update/`, check its hash there; `touch /mnt/update/allow-unsigned`;
`x6100-update install FILE` (~80 s, GUI restarts, not a reboot); GUI sha256 = the manifest's; status pending ->
`confirmed` by the GUI about a minute later. Then remove `allow-unsigned` and the bundle copy (rollback uses
`/var/lib/x6100-update/prev`). Rollback: `x6100-update rollback`, check the old hashes.
`--allow-pages`: DFN/DFL/VM taps (they only step button pages, `screen_main.c` `page_key`); holds and MSG stay refused.
Waterfall levels from pixels: palette Grey (`disp_set wf_palette 3`) makes grey = palette index; the scale is the
band's `grid_min..grid_max` (default -121..-73 dB, 0.188 dB a step); remove a known overlay blend arithmetically
(R=G=B after is the check); count the pixels clipped at 0 and give medians with the means. Put the palette back.
Label/estimator checks on voice: alternate the dial between two settings 100 Hz apart, >= 8 readings each, and
compare medians (the station pauses: readings go missing). Verified #388 that way (2026-11-28).
**X6200 test bundle, verified 2026-11-30** (test GUI `6618ce62`, `x6200-test-381-387-388/SMOKE-RESULT.md`): same flow;
run the install from a radio-side script with `trap` removing `allow-unsigned` and the bundle (survives an SSH drop);
install 72 s, GUI confirmed ~70 s later, rollback 25 s (`ok back to ...`), `/proc/PID/exe` hash both ways. The KEY
pages and F5 Log QSO are the same on the X6200. **On the main screen an MFK turn changes the MFK's control (Zoom
here, saved per band)**: do not use a knob turn as a focus check; GEN is the recovery check. #388 on the X6200:
no `wf_closeup` in `disp_get` or `/api/display` (HW_CAP_PSD); the 3D floor default is 12 (not stored). CPU 20 s windows
swing 10-20 points with band activity on 40 m evening: interleave builds for a real figure.

### 6f+. Live swap of a supervised binary (Pat, X6200 bench-final `01ed8019`, verified 2026-12-05)
Owner's go for the swap and the service restart; no update tool, no disk write to `/usr`. Scripts:
`bench-logs/gh439-live-20261205.vvt5wE/tools/` (`wd.sh` + `wd-*.conf`, `guard.py`, `swap_in.sh`, `state.py`,
`sanitize.py`).
1. Provenance: the image's Pat is buildroot's strip of `tools/pat/build.sh`'s output. The bench tree's
   `target/usr/bin/pat` equals the live hash. A build.sh candidate is unstripped, and bigger.
2. Copy the candidate to `/tmp/<test>/` (tmpfs) and check its hash there. Run no Pat command by hand (section 6).
3. Before any change, arm a radio-local watchdog: `setsid sh wd.sh live SECONDS`, with a flock lock and an owner
   token. At the deadline or on `fire` it:
   - unmounts (`umount -l`) only a mount on `/usr/bin/pat` whose mountinfo root is the test file;
   - checks the original hash;
   - sends SIGINT, SIGINT, then SIGKILL to a Pat not on the original, and waits up to 90 s for the supervisor's;
   - removes only the listed test files inside the cache dir.

   Dry-run it on a `/tmp` bind mount first: deadline, second instance refused, disarm.
4. `mount --bind /tmp/<test>/pat /usr/bin/pat` (the disk file stays as it is), then hash `/usr/bin/pat`. SIGINT the
   running Pat: `x6100-winlink run` starts it again from `/usr/bin/pat` in about 6 s with the same argv (HTTP only).
   Check `/proc/PID/exe`, the argv and the guard (TX 0, no outside clients).
5. Restore through the watchdog's own path (`cp token fire`): 12 s here, with Pat back on the original hash under the
   same supervisor. Then remove `/tmp/<test>`, `/tmp/x6drive.py` and `/tmp/shots`, and diff a full state probe with
   the baseline.

The X6200 has `setsid`, `nohup`, `flock`, `mount --bind` and `umount -l`. It has no `stat`, `unshare`, `pgrep` or
`timeout`. The Mail cache is `/mnt/winlink/pat/rmslist-<CODES>.json` on vfat. Pat reads it only on an
`/api/rmslist` call, and never downloads it again by itself.
Tuning outside the bands writes the out-of-band memory (band -1 in `band_params`) and a band change may add a
`vfo` row: say so; they cannot be removed through the GUI. Host suite: 122 dirs; `wifi_restore` needs `dbus-send`
on the PC (fails here for that alone).
Signals for label/alignment checks: RWM 14.996 MHz carrier (daytime here, +29 dB, keyed); a single clean SSB
voice is hard to find on a Saturday 40 m (crowded: estimates jump).
Reference (X6100 14.100 USB, 3D on, no client): bench GUI 40.5 % of a core; with #388 49.9 % (close-up on), 46.2 %
(close-up off).

## 7. Report

For a Winlink gateway-cache test that needs ARM hardware but not the live GUI, reuse only the gateway fixture
(`tools/winlink/winlink_mail_test.py` `run_download`, not `main`). Run exact hash-verified stock and candidate
Pat binaries as separate instances in private `/tmp` tmpfs with synthetic config/data, no rig or listen, no send,
and a fresh network namespace. The X6200 may lack the `unshare` binary; Python `ctypes` can call libc
`unshare(CLONE_NEWNET)` (`0x40000000`). The namespace can have a default `tunl0` device: require it down,
only loopback up, no external route, and a distinct namespace ID before executing the fixture. Verify both live
PIDs and hashes, cache, dial, TX/tune and cleanup afterward. This validates ARM behavior without installing or
restarting the live Pat service; it does not validate the live APP > Mail flow or cache writes on the SD card's FAT
partition. See `BENCH_OBSERVATIONS_2026-12-05.md` for the #439 isolated A/B. The live flow was checked separately
on 2026-12-05, with a candidate Pat swapped in by a bind mount (6f+), a seeded 104-byte cut-short cache on `/mnt`,
and APP > Mail > Verbinden. The list showed, and Pat downloaded it again and wrote it whole: same observations file.

Separate **smoke** (works / plausible on this radio) from **calibrated** (side by side with a reference: WSJT-X,
a signal generator, a meter). Record for each check: radio, card level, GUI MD5, baseband, setup (antenna, band,
filters, AGC, NB/NR/DNF), UTC times, result, and what is blocked and why. Write it to
`BENCH_OBSERVATIONS_<date>.md`; add passes to `docs/radio_bench_tests.md` only when asked.

### 7a. Sealed on-device A/B of a supervisor + Pat pair (X6200 bench-final `01ed8019`, verified 2026-12-05)
Use this when a fix needs the radio's ARM CPU, kernel and Python, but must not touch the live service. Example: the
Winlink modem-switch guard, candidate supervisor + Pat 0013 against main's pair. Nothing is installed, mounted on the
radio's own view or restarted. Tools: `bench-logs/owg-isolated-x6200-20261205/tools/` (`SHA256SUMS` beside it).

1. Rebuild each binary to its recorded hash first. Pat: a git checkout of the tag, as `tools/pat/build.sh` makes it.
   A `git archive` tree builds another hash, since Go then has no VCS stamp (`go version -m` shows `vcs.*`).
2. Stage with `deploy.sh`; its paths are this lane's, so edit them. It makes `/tmp/owg.XXXXXXXX` (0700), with
   `stage/` (0755), and `results/` and `newroot/` (0700, empty). It copies only the files in `SHA256SUMS`, and
   checks on the radio the exact set, hashes, modes and owner (`verify_stage.py`).
3. Run `python3 -I -B T/stage/nsrun.py T gate` alone first. Then prove the three stop paths, each followed by
   `cleanup.py T` reading `CLEAN`:
   - `sleep:30:5`: the run's deadline;
   - `sleep:120:300`, stopped by `stop_outer.py` from a second session;
   - `sleep:120:301`, with the local ssh killed. The runner sees the closed channel at its next 15 s heartbeat.

   Then run `runs NAME:SUP:PAT:SCENARIO ...`, attached to one SSH session.
4. A run, as `nsrun.py` builds it. Each step was checked on the X6200, kernel 6.1.82:
   - ctypes `unshare(NEWNS|NEWPID|NEWNET|NEWIPC|NEWUTS)`. The image has cgroup/ipc/mnt/net/pid/uts namespaces, but
     no user namespaces and no `unshare` binary.
   - `/` made rprivate. No mount on this image propagates.
   - A tmpfs root with read-only `/lib` and `/usr/lib` (the X6200 control and GUI libraries masked by an empty file),
     python3 and busybox `env` only, a synthetic `/etc`, `/dev` with null/zero/full/random/urandom, and its own
     `/proc`.
   - `pivot_root`, ARM EABI syscall 218, then the old root detached.
   - 18 gates must all hold before anything runs, among them:
     - the mount table exactly as planned;
     - the radio's paths and Unix sockets absent;
     - only lo up (the new namespace also has `tunl0`, down);
     - no route;
     - the live ports refused on the namespace's loopback;
     - the radio's addresses and 1.1.1.1 ENETUNREACH;
     - no name resolution;
     - PID 1 alone.
   - The fixture runs as uid/gid 65534, with no capabilities (the bounding set emptied too) and no new privileges.
   - The runner ends the run itself on a deadline, a SIGTERM or a closed channel, which is what was tested. As a
     backstop, both of its forks have SIGKILL as their parent-death signal. A SIGKILL of the runner itself was not
     tried on the radio.
5. Fetch `results/`, and summarize on the PC: `bench_summarize.py RESULTS SHA256SUMS`, then
   `cleanup.py T remove`. Then, from a fresh session, take `live_probe.py` and a Panel view, and diff them with the
   baseline.

Time per run with `E2E_SLOW=2`: 28–29 s for the QSY and settings-file races, 18–23 s for an incoming call, 9 s for an
idle change, 12 s for a hold. The PC takes 23, 14–19, 5 and 8 s. This proves ARM execution of the exact pair. It does
not prove RF, the live GUI's APP > Mail, or the live service. Results: `BENCH_OBSERVATIONS_2026-12-05.md`.



**Mercury version runs (joint #419+#432 bundle's supervisor, Pat and both Mercury programs; X6200 bench-final `01ed8019`,
verified 2026-12-06).** Fixture `e2e_pat_layer_mercury.py` = the 7a fixture plus `mercury-aba`, `mercury-busy` and
`mercury-real`; `nsrun.py` with only the fixture path changed (tools and diffs:
`~/.hermes/artifacts/openx6x00/2026-12-11/winlink-bench/result/evidence/tools/`).
- A stand-in TNC must print x6x00-mercury's `x6x00-mercury: connected to <sock>` and `Mercury 1.9.25 (git 33efac4e)` /
  `Mercury 1.9.27 (git 2433fa0d)`: the supervisor takes `modem=ready` and `mercury_running` from those lines.
- `mercury-real` runs the bundle's real ARM `x6x00-mercury` and `x6x00-mercury-current` in the sealed root, with a quiet
  `SOCK_SEQPACKET` peer on `run/ardop.sock` (it accepts, drops what comes, sends nothing). Both reached `modem=ready`
  and said their versions; Pat (varahf, 127.0.0.1:8300) ran on each. No audio device exists in the root.
- `x6100-winlink mercury current|legacy` took about 4.0 s each way, with one Pat restart. Runs took 18.6 s (aba),
  46.5 s (busy, the stand-in's 30 s silent call included) and 19.4 s (real).
- Read the session lock from `/proc/locks` (never a `LOCK_EX` probe).
- Pitfall: to prove the ssh-killed stop path, kill the ssh client's own PID. `kill $!` after `shellfunction &` stops
  only the subshell: ssh stays attached and the run goes on to its end. Killing ssh itself: CLEAN 10 s later.

## 6g. CAT (CI-V) interoperability through a virtual serial port (X6100, verified 2026-11-28, test GUI 665968140f4d)
Needs the owner's OK for **two GUI restarts**. No cable, no TCP listener:
1. Baseline: GUI pid, `ls -l /proc/PID/fd` (CAT on `/dev/ttyS2`), `band_params`/`mode_params` dumps, named params
   only (never `select * from params`), `radio_get`.
2. `scp bench-tools/catbridge.py` to `/tmp`. Locally:
   `socat PTY,link=$S/x61cat,raw,echo=0 EXEC:"ssh -o StrictHostKeyChecking=yes -o BatchMode=yes root@x6100.local
   python3 -u /tmp/catbridge.py" &`. `/tmp/catbridge.dev` on the radio names its pty.
3. On the radio: `/etc/init.d/S95gui stop; X6100_CAT_DEV=$(cat /tmp/catbridge.dev) /etc/init.d/S95gui start`, then
   check `/proc/PID/environ` and the pts fd.
4. `RIGCTL=.../rigctl LD_LIBRARY_PATH=... cat_poll.py x6100.local $S/x61cat OUTDIR 45 14100000:USB:USB ...`. Stay
   inside one band so that only that band's memory moves, and end on the starting dial. Hamlib 4.5.4 is built in
   `~`'s cat-387 scratch (`hl-inst`), see the cat-hamlib memory.
5. Restore **before** stopping the bridge: `/etc/init.d/S95gui restart` from a clean shell (no variable), check the
   environment and `/dev/ttyS2`. Then `scp` back `/tmp/catbridge.log`, kill socat and remove `/tmp/catbridge.*`.
   Diff the tables.
Known (Hamlib 4.5.4, X6100 model 3087):
- `v` always errors: the backend has no get_vfo ("Can get VFO: N"), so the radio is never asked.
- Polling uses `25 00` / `26 00` / `1A 03`.
- `rig_open` tries `25 00` set +100 Hz and back, plus `07 01`. The gate blocks them; an unfiltered client would move
  the dial and select VFO B.
- Transceive `00`/`01` frames keep the client current with no lag.
- Pitfall: the radio's `print(recv)` adds empty lines, so skip them in any guard that parses `radio_get`.

## 6h. Wi-Fi tests (X6200 bench-final `01ed8019`; read-only facts and the PR #420 live lane, verified 2026-12-05)
- While the USB Ethernet adapter is connected **with a gateway** (the bench's DHCP), the GUI holds Wi-Fi off: NM
  `WirelessEnabled` false, status Off, "Ethernet in use".
  - Code: `wifi.cpp` `eth_refresh_cb`, `hold = connected && gw`. Only `src/wifi.cpp` writes WirelessEnabled.
  - No scan, list or association through the GUI then. Never set WirelessEnabled or rfkill around the GUI.
- A GUI Wi-Fi test that keeps wired SSH needs eth0 without a gateway for the test, and the owner's go for it. The
  verified way writes nothing to disk. Tools are in `bench-logs/pr420-x6200-live-20261205.ufO1SK/tools/`: `nmh.py`,
  `wd.sh`, `live_arm.sh`, `live_fire.sh`, `swap_in.sh`, `wstate.py`, `guard.py`, `rowscan.py`, `redact.py` and
  `wifi_drive.py`.
  1. Dry-run on an in-memory ipip tunnel, with `drysup.py` as a stand-in supervisor:
     - Create it with `nmh.py dry-add pr420dry 192.0.2.10 STATE` (AddConnection2 flag 0x2).
     - Run four paths: disarm, fire, the deadline with no SSH session, and an NM checkpoint left to time out alone. On
       the last, NM reactivates the profile and drops the checkpoint.
     - Then run `dry-del` and remove the dispatcher's rule for 192.0.2.10.
  2. `live_arm.sh 2700 300` refuses unless all of these hold: the guard; eth0 on DHCP with the gateway and the lease
     .209/24; eth0 the only device; no checkpoint; `wifi_enabled` 0. Then it:
     - arms the watchdog;
     - runs `CheckpointCreate` on eth0 (flag 0x2);
     - runs `Device.Reapply` on eth0's applied connection: IPv4 manual .209/24, no gateway, no DNS.

     The saved profile and its file stay as they are, and a reboot also undoes the change. SSH stays up, since the
     PC is on-link.
  3. From a fresh pinned SSH, run `nmh.py check eth0 manual:172.16.31.209/24`, then `cp-adjust` to cover the window.
     The GUI lifts its hold by itself: WirelessEnabled goes true.
  4. To end, switch Wi-Fi power off in the GUI and press GEN. Run `live_fire.sh`, then `live_fire.sh wait` from a
     fresh session:
     - Reapply of the saved profile (`@a{sa{sv}} {}`) brings DHCP and the gateway back in about 4 s.
     - Then the watchdog unbinds and restarts the GUI, as in 6f+.
     - Then run `cp-destroy`.

  If Reapply were refused, the fallback is Settings > Wireless > ETHERNET Static or web System > Network. Both are
  saved writes: avoid them.
- Wi-Fi/BT power is the GUI setting `wifi_enabled`: the Wi-Fi window's F1, or the switch at the top of Settings >
  Wireless. It switches the chip's pin, so Bluetooth goes with it. It was 0 on the bench, so no Wi-Fi device existed.
- Settings > Wireless by keys (X6200, Dutch):
  - APP opens APP 1:6. The first key after idle may only wake the screen.
  - F1 shows APP 2:6, F2 opens Instellingen on Algemeen, F5 opens Draadloos.
  - The MFK focus chain on the WIFI card: power switch, Scan, the network rows, then the next card.
  - **Turn one detent per call, and check the focus in a shot before any press.** Once, `mfk -5` from row 5 ended on
    the power switch, and the press switched Wi-Fi/BT off. The cause is not known; single detents were exact.
  - The row menu opens with item 0 selected: Verbreken / Verbinden (Disconnect / Connect). The saved secured network's
    menu has 3 items.
  - A GUI Disconnect does not race NM's autoconnect. Verbinden reactivates the saved profile in under 12 s.
- The bench AP puts wlan0 on eth0's subnet: 172.16.31.192/24, default route metric 600. The kernel still sends to the
  subnet over eth0 (metric 100), so bind the traffic proof to wlan0:
  - `wstate.py traffic` runs `ping -I wlan0` to the Wi-Fi gateway, reads the wlan0 and eth0 counters, and runs
    `ip route get GW oif wlan0`.
  - Verified 2026-12-05: 5/5 replies, eth0 tx +0.
- To count rows without reading a name, run `rowscan.py` on the radio, on the raw dumps before `redact.py`
  (`wifi_drive.py --rows`):
  - Per whole row it prints numbers only: bars lit, padlock, pill width and colour, name width in px. A hidden
    network's "--" is about 20 px.
  - The focused row's x is 2 px larger, because of its border. The script's own focused flag misreads some shots.
  - Compare with `wstate.py rows`: NM's named networks (strength, saved, secured, name length) and the stock and PR
    row rules.
- Dispatcher `90-source-route`:
  - A Wi-Fi power-off removes wlan0 before its "down" event, so the script exits early. It leaves
    `from <wlan0 addr> lookup <100+ifindex>`, one per power cycle, and the ifindex grows. Remove only those whose table
    is empty and whose interface is gone.
  - After the eth0 Reapply it re-adds eth0's rule at a new priority (32762 for 32765). Add the rule back at the old
    priority, then delete the new one.
  - `99-ntp-sync` runs ntpdate and hwclock on each wlan0 up.
- The radio has no `nmcli` and no `stat` (use `python3` `os.stat`). Read NM over D-Bus on the radio and print flags
  only, never an SSID, BSSID or secret: `bench-logs/pr420-x6200-wifi-20261205.ZghOSh/tools/state.py`, run as
  `rsh 'python3 -' < state.py`.
- The bench's one saved Wi-Fi profile: broadcast, WPA-PSK, autoconnect. It was first activated on this radio on
  2026-12-05 (the PR #420 lane):
  - NM's `/var/lib/NetworkManager/timestamps` and `seen-bssids` now record it, as "used before".
  - The keyfiles were not written.
  - There is no supported way to undo that bookkeeping: report it.

## 6i. Settings paint timing with probe builds (PR #424, X6200 bench-final `01ed8019`, verified 2026-12-05)
Owner's go for a temporary GUI swap and the named `language` key. Tools: `~/.hermes/cache/scratch/openx-bench-424-and-prs/bench-resume/tools/`
(`radio/wd.sh`, `radio/arm.sh`, `radio/trial.sh`, `radio/launch.py`, `radio/fetch.sh`, `radio/rget.py`, `t.sh`, `auto.sh`,
`runner.sh`, `crop.py`, `refs.txt`, `analyze.py`); the probe ELFs and their parser are in the #424 lane
(`openx-next-432-430-424-423/pr424-font`, `bin/device_trial.py`).
- **Endpoints.** The probe logs `P424 INPUT/PAGE/END` to stderr (unbuffered, in `/tmp/x6100_log.txt`). Start: the kernel
  timestamp of the F1 release that `x6drive.py` writes into `/dev/input/event0` (the GUI sets `EVIOCSCLOCKID`
  CLOCK_MONOTONIC on that fd). This is a write-injected event: the input core onward is real, the key matrix is not.
  End: the DRM page-flip event's kernel timestamp (`DRM_CAP_TIMESTAMP_MONOTONIC`) for the frame that carried the
  tagged destination page. Not the LCD's optical response. Polling and screenshots never give a time.
- **Swap without touching `/usr`.** Stage to `/tmp/p424` (0700) and check the hashes there. `S95gui stop`; write the
  named key `language` while no GUI runs (`''` English, as Settings saves it, or `zh_CN`); `mount --bind` the probe over
  `/usr/sbin/x6100_gui`. Then `S95gui start` through `launch.py`, with the boot daemon's saved `/proc/PID/environ` plus
  `OPENX_BENCH_INITIAL_TAB`. The GUI has no environment hook for language or theme. Check `/proc/PID/exe` and the
  variable.
- **Settings with no APP-bar F-key.** APP opens the grid on Modes: the selection (`sel_app`) is not kept across GUI
  starts. `mfk 30` clamps on the last tile, Settings. `grid_sel.py` must say `tile col 0 row 3`, then press MFK once
  (short). Settings F1 is the page key "SETTINGS n:3": 1:3 General/Display/Audio/Wireless, 2:3 Bluetooth/Keys/Cluster/
  **TX Cal (F5, never)**, 3:3 Info/Walkie/Voice/Apps. A page turn selects that page's first tab.
- **Bar-hash gate.** The bar crop (0,418,800,480) is byte-stable per language, theme and page. Check each one by eye
  once (`refs.txt`, RF.Guru en and zh_CN), then allow a single F1 only when the latest shot's bar hash equals the
  verified bar of the tab shown. Wait 2.5 s after each F1 before the shot: a Chinese page took up to 2 s on the main build.
- **Watchdog pitfall (fixed).** The restore path's supervisor start inherited the watchdog's flock fd 9. The restarted
  stock daemon and GUI then held the lock, and the next arm failed with "lock held". Run STOP and START with `9>&-`. Dry
  tests must include **fire, then re-arm at once**: the first dry set killed the stand-in before re-arming and missed it.
- **Bounded runner.** Arm a fresh 300 s watchdog per matched base/candidate pair (`arm.sh` refuses unless stock and
  unmounted). Fire and verify after each pair, and fire on EXIT/INT/TERM. Restore takes about 15 s: fire, then the stock
  GUI on its hash, with the named keys and the dial back. A trial takes about 95 s.
- **Side effects of the normal lifecycle.** `S95gui stop` ends the loop before the GUI, so `/tmp/x6100_log.txt` is not
  moved to `/mnt/app_logs`, and the next start truncates it. The stock GUI's run log since boot was lost at the first
  swap: save it first next time. Each loop start adds a `start_trace.txt` line on `/mnt`.
- busybox `sh` exits on `.` of a missing file, even with `2>/dev/null || ...`: after removing the staging dir, a
  post-check that sources a file from it ends at its first line. Check `[ -r FILE ]` first.
- Reference (X6200, RF.Guru, release to flip, main-build probe vs PR #424 probe, 2026-12-05): Simplified Chinese
  General 1.86-1.94 s vs 0.20-0.21 s, Bluetooth 0.66 s vs 0.11-0.12 s, Info revisit 1.12-1.15 s vs 0.07-0.08 s.
  English General 0.12-0.13 s on both. VISION is not measured yet. Results: `BENCH_OBSERVATIONS_2026-12-05.md`.

## 6j. FT8 Tiles focus, RX-only X6100 (PR #452)
Use the model-specific `2026-12-08/ft8-452-x6100/package/RUN.md` under `~/.hermes/artifacts/openx6x00/`.
Require the strict hostname pin, operator-approved temporary writes, the live gate, and a stand-in rollback pass.
Arm each build separately; saved Auto and UDP must be off during the test. Check the actual FT8 1:5 bar and
the Panel RX/no-CQ/no-Auto/no-sending/no-queue predicates before F3 or F5. Do not visit FT8 4:5 or press MFK
in FT8. Visually check the selected FT8 tile before entering, and check the Tiles bar before sampling VOL.
An exact pixel match to a visually approved button bar on the same display/theme/language can gate the candidate;
if a candidate does not match, inspect the capture instead of claiming `seen=` from the script's prior expectation.
Sample +2/−2 detents on first opening as a control, then close with GEN and reopen Tiles and repeat. Restore
stock and wait for its delayed settings save before comparing named rows/files and the last-good DB. After cleanup,
read back hashes, dial, volume and absence of test mounts independently. GUI restarts still affect runtime logs (§6i).
Verified on 2026-12-08: both first opens 16→18→16; after reopening, baseline 16→16→16 and #452 16→18→16.
This verifies the VOL path with injected input, not a physical encoder or MFK station selection without decodes.
Evidence: `ft8-452-x6100/live-ab.5aiftpdS/RESULTS.md`.

## 6k. Remote SDR split-audio recovery gate
Before any real-headset route change, reproduce and resolve abnormal-exit recovery with private PulseAudio,
null sinks, synthetic RX/SDR tones, and the production routing code. Keep the source, recorder, unrelated
tone and PulseAudio server independent of the GUI. Measure stock RX in both ears, verify the split, then
compare orderly close with killing only the simulator GUI. Test pre-muted, replaced, and reused-ID routes;
check unrelated audio and saved defaults. A missing viewer stream or reconnect alone does not prove stock RX
restoration. A mute written to a stock PulseAudio input can outlive the GUI, and stream-restore may reapply
it on recreation. Require recovery scoped to the exact stock input and the viewer stream, without changing
user mute or volume, before testing a model-matched candidate with real Bluetooth stereo.
Prior result: both simulated models restored RX on normal close, but left both ears silent after sudden
exit while the local source and unrelated audio survived. No live radio was changed. See
`~/.hermes/artifacts/openx6x00/2026-12-11/remote-sdr-recovery.AIQYmW0y/HANDOFF.md` and its physical acceptance plan.

Fixed candidate: select the model-matched artifacts and runbook in
`~/.hermes/artifacts/openx6x00/2026-12-11/remote-sdr-fix.Sn8cOl6I/PHYSICAL-ACCEPTANCE.md`.
Check Pulse daemon/core/common hashes against that package because the lease uses Pulse's private ABI;
check that the running route producer created a tagged loopback. Missing policy or an old untagged route
must refuse viewer playback without changing RX. The updated server releases the gain factor on loss of
either exact stream, rather than saving a mute bit. Both model fixtures passed independently, but the
positive fixture uses synthetic sinks; only real A2DP can verify physical channel isolation and recovery.
Check the BlueZ sink's actual sample specification and channel map, not just the active profile name or
the loopback stream's input channels. A2DP/SBC can report a mono sink even when the stock loopback sends
two channels; that route cannot validate split playback. Keep stock unchanged and prove an actual
front-left,front-right sink before staging the live split trial.

For HTTPS receivers, verify system trust and clock without changing them. Separate a web page result from a
bounded production guest admission/WSS decode check, and both from physical audio routing. Use only its
owner-approved origin, no saved login, and retain counts rather than received audio. Verify certificates and
hostnames end to end; a TLS-terminating local proxy or a browser redirect does not qualify the native client.
See `~/.hermes/artifacts/openx6x00/2026-12-11/remote-sdr-tls.KobJVClo/BENCH.md` for the TLS candidate.

## 6l. Remote SDR built-in speaker route, X6100
Inventory the stock radio without writing audio controls: compare `/proc/asound/pcm`, `amixer -c 0 controls`,
`pactl list short sinks`, and the running `/proc/device-tree/sound` routing. A generic codec sink or an open
GUI stream does not establish a separate speaker path. On the X6100 level-4 v0.3.13 bench build, there was one
AIF1 playback/capture PCM, one platform codec sink, and no separate speaker output in the Linux routing.
The base owns normal speaker volume and the existing record/play route shares the codec path with modulation.
Do not inject PCM or toggle mixer/record/play controls to infer isolation. Find a documented speaker-only path
that can coexist with normal RX before a reversible acoustic trial; require independent RX restoration on viewer
loss and verify the actual speaker. No speaker audio was injected in this check. X6200 is a separate gate.
