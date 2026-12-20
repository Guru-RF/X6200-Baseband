# Review of x6200_bb_fw v1.2.4: checked findings

Sent to Georgy as gdyuldin/x6200_bb_fw#6 (A), #7 (B) and #8 (C), with an overview on Guru-RF/X6200-Baseband#1. Raw model reports: `~/.cache/x6200-gh1-upstream/reviews/` (fable-max.md, astra-max.md, agy-argon-high.md).


**How it was made**
- Three independent AI code reviews: Claude Fable, OpenAI GPT-6.3-Astra and Google Gemini-4-Argon.
- Every finding was then re-checked against the source by reading the code, and duplicates were merged.
- **Status:**
  - CONFIRMED: the mechanism holds in the code.
  - PLAUSIBLE: the mechanism is real, but the effect depends on hardware, signal or timing; a bench test is named.
  - REJECTED: wrong or already guarded; listed at the end with the reason.
- **Nothing was built, run or measured on a radio yet.** Severities are our judgement. Please push back wherever we have misread the code or the hardware; you know the board far better.
- File:line references are for v1.2.4.

The review is split into three issues by area: **A** transmit and RF safety, **B** boot, calibration, power and host link, **C** DSP, receive and spectrum. Some items appear in two areas from different angles: A3=B3, A4=C1, A7/A20~B9, A19~B7, A21=B17, A28~B16, A29=B18, A30~B14, B21=C11.

---

## A. Transmit and RF safety

Scope: x6200_bb_fw v1.2.4, read-only verification of the three AI reviews (Fable = fable-max.md, Astra = astra-max.md, Gemini = agy-argon-high.md). All paths are relative to `src-v1.2.4/`. Nothing was built, run or measured. "Status" applies to the software mechanism. Where the physical consequence depends on the board, the entry says what to measure.

Context used throughout:
- Interrupt priorities (lower number wins): FPGA tick EXTI15_10 = 0 (`Core/Src/gpio.c:244`), TIM7 CW key = 1, CW paddles EXTI3/4 = 1, I2S DMA = 2 (`Core/Src/dma.c:47`), SysTick = 3, hand-mic PTT EXTI9_5 = 3 (`gpio.c:241`), PendSV = 6, TIM6 protection/power tick = 8 (`Core/Src/tim.c:295`), I2C1 = 8.
- `Bsp_Irq_SaveLow()` masks every priority except 0 (`Platform/bsp_irq.h:29-37`).
- The main loop is a cooperative scheduler on a fixed grid (`App/app_scheduler.c:74-80`). The IWDG is started by the bootloader with /256 and RLR 0xFFF (about 32.8 s, `Platform/bsp_iwdg.h:6-9`). It is kicked only by the 1 s housekeeping task (`App/app_housekeeping.c:63`).
- The release build compiles the debug console out (`CMakeLists.txt:43-53`).

---

### A1. LPF relay sequence is not interlocked with TX un-mute

- **Status:** CONFIRMED. **Severity:** high. The hazard class is RF on a filter bank that is switching; exposure is narrow (see trigger).
- **Reported by:** Fable (H3), Astra (2), Gemini (5.1).
- **Where:**
  - `App/app_radio.c:1172-1183`: TX entry opens a fixed 120 ms mute only when `LpfWillChange()` is true. `APP_RADIO_TX_RELAY_SETTLE_MS` is defined at `App/app_radio.h:23`.
  - `App/app_radio_state.c:264-276`: retune while keyed uses the same fixed mute.
  - `App/app_radio.c:420-421`: un-mute is purely time-based.
  - `App/app_radio_rfpath.c:183-203`: the sequence starts only from a 30 ms periodic task, and a running sequence for the previous target is finished first.
  - `App/app_radio_rfpath.c:205-213`: `SetFreq` only stores the target.
  - `Devices/drv_pca9535.c:174, 197, 205-213, 220`: the start deadline is taken after the blocking write, failed phases are retried with no bound, and the next deadline is measured from after the write.
  - `App/app_scheduler.c:74-77`: the scheduler runs on a fixed grid (`last_ms += period`).
  - `Platform/board_config.h:25`: 30 ms step.
- **What is wrong:** The four phases (reset 0x7FC0, release, code, release) start 0-30 ms after `SetFreq()` and are 30 ms apart. Nominally the SET pulse is written at 60-90 ms and the mute ends at 120 ms. That margin is lost in three ways:
  1. A phase deadline is "time after the I2C write + 30 ms" on a fixed 30 ms task grid. Whenever the millisecond counter ticks during the write, the phase slips one whole period.
  2. A sequence already in flight for the old target must finish first.
  3. A NACKing expander is retried forever. Nothing extends the mute or reports upwards.
- **Trigger and effect:**
  - Cross-band split, or XIT across an LPF edge, where the TX needs a different LPF from RX. A re-key 0-30 ms after the RX-band sequence started puts the new SET pulse at about T0+150 ms, after un-mute at T0+120 ms. The bank sits in its all-reset state, then a relay closes under drive.
  - One or two phase slips do the same without the overlap.
  - Same-band TX is not affected. `LpfWillChange()` is false, so no relay moves.
  - The CW first-element guard uses the same fixed 120 ms (`s_tx_settle_until_ms`, `app_radio.c:1180-1181`), so it inherits the problem.
- **Fix:**
  - Keep the mute (and the CW guard) armed while `Drv_Pca9535_SequenceBusy(&s_lpf_seq) || s_lpf_applied != s_lpf_target`, plus a contact-settle time.
  - Start the sequence directly from `SetFreq()` when it is idle.
  - Schedule phases from the previous deadline (`deadline += step_ms`).
  - Bound retries, and on failure force RX with a latch.
- **Bench test:** Scope the LPF coil lines on expander 0x21 (bits 6-15) against the RF envelope on a dummy load. Use cross-band split (RX 14.2 MHz, TX 7.1 MHz) with PTT pulses whose off-time is swept from 0 to 60 ms. Look for coil activity after RF has resumed. Also check what the all-reset bank presents to the PA (VSWR at the PA output during the reset phase).

### A2. TX frequency permission and 54 MHz limit are not re-checked while keyed

- **Status:** CONFIRMED. **Severity:** high (regulatory: transmitting outside the per-unit TX ranges or above 54 MHz).
- **Reported by:** Astra (1), Gemini (1), Fable (L2).
- **Where:**
  - `App/app_ptt.c:174-191`: `tx_mode_allowed` and `tx_freq_allowed` are evaluated only when `mode == RX`.
  - `App/app_ptt.c:153-172`: in TX only "no request" ends it.
  - `App/app_radio_state.c:264-276, 322-337, 389-392`: a committed VFO, split or XIT change retunes the LPF/BPF and calls `App_Fpga_SetTxFrequency()` while keyed, with no permission check. No PTT event is raised for a frequency change. Only a TX mode change raises one (`:411-418`).
  - `App/app_radio_state.c:246-258`: `branch_freq()` uses the raw host `swr_scan` flag to drop split. The arbiter uses the scan *winner* (`App/app_ptt.c:69-83, 144-150`). Setting the scan bit while another source holds TX therefore moves the TX frequency to the active VFO, also unchecked.
- **What is wrong:** The checks guard only the RX-to-TX edge. Any later retune is applied directly to the FPGA NCO and RF path.
- **Trigger and effect:**
  - Key on an allowed frequency, then turn the VFO across a band edge, or toggle split to a receive-only frequency, while holding PTT. The radio keeps transmitting on the new frequency.
  - On a full-band unit, 53.999 MHz plus XIT exceeds the absolute limit. Above 54 MHz the 6 m LPF is the terminal index (`App/app_radio_rfpath.c:41-49, 100-103`).
  - Whether this happens in practice depends on whether the Linux UI allows tuning while transmitting. The firmware does not stop it.
- **Fix:**
  - In `App_RadioState_Apply()`, when `tx_active` and `new_tx_freq != old_tx_freq`, run the same `tx_freq_allowed()` test (with the scan/two-tone/tandem "wide" rule).
  - On failure, do not program the NCO; force RX and latch `blocked`.
  - Alternatively, re-evaluate frequency permission in `app_ptt_evaluate()` in TX as well, and notify `APP_SCHED_EV_PTT` on every TX-branch frequency change.
  - Derive the split exception from `App_Ptt_IsSwrScanActive()`, not the raw flag.
- **Bench test:** Use a unit with a restricted TX range in calibration. Key on an allowed frequency, then send a VFO-B or split change to a disallowed one. Watch a spectrum analyser through an attenuator.

### A3. Host PTT stays latched when the host stops; there is no transmit time-out

- **Status:** CONFIRMED. **Severity:** high (unattended carrier for minutes, or indefinitely). Bounded only by the PA temperature latch.
- **Reported by:** Fable (M1, first half), Astra (16).
- **Where:**
  - `App/app_ptt.c:42-65, 146-149`: `mtx`, `iptt`, `civptt`, `calib` and `swr_scan` are levels.
  - `App/app_hostlink.c:200, 256`: every host *read or write* resets the idle timer.
  - `App/app_power.c:77-91, 114-116`: the idle timer only arms auto power-off.
  - `Platform/board_config.h:47-49`: 3 s idle, 10 s grace, 180 s countdown.
- **What is wrong:** Nothing ties host-originated TX requests to host liveness, and there is no TOT. The host-idle mechanism powers the radio off after about 193 s. Any I2C traffic, including telemetry reads from an unrelated process, keeps resetting it.
- **Trigger and effect:**
  - The Linux process that set `iptt` or `civptt` crashes, or the Linux side hangs, during FM, AM, digital or tune. The carrier continues at the set power for about 193 s (full host loss), or indefinitely if another process keeps polling.
  - An external amplifier keyed through ACC_TRX stays keyed as well.
- **Fix:**
  - Add a host-PTT lease: clear host-owned sources (and latch `blocked`) if no write to the PTT word (or a dedicated keep-alive) arrives within N seconds while keyed.
  - Add a configurable TOT for all sources.
  - Agree the refresh contract with the Linux client.
- **Bench test:** Key with `iptt` from a host tool, then kill the tool and keep a second process reading telemetry. Measure carrier duration on a dummy load.

### A4. NBFM modulator phase is never wrapped; angle reduction is O(|phase|) inside the I2S ISR

- **Status:** PLAUSIBLE. The mechanism is confirmed. Time-to-failure depends on the DC mean at the modulator input, which must be measured. **Severity:** high when it occurs.
- **Reported by:** Fable (H1), Gemini (4).
- **Where:**
  - `App/SDR/sdr_nbfm.c:313-326`: `last_phase += k * v` with no wrap.
  - Reset only when leaving TX: `on_rx_tx` (`:131-144`) and `apply_pending` (`:250-255`).
  - `Platform/bsp_cordic.c:14-24`: `while (val > M_PI) val -= M_TWOPI;`, and `FIX_INF` maps ±Inf to ±FLT_MAX.
  - DC path: `App/SDR/sdr_tx.c:280-292`. The only HPF is before the compressor and clipper; only LPF2 (a lowpass) follows. Then `:351-353` (×0.707, `Sdr_NBFM_Mod`).
- **What is wrong:** Any non-zero mean after the compressor and voice clipper makes |phase| grow linearly through the over. Each sample then costs |phase|/2π loop iterations in the priority-2 audio ISR. Once the ISR fills its 1.33 ms period, SysTick, TIM6 (protection, power key), the I2C slave and the main loop (PTT release, IWDG kick) get no CPU. A single ±Inf sample would loop forever at once.
- **Trigger and effect:**
  - A long FM over with the microphone path (compressor and clipper active). Rough estimate: deviation 5 kHz, DC fraction d, pre-emphasis DC gain about 0.3 gives about 10⁴ rad after several minutes at d = 0.1 %.
  - Effect: the radio cannot un-key, VSWR and temperature protection stop, then an IWDG reset after up to 32.8 s keyed.
- **Corrections to the reports:**
  - Gemini says the phase is not reset between PTTs. It is reset on TX exit (`sdr_nbfm.c:131-144, 250-255`).
  - Gemini's float-precision infinite loop needs |phase| near 2²⁷ rad, which starvation prevents from being reached.
  - The watchdog period is about 32.8 s, not 13 s.
- **Fix:**
  - Wrap per sample (one compare and subtract suffices, since |k·v| < π), or carry phase as a uint32 turn fraction.
  - Make `angle_float_to_q31()` O(1) (`val - 2π·rintf(val/2π)`) and return 0 for non-finite input.
  - Add a DC blocker immediately before the integrator.
- **Bench test:**
  - Log the mean of the audio at the `Sdr_NBFM_Mod` input during speech with the compressor on.
  - Profile the I2S ISR time (`BSP_PROF`) at t = 0, 2, 5 and 10 min of continuous FM TX with voice or a slightly asymmetric tone.

### A5. ATU tune can start while another source already holds TX

- **Status:** CONFIRMED. **Severity:** medium. It needs a host tune command while keyed, but then relays switch under modulated RF with VSWR protection suppressed.
- **Reported by:** Astra (4), Gemini (6, partially).
- **Where:**
  - `App/app_atu.c:877-900`: `RequestTune` checks only "already tuning" and the raw scan flag.
  - `App/app_atu.c:713-724`: `TUNER_ON` pulses the tuner_on relay at once.
  - `App/app_atu.c:726-752`: `TX_ON` accepts any existing TX mode.
  - `App/app_ptt.c:42-56, 51-53`: `s_source` changes only on a 0-to-1 edge of "any active", so it stays HPTT/MTX/etc.
  - `App/app_radio.c:727-761`: the tune-carrier branch is selected only by `s_tx_source`, so the modulator keeps running and `SetTuneCarrier(false)` blanks nothing.
  - `App/app_tx_monitor.c:255-258`: VSWR trip counting is cleared while tuning.
  - `App/app_alc.c:701-722, 748-762`: tune setpoint applied, SWR clamp and external ALC skipped.
- **What is wrong:** The ATU never takes exclusive ownership of TX. Its carrier blank, which is its only relay-switch mute, acts on a branch that is not running.
- **Trigger and effect:** Hold mic or host PTT in SSB/FM and issue host command 0x8004 (`App/app_hostlink.c:309-312`). The tuner_on, L, C and switch relays step through the search under voice/FM drive at the tune setpoint. VSWR trip and the ALC SWR clamp are off for the whole tune.
- **Fix:**
  - Refuse `RequestTune()` unless the radio is in RX and no PTT source is active, or force RX first and wait.
  - In `TX_ON`, require `App_Ptt_GetSource() == APP_PTT_SOURCE_ATU_TUNE`.
  - Abort the tune if the source changes.
- **Bench test:** Hold PTT with a tone in USB into a dummy load, send 0x8004, and scope the RF envelope against the ATU coil lines.

### A6. Host ATU enable and ATU network changes move relays during TX; PTT is not gated on a pending ATU pulse

