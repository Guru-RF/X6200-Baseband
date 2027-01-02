# Protections and power management

The firmware continuously monitors the battery, the PA temperature, the supply
voltages and the transmit reflected power, and reacts to keep the radio and the
PA within safe limits. This document describes the conditions, the actions taken
and how a condition clears.

## How protections run

```mermaid
flowchart TD
    S["Periodic sample:<br/>gauge, charger, ADC"] --> E["Evaluate thresholds<br/>with hysteresis"]
    E --> C{"Any condition tripped?"}
    C -->|"temp / cell / pack / SOC / DC low / invalid or unknown data"| CH["Inhibit charging"]
    C -->|"PA over-temperature / invalid NTC"| TX["Inhibit TX (latched)"]
    C -->|"VSWR / reflected power"| RX["Force RX + ALC gain clamp"]
    CH --> A["Combine actions"]
    TX --> A
    RX --> A
    A --> W{"Low battery<br/>or host idle?"}
    W -->|yes| OFF["Auto-off countdown<br/>then safe shutdown"]
```

Sensors are read in a periodic housekeeping tick over the I2C buses and the
microcontroller ADC. When sensor data cannot be read, it is treated as unsafe
rather than assumed good, so a failed sensor fails safe. Any trip inhibits
charging, and the relevant trips also cut transmission. A hardware fault in the
ADC monitor (DMA error, overrun or a stopped DMA stream) also inhibits TX
immediately, restarts the scan from the first channel, and releases only after
valid aligned scans resume. Thresholds and their hysteresis (release) values are
configured in the platform board configuration file; this document describes
what they control rather than the numbers.

TX teardown is split by context: protection trips in the timer ISR stop the
FPGA drive and force the PA supply, bias enable, T/R relays and ACC TRX to the
safe receive state directly, and the main loop completes the RF-path switch.
Fault handlers and the HAL error handler force the same safe lines and reset
the controller. A high-priority guard tick drops the PA if the main loop or
audio stream stalls or the ADC monitor reports a hardware fault while
transmitting, and entering the bootloader or powering off all use the same
safe-line path.

Normal PTT release uses the graceful TX exit; protection trips, force RX,
power-off, IAP and fault guards keep the immediate safe-line kill and never wait
for the exit ramp. The codec stream is guarded too: an I2S DMA error or a
missing codec block while running kills RF and resets the controller instead of
restarting the stream. If no hostlink frame arrives for 1.2 s, the firmware
forces RX, aborts a running ATU tune and clears the host's TX requests; a PTT on
the radio itself stays latched off until it is released.

## Battery temperature

The pack temperature is watched for high, low and cold extremes. High and low
temperatures inhibit charging; the cold condition also inhibits charging, since
charging a cold Li-ion pack is unsafe. Each condition clears only when the
temperature returns past its release point.

## Cell and pack voltage, state of charge

- **Per-cell over-voltage** — stops charging when a cell is full; releases below
  its hysteresis point.
- **Per-cell under-voltage** — a weak cell; charging drops to a low precharge
  current until the cell recovers.
- **Pack low voltage** — the whole pack is low; raises the low-battery warning.
- **Low state of charge** — raises the low-battery warning.

The low-battery warning arms the auto-off countdown (below). The voltage and SOC
conditions cannot be fully trusted when the fuel gauge is absent or unreadable,
in which case the data is reported as invalid and charging is inhibited. A
per-cell reading of zero is likewise treated as invalid rather than as a
balanced pack, because all packs use the same cell wiring; an invalid per-cell
reading is not used to drive the cell thresholds.

## PA temperature

The PA has its own thermistor. Over-temperature inhibits transmission with a
latch: it is not cleared by a momentary temperature dip but only by a valid
reading at or below the release threshold. An invalid thermistor reading also
inhibits transmission. This protection is independent of the ALC.

## VSWR and reflected power

During transmission the firmware computes the forward and reflected power and
the standing-wave ratio from the PA detectors:

- A **VSWR trip** forces the radio back to receive (a one-shot event). A
  still-held PTT source cannot re-enter transmit until it is released.
- The **ALC SWR clamp** winds the gain down for a mismatched load.
- The **fast clamp** is an absolute ceiling on the applied gain.

While the automatic tuner is tuning or the host is scanning SWR, the VSWR trip
and the SWR clamp are disabled so they do not interfere with the measurement;
the temperature and PA protections stay active. Outside the permitted TX
ranges the SWR scan emits no carrier while remaining keyed.

## External DC input

The firmware detects whether an external DC adapter is present and whether its
voltage is high enough. A too-low external input inhibits charging. The charger
itself also reports adapter presence.

## Charging policy

Charging is enabled by default and can be turned off by the user (a stored
preference). The user preference can only remove the firmware's permission; it
never overrides a protection trip. The charger uses a low precharge current for a
weak cell and tapers the current as the maximum cell voltage approaches full.
The charge-voltage cap is set to the standard Li-ion end-of-charge level, below
the pack's high-voltage cell rating, to extend cycle life.

The charger itself does not terminate a charge. The firmware detects completion
by a sustained low charge current at the voltage cap while the radio is not
transmitting, then inhibits charging until the strongest cell falls to the
recharge threshold. Transmit bursts are excluded because the system can draw
from the pack while the adapter is connected, which masks the charge current.
The charger also has its own SMBus watchdog, so charging auto-suspends if the
firmware stops refreshing it.

## Portable power and shutdown

- **Power button** — a long press requests power-off.
- **Auto-off** — if no host frame is received for a while, or a low-battery
  warning is active, a countdown starts and the radio powers itself off if the
  condition persists.
- **Safe shutdown sequence** — before cutting power, the firmware inhibits
  charging, silences the PA, saves the charger preference, puts the battery gauge
  to sleep, and finally drops the power holds and resets.

The button scan, the auto-off countdown and the shutdown timing stay in the
periodic protection tick, so power-off remains reachable when the main loop is
busy or stuck. The blocking shutdown phase, including the EEPROM save, runs as a
main-loop scheduler event; if the main loop does not run it in time, the tick
falls back to a shutdown that skips the EEPROM save. A calibration save that is
already in progress finishes before the shutdown phase runs, and no new save is
started once power-off has been requested.

## Summary

| Condition | Action | Clears when |
|---|---|---|
| Battery too hot / too cold / too low | Inhibit charging | Temperature returns past release |
| Per-cell over-voltage | Inhibit charging | Cell falls below release |
| Charge complete (low current at CV) | Inhibit charging | Strongest cell falls below recharge threshold |
| Per-cell / pack under-voltage | Precharge, warn | Voltage recovers |
| Low state of charge | Warn, arm auto-off | SOC recovers |
| PA over-temperature | Inhibit TX (latched) | Valid reading at/below release |
| Invalid PA thermistor | Inhibit TX (latched) | Valid reading returns |
| High VSWR during TX | Force RX + PTT latch | All sources released; ALC clamp recovers |
| ADC monitor DMA error, overrun or stopped stream | Inhibit TX (latched), restart scan | Valid aligned scans resume |
| Hostlink silent while TX / PTT active | Force RX + PTT latch | All sources released |
| Codec I2S error or block stall | Kill RF and reset | Reset |
| Bias update during driven TX | Refused, no calibration or DAC change | RX or calibration TX |
| External DC too low | Inhibit charging | Input voltage recovers |
| Sensor data unknown or invalid per-cell | Inhibit charging | Valid reading returns |
| Power button long press | Power-off | — |
| Host idle / low battery | Auto-off countdown | Host frame or battery recovers |