- **Status:** CONFIRMED. **Severity:** medium (needs a host change while keyed, or PTT within about 60 ms of a change).
- **Reported by:** Fable (M4), Astra (5), Gemini (5.2).
- **Where:**
  - `App/app_atu.c:903-923`: `ApplyNetwork` calls `apply_begin(..., false)`, which means no blank.
  - `App/app_atu.c:925-944`: `SetOn` requests the tuner_on relay at once.
  - `App/app_hostlink.c:502-514`: the same word carries the PTT bits and `atue`.
  - `App/app_hostlink.c:707-716`: the network word.
  - `App/app_radio.c:1158-1207`: TX entry does not check `Drv_AtuRelay_Busy()`. Its 14 ms switch mute is shorter than one 30 ms tuner_on phase (`Devices/drv_atu_relay.c:20, 32-33`).
- **What is wrong:** Host-driven relay moves have no TX interlock and no blank. A PTT and an `atue` change in one host write start a relay pulse and then key TX about 14 ms later, while the pulse is still running.
- **Trigger and effect:**
  - ATU toggled during an over, or a per-frequency ATU memory recall on a QSY while keyed. The latching relays switch at full set power (not tune power).
  - The PA sees the intermediate network, and contact wear is increased.
- **Fix:**
  - Defer host relay requests while the mode is TX and apply them on the RX transition.
  - Hold TX entry (keep the mute armed) while `Drv_AtuRelay_Busy()`.
- **Bench test:** Key a carrier and toggle `atue`. Scope the 0x21 bits 0-2 and the RF envelope.

### A7. Power-off (`APP_RADIO_MODE_OFF`) leaves PA supply, bias enable, T/R relays and ACC_TRX in TX state

- **Status:** CONFIRMED. **Severity:** medium (3 s window; FPGA drive is already off).
- **Reported by:** Fable (M1, second half), Gemini (3), Astra (12).
- **Where:**
  - `App/app_radio.c:1210-1217`: the OFF branch does only `SetTxActive(0)`, spectrum, `Drv_Codec_Stop()` and LPF back to RX. Compare the RX branch at `:1141-1151`.
  - `App/app_power.c:42-64` (runs in the TIM6 ISR) and `:94-100`: a 3 s settle (`BOARD_POWER_OFF_SETTLE_MS`) before the final cut.
  - `App/app_ptt.c:282`: `ForceRx` does nothing once the mode reads OFF.
- **What is wrong:** OFF is treated as a third mode that skips the RX GPIO teardown. Gemini quotes `Drv_PaBias_Off()` and `App_Radio_DisableAudio()` in this branch. Neither exists in v1.2.4; the bias DAC is not touched either.
- **Trigger and effect:** Power key held for 5 s, host 0x8009, or auto-off while keyed (see A3). For 3 s, PB4 PA_PWR_EN, PF2 bias enable, PB5, PF4 and ACC_TRX stay asserted while `Drv_Pmic_DropOutputs()` collapses the FPGA and RF rails. An external amplifier stays keyed during the collapse.
- **Fix:** In the OFF case run the RX line sequence (PA_PWR off, bias enable off, relays and ACC off) before `Drv_Pmic_DropOutputs()`. Preferably use a shared `radio_rf_kill()` helper used by OFF, IAP and fault paths.
- **Bench test:** Key a carrier, hold the power key for 5 s, and log PB4, PF2 and PF14 together with the PMIC rails until the cut.

### A8. Fault handlers and hangs leave the transmitter keyed for up to 32.8 s

- **Status:** CONFIRMED for the control lines. **Severity:** medium. Whether RF continues depends on the FPGA (PLAUSIBLE).
- **Reported by:** Fable (M2), Astra (12, partially).
- **Where:**
  - `Core/Src/stm32h7xx_it.c:99-154`: HardFault, MemManage, BusFault and UsageFault are empty `while (1)`.
  - `Core/Src/main.c:238-247`: `Error_Handler` is `__disable_irq(); while (1)`.
  - `App/app_housekeeping.c:63`: the only IWDG kick.
  - `App/app_radio.c:1126-1131`: the comment says the FPGA TX module keeps its last block.
- **What is wrong:** Nothing drives PA_PWR_EN, bias enable, the T/R relays or ACC_TRX to safe levels on a fault. Under a fault even the FPGA tick ISR stops, so no zero samples are sent. While the main loop stalls (A4) or the CPU sits in a handler, VSWR and temperature protection are dead until the IWDG fires.
- **Trigger and effect:** Any fault or ISR starvation during TX (A4, or a stack overflow) leaves the PA powered, biased and switched to TX with ACC keyed for up to 32.8 s. The FPGA may also keep emitting.
- **Fix:**
  - Add a common fault hook that writes the PA and T/R GPIOs to RX directly (BSRR) and then calls `NVIC_SystemReset()`.
  - Add a TX heartbeat checked from an ISR independent of the main loop that drops the PA lines if the main loop or the audio ISR stalls for more than 100-200 ms.
- **Bench test:**
  - Trigger a deliberate fault (debug build) while keyed into a dummy load. Scope PB4, PF2, PF14 and RF until the reset.
  - Separately, stop feeding the FPGA while it is active and observe its output.

### A9. Forced RX from the TIM6 ISR runs the full, non-reentrant mode switch

- **Status:** CONFIRMED (mechanism). **Severity:** medium, mostly functional, with no direct RF hazard.
- **Reported by:** Fable (M3), Astra (13, 14), Gemini (2.2, 2.3).
- **Where:**
  - ISR callers: `App/app_protect.c:673-683` → `App/app_ptt.c:273-285` → `App/app_radio.c:1117-1242`. Also `App/app_power.c:62` via `protect_tick` (`app_protect.c:752-764`).
  - Main-loop callers: `App/app_ptt.c:156, 182` and `App/app_radio_state.c:493`.
  - Shared state: `s_radio_mode` is written last (`app_radio.c:1219`).
  - The expander read-modify-write on the shadow is at `Devices/drv_pca9535.c:57-72`.
  - The bus-1 HAL calls are polling with a 10 ms expander timeout (`Platform/bsp_i2c_bus.c:182-193`, `Devices/drv_pca9535.h:31`).
- **What is wrong and what happens:**
  - **Concurrent bus-1 users.** If TIM6 preempts the main loop while it holds I2C1, the forced-RX BPF write and the codec route writes (`app_radio.c:1137, 1228`) return HAL_BUSY.
  - **Lost BPF write.** The main loop's completing write then sets `applied`/`dirty=false` from its own `next`. The ISR's BPF change is lost until the next 0x20 write: RX runs through the TX band's BPF in split. The codec route writes are never retried.
  - **TX-entry race.** A trip during TX entry (`:1163`–`:1219`) sees mode RX and does nothing; the main loop then energises the PA.
    - For the PA-hot latch this heals in at most 10 ms, because `evaluate()` repeats `ForceRx()` every tick while the latch is set (`app_protect.c:673-676`).
    - A VSWR trip cannot arrive in that window: it needs forward power during TX (`app_tx_monitor.c:254-262`). The "lost trip" scenario is therefore not reachable for VSWR.
  - **De-key latency.** Astra's "blocking I2C before disabling the PA" is overstated. `Drv_Fpga_SetTxActive(0)` is the first action (`:1125`), so drive stops at the next FPGA tick. A stuck expander write delays only the PA_PWR, bias and relay GPIOs (`:1141-1151`) by at most about 10 ms, with no drive present.
- **Trigger and effect:** A VSWR or thermal trip while the main loop is in an RF-path, codec, ATU or EEPROM transfer. Results: wrong BPF or codec routing after the trip, RxTx subscribers called from ISR context, and the TX entry completed up to 10 ms after a thermal trip.
- **Fix:**
  - In the ISR do only the hard kill: `Drv_Fpga_SetTxActive(0)`, the PA_PWR, bias, T/R and ACC GPIOs, latch `blocked`, then notify the PTT event. Run the full RX switch from the main loop.
  - In TX entry, re-check `App_Protect_IsTxInhibited()` and `blocked` with IRQs masked immediately before `SetPAPwr(true)`.

### A10. ATU tune has no overall timeout and no abort

- **Status:** CONFIRMED. **Severity:** medium (rare trigger; the radio stays keyed without drive until power cycle).
- **Reported by:** Fable (M5), Astra (24), Gemini (5.3).
- **Where:**
  - `App/app_atu.c:754-832`: after `TX_ON` (2 s limit, `:726-752`) no state has an upper bound.
  - `App/app_atu.c:212-233`: `apply_step` waits on `Drv_AtuRelay_Busy()`.
  - `Devices/drv_atu_relay.c:204-215` and `Devices/drv_pca9535.c:205-213`: a failed phase is retried forever.
  - `App/app_atu.c:294-320`: `MPHASE_SAMPLE` re-arms forever if `App_TxMonitor_AtuTake()` never returns fresh, which happens only when ADC scans stop.
  - While tuning, host commits are held (`App/app_radio_state.c:295-300`).
- **What is wrong:** Waits on relay completion and on measurement windows are unbounded, and there is no host abort.
- **Trigger and effect:**
  - Expander 0x24 or 0x21 stops acknowledging mid-tune. The radio stays in TX with the carrier blanked (PA powered and biased, relays TX, ACC asserted), ignores frequency and mode commits, and holds `atu_tune`.
- **Corrections to the reports:**
  - Gemini's "TX forced to RX makes AtuTake never return" is wrong. The window completes on scan count regardless of TX (`app_tx_monitor.c:178-195`); it just yields invalid gamma, and the search ends normally.
  - Fable's "search keeps stepping relays after PA-hot" is true but bounded.
- **Fix:** Add an overall tune deadline and a per-relay-step deadline that lead to `ABORT`, propagate relay failure, add a host abort command, and abort when the mode is no longer TX or TX is inhibited.
- **Bench test:** Hold SCL or SDA of expander 0x24 low (or lift its address strap) during a tune, then observe the PTT state and telemetry.

### A11. ALC band level, learned K and wattmeter correction follow the RX frequency in cross-band split

- **Status:** CONFIRMED. **Severity:** medium.
- **Reported by:** Fable (M7), Astra (6).
- **Where:**
  - `App/app_alc.c:1461-1500`: `NotifyFrequency` selects the band level, K and meter band.
  - Its only runtime caller is `apply_branch_freq` (`App/app_radio_state.c:273`), which passes the RX frequency while receiving.
  - TX entry notifies only the RF path (`App/app_radio.c:1172-1183`) and then `App_Alc_NotifyTxStart()` (`:1205`, `app_alc.c:1329-1372`) applies "the recalled band" calibration.
  - Tables: `app_alc.c:351-363` and `App/app_tx_monitor.c:51-63`.
- **What is wrong:** The TX starts with the RX band's drive level and K. The meter correction also belongs to the RX band. Once TX retunes while keyed, the ALC stays on the TX band after returning to RX, because there is no notify on the RX transition.
- **Trigger and effect:**
  - RX 51 MHz, TX 7.1 MHz: the start drive is +10.6 dB too high until the fast limiter catches it. Fast-limit reaction time is per ADC scan, so the overshoot is short.
  - RX HF, TX 6 m: the meter under-reads by the 6 m correction, so steady-state power is over the setpoint (about +1 dB with the current amplitude-domain conversion, see A27).
  - K learned in the over is stored in the wrong band slot.
- **Fix:** Call `App_Alc_NotifyFrequency(tx_freq)` before `App_Alc_NotifyTxStart()` and `App_Alc_NotifyFrequency(rx_freq)` in the RX branch, or keep a separate TX band state.
- **Bench test:** RX on 6 m, split TX on 40 m at 5 W into a calibrated meter. Record the first 50 ms envelope and the steady power, then repeat in reverse.

### A12. An I2S DMA error during CW leaves the CW TX request asserted indefinitely

- **Status:** CONFIRMED. **Severity:** medium (rare trigger; result is a stuck PTT without RF drive).
- **Reported by:** Fable (L1), Astra (17).
- **Where:**
  - `Devices/drv_codec.c:588-597`: the error callback stops DMA and sets ERROR, and nothing else.
  - Release and QSK-tail expiry are computed only in `Sdr_CW_KeyerUpdate()` (`App/SDR/sdr_cw.c:1346-1373`), called from the codec block callback (`App/app_radio.c:546`).
  - Key-down can still be asserted from TIM7 (`sdr_cw.c:550-579`).
  - Restart happens only on a mode transition (`app_radio.c:1138, 1185`).
- **What is wrong:** With the audio stream dead, `cwkey` can go true but never false. The arbiter stays in TX, because `cwkey` is a request. No supervisor forces RX.
- **Trigger and effect:**
  - I2S DMA error while the key is down. The PA stays powered and biased, the relays stay in TX and ACC_TRX stays keyed until reboot.
  - RF drive is zero: the FPGA tick ISR emits zeros on an empty ring (`Devices/drv_fpga.c:660-667`).
  - Host PTT changes cannot clear it.
- **Fix:** On codec error force RX, clear `cwkey` and `hptt`-like audio-dependent requests, and restart the stream from the main loop. Supervise the block-callback heartbeat.
- **Bench test:** In a debug build, force `HAL_I2S_ErrorCallback` while the key is held, release the key, and observe PB4 and ACC_TRX.

### A13. CW: TX is released before the 14.67 ms delayed RF envelope has finished

- **Status:** CONFIRMED. **Severity:** medium. It affects users who set QSK below about 20 ms (0 is allowed); it is a keying and emission defect, not a hardware hazard.
- **Reported by:** Fable (M8), Astra (37).
- **Where:**
  - `App/SDR/sdr_cw.c:61-70`: the ring is 12 slots, giving 11 blocks = 14.67 ms of delay.
  - `App/SDR/sdr_cw.c:842-850, 1500-1513`: the modulator reads the delayed copy.
  - `App/SDR/sdr_cw.c:1346-1373`: the request is "active or QSK tail".
  - `App/SDR/sdr_cw.c:1024-1027`: QSK is clamped to 0..1000 ms only.
  - Un-key: `App/app_radio.c:1125` followed at once by `:1141-1151`.
- **What is wrong:** The PTT request ignores the RF delay line and the ALC look-ahead block. With a short QSK tail the radio leaves TX while up to about 15-19 ms of envelope, including the 3 ms falling ramp, is still queued.
- **Trigger and effect:** QSK set to 0-15 ms with a straight key or host key. Every element is shortened and ends with a hard cut instead of the ramp, which produces key clicks. The FPGA drive stops before the relays release, so this is not a hot-switch.
- **Fix:** Hold the request for at least ring delay + ALC look-ahead + ramp after `active` falls, and add the user QSK on top.
- **Bench test:** QSK = 0, straight key, 20 ms elements into a dummy load. Compare the RF envelope with the key line, and check the spectrum for clicks.

### A14. Host power setting is not clamped to the 8 W board maximum

- **Status:** CONFIRMED. **Severity:** medium (host-only trigger).
- **Reported by:** Fable (L5), Astra (21).
- **Where:**
  - `App/app_hostlink.c:424-430`: the setting is one byte in 0.1 W units, up to 25.5 W.
  - `App/app_radio_state.c:836-842`: stored as is.
  - `App/app_alc.c:1020-1045`: `k_mod` is clamped to 1, but `limit_mw` is raw.
  - Uses of `limit_mw`: `:1215-1218` (fast limit), `:1096-1129` (slow level), `:1627-1634` (feed-forward).
  - `App/app_alc.c:91, 665-668, 1612-1618`: `g_cal` may rise to +3 dB.
- **What is wrong:** The regulation target, fast-limit threshold (120 %) and feed-forward threshold all follow the unclamped request. Nothing pulls output back to `BOARD_TX_MAX_POWER_W`, and `g_cal` can add up to 3 dB of drive beyond full-scale `k_mod`.
- **Trigger and effect:** A host sends a power byte above 80. The output is limited only by PA saturation and the +3 dB `g_cal` ceiling, not by the 8 W rating.
- **Fix:** Clamp `txpwr_w` to `BOARD_TX_MAX_POWER_W` in `App_Alc_SetPowerLimit()`, including the saved tune limit, and in the host decoder.
- **Bench test:** Set 25.5 W at 13.8 V into a calibrated load and compare with the 8 W setting.

### A15. Board revision above 1: PA bias DAC is never started, but TX is not inhibited

- **Status:** CONFIRMED. The mechanism is latent until such boards exist. **Severity:** medium.
- **Reported by:** Fable (M6), Astra (11).
- **Where:**
  - `Devices/drv_pa_bias.c:14-21, 99-105`: `s_enabled = hw_rev <= 1`, with an early return.
  - `Drv_PaBias_IsEnabled()` (`:233-235`) has no caller.
  - TX entry checks only configuration and the PA-hot latch (`App/app_radio.c:1159-1165`).
  - Init result ignored: `App/app_main.c:106-107`.
  - `Drv_PaBias_Init` also clears `s_enabled` on a DAC start failure (`:118-131`), with the same result.
- **What is wrong:** The source comment says later revisions should be receive-only, but any PTT asserts PA_PWR_EN, bias enable and the relays and applies drive, with the bias pins left undriven (analog high-Z).
- **Trigger and effect:** A revision 2 board, or a DAC start failure. The gate bias is set by whatever the external network gives, and the ALC drives harder because it sees low forward power.
- **Fix:** Refuse TX in `App_Radio_SetRadioMode(TX)` when `!Drv_PaBias_IsEnabled()`, and report the reason to the host. Astra 11's broader point (FPGA init, TIM6 start failure) belongs to the boot area.
- **Bench test:** Strap BOARD_DETECT to revision 2, key at low power with a current-limited supply, and measure the gate voltage and drain current.

### A16. ATU L/C sequence masks strip bit 0 and bit 7, which the latch codes explicitly set

- **Status:** PLAUSIBLE. The code provably computes bits that it then discards; whether those bits are the bank common lines is not known without the schematic. **Severity:** medium. The impact is functional: if the bits are the common lines, the ATU can never change L or C.
- **Reported by:** Fable (M11).
- **Where:**
  - `Devices/drv_atu_relay.c:30-31`: masks 0x007E and 0x3F00.
  - `Devices/drv_atu_relay.c:54-56, 78-80`: the codes start from 0x007F and 0x3F80.
  - `Devices/drv_atu_relay.c:14-15`: the fills.
  - `Devices/drv_pca9535.c:59`: masked write.
  - The LPF bank's analogous common bit (bit 15) is inside its mask: `App/app_radio_rfpath.c:17-19, 46-49`.
- **What is wrong:** If P0.0 and P0.7 are the coil common lines, the set phase never reverses polarity: unselected coils get a second reset and selected coils get nothing. Every L/C code would then leave all relays reset.
- **Fix:** Use masks 0x007F and 0x3F80, or remove the bits from the constants if those pins are unconnected. Add a host test for the ATU sequences.
- **Bench test:** Scope 0x24 P0.0 and P0.7 during a manual L/C change, and check with a VNA on the antenna port whether the network actually changes between codes.

### A17. `App_Ptt_ForceRx()` does not latch `cwkey`

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Fable (L4), Astra (18), Gemini (2.1).
- **Where:**
  - `App/app_ptt.c:275-277`: `cwkey` is missing.
  - Compare `any_source_active_locked()` at `:30-34`.
- **What is wrong:** If CW is the only active source when a VSWR trip forces RX, `blocked` stays false. While the key or QSK tail still holds `cwkey`, any unrelated arbiter event (a host flag write, a hand-mic edge or a TX mode change) re-keys into the fault. The thermal latch is not affected, because `SetRadioMode(TX)` refuses and `evaluate` then sets `blocked`. A re-key re-trips VSWR after about 19 ms (12 blocks of 10 scans at about 156 µs, `app_tx_monitor.c:34-35, 258-264`).
- **Correction to the reports:** Gemini's "1-second hang `DRV_HM_KEY_CW_RELEASE_MS`" does not exist in v1.2.4. The hold is the QSK tail, default 100 ms (`App/app_radio_state.c:208`).
- **Trigger and effect:** CW into an open or shorted antenna with the paddle held while the host writes a PTT word. The result is repeated short bursts into a bad load.
- **Fix:** Use `any_source_active_locked()` in `ForceRx()`.

### A18. Winning TX source is sticky: `s_source` is set only on the first source

- **Status:** CONFIRMED. **Severity:** low (it feeds A5).
- **Reported by:** Gemini (6), Fable (L16, partially).
- **Where:**
  - `App/app_ptt.c:42-65, 86-107`: the source is set only when none was active and cleared only when all are released.
  - `App/app_radio.c:1002-1005`: the source drives the audio input and `s_tx_signal_inhibit`.
  - `App/app_ptt.c:146`: `mtx` is ignored as a request in CW but still occupies the source.
- **What is wrong:** Overlapping sources keep the first source's TX path.
- **Trigger and effect:**
  - `calib` set while mic PTT is held: the modulator is not inhibited during a bias calibration.
  - Mic held, then `calib` released first: the inhibit stays on, which is fail-safe silent.
  - Host `mtx` left set in CW, then an ATU tune: CW modulator instead of tune carrier, so the tune fails.
- **Fix:** Compute the source in `app_ptt_evaluate()` from the active flags in a fixed priority order on every evaluation, and push `App_Radio_SetTxSource()` and the audio routing each time.

### A19. Host PA bias words are accepted without bounds; torn I2C writes are dispatched

- **Status:** CONFIRMED for the missing validation; the torn-write trigger is PLAUSIBLE. **Severity:** low (host or bus-error trigger). This overlaps the host-protocol area.
- **Reported by:** Fable (L11), Astra (7).
- **Where:**
  - `App/app_hostlink.c:432-445`: raw 16-bit words go to RAM calibration and the DAC in any radio state.
  - `Devices/drv_pa_bias.c:41-48`: clamped only to 4095. The factory values quoted in the comment at `:16-18` are 3226/3958, already near full scale.
  - `Platform/bsp_i2c_slave.c:140-153`: payloads are dispatched also on BERR, ARLO and OVR.
  - `App/app_hostlink.c:810-811`: the receive image starts at 0xFF.
- **What is wrong and what happens:**
  - A bad or torn bias word can push the final-stage bias toward DAC full scale while keyed.
  - A first write of the PTT word that is cut after the low half leaves 0xFFFF in the upper half (bit masks at `app_hostlink.c:77-81`), which sets IPTT and CIVPTT.
- **Fix:**
  - Validate bias words against a plausibility window around the calibration and refuse changes while keyed.
  - Drop I2C transactions ending in BERR, ARLO or OVR, and require whole 32-bit words for the PTT and bias registers.

### A20. IAP entry does not force RX

- **Status:** CONFIRMED. **Severity:** low (unusual host action while keyed).
- **Reported by:** Fable (L8), Astra (12).
- **Where:**
  - `App/app_hostlink.c:323-327`: 100 ms delay in the main loop, then the jump.
  - `Platform/bsp_boot.c:107-136, 156-173`: DAC12 is reset by APB1L but the GPIOs survive the pulse.
- **What is wrong:** If 0x800A arrives while keyed, the audio ISR keeps publishing for the delays, PTT release cannot be serviced, and the PA and ACC lines stay in TX state into the bootloader. The bias DAC is meanwhile reset.
- **Fix:** Run the RF kill (see A7) before any delay in the IAP path.

### A21. PA bias enable is asserted from GPIO init until the host configuration arrives

- **Status:** PLAUSIBLE. The GPIO level is confirmed; the physical effect depends on whether PA_PWR_EN gates the drain supply. **Severity:** low.
- **Reported by:** Fable (L9), Astra (34).
- **Where:**
  - `Core/Src/gpio.c:68`: PF2 is driven low, and low means "bias on" (`Platform/bsp_board.c:68-71`).
  - The bias DACs are started at `App/app_main.c:106-107`.
  - PF2 is first driven high in `SetRadioMode(RX)` at host configuration (`App/app_radio_state.c:488-494`).
  - PA_PWR_EN is held low from `gpio.c:59`.
- **Effect:** Gate bias is applied with the PA supply off for the whole Linux boot, or indefinitely without a host.
- **Fix:** Drive PF2 high before configuring it as an output, and run the RX line sequence in `App_Radio_Init()`.
- **Bench test:** Measure PF2, the gate voltages and PA rail current from reset to host configuration.

### A22. Latching tuner relay state is assumed "off" at boot

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (35).
- **Where:**
  - `App/app_atu.c:862`: `tuner_on = false`.
  - `App/app_atu.c:925-928`: `SetOn(false)` returns early.
  - `Devices/drv_atu_relay.c:231-240`: the driver cache is correctly "unknown" (-1), but it is never consulted for that request.
- **Trigger and effect:** A reset while the tuner is engaged, followed by a host restoring ATU = off. The L/C network stays physically in line while both sides think the tuner is bypassed, so the TX goes through an unknown network. VSWR protection trips only at 25:1.
- **Fix:** Initialise `tuner_on` to unknown, or explicitly pulse the bypass relay once at init.

### A23. Retune while keyed: queued TX samples and band-voltage output are not blanked

- **Status:** PLAUSIBLE. **Severity:** low.
- **Reported by:** Astra (3).
- **Where:**
  - `App/app_radio_state.c:264-276, 389-392`: the mute affects future publishes only.
  - `Devices/drv_fpga.c:37`: 128-sample staging ring (2.7 ms).
  - The ALC look-ahead holds one more block.
  - `App/app_radio_rfpath.c:205-213`: the band-voltage PWM changes immediately, with no mute when the LPF does not change (for example 18.1 to 21.2 MHz).
- **Effect:**
  - Up to about 4 ms of old drive goes out at the new NCO frequency before the mute takes effect. If the LPF task runs in the same loop pass, this can overlap the reset phase.
  - An external amplifier's band input changes while ACC is keyed.
- **Fix:** Flush the staging ring (`rd = wr`) and the ALC delay line when muting for a retune. Gate band-voltage changes behind the same mute while keyed.
- **Bench test:** Retune across an LPF edge while keyed and capture RF and the PA3 band voltage.

### A24. TX mode change while keyed does not reselect the audio input

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (36).
- **Where:**
  - `App/app_radio.c:563-569`: the ISR adopts the new TX mode immediately.
  - `App/app_radio.c:508-527, 951-955`: the input is selected only at TX entry.
  - `App/app_radio_state.c:446-451`: `ApplyAudioConfig` is not called on a TX mode change.
- **Effect:**
  - USB to USB-D while keyed: the digital modulator runs from the microphone.
  - An unsupported mode outputs zeros (`App/SDR/sdr_tx.c:265-275`), which is safe.
- **Fix:** Re-run `audio_apply_tx_input()` when the TX mode changes in TX, or end TX on a mode change.

### A25. No envelope ramp or drain on TX-to-RX

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Fable (L3).
- **Where:** `App/app_radio.c:1125-1151`. `SetTxActive(0)` and `TxReset` are followed at once by the GPIOs.
- **Effect:** Releasing PTT mid-syllable gives a hard RF edge (splatter). The look-ahead block and the staging ring are discarded.
- **Fix:** Ramp the output over 2-5 ms and let the ring drain before `SetTxActive(0)`.
- **Bench test:** Spectrum of SSB PTT release under modulation.

### A26. ALC soft-start edges: first driven block at gain 0; zero-to-nonzero power change while keyed

- **Status:** PLAUSIBLE. **Severity:** low.
- **Reported by:** Fable (L7), Astra (23).
- **Where:**
  - `App/app_alc.c:1195-1207`: ramp steps per ADC scan.
  - `App/app_alc.c:1712-1718`: armed after the first block carrying drive.
  - `App/app_alc.c:1047-1058`: `SetPowerLimit(0)` sets `tx_ramp = 1`, `active = false`, `armed = false`.
- **Effect:**
  - On a normal key-down the first driven block is lost.
  - After 0 W to X W while keyed, one block may go out at ramp 1 before the ramp re-arms from 0, giving a step followed by a dip. The actual amplitude depends on the other layers.
- **Fix:** Re-initialise the ramp to 0 on any zero-to-positive setpoint transition, and arm before scaling the block.
- **Bench test:** RF envelope at key-down, and at a 0-to-5 W change while keyed.

### A27. Wattmeter correction uses an amplitude dB conversion on power

- **Status:** PLAUSIBLE. The arithmetic is confirmed; whether it is wrong depends on how the table was measured. **Severity:** low.
- **Reported by:** Astra (22).
- **Where:**
  - `App/app_tx_monitor.c:200-203, 323, 336, 352`: `Sdr_Db2Lin()` = 10^(dB/20) (`App/SDR/sdr_common.h:114-117`) multiplies watts.
  - Table: `app_tx_monitor.c:51-63`.
- **Effect:** If the table holds true power dB, each correction is applied at half strength (6 m: +1.05 dB instead of +2.11 dB). That error feeds the ALC regulation directly.
- **Fix:** Use 10^(dB/10) and re-fit the table against a reference meter, or document the table as amplitude dB.

### A28. ADC scan failures: no fast TX interlock; possible mixed-scan samples

- **Status:** CONFIRMED (bounded). **Severity:** low.
- **Reported by:** Astra (19, 20), Fable (L16).
- **Where:**
  - `Devices/drv_adc_mon.c:113-117`: DMA error is only counted.
  - `App/app_protect.c:579`: the code itself carries a `// TODO: maybe stop TX`.
  - `App/app_protect.c:300-318`: `Drv_AdcMon_Sample()` fails, which makes `pa_valid` false and forces RX. This runs only every 50 ticks (0.5 s), and it busy-waits up to 10 ms inside the TIM6 ISR.
  - `Devices/drv_adc_mon.c:74-87`: a single circular buffer is copied in the completion ISR.
- **Effect:**
  - If scans stop during TX, the ALC and VSWR protection run on stale data for up to about 0.5 s, then TX is inhibited until reboot (fail-safe).
  - A mixed forward/reflected scan needs about 26 µs or more of ISR latency at priority 1. It cannot trip VSWR (12 consecutive blocks are required) but can disturb one ALC update.
- **Fix:** Inhibit TX on a DMA error or on scan age over a few ms, checked in the TIM6 tick. Use a double buffer.

### A29. TX mute and settle deadlines are compared as absolute 32-bit milliseconds

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Fable (L6), Astra (44).
- **Where:** `App/app_radio.c:420-421, 1248-1256, 1235-1240` (`TxSettleRemainingFrames`).
- **Effect:**
  - Within the 120 ms before the 49.7-day wrap, a new mute that wraps compares as smaller and is dropped. That means no relay-settle mute, the unsafe direction, but the window is tiny.
  - After the wrap, a stale pre-wrap deadline mutes all TX until reboot (fail-safe).
- **Fix:** Use signed differences and an explicit "mute active" flag.

### A30. A calibration save blocks the main loop during TX

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (15).
- **Where:**
  - `Devices/drv_eeprom.c:49-76`: 8 pages, with 10 ms between pages.
  - Run from the main-loop host command (`App/app_hostlink.c:313-316`).
  - PTT release is evaluated in the main loop (`App/app_ptt.c:136-160`).
- **Effect:** A PTT release during a save is serviced about 70-80 ms late.
- **Fix:** Refuse or defer calibration saves while keyed.

### A31. While the PA-hot latch is set, TIM6 logs a warning and calls `ForceRx()` every 10 ms

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Gemini (2.4), Fable (L16).
- **Where:** `App/app_protect.c:673-676`.
- **Effect:** 100 log lines per second from ISR context for as long as the NTC is hot or invalid. An open NTC keeps this going forever, adding CPU and log-buffer load.
- **Fix:** Log and force RX on the rising edge, or only when the mode is TX.

### A32. Debug console calibration modes bypass the ALC globally

- **Status:** CONFIRMED. **Severity:** low (Debug builds only; `CMakeLists.txt:43-53`).
- **Reported by:** Fable (L17), Astra (45).
- **Where:**
  - `App/app_cal_tandem.c:53-58` and `App/app_cal_imd.c:75-80`: bypass is set on mode entry.
  - `App/app_alc.c:1583-1585`: the bypass return precedes the zero-power gate.
  - `App/app_alc.c:1024-1026`: power changes are dropped while bypassed.
- **Effect:** In these console modes an ordinary PTT transmits unregulated, even at 0 W.
- **Fix:** Scope the bypass to the calibration source only, and keep the zero-power gate in front of it.

---

### Rejected or corrected claims

1. **Gemini 9, "PendSV (priority 6) starves TIM6 protection and the hand-mic PTT EXTI3".** Rejected for area A.
   - The hand-mic PTT is PG6 on EXTI9_5 at priority 3 (`Core/Inc/main.h:173`, `Core/Src/gpio.c:241`), which preempts PendSV.
   - EXTI3 is the CW paddle ring at priority 1 (`gpio.c:235`).
   - PendSV is pended only from the RX audio path (`App/SDR/sdr_nr.c:448-451`) and is capped at 2 frames per entry (`:327`). It does not run during TX, so TX protection latency is unaffected.
   - Running PendSV above TIM6 is a documented choice (`Platform/bsp_pendsv.c:5-8`). Any RX-side latency belongs to the DSP area.
2. **Astra 14, "emergency de-key performs blocking I2C before disabling the PA".** Mostly rejected. Drive is removed first (`App/app_radio.c:1125`). The expander write (10 ms timeout, `Devices/drv_pca9535.h:31`) delays only the PA_PWR, bias and relay GPIOs, which switch with no drive. The real residue (ISR re-entrancy) is A9.
3. **Gemini 4 sub-claims.**
   - "Phase accumulates across all PTTs": it is reset on TX exit (`App/SDR/sdr_nbfm.c:131-144, 250-255`).
   - "Guaranteed infinite loop at about 2^26·π": unreachable, because the ISR starves long before that.
   - "IWDG about 13 s": it is about 32.8 s (`Platform/bsp_iwdg.h:6-9`).
   - The O(|phase|) finding itself stands (A4).
4. **Gemini 1 sub-claim, "a TX mode change while keyed transmits in an unsupported mode".** Rejected. An unsupported mode produces zeros (`App/SDR/sdr_tx.c:265-275`). The frequency part stands (A2).
5. **Gemini 5.3 and the Fable M5 aside, "a forced RX during a tune leaves `AtuTake` pending forever".** Rejected. The ATU window completes on scan count regardless of TX state, returning invalid gamma (`App/app_tx_monitor.c:178-195, 452-469`). Only an ADC stall or a relay I2C failure makes the tune unbounded (A10).
6. **Factual errors in otherwise valid findings.**
   - Gemini 3 quotes `App_Radio_DisableAudio()` and `Drv_PaBias_Off()` in the OFF branch. Neither exists in v1.2.4 (`App/app_radio.c:1210-1217`).
   - Gemini 2 cites a 50 ms I2C timeout; it is 10 ms.
   - Gemini 6 cites `DRV_HM_KEY_CW_RELEASE_MS = 1000`; no such constant exists.
   - Astra 13's "lost VSWR trip during TX entry" is not reachable, because a VSWR trip needs forward power in TX. The thermal variant self-heals within 10 ms (A9).

## B. Boot, calibration, power and host link

Scope: x6200_bb_fw v1.2.4, source tree `src-v1.2.4`. All paths below are relative to that root. Every entry was checked against the code, including callers, ISR or main-loop context and existing guards. Nothing was built or run.

Reviewer tags: Fable = fable-max.md, Astra = astra-max.md, Gemini = agy-argon-high.md.

Context used throughout:
- NVIC priorities (lower number wins): FPGA EXTI15_10 0; ADC DMA (DMA1_Stream7) 1; I2S DMA 2; SysTick 3; I2C2, I2C3 and USART2 5; PendSV 6; TIM6 8; I2C1 8.
  - Sources: `Core/Src/gpio.c:235-245`, `Core/Src/dma.c:47-62`, `Core/Src/i2c.c:241-321`, `Core/Src/tim.c:295`, `Platform/bsp_pendsv.c:8`.
- `Bsp_Irq_SaveLow()` masks priority 1 and below and leaves only priority 0 running (`Platform/bsp_irq.h:17-37`).
- TIM6 runs at 10 ms. It carries the protection tick, the charger policy and the power tick (`App/app_protect.c:752-770`).
- The IWDG is started by the bootloader: /256, RLR 0xFFF, about 32.8 s (`Platform/bsp_iwdg.h:6-9`). The application only reloads it, from the 1 s housekeeping task (`App/app_housekeeping.c:62-63`) and from the EEPROM and FPGA loops.

---

### B1. A failed boot read of the calibration lets a later save overwrite the factory calibration

- **Status:** CONFIRMED. **Severity:** high.
- **Reported by:** Astra (#9), Fable (M10, second bullet).
- **Where:**
  - `App/app_nvram.c:105-122`: marker error zeroes the shadow; a bus error leaves it partly read; neither is latched.
  - `Devices/drv_nvram.c:43-59` reads straight into the live shadow.
  - `Devices/drv_nvram.c:61-75` stamps the markers on any image.
  - `App/app_hostcmd.c:36-39` and `App/app_hostlink.c:315-318`: host command 0x8005 saves unconditionally.
  - `App/app_hostlink.c:432-445`: word 41 writes bias into the shadow.
  - `App/app_main.c:71`: the `App_Nvram_Init()` return value is ignored.
- **What is wrong:**
  - `Drv_Nvram_CalibRead()` reads directly into `s_calib`. On a bus error the struct is partly filled; on a marker error it is zeroed. No "calibration valid" state is kept.
  - `Drv_Nvram_CalibSave()` writes valid markers onto whatever the shadow holds.
  - So a transient I2C1 failure at boot, followed by any 0x8005 save, replaces the good EEPROM image. The new image is zeros or partial data with valid markers, and the marker check will accept it from then on.
- **Trigger and effect:**
  - Trigger: a NACK or timeout on I2C1 during `App_Nvram_Init()`, for example the EEPROM still in a write cycle after a warm reset, or a bus glitch. The user then adjusts bias in the host application, which sends word 41 and then 0x8005.
  - Effect: permanent loss of the per-unit data: FPGA calibration, S-meter offsets and the TX band table (all zero, so TX is refused everywhere). The bias words become the host-supplied values.
  - There is no second copy.
- **Fix:**
  - Read into a temporary buffer, validate it, then publish.
  - Keep `s_calib_valid`. Refuse 0x8005 while it is false, unless the host sends an explicit "initialise" command with a full image.
  - Retry the read a few times at boot, with a short delay.
  - Report "calibration invalid" to the host through telemetry.
- **Bench test:**
  - Use a sacrificial EEPROM.
  - Hold SDA low or disconnect the EEPROM during boot, then reconnect it.
  - Send word 41 and 0x8005, reboot, and compare a dump of 0x1000..0x11FA with the image taken before.

### B2. The calibration save has no integrity protection and is not atomic

- **Status:** CONFIRMED. **Severity:** high.
- **Reported by:** Fable (M10), Astra (#8), Gemini (#11; the trigger is wrong, see the rejected list).
- **Where:**
  - `Devices/drv_eeprom.c:49-78`: eight page writes, no read-back, no wait after the last page.
  - `Devices/drv_nvram.c:43-58`: the only check is two constant marker bytes.
  - `Devices/drv_nvram.h:33-37, 94-95`: the markers are at 0x1F9/0x1FA, in the last page.
  - `App/app_hostlink.c:317`: the save result is discarded.
  - `App/app_nvram.c:61-73` and `App/app_hostlink.c:272-285`: host writes land in the live shadow at any time, unvalidated.
  - `Devices/drv_pa_bias.c:12, 36-50`: oversized bias values are saturated to DAC full scale.
- **What is wrong:**
  - The 507-byte image is written in place, page by page, starting at 0x1000. The markers live in the last page.
  - If the save is cut short by power loss, an I2C1 error (see B6) or a watchdog reset, the old markers stay valid. The next boot then accepts a mix of new and old pages. A page cut during its internal write cycle can hold undefined bytes.
  - There is no CRC, no sequence number, no second copy and no verify read.
  - `Drv_Eeprom_Write()` returns right after the last page, so an EEPROM access within about 10 ms gets an address NACK. In this tree nothing accesses the EEPROM that soon, except a second 0x8005 sent at once, so the effect is a failed save that nobody reports.
- **Trigger and effect:**
  - Trigger: the battery is pulled, the power key is held, or B6 collides during the roughly 120 ms that a save blocks.
  - Effect: a mixed or garbage image that the marker check accepts.
    - Bias words 0x119/0x11B can become arbitrary. Values up to 0xFFFF are clamped to DAC code 4095, above every factory value.
    - The TX band table can become arbitrary.
  - The host never learns that a save failed.
- **Fix:**
  - Store two copies (A/B), each with a CRC32 and a sequence number. Write the inactive copy, read it back and verify it, then commit it by writing its header last.
  - At boot, choose the newest valid copy.
  - Poll for ACK, or wait tWR, after every page including the last one.
  - Return the save status to the host.
  - Put plausibility limits on bias and band fields, both on host writes and on load.
  - Before allocating the redundant copy, confirm that the EEPROM area is free in the OEM layout.
- **Bench test:**
  - Use a sacrificial unit.
  - Cut power at each page boundary of a save. A GPIO toggled before each page can trigger a supply switch.
  - Reboot and check what the firmware accepts.

### B3. Host PTT flags stay set when the host stops controlling the radio

- **Status:** CONFIRMED. **Severity:** high. TX consequences are shared with the TX agent; this entry covers host-link liveness.
- **Reported by:** Fable (M1), Astra (#16).
- **Where:**
  - `App/app_hostlink.c:452-509`: MTX, IPTT and CIVPTT are levels.
  - `App/app_hostlink.c:200, 256`: every read or write counts as host life.
  - `App/app_power.c:77-91, 114-116, 143-145` and `Platform/board_config.h:47-49`: 3 s idle, 10 s grace, 180 s countdown.
- **What is wrong:**
  - Host PTT bits are stored as levels, and nothing clears them when the host stops refreshing them.
  - The only liveness check is the auto power-off. Any I2C frame resets it, including telemetry reads from an unrelated process.
- **Trigger and effect:**
  - Case 1: the process that set CIVPTT crashes while another process keeps polling telemetry. The radio transmits until the PA temperature latch trips, with no time limit.
  - Case 2: all host traffic stops. The radio transmits for about 193 s, then the power-off runs.
- **Fix:**
  - Add a host-TX lease: PTT bits must be re-sent, or a dedicated keepalive word written, every N ms, and are cleared on expiry.
  - Add a TOT.
  - Count only writes to the command block as control liveness.
- **Bench test:** key with CIVPTT into a dummy load, kill the host CAT process while keeping telemetry polling, and time how long the carrier stays on.

### B4. Charger: the hardware voltage limit is above the software stop, and there is no current-based termination

- **Status:** PLAUSIBLE; it depends on the cell chemistry. **Severity:** medium (high if the pack uses 4.20 V cells).
- **Reported by:** Fable (M16).
- **Where:**
  - `Devices/drv_charger.h:41-42`: 512 mA, 8704 mV, which is 4.352 V per cell.
  - `Devices/drv_charger.c:233-243` and `App/app_protect.c:249-251`: 8704 mV is rewritten on every allow.
  - `Platform/board_config.h:63-64, 101-105`: OV 4250, release 4200; taper 4150/4200.
  - `App/app_protect.c:153-178`: policy.
  - `App/app_protect.c:134-148`: when the per-cell readings are zero, each cell is taken as batt/2.
- **What is wrong:**
  - The bq24725 is host-controlled and does not terminate charge on its own. The firmware never terminates on current.
  - With the adapter attached, the pack is charged to the 4.25 V/cell OV latch, inhibited, released at 4.20 V and charged again. It is held between 4.20 and 4.25 V for as long as the radio is on.
  - The only hardware backstop is CV at 4.352 V per cell.
  - In the batt/2 fallback, cell imbalance is invisible: one cell can sit above 4.25 V while the average reads below it.
- **Trigger and effect:**
  - Normal operation from an adapter: a 4.20 V Li-ion pack is held at its upper limit indefinitely, which shortens its life.
  - With a gauge that reports a plausible but wrong voltage, or an imbalanced pack in fallback, the charge stops only at 8.704 V for the whole pack.
- **Fix:**
  - Confirm the cell type with Xiegu or the pack label.
  - Set the CV to the real end-of-charge voltage (8400 mV for 4.20 V cells).
  - Terminate when current falls below C/10 to C/20 at CV, and recharge only below about 4.10 V per cell.
  - In the batt/2 fallback, lower the OV threshold or inhibit charging.
- **Bench test:** with the radio on and the adapter attached for 12 h, log cell1, cell2 and pack voltage plus charge current from the gauge. Measure the pack voltage at the connector with a DMM.

### B5. The asynchronous charger OPTION write can record the wrong inhibit state

- **Status:** PLAUSIBLE; it depends on timing. **Severity:** medium (bounded by the charger's 44 s SMBus watchdog).
- **Reported by:** Astra (#26).
- **Where:**
  - `App/app_protect.c:224-236`: the completion handler records `s_inhibit_desired` as it is when the write completes.
  - `App/app_protect.c:255-256`: the request uses the value at the time the write started.
  - `App/app_protect.c:277-280`: no write is made when the record says INHIBITED.
  - `Devices/drv_charger.c:360-370`.
  - Priorities: I2C2 at 5 preempts TIM6 at 8, and PendSV at 6 can delay TIM6.
- **What is wrong:**
  - Suppose an "allow" OPTION write is in flight and `evaluate()` flips `s_inhibit_desired` to true.
  - On completion the handler records `s_inhibit_written = INHIBITED` while the device is set to ALLOWED.
  - Every later `apply_start()` sees desired == written and writes nothing.
  - Separately, `apply_write_done()` moves to the next step even when a CURRENT or VOLTAGE write failed, so OPTION=allow can follow a failed taper write. That case heals at the next 0.5 s burst.
- **Trigger and effect:**
  - Trigger: a cell-OV, temperature or user-disable decision lands during the roughly 0.4 ms OPTION transfer. The window is widened when TIM6 is delayed (PendSV NR task) between `service_io()` and `evaluate()`.
  - Effect: charging continues after a trip until the bq24725 watchdog expires. No CURRENT or VOLTAGE refresh is sent while inhibited, so the watchdog suspends charge within 44 s.
- **Fix:**
  - Capture the requested inhibit value per transaction and record exactly that value.
  - After completion, compare it with the current desired value and re-queue if they differ.
  - Abort the plan towards inhibit if any step fails.
- **Bench test:**
  - Instrument the firmware: force `s_inhibit_desired=true` from the I2C2 completion of the OPTION write.
  - Read ChargeOption back over SMBus with a logic analyser, and log the firmware's `s_inhibit_written`.

### B6. Power-off phase 0 writes the EEPROM over I2C1 from the TIM6 ISR

- **Status:** CONFIRMED. **Severity:** medium.
- **Reported by:** Fable (M3, last bullet), Gemini (#3, last paragraph).
- **Where:**
  - `App/app_power.c:42-64`, called from `App_Power_Tick()` in TIM6 (`App/app_protect.c:764`).
  - `App/app_nvram.c:54-59`, `Devices/drv_eeprom.c:38-78`, `Platform/bsp_i2c_bus.c:182-216`.
- **What is wrong:**
  - I2C1 is shared with blocking main-loop users: codec, PCA9535 expanders, clock generator and calibration saves.
  - `poweroff_phase0()` calls `App_Nvram_ChargeSave()` in the ISR. Only I2C2 is aborted first (line 45); I2C1 is not.
  - If the tick preempts a main-loop I2C1 transfer, HAL returns busy. The NVPARAM save then fails and is only logged.
  - If the tick lands in the 10 ms gap between two calibration pages, the main loop's next page gets a NACK and the calibration save stops part-way (feeds B2).
  - `__HAL_LOCK` is not atomic, so a preemption at the wrong instruction can also corrupt the main-loop transfer.
- **Trigger and effect:**
  - Trigger: a power-key hold, the auto-off or a 0x8009 command while the main loop is on I2C1.
  - Effect: the charger enable/disable preference is not stored, so the bootloader's off-state charge loop uses the previous setting. Charging the user disabled can resume when off.
  - Effect when a calibration save is in progress: a partial calibration image.
- **Fix:**
  - Run phase 0 from the main loop: set a flag in TIM6 and do the work in a scheduler event, with a TIM6 timeout fallback.
  - Or take an I2C1 ownership flag that the ISR checks, and retry from the settle phase.
  - Do not start power-off while a calibration save is running; defer the save instead.
- **Bench test:** toggle charging off, then trigger power-off while forcing continuous I2C1 traffic (for example ATU relay stepping). Read NVPARAM 0x2000 afterwards.

### B7. The I2C slave dispatches truncated frames, so a word can be half-updated

- **Status:** CONFIRMED. **Severity:** medium.
- **Reported by:** Astra (#7), Fable (L10).
- **Where:**
  - `Platform/bsp_i2c_slave.c:140-160`: BERR, ARLO and OVR are dispatched like AF.
  - `Platform/bsp_i2c_slave.c:112-124`.
  - `App/app_hostlink.c:262-269, 769-787, 810-811`: the block is seeded 0xFF and every changed word is dispatched.
  - `App/app_hostlink.c:432-445` (bias) and `:452-509` (PTT bits).
  - `Devices/drv_pa_bias.c:36-50`: values are saturated to 4095.
- **What is wrong:**
  - The comment justifies dispatching on AF, which is the legitimate short write. BERR and ARLO mean the frame is corrupt, yet the bytes received so far are written into the command block.
  - The task then applies any word that differs from the shadow.
  - On the first write of a word, the untouched bytes are 0xFF. Later, they are the old value.
  - I2C3 has clock stretching enabled (`Core/Src/i2c.c:137`), so OVR is unlikely. BERR is realistic: Linux i2c bus recovery after a host timeout issues clock pulses and a STOP mid-frame.
- **Trigger and effect:**
  - Bias word 41: if only its low half arrives on the first write, `bias_final` = 0xFFFF and DAC final gets 4095. The value is also copied into the calibration shadow, and a later 0x8005 saves it.
  - Word 12: if only its low half arrives on the first write, the upper half is 0xFFFF. That sets IPTT, CIVPTT and the bias-off bits.
  - On later writes, a frequency word can become half old and half new.
- **Fix:**
  - Dispatch only on AF/STOP. Discard the frame on BERR or ARLO.
  - Accept only whole, aligned 32-bit words.
  - Range-check bias (0..4095 and a plausibility window) before both the DAC write and the shadow write.
- **Bench test:** with a bus master such as an FT232H, write 2 of the 4 bytes of word 41 to 0x00A4, then force a misplaced STOP. Read the DAC outputs (PA4, PA5) with a DMM, with PA power off.

### B8. Extended host page: the receive image is not seeded, and writes made while the page is closed are lost

- **Status:** CONFIRMED. **Severity:** medium.
- **Reported by:** Fable (M12), Astra (#41), Gemini (#7).
- **Where:**
  - `App/app_hostlink_ext.c:59`: `s_cmd_words_rx` is zero-filled by the startup code (`startup_stm32h725xx.s:97-108`).
  - `App/app_hostlink_ext.c:280-287`: only the shadow is set to 0xFF.
  - `App/app_hostlink_ext.c:264-276`: the shadow is updated before the closed-page check.
  - `App/app_hostlink_ext.c:240-255`: magic is handled before commands, and the page never closes.
  - `App/SDR/sdr_agc.c:413`: the AGC noise delta defaults to 16 dB.
- **What is wrong:**
  - After the magic is written, the first write to any single word makes all other words differ from the 0xFF shadow. They are dispatched with value 0. The handlers' 0xFFFFFFFF "not set" guards never apply.
  - Effects of the zero dispatch:
    - CESSB off at 0 dB and CW peak off.
    - Stream mode set to default and audio routes cleared.
    - Demod tap set to raw and telemetry profile set to 0.
    - AGC noise delta set to 0 dB instead of 16 dB.
    - Word 0 (TX filter, no guard) is rejected by `Sdr_Tx_SetFilterFreq()`.
  - Words written while the page is closed update the shadow, so re-sending the same value after the magic is ignored.
  - Commands and magic received in the same task run are processed magic first. Commands written before the magic are therefore accepted in that case.
- **Trigger and effect:** a layout-1 host writes only the telemetry profile. RX gets about 16 dB less AGC noise margin, and the other features are silently reset. A host that writes words before the magic loses those values.
- **Fix:**
  - `memset(s_cmd_words_rx, 0xFF, ...)` in `App_HostLinkExt_Init()`.
  - Update the shadow only when the page is open, or discard writes to 0x4100.. at receive time while the page is closed.
  - Track dirty words per word instead of diffing the whole block.
  - Add a guard for word 0.
- **Bench test:** write the magic, then only word 6. Read the AGC behaviour and the CESSB state from the debug log, or from the telemetry noise floor.

### B9. Firmware-update (IAP) entry does not put the radio in a safe state, and it blocks for about 1.2 s

- **Status:** CONFIRMED. **Severity:** medium. The state of the TX outputs is also covered by the TX agent.
- **Reported by:** Fable (L8), Astra (#12, IAP part).
- **Where:**
  - `App/app_hostlink.c:323-327`.
  - `Platform/bsp_boot.c:107-210`:
    - 109: 100 ms delay.
    - 119-121: the PMIC hook.
    - 131-136: DMA clocks gated, then a 1000 ms delay.
    - 41-43, 154-169: GPIO is not reset.
- **What is wrong:**
  - 0x800A is accepted in any radio mode.
  - The main loop is blocked for about 1.2 s with interrupts running. During that time PTT, relay sequencing and the IWDG kick do not run.
  - The I2S and ADC DMA are stopped by clock gating at about 200 ms. TIM6 keeps running and spends 10 ms busy-waiting for an ADC scan in each burst.
  - GPIOs keep their state into the bootloader: PA_PWR_EN, PA_BIAS_EN, T/R relays and ACC_TRX.
- **Trigger and effect:** an update started while the radio is keyed, for example with a host PTT left set (B3). The T/R relays and an external amplifier's ACC_TRX stay keyed through the whole flash process, unless the bootloader drives those pins.
- **Fix:**
  - Refuse IAP unless the radio is in RX or OFF, or force RX and wait for the relay sequence to finish.
  - Drive the PA, bias, relay and ACC lines to their RX levels with direct register writes immediately before the jump.
- **Bench test:** key into a dummy load, send 0x800A, and scope PA_PWR_EN (PB4), ACC_TRX (PF14) and RF_TX_RELAY (PF4) through the hand-off and the bootloader.

### B10. Boot continues after critical init failures, and nothing records whether TX is safe to enable

- **Status:** CONFIRMED. **Severity:** medium. The TX gating itself is shared with the TX agent.
- **Reported by:** Astra (#11), Fable (M6).
- **Where:** `App/app_main.c`:
  - 71: NVRAM result ignored.
  - 77-90: FPGA failure is logged only.
  - 105: `App_Periph_Init()` result ignored (PCA9535 and ADC init, `App/app_periph.c:31-41`).
  - 106: bias.
  - 116: `App_Protect_Init()` result ignored; it returns -1 if TIM6 does not start (`App/app_protect.c:816-819`).
- **What is wrong:**
  - `Devices/drv_pa_bias.c:95-105`: on a hardware revision above 1, the bias DACs are never started, and `Drv_PaBias_IsEnabled()` has no caller.
  - If TIM6 fails to start, protection, charger policy, power-key emergency-off and auto-off are all dead. The charger then falls back to its 44 s SMBus watchdog.
  - The ADC init failing is fail-safe: PA NTC data goes invalid and latches TX inhibit.
  - The other failures leave TX enabled.
- **Fix:**
  - Keep one TX-ready latch. It requires the FPGA version read, bias enabled, PCA9535 init, ADC scans, the TIM6 tick and valid calibration (B1).
  - Check the latch in `App_Radio_SetRadioMode(TX)`.
  - Report the failure reason in the base-info or telemetry block.
- **Bench test:** strap BOARD_DETECT to revision 2, or stub the TIM6 start to fail, and try to key.

### B11. ADC monitor DMA: errors are never recovered, and an overrun can shift the channel order

- **Status:** CONFIRMED (no recovery); PLAUSIBLE (channel shift). **Severity:** medium.
- **Reported by:** Astra (#19), Fable (L16; section 6 lead on overrun rotation).
- **Where:**
  - `Devices/drv_adc_mon.c:113-117`: the error callback only counts.
  - `Devices/drv_adc_mon.c:101-104, 136-139`: the OVR flag is cleared without resynchronising.
  - `Devices/drv_adc_mon.c:62-72`: a 10 ms busy-wait, called from TIM6 (`App/app_protect.c:307`).
  - `App/app_protect.c:571-580`: the diagnostics only log ("TODO: maybe stop TX").
  - `Core/Src/adc.c:53-59`: circular DMA, `ADC_OVR_DATA_PRESERVED`.
- **What is wrong:**
  - A DMA transfer error disables the stream. Scans stop for good: TX is latched off through the PA NTC path, which is fail-safe, but only within the next 0.5 s burst. Until then, forward and reflected readings are stale.
  - After the stop, every burst busy-waits 10 ms in the TIM6 ISR.
  - With OVRMOD=0, an overrun blocks DMA requests until OVR is cleared. Conversions continue meanwhile, so the DMA write index can end up offset from the sequence rank. The 6-entry buffer is then rotated: PA NTC, VEXT, FWD and REF read the wrong channels until reboot.
- **Fix:**
  - On an error or overrun: stop the ADC, restart DMA from rank 0, and discard one scan.
  - Inhibit TX immediately on a DMA error or a scan age above about 2 ms, instead of waiting for the burst.
  - Do not busy-wait in the ISR; use the scan counter instead.
- **Bench test:**
  - Force an overrun by stalling DMA1 in a debug build: halt the core at a breakpoint for more than 30 µs with the ADC running.
  - Check whether the `s_scan[]` values move by one channel: VEXT should read about 12-13 V on an adapter.

### B12. A USART2 TX DMA error stops all stream output for good

- **Status:** CONFIRMED. **Severity:** medium (functional; recovered by reboot).
- **Reported by:** Astra (#43), Gemini (#12), Fable (L14).
- **Where:**
  - `Platform/bsp_uart.c:238-274`: an AUX DMA error is classed as RX, so `tx_done` is never called.
  - HAL `UART_DMAError` ends both the TX and RX transfers (`Drivers/STM32H7xx_HAL_Driver/Src/stm32h7xx_hal_uart.c:3838-3866`).
  - `App/app_stream.c:85, 260, 275-281, 294-296`: `s_busy` is cleared only by `stream_tx_done()`.
- **What is wrong:** USART2 also transmits by DMA (DMA1_Stream1, `Core/Src/usart.c:315`). After a TX DMA error the RX restart runs, but the stream's busy flag stays set. Every later frame is dropped and counted in `tx_drops`.
- **Second, minor point (PLAUSIBLE, low):** the RX event handler (`bsp_uart.c:199-223`) can deliver the full 256-byte DMA buffer twice. This needs a half-transfer event serviced at exactly NDTR == 256 after an IDLE event at an offset x, followed by the transfer-complete event.
- **Trigger and effect:** a transfer error on DMA1_Stream1 permanently stops spectrum, telemetry and audio to the host.
- **Fix:** keep TX and RX error handling apart. Use `gState` / `RxState`, or check for DMAT, to decide which transfer failed, and complete a failed TX once with an error status.
- **Bench test:** in a debug build, set a TX DMA source address in an invalid region once, and check that streaming resumes.

### B13. Gaps in charge-policy ordering and inputs

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (#25, #27, #28), Fable (M16, bullets 2-3).
- **Where:**
  - `App/app_main.c:58` → `App/app_power.c:178`: the charger is programmed (512 mA / 8704 mV, inhibit bit left as found) before NVPARAM is read (`app_main.c:71-74`) and before the first protection burst (`app_main.c:116`). The gap is the FPGA and DSP init, typically hundreds of ms.
  - `App/app_protect.c:272-276`: the UNSYNCED plan writes WATCHDOG, CURRENT and VOLTAGE before OPTION.
  - `App/app_protect.c:376-401`: a failed burst (with `s_fail_streak` < 3) still advances `s_charge_allow_samples`, and the decision uses latches computed from the previous snapshot. `evaluate()` runs after `service_io()` (`:758-761`).
  - `App/app_protect.c:175-178` against `docs/protection.md:74-75, 111`: `s_dc_in_low` does not inhibit charging, although the documentation says it does.
- **Effect:** short windows of charging, of the order of ms to about 1 s, before the policy has run. Charging can also be allowed after one fresh sample plus one stale sample. These are small by themselves, but they add to B4 and B5.
- **Fix:**
  - Assert inhibit first in `Drv_Charger_Init()` and in the UNSYNCED plan.
  - Count only fresh, successful bursts toward allowing charge, and reset the counter on failure.
  - Run the latch update before `finish_burst()` decides.
  - Add `s_dc_in_low` to `charge_inhibit_now()`, or correct the documentation.
- **Bench test:** boot with the adapter attached, NVPARAM chge=0 and a warm pack. Log the charger current on a shunt from reset to the first TIM6 apply.

### B14. A calibration save blocks the main loop and is allowed during TX, and its snapshot is not coherent

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (#15, #10).
- **Where:**
  - `Devices/drv_eeprom.c:49-78`: 8 pages with 7 × 10 ms delays.
  - `App/app_hostlink.c:315-318`.
  - `Devices/drv_nvram.c:67`: the 507-byte struct is copied without masking, while the I2C3 ISR can write it through `App_Nvram_CalibWrite()` (`App/app_nvram.c:61-73`).
- **Effect:**
  - About 100-130 ms with no scheduler: PTT release, relay sequencing and the host block are delayed. This also applies while transmitting.
  - A host calibration write that lands during the copy, a window of microseconds, can save a mix of old and new data.
- **Fix:**
  - Refuse or defer 0x8005 in TX.
  - Take the copy under `Bsp_Irq_SaveLow()`.
  - Make the page writer a state machine.
- **Bench test:** scope PTT release against PA_PWR_EN with 0x8005 sent during TX.

### B15. FPGA interrupt registration order, and the clock-recovery retry, race the FPGA ISR

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (#33).
- **Where:**
  - `Core/Src/gpio.c:221-225, 244-245`: PE10 EXTI is enabled at priority 0 before registration.
  - `Platform/bsp_exti.c:40-42`: the pin is published before `fn`.
  - `Platform/bsp_exti.c:61-63`: `fn` is called with no NULL check.
  - `Devices/drv_fpga.c:897` registers even after a failed probe.
  - `App/app_main.c:81-86`: the retry re-runs `Drv_Fpga_Init()`, which resets `s_state`, `s_raw` and `s_tx` and runs the GPIOE walk test (`drv_fpga.c:846-882`).
  - `Devices/drv_fpga.c:1139-1165`: `Drv_Fpga_Service()` drives the same bus.
- **What is wrong:**
  - Once the retried clock generator starts the FPGA, PE10 ticks arrive at 48 kHz. `Drv_Fpga_Service()` from the first registration then interleaves with the second init's walk test and state reset, so the retry can fail spuriously or start with corrupted state.
  - Separately, a tick between `pin` and `fn` being stored calls through a NULL pointer. The window is a few instructions.
- **Fix:**
  - Disable EXTI15_10 during init and registration.
  - Store `fn` and `ctx` before `pin`, with a barrier.
  - Register only after a successful probe.
- **Bench test:** delay the clock generator start so that the first probe fails, and check whether the retry passes.

### B16. ADC scan copy can mix two scans

- **Status:** PLAUSIBLE; it depends on ISR latency. **Severity:** low in this area (the SWR consequence is TX's).
- **Reported by:** Astra (#20).
- **Where:**
  - `Devices/drv_adc_mon.c:25-27, 74-87`: one 6-entry circular buffer, copied in the completion ISR while the next scan is overwriting it. The channel interval is about 26 µs.
  - Priority-0 FPGA service and `Bsp_Irq_Save()` sections can delay the ISR.
- **Fix:** double-buffer (12 entries with half/full callbacks), or check DMA NDTR before and after the copy.
- **Bench test:** measure the worst-case entry latency of DMA1_Stream7 with a GPIO toggle during TX and the NR task.

### B17. PA_BIAS_EN is asserted from GPIO init until the host configures the radio

- **Status:** PLAUSIBLE. **Severity:** low.
- **Reported by:** Fable (L9), Astra (#34).
- **Where:**
  - `Core/Src/gpio.c:68, 169-174`: PF2 is driven low.
  - `Platform/bsp_board.c` `Bsp_Board_SetPABias`: low = bias on.
  - `App/app_main.c:106-107`: the DACs are loaded with the calibrated bias.
  - The first RX line sequence comes only via host configuration (`App/app_radio_state.c:491-493`).
  - PA_PWR_EN is low during this time (`gpio.c:59`).
- **Effect:** depends on whether the bias network draws current, or stresses the gate, with the drain supply off. It could last indefinitely if Linux never configures the radio.
- **Fix:** initialise PF2 high in `MX_GPIO_Init`, and run the RX line sequence in `App_Radio_Init()`.
- **Bench test:** measure the PA gate voltages and the 13.8 V input current from reset until the host connects.

### B18. Tick wrap after 49.7 days

- **Status:** CONFIRMED. **Severity:** low (fail-safe).
- **Reported by:** Fable (L6), Astra (#44).
- **Where:** `App/app_radio.c:420-421, 1248-1255, 1262-1264`: absolute `>` comparisons.
  - Everything else checked is wrap-safe: the scheduler (`App/app_scheduler.c:77`), the PCA9535 (`Devices/drv_pca9535.c:197`) and the ATU (`App/app_atu.c:163`).
- **Effect:**
  - After the wrap, a stale pre-wrap `s_tx_mute_until_ms` mutes TX output for up to 49.7 days, and new mutes cannot replace it.
  - In the last 120 ms before the wrap, a relay mute is lost.
- **Fix:** keep an active flag and compare `(int32_t)(until - now) > 0`.
- **Bench test:** in a debug build, start `uwTick` at 0xFFFF0000.

### B19. Watchdog coverage depends on an unverified bootloader configuration

- **Status:** PLAUSIBLE. **Severity:** low. Fault-handler TX state belongs to the TX agent.
- **Reported by:** Fable (M2, §5 item 13), Gemini (bench item 3).
- **Where:**
  - `Platform/bsp_iwdg.h:6-23`, `App/app_housekeeping.c:62-63`.
  - `Core/Src/stm32h7xx_it.c:99-154` and `Core/Src/main.c:238-247`: the fault handlers spin.
- **What is wrong:**
  - The application never checks that IWDG1 is running or what its period is.
  - The only regular kick is a main-loop task, so a stalled TIM6 is not detected. When TIM6 stops, the power key, auto-off and charger policy stop with it.
  - In a fault spin, the power key does not work for up to 32.8 s.
- **Fix:**
  - At boot, read IWDG1->PR and RLR, or the `FLASH->OPTSR` IWDG_SW bit, and log the result.
  - Kick only when both the main loop and the TIM6 tick have checked in since the last kick.
- **Bench test:** read IWDG1 PR, RLR and SR over SWD after boot, and time a deliberate `while(1)` in the main loop.

### B20. Host writes wrap at region ends, and only one host command can be pending

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Gemini (#13), Fable (L10), Astra (#42).
- **Where:**
  - `App/app_hostlink.c:264-266, 272-285`: the calibration window wraps to offset 0.
  - `App/app_hostlink_ext.c:102-105`.
  - `App/app_hostlink.c:288-296, 795-802`: one slot.
- **Effect:**
  - An over-long write wraps into word 0 of the block. In the base block word 0 has no handler; in the extended page it is the TX filter.
  - A write longer than 216 bytes (the buffer allows 518) wraps further, into VFO words.
  - A second command sent before the main loop runs replaces the first. For example, 0x8005 followed by 0x8009 loses the save.
- **Fix:** truncate at the region end instead of wrapping, and queue commands (4 entries) or report busy.

### B21. PendSV (the NR task) has a higher priority than TIM6

- **Status:** PLAUSIBLE. **Severity:** low in this area.
- **Reported by:** Gemini (#9; partly wrong, see the rejected list).
- **Where:** `Platform/bsp_pendsv.c:5-14` (deliberate, documented), `Core/Src/tim.c:295`.
- **Effect:** the power tick, the charger policy and the protection evaluation are delayed by the length of an NR burst (up to 2 frames of NN inference). The I2C2 completions (priority 5) still run.
- **Fix:** measure first. If a burst can exceed a few ms, move TIM6 above PendSV, or split `nr_task()`.
- **Bench test:** toggle a GPIO in PendSV and TIM6 and record the maximum TIM6 latency with NR on.

### B22. The fuel gauge SHDN bit set at power-off is never cleared

- **Status:** PLAUSIBLE. **Severity:** low.
- **Reported by:** Fable (§6 lead).
- **Where:** `Devices/drv_gauge.c:117-125`; `Devices/drv_gauge.c:112-115` (init only probes).
- **Effect:**
  - If the MAX172xx is still in shutdown at the next boot, gauge reads fail. Data becomes invalid: charging is inhibited and, on battery, auto-off is armed.
  - This depends on how the part leaves shutdown, and on whether the bootloader handles it.
- **Fix:** at init, clear Config.SHDN, or issue the documented wake sequence, if the probe fails or SHDN is set.
- **Bench test:** power off, then on with and without the adapter, and read Config (0x1D) at boot.

### B23. The clock generator output-config mask drops bit 3

- **Status:** PLAUSIBLE. **Severity:** low.
- **Reported by:** Fable (L16).
- **Where:** `Devices/drv_clockgen.c:71-73`: mask 0xF3 against `CLOCKGEN_OUT_PWR_3V3` = 0x18. The write sets bit 4 only; bit 3 keeps its previous value.
- **Effect:** none if the 5P49V6965 treats 1x as 3.3 V or the reset value has bit 3 set. Otherwise the output level is wrong.
- **Fix:** mask 0xFB (or 0xFF) to match the fields actually written.
- **Bench test:** read back registers 0x60-0x6F after init.

### B24. Debug console: the bias "save" only updates RAM

- **Status:** CONFIRMED. **Severity:** low (Debug builds only, `CMakeLists.txt:43-53`).
- **Reported by:** Astra (#46), Fable (L17).
- **Where:** `App/app_cal_bias.c:126-130`: `App_Nvram_CalibSetBias()` changes only the shadow, prints "Saved to NVRAM", and then falls through into the `'p'` case.
- **Fix:** call the persistent save and print its result.

---

### Rejected or corrected claims

- **Gemini #13, "the wrap corrupts slot 0 = VFOA_FREQ":** VFOA is word 1 (`App/app_hostlink.c:97`). Word 0 has no handler (`:719-753`).
  - In the extended page, word 0 is the TX filter. The magic is a separate 8-byte register at 0x4000 (`App/app_hostlink_ext.c:19, 48-50, 90-97`).
  - The wrap mechanism itself is kept in B20.
- **Gemini #13, "a repeated-START read drops the preceding write payload":** not a defect. The host protocol writes a 2-byte register address and then reads. `slave_on_read_addr()` latches the register from those bytes (`Platform/bsp_i2c_slave.c:66-73`), and there is no write-then-read-with-payload use.
- **Gemini #11, trigger "App_Nvram_SaveTask writes nvparam then calib back to back" (`app_nvram.c:261-290`):** no such function exists. `App/app_nvram.c` ends at line 140, and nothing in the tree accesses the EEPROM within tWR of a write. The missing final tWR is kept in B2 as a minor sub-point.
- **Gemini bench item 3, "BOARD_IWDG_TIMEOUT_MS = 13100":** no such symbol. The IWDG is /256 with RLR 0xFFF, about 32.8 s (`Platform/bsp_iwdg.h:6-9`).
- **Gemini #9, "EXTI3 hand-mic PTT is at priority 6 and is blocked by PendSV":** EXTI3 is priority 1 (`Core/Src/gpio.c:235`). The remaining TIM6 point is kept in B21.
- **Gemini #7 details:** "magic word 0 = 0x58363245" is wrong; the magic is "R2RFE_FW" at 0x4000. The AGC default is at `sdr_agc.c:413`, not `:61`. The finding itself stands as B8.
- **Fable §6 lead, telemetry external-voltage field wraps:** it does not. The maximum is 19800 mV / 100 = 198, which fits in a uint8 (`App/app_telemetry.c:183`, `Devices/drv_adc_mon.h:44`).
- **Fable §6 lead, I2C2 reads use STOP+START instead of a repeated START:** no defect shown. The charger and gauge reads work at init with read-back (`Devices/drv_charger.c:176-243`), and both parts keep their register pointer.
- **Fable §6 lead, PMIC comment and code disagree:** the comments at `Devices/drv_pmic.c:84-106` match the tables as read. Cosmetic at most.
- **Astra #41 hint that `.ram_d1_bss` might be uninitialised:** startup zero-fills it (`startup_stm32h725xx.s:97-108`). The receive image is zero, not garbage, and B8 stands as described.

## C. DSP, receive and spectrum

Verification of the three AI reviews (Fable = fable-max.md, Astra = astra-max.md, Gemini = agy-argon-high.md) against x6200_bb_fw v1.2.4. All references are relative to `src-v1.2.4/`. Read-only static check: nothing was built or run, and all timings come from the constants in the code. Calling context used below: the FPGA PE10 tick runs at priority 0, the I2S DMA callback (`radio_block_cb`, all RX/TX DSP) at 2, PendSV (NR) at 6 and TIM6 (protection) at 8. `App_Event_*` callbacks are dispatched later, from the main loop (`App/app_event.c:220-235`).

### Background: DSP state across PTT, and when the CESSB "cfg event" fires

The factual answer:

- `App_Event_NotifyTxCfg` has exactly two callers:
  - `publish_initial_blocks()` (`App/app_radio_state.c:169`), at boot from `App_RadioState_Init()` (`:229`) and again on the host-configuration bring-up edge (`:494`);
  - `App_RadioState_Apply()` (`:411-417`), only when the committed TX modulation changes (`new_tx_mode != old_tx_mode`, where TX mode is the inactive VFO's mode in split).
  
  It never fires on PTT. `App_Radio_SetRadioMode()` publishes only `App_Event_NotifyRxTx` (`App/app_radio.c:1236`).
- CESSB subscribes only to TxCfg (`App/SDR/sdr_cessb.c:190`). `on_tx_cfg()` (`:127-140`) also ignores events whose mode equals the cached mode, so the state is reset only:
  - on a real TX-mode change;
  - on a TX band change (`Sdr_Cessb_SetBand()`, applied at `:277-284`);
  - on an off-to-on enable (`:272-274`).

  The CESSB delay line, its 129-tap correction FIRs and its NCO are **not cleared at PTT**.
- What *is* cleared per PTT:

  | State | Where it is cleared | When |
  |---|---|---|
  | TX HPF, LPF1 and LPF2 | `reset_bpf()` (`App/SDR/sdr_tx.c:135-149`) | Flag set on TX->RX, applied on the first block of the next over |
  | Compressor | `reset()` in `App/SDR/sdr_compressor.c:140-149` | Directly in the main loop on TX->RX |
  | SSB Hilbert/sideband state | `App/SDR/sdr_ssb.c:208-226, 273-278` | Flagged on every RX/TX edge |
  | NBFM pre-emphasis and phase | `App/SDR/sdr_nbfm.c:131-144, 250-255` | When leaving TX |
  | TXIN/PLAY/mic resamplers | `App/app_radio.c:1230-1233` | On every mode change |

  Not cleared at PTT:
  - CESSB;
  - the 12->24->48 kHz TX IQ interpolators, which are reset only when the input rate changes (`App/SDR/sdr_resample.c:385-388`);
  - the mic EQ;
  - NR (RX side, see C10).
- Memory against the mute. CESSB runs at 12 kHz:
  - its delay line is 64 samples = 5.33 ms at full amplitude;
  - its correction FIR spans 128 samples = 10.67 ms, with small taps at the ends;
  - the two interpolators add 20 samples at 12 kHz and 18 at 24 kHz, about 2.4 ms.

  Old-over content can therefore reach the 48 kHz output for up to about 13.1 ms after the first TX block: full-amplitude residue for about 7.7 ms, and only the FIR tail after that.
- The mute works as follows:
  - It is armed at `App/app_radio.c:1176`, before `s_radio_mode = TX` (`:1219`). Between the two there are only GPIO writes and one PCA9535 BPF write.
  - It is tested per block at callback time with millisecond granularity (`:420-421`).
  - The DSP keeps running during the mute, fed with live audio, so the state is flushed rather than frozen. Only the published IQ is replaced by zeros.

  The effective mute is therefore 13-14 ms of processed output (9-11 blocks).
- Conclusion: Georgy's statement is correct for what it covers (a TX-mode change). At PTT the CESSB is not reset, but the 14 ms mute hides the full-amplitude residue with about 6 ms to spare. Only the low-level FIR edge-tap tail can reach the 0-1 ms margin. I expect no measurable effect. Resetting CESSB and the interpolators on the RX->TX edge inside the ISR would make this deterministic at almost no cost (see C14).

---

### C1. NBFM modulator phase is never wrapped; the CORDIC angle reduction is O(|phase|) inside the audio ISR

- **Status:** CONFIRMED (mechanism); time-to-failure PLAUSIBLE. **Severity:** high.
- **Reported by:** Fable (H1), Gemini (4).
- **Where:**
  - `App/SDR/sdr_nbfm.c:317-326` (`last_phase += k * v`, never wrapped, carried in `s_tx_angles[63]`);
  - `Platform/bsp_cordic.c:14-24` (`while (val > M_PI) val -= 2pi`), called per sample from `Bsp_Cordic_SinCos()` (`:64, :71`) in the I2S DMA ISR (priority 2);
  - `Platform/bsp_cordic.c:10, 16` (`FIX_INF` maps ±Inf to ±FLT_MAX).
- **What is wrong:**
  - The FM phase accumulator grows for the whole over, and the angle reduction costs |phase|/2pi loop iterations per sample.
  - Any mean value at the integrator input makes |phase| grow linearly. Possible sources: asymmetric speech through the soft clipper (`sdr_tx.c:288-289`), compressor gain modulation, and the pre-emphasis, which has DC gain of about 0.3.
  - Past about 1.3e8 rad (where the float ULP exceeds 4pi), `val - 2pi == val` and the loop never ends. An Inf input becomes FLT_MAX and hangs at once.
  - The accumulator is reset when TX ends (`sdr_nbfm.c:136, 251-254`), so the growth is bounded per over, not across overs.
- **Trigger and effect:**
  - Drift rate: about 6.6e3·d rad/s in the 5 kHz band, where d is the mean offset as a fraction of full scale.
  - With about 300k spare cycles per 1.333 ms block, the ISR saturates near 7e3 rad: about 2 min at d = 1 %, about 20 min at d = 0.1 %.
  - Once saturated, the priority-2 ISR runs back to back. SysTick, TIM6 protection and the main loop starve, so the PTT release (main loop) is never evaluated and the IWDG resets the MCU with the PA keyed.
  - Before that, float resolution of the phase degrades the FM (ULP is 0.008 rad at 1e5 rad).
- **Fix:**
  - Wrap per sample (`if (p > pi) p -= 2pi; else if (p < -pi) p += 2pi`; one step is enough because |k·v| < pi), or keep the phase as a uint32 turn fraction and write the Q31 angle directly.
  - Make `angle_float_to_q31()` O(1) (`x - 2pi*rintf(x/2pi)`) and return 0 for non-finite input.
- **Test:**
  - Offline: feed `Sdr_NBFM_Mod` 10 min of clipped speech, or a +0.5 % DC, and log `max |s_tx_angles|`.
  - Bench: NFM over of 5-10 min with the compressor on, toggling a GPIO around `Bsp_Cordic_SinCos` and watching the duty cycle grow.

### C2. RX audio and spectrum stop after 2^31 raw samples in one epoch

- **Status:** CONFIRMED. **Severity:** high (functional, no RF hazard).
- **Reported by:** Fable (H2), Astra (31).
- **Where:**
  - the test is in `App/SDR/sdr_rx.c:398` and `App/SDR/sdr_spectrum.c:555`;
  - the producer is `Devices/drv_fpga.c:646`;
  - `valid_from` is written only at `Devices/drv_fpga.c:707` and `:852`, and the epoch starts only on TX->RX or a rate commit (`:747-763`).
- **What is wrong:**
  - `(int32_t)(write_pos - valid_from) < 0` is meant to cover the settle window after an epoch starts, but it is evaluated for the whole life of the epoch. It becomes true again once 2^31 samples have been written.
  - Both consumers then return early for another 2^31 samples: RX audio is zero and the spectrum, S-meter and noise floor (AGC reference) freeze.
- **Trigger and effect:** continuous RX with no PTT and no span change stops after 93.2 min at 384 kHz (fftdec 0, the boot default `Devices/drv_fpga.h:86`), 3.1 h at 192 kHz, 6.2 h at 96 kHz or 12.4 h at 48 kHz. Frequency changes do not cure it; a PTT or a span change does. In CW zoom the recovery then hits C3.
- **Fix:** latch validity per consumer: run the signed test only until it passes once per generation, then rely on the generation counter and the bounded `delta` checks. Alternatively, publish a `settled` flag from the driver under its IRQ mask.
- **Test:** a host unit test that advances `wr_total` past `valid_from + 2^31` and checks `radio_read_iq()`. On the bench, start an epoch with `wr_total` preset near 2^31 (debug hook) instead of waiting 93 min.

### C3. CW zoom path writes an unclamped sample count into 1024-sample buffers (audio ISR)

- **Status:** CONFIRMED (mechanism); trigger PLAUSIBLE. **Severity:** high (memory corruption in the ISR).
- **Reported by:** Fable (M9), Astra (29).
- **Where:**
  - `App/SDR/sdr_spectrum.c:559-564` (count = delta - 64, no upper bound);
  - `:587` (zoom path);
  - `:473-479` (`s_zoom_i_in[n]` and `s_zoom_q_in[n]` for every `n < count`, buffers of 1024 at `:142-146`; `s_zoom_a`/`s_zoom_b` are 512);
  - resync at `:534-542` sets `s_raw_r_total = epoch.valid_from`, and `Sdr_Spectrum_SetTxMode(false)` requests it at `:391`.

  The non-zoom path is clamped in `burst_copy` (`:499-501`); the RX audio path resyncs on overrun (`sdr_rx.c:403-415`).
- **What is wrong:** the zoom path consumes everything since `s_raw_r_total`. A resync puts that cursor at `valid_from`, which is only current if an epoch has just started. Otherwise the backlog can be far larger than the ring and is written into fixed buffers.
- **Trigger and effect:**
  1. **End of the C2 stall in CW with zoom.** At 48 kHz (zoom forces fftdec 3) that is about 24.8 h of continuous CW receive. Then `delta` is about 2^31, the loop walks through D1 RAM and the CPU faults.
  2. **Bring-up.**
     - The codec runs while the radio is OFF (`App/app_radio.c:1090`), so the spectrum tracks the ring.
     - If an earlier host block committed CW+zoom (rate commit, new epoch at T0), and the block carrying `configured` arrives more than 21 ms later, then `SetRadioMode(RX)` (`app_radio_state.c:493`) triggers a resync to `valid_from` = T0.
     - The next call appends 48 samples/ms × (now - T0) into the 1024-sample buffers. This depends on how the host splits its first blocks; Astra's 100 ms example gives about 4,800 samples.
  3. Any gap of more than 21 ms between audio callbacks in CW zoom.
- **Fix:** in `Sdr_Spectrum_Process` (or `spectrum_append`), if `count > DRV_FPGA_RAW_WINDOW_SAMPLES - SDR_SPECTRUM_RAW_LAG`, set `s_raw_r_total = write_pos - lag`, reset the zoom stages and return. On resync, use `max(valid_from, write_pos - lag)`.
- **Test:**
  - Offline: call `spectrum_append(0, 4096)` with zoom 4 in a host build with ASan.
  - Bench: boot with the host in CW + zoom, delay the `configured` block by 200 ms, and watch for a HardFault or watchdog reset.

### C4. S-meter bin range comes from unvalidated filter edges and can index past `s_raw[1024]`

- **Status:** CONFIRMED. **Severity:** medium.
- **Reported by:** Fable (M13), Astra (30), Gemini (8).
- **Where:**
  - `App/SDR/sdr_spectrum.c:247-248` (unsigned bins, no clamp, no ordering);
  - the loop at `:708-710`, which runs in the main loop, not in an ISR;
  - edges stored unchecked at `App/app_radio_state.c:859-866`.
- **What is wrong:** with CW zoom the effective bandwidth drops to 3 kHz (fftdec 3 + 4 stages), so an upper edge above 1.5 kHz gives `s_bin_to` beyond 1023.
- **Trigger and effect:**
  - CW, zoom 4, FFT 1024, a 300-2900 Hz CW filter: bins 614-1501, so 478 floats are read past `s_raw` in D1 RAM. The result is a garbage S-meter (telemetry via `sdr_rx.c:615`). The noise estimate uses in-range bins, so the AGC is not affected.
  - With FFT 512, bins 512-1023 hold stale data from an earlier 1024 frame (in bounds, but wrong).
  - A fault needs `freq_from` above -bw/2 and `freq_to` below it, which means inverted or invalid host edges. Gemini's WFM case (both edges wrapped, `from > to`) makes the loop not execute at all and is harmless.
- **Fix:** compute in int32/int64, intersect with `[0, fft_size-1]`, require `from <= to`, and initialise the `default:` case; validate the edges in `App_RadioState_SetRxFilter`.
- **Test:** unit-test `update_filters()` over modes × zoom × FFT size × edges and assert the bins stay in range. On the bench, CW zoom 4 with a wide filter: the S-meter jumps or reads implausibly.

### C5. WFM de-emphasis coefficients are designed for 192 kHz but run at 48 kHz

- **Status:** CONFIRMED. **Severity:** medium (audio quality).
- **Reported by:** Fable (M14).
- **Where:**
  - the de-emphasis runs on 48 kHz audio at `App/SDR/sdr_wfm.c:152-158`;
  - the coefficients come from `App/SDR/sdr_wfm_filters.h:7` (Fs 192000) and `:100`.
- **What is wrong:** the shelf (pole 0.9329, zero 0.606) gives 75 µs and a 15 kHz zero at 192 kHz, but 300 µs (530 Hz) and 3.8 kHz at 48 kHz. Computed from the coefficients, relative to DC:

  | Frequency | At 48 kHz (as run) | At 192 kHz (as designed) |
  |---|---|---|
  | 1 kHz | -6.3 dB | -0.9 dB |
  | 3 kHz | -13.1 dB | -4.8 dB |

  Broadcast audio is about 5-8 dB too dull above 1 kHz.
- **Fix:** regenerate the WFM IIR at 48 kHz (`tools/gen_fm_filters.py`, set the IIR rate for the wfm profile) and print the IIR rate in the header.
- **Test:** offline, compute `freqz(b, a, fs=48000)` and compare with the 75 µs target. On the bench, a WFM signal generator with 1 and 3 kHz tones at the same deviation; compare the audio levels.

### C6. Noise blanker can stay muted after a width change (equality exit test)

- **Status:** CONFIRMED. **Severity:** medium.
- **Reported by:** Fable (M15a).
- **Where:**
  - `App/SDR/sdr_nb.c:386-391` (`counter == width_pre`);
  - `:296-327` (`Sdr_NB_SetParams` changes `width_pre` without resetting the state unless the enable flag toggles).
- **What is wrong:** if the width is reduced while the state machine is in `ENTER_2` and the counter is already at or past the new `width_pre`, the exit never matches. The output stays scaled by 0 until `counter` wraps: 2^32 samples, about 3.1 h at 384 kHz.
- **Trigger and effect:** moving the NB width control down during impulsive noise. RX goes silent until NB is switched off and on, or the rate changes (`nb_set_rate`).
- **Fix:** use `>=` in every counter exit, or reset `state`/`counter` when the widths change.
- **Test:** host test: drive the state machine into `ENTER_2`, call `SetParams` with a smaller width, and assert it returns to `WAIT` within `width_pre + NB_RAMP_LEN` samples.

### C7. RX sample-rate change can be committed before its DSP configuration is staged

- **Status:** CONFIRMED (mechanism), timing-dependent. **Severity:** medium.
- **Reported by:** Fable (L12), Astra (32).
- **Where:**
  - `App/app_radio_state.c:363` (`App_Fpga_SetSampleRate`) runs before `:409` (`Sdr_Rx_SetConfig`);
  - the commit is in `App/SDR/sdr_rx.c:370-391` and the staging in `:328-336`;
  - the size check that then fails is `App/SDR/sdr_resample.c:329-333`.
- **What is wrong:** the FPGA tick (priority 0) can commit the new generation, and an I2S callback can observe it, between those two lines. The callback finds nothing staged. The config staged afterwards waits for a generation change that has already happened.
- **Trigger and effect:** the window is tens of µs per span change, against a 1.333 ms block, so roughly 1-3 % of span changes. RX is then silent (the decimator rejects every block) until the next TX->RX or rate change.
- **Fix:** stage the DSP config before requesting the FPGA rate. Also commit a pending config whenever `epoch.fftdec != s_rx_cfg.fftdec`.
- **Test:** add a delay of about 2 ms between the two calls in a debug build and change span repeatedly; read `s_size_errors`.

### C8. Host TXIN audio is always routed through the mic compressor and voice clipper

- **Status:** CONFIRMED (mechanism); whether it is intended is for the author. **Severity:** low-medium.
- **Reported by:** Fable (L13).
- **Where:** `App/app_radio.c:740-742` passes `mic_input = tx_in == MIC || txin_active`. The comment at `App/SDR/sdr_tx.c:282-283` says host and USB audio bypass the compressor and clipper.
- **What is wrong:** when the TXIN route is active, any source (MTX, CIVPTT, digital modes) gets LPF1 + the 4:1 compressor with gate + the clipper (knee 1.26). The USB line-in does not.
- **Trigger and effect:** a multi-tone or OFDM modem streamed over TXIN in USB-D gets level-dependent gain and clipping: IMD and splatter.
- **Fix:** pass `tx_in == APP_RADIO_TX_IN_MIC` only, or add an explicit host flag for "voice via TXIN".
- **Test:** two-tone over TXIN in USB-D; measure IMD3 against the same audio on the USB line-in.

### C9. Noise blanker running sum (float) is never renormalised

- **Status:** PLAUSIBLE. **Severity:** low-medium.
- **Reported by:** Fable (M15b).
- **Where:** `App/SDR/sdr_nb.c:159-170` (`acc += pwr; acc -= old`), reset only in `nb_sma_reset` (`:136-140`, on enable toggle or rate change).
- **What is wrong:** rounding residue scales with the largest `acc` seen (window up to 512 × peak power) and stays in the sum.
  - After a level drop of more than about 40 dB (strong station gone, ATT/preamp change, band change) following tens of seconds at the high level, the residue can be comparable to the true sum.
  - If the residue is positive, the blanker goes deaf. If it is negative (`pwr_avg` < 0), `pwr > pwr_avg*k` is always true and the blanker chops continuously.
- **What to measure:** with NB on, hold a strong carrier for 60 s, remove it, then log `s_nb.sma.acc` against the sum recomputed from `buf`. Also watch for continuous blanking.
- **Fix:** recompute `acc` from `buf` once per window wrap (or use a double or integer accumulator) and clamp it at ≥ 0.
- **Test:** offline, replay a 60 dB step through `nb_sma_update` with float32 and compare against float64.

### C10. NR rings: masked occupancy, no flush across TX or FM, edge normalisation of the first hop

- **Status:** CONFIRMED (a, b); PLAUSIBLE (c). **Severity:** low.
- **Reported by:** Gemini (10), Astra (40, RX part), Fable (L15 and the section 6 lead).
- **Where:**
  - `App/SDR/sdr_nr.c:134-135` (`(w - r) & (cap-1)`);
  - `:432-452` (Process); `:325-336` (task);
  - `:417-430` (reset only on disable);
  - `:304-308` (OLA normalisation);
  - `App/SDR/sdr_rx.c:243-247` (NR skipped in NFM/WFM; not run in TX).
- **What is wrong:**
  - **(a) Masked occupancy.** A full `s_in` (2048) reads as 0 ready. Because the ring index is also masked, the effect is a self-healing skip of one ring: about 43 ms of zero output and an overlap-add discontinuity, not corrupt data. It needs PendSV to lag by more than 1024 samples (43 ms), i.e. CPU overload.
  - **(b) No flush on RX->TX->RX or SSB->FM->SSB.** NR has no RxTx/RxCfg subscriber, so on return `s_out` replays up to about 20-40 ms of pre-TX audio, and the next frame mixes old and new input. The 50 ms FPGA RX mute delays it but does not remove it.
  - **(c) First hop after enable.** It is normalised by a rising half Hann window (w down to 1e-8). Masked-spectrum leakage near the frame start is amplified by about 1/sqrt(hann); expect a click when NR is enabled.
- **Fix:** `nr_ring_ready()` returns `w - r` unmasked, with an overrun check in `Process`; call `nr_reset_audio()` on RX/TX and on mode changes, from the ISR side (flag consumed in `Sdr_NR_Process`); ramp in the first hop or prime `s_w2` with one window.
- **Test:** NR on, receive speech, key for 1 s, unkey, and record the audio: a fragment of pre-TX audio appears after the RX mute. Toggle NR on a noise signal and look for a spike in the first 21 ms.

### C11. PendSV (NR inference) is above TIM6 protection in priority

- **Status:** PLAUSIBLE (deliberate design; the effect depends on run time). **Severity:** low.
- **Reported by:** Gemini (9).
- **Where:** `Platform/bsp_pendsv.c:5-8, 13` and `Core/Src/stm32h7xx_hal_msp.c:73` (PendSV 6); TIM6 at 8 (`Core/Src/tim.c:295`); NR runs up to 2 frames per entry (`sdr_nr.c:328`).
- **What is wrong:** while `nr_task` runs, TIM6 (VSWR/temperature evaluation, ADC scan kick, power tick) is delayed by the whole NR run time. Gemini's claim that EXTI3 (hand-mic PTT) is at 6 is wrong: it is at 1 (`Core/Src/gpio.c:235`).
- **Trigger and effect:** NR is fed only in RX, but a PendSV pending at key-down can run up to 2 frames at the start of TX. A TIM6 tick is delayed, or merged with the next one if NR takes more than 10 ms.
- **What to measure:** `BSP_PROF_SECTION_NR` worst case. If it stays well under 10 ms, the delay is cosmetic.
- **Fix:** put PendSV below TIM6 (for example 10); it still preempts the main loop.
- **Test:** toggle a GPIO in `nr_task` and in `TIM6_DAC_IRQHandler`, and measure the TIM6 jitter with NR on.

### C12. Host TXIN ring: stale audio across overs, and partial frames discarded

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (38).
- **Where:**
  - `App/app_stream.c:408-426` (accepts TXIN whenever the route is set, in any radio mode; pushes sample by sample from the main loop);
  - `:646-665` (`ReadAudio` consumes what is there even when it is short);
  - `App/app_radio.c:366-382` (a short read becomes a whole block of silence);
  - the ring is reset only at init (`app_stream.c:504`).
- **What is wrong:** up to 1023 samples (42.6 ms at 24 kHz) left over from a previous over, or sent during RX, are transmitted at the next key-down. About 14 ms of that falls inside the mute. When the ring is nearly empty, the ISR can take part of a frame that is still being pushed and throw those samples away.
- **Trigger and effect:** a host that keeps streaming a little after PTT release produces a 20-30 ms tail of old audio at the start of the next over; near underrun, extra dropouts.
- **Fix:** flush TXIN on the RX->TX edge (`App_Radio_SetRadioMode`); in `ReadAudio`, consume only when `samples` are available; publish the head once per frame.
- **Test:** stream a marker tone, stop the stream 20 ms after PTT release, key again with silence, and look for the marker in the TX monitor or spectrum.

### C13. TX-mode change while keyed: input routing goes stale, and an unsupported mode leaves the monitor buffer stale

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Astra (36), Fable (L16, monitor part).
- **Where:**
  - the ISR adopts the new mode each block (`App/app_radio.c:563-567`);
  - `s_tx_audio_in` is recomputed only in `audio_apply_tx_input()` (`:951-956`), which runs at TX entry or on the audio-parameter changes listed at `app_radio_state.c:464-470`;
  - `Sdr_Tx_Process` returns without writing `monitor` on `!supported` or `default` (`App/SDR/sdr_tx.c:269-275, 354-359`);
  - the mode gate exists only at key-down (`App/app_ptt.c:117, 175`).
- **What is wrong:** switching USB to USB-D while keyed keeps the mic input, with mic processing, in the digital mode, and the reverse. Switching to WFM while keyed sends zero IQ but repeats the last monitor block (a 750 Hz buzz in the speaker).
- **Fix:** call `audio_apply_tx_input()` when the TX mode changes during TX (or drop TX on a mode change); zero `monitor` on every early return.
- **Test:** hold PTT in USB and switch to USB-D, then WFM; check the codec input selection and the monitor audio.

### C14. TX DSP state carried across PTT and mid-over changes (CESSB, interpolators, compressor toggle)

- **Status:** CONFIRMED (no reset); the effect at key-down is masked by the 14 ms mute, see Background. **Severity:** low.
- **Reported by:** Astra (39, 40 TX part), Fable (section 6 lead on the interpolator; Fable section 7 lists CESSB and compressor state as sound).
- **Where:**
  - CESSB reset only on TX-mode, band or enable change (`App/SDR/sdr_cessb.c:127-140, 261-284`);
  - interpolator reset only on input-rate change (`App/SDR/sdr_resample.c:385-388`), and it is called only for SSB, so USB->AM->USB leaves the old state;
  - compressor disable leaves the lookahead ring untouched (`App/SDR/sdr_compressor.c:203-205, 283-286`);
  - RX/TX-edge resets (SSB sideband, TX BPF) are flagged from the main-loop event dispatch, not at the edge itself (`sdr_ssb.c:208-226`, `sdr_tx.c:141-149`).
- **What is wrong, and the effects:**
  1. At key-down, up to about 13 ms of old-over CESSB/interpolator content reaches the output; the full-amplitude part ends at about 7.7 ms, inside the 13-14 ms effective mute.
  2. Compressor re-enabled during an over: about 4 ms (191 samples) of audio from before the disable is replayed. The ring is cleared at every TX end, so this only happens within one over.
  3. TX band (`Sdr_Tx_SetFilterFreq`, from `app_hostlink_ext.c:141`) or mode change during an over: CESSB is zeroed with no mute, giving a 5.3 ms gap. The TX IIR coefficient swap without a state reset gives a small transient.
  4. If the main loop is late dispatching the RX->TX event by more than about 13 ms (for example a blocking EEPROM save), the SSB sideband reset lands after the mute, mid-speech.

  Astra's 191/192-sample RMS window point is about 0.02 dB and not a defect.
- **Fix:** detect the RX->TX edge in the ISR (in `Sdr_Tx_Process`, compare with the previous call's mode) and reset CESSB, the interpolators and the sideband state there, before the first block. Reset the compressor ring on enable. Optionally apply a short TX mute when the band or mode changes during TX.
- **Test:** offline, run two consecutive overs through `Sdr_Tx_Process` and diff the first 20 ms of output against a run with a cold reset. On the bench, look at the TX IQ (`Sdr_Spectrum_AppendTx` tap) for 0-20 ms after key-down, then toggle compression during an over.

### C15. WFM discriminator turn-carry can grow without bound at large tuning offsets

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Fable (L15).
- **Where:** `App/SDR/sdr_fm_disc.c:29-37` (at most one threshold per block); `App/SDR/sdr_wfm.c:34, 118` (100 turns); 256 samples per block at 192 kHz.
- **What is wrong:** a mean offset f advances the phase by f/750 turns per block. Above 75 kHz this exceeds the 100-turn recentring, so the carry grows. The float precision of the phase degrades, and after retuning it recentres at only 100 turns per block.
- **Trigger and effect:** tuned more than 75 kHz off a strong carrier in WFM for minutes, then retuned: seconds of noisy audio.
- **Fix:** recentre by `th * floorf(offset/th)`, or wrap `offset` modulo 2pi·N each block.
- **Test:** offline, feed a constant 80 kHz tone for 10 s, then 0 Hz, and look at `d->offset` and the output SNR.

### C16. FM discriminator differentiator coefficients are in natural order; CMSIS expects them time-reversed

- **Status:** PLAUSIBLE (the net polarity also depends on the IQ convention, `s_tune.rx.inv`). **Severity:** low.
- **Reported by:** Fable (L15).
- **Where:**
  - `App/SDR/sdr_fm_disc.c:13, 52`;
  - the generator says "natural order" (`tools/gen_fm_filters.py:620-621`);
  - the taps are antisymmetric (`App/SDR/sdr_nbfm_filters.h:64-105`).
- **What is wrong:** reversing an antisymmetric differentiator negates it, so the demodulated audio polarity is inverted relative to the design.
- **What to measure:** NFM signal generator, tune +1 kHz high, and check the sign of the discriminator mean before the DC blocker. Only polarity-sensitive data (POCSAG, some FSK modes on the host) would notice.
- **Fix:** reverse the arrays in the generator output, or document that the inversion is intended.

### C17. A rejected RX filter design keeps the old audio filter while the spectrum and S-meter use the new edges

- **Status:** CONFIRMED. **Severity:** low.
- **Reported by:** Fable (L15).
- **Where:** `App/SDR/sdr_ssb.c:109-113, 147-151` (return on a design error without restoring state); `App/SDR/sdr_iir.c:288-290` (`f_edge >= Fs/2` rejected); the spectrum takes the edges unconditionally (`App/app_radio_state.c:459-462`).
- **Trigger and effect:** an out-of-range edge from the host. Audio keeps the old passband, while the S-meter integrates the new one.
- **Fix:** validate the edges once in radio_state and reject them for all consumers.
- **Test:** send an edge ≥ 12 kHz in SSB and compare the S-meter with the audio.

### C18. `xy_float_to_q31()` divides by a tiny magnitude (UB on Inf/NaN conversion)

- **Status:** CONFIRMED (UB); practical effect negligible. **Severity:** low.
- **Reported by:** Gemini (14).
- **Where:** `Platform/bsp_cordic.c:26-43`, used only by `Bsp_Cordic_Atan2` (FM discriminator).
- **What is wrong:** for 0 < max(|x|,|y|) < 2^-97, `k` overflows to Inf, and converting Inf or NaN to `q63_t` is undefined. Gemini's description of the zero case is also wrong: the code returns (Q31_MAX, 0), i.e. angle 0.
- **Trigger and effect:** IQ decaying to about 1e-30 during exact-zero input. One wrong phase sample in silence, which is inaudible.
- **Fix:** treat `max_val < 1e-20f` like zero.

### Boundary items not rated here (other areas)

- CW release vs the 14.67 ms envelope delay line (Fable M8, Astra 37) and CW keyed after a codec DMA stop (Fable L1, Astra 17): PTT/TX safety.
- The extended host page zero-seeded receive image (Fable M12, Astra 41, Gemini 7): host link. The DSP effects are real: CESSB off with level 0 and AGC noise delta 16 -> 0 dB on the first partial write.
- Queued TX samples on a live retune (Astra 3), ALC ramp and power-meter dB (Astra 22, 23, Fable L7), PTT source tracking (Gemini 6): TX/RF safety.

### Rejected items

- **Gemini 4, sub-claim** "the NBFM phase accumulates across all PTT key-downs; only zeroed on a tx_mode change": wrong. It is reset when TX ends (`App/SDR/sdr_nbfm.c:131-137` sets `reset_tx`, applied at `:250-255`). The C1 mechanism stands per over.
- **Gemini 9, sub-claim** "EXTI3 hand-mic PTT at priority 6 cannot preempt PendSV": EXTI3 is at priority 1 (`Core/Src/gpio.c:235`).
- **Gemini 8, WFM sub-scenario** (bin_from wraps): with `from > to` (unsigned) the loop does not execute (`App/SDR/sdr_spectrum.c:708`), so there is no fault and the meter reads the 1e-4 floor. The fault case needs inverted host edges (folded into C4).
- **Astra 39, RMS window "191 of 192"**: a 0.02 dB error; not a defect (noted in C14).
- **"CESSB resets at PTT through the cfg event"** (the premise under check): there is no TxCfg event on PTT (`App/app_radio_state.c:169, 229, 494, 411-417`; `App/app_radio.c:1236` publishes only RxTx). Not a defect in practice, because the mute covers the residue (C14).
- **Fable L15** "`Sdr_Rx_SetConfig` logs through NULL": true (`App/SDR/sdr_rx.c:319-321` dereferences `cfg` when it is NULL), but no caller passes NULL; dead path, no action needed beyond splitting the condition.
