# SHIFTR for Saris v2: architecture and plan

Status: **draft for review**, branch `v2`, based on `v1.6.1-ftms` (`saris-ftms` stays the
frozen v1 line and only gets bug fixes).

## Goals

1. **Power2Max NG as a second sensor.** Connect over Bluetooth alongside the trainer
   and read its power, cadence, balance and torque.
2. **Complete logging to the Zwift PC.** Every second, everything the bridge knows, plus
   events (shifts, Zwift commands, trainer commands, connects/drops), recorded by a
   browser page on the PC into a CSV file.
3. **Better power calibration to Zwift.** First learn from logs which meter is right,
   then choose in Settings what Zwift receives: trainer, Power2Max, or the trainer
   corrected by a learned factor.

Decisions so far: the Power2Max isn't connected to anything indoors; logging goes
through a browser page; the reference meter is decided from the logs; the power Zwift
receives is selectable in Settings.

## What we know about the hardware

| | Saris H1 (trainer) | Power2Max NG |
|---|---|---|
| Radio | BLE (FTMS, CPS, FE-C) | ANT+ and BLE (Cycling Power Service) |
| Measures | Power at the hub, after the chain | Torque at the chainring spider, before the chain |
| Update rate | 1 Hz (FTMS Indoor Bike Data and CPS, measured) | 1 Hz (measured) |
| Cadence | Estimated from flywheel speed, or CPS crank data | Measured, no magnet |
| Zero / calibration | Spindown (Saris app; FTMS op 0x13 if supported) | Auto zero after 2 s without force; manual zero optional |
| Stated accuracy | ±2 % | ±1 % |
| Connections | One BLE controller | BLE normally allows one connection; **ANT+ broadcasts to any number of receivers at the same time** |

Consequences for the design:

- With perfect meters the trainer should read **2–4 % lower** than the Power2Max
  (chain and bearing losses between spider and hub). A 10 % gap is well outside that,
  so one of the two is off by about 6–8 %, and logging should tell us which kind of
  error it is (see Calibration).
- The Power2Max sleeps after ~2 min without pedalling and only advertises for pairing
  for about a minute after it wakes. The bridge must keep scanning for its stored
  address while it is missing and connect as soon as it advertises.
- Once the bridge holds the Power2Max's BLE connection, a phone app can't connect to it
  over BLE, but a **Garmin/Wahoo head unit can still record it over ANT+**. That gives
  a free independent recording to check the bridge's logs against.
- NimBLE allows 3 simultaneous connections by default: trainer + Power2Max fits.

## Architecture

```
            BLE                     ESP32 (WT32-ETH01)                    Ethernet
 Saris H1 ───────► TrainerLink ──┐                                ┌─► DirCon ──► Zwift
                                 ├─► RideData ─► PowerOutput ─────┤
 Power2Max ──────► SensorLink ───┘     │  (all values,      │     └─► ERG / VS control
                   (CPS)               │   freshness)       │          (TrainerControl)
                                       ▼                    │
                                   Telemetry ◄──────────────┘
                              (1 Hz samples + events,
                               ring buffer, /log)
                                       │ HTTP poll
                                       ▼
                         /logger page in Chrome/Edge on the Zwift PC
                         ──► CSV file on the PC (File System Access API)
```

### New and changed modules

| Module | New/changed | Job |
|---|---|---|
| `BLELink` (from `BTDeviceManager`) | changed | One class per connected peripheral: scan, connect, subscribe (CCCD with response), reconnect, RSSI. Two instances: trainer and power meter. Shared scanner. The trainer path keeps v1 behaviour. |
| `PowerMeter` | new | Subscribes to Cycling Power Measurement (0x2A63), reads CP Feature (0x2A65). Parses power, crank revolutions (reusing `TrainerProtocol::CrankCadence`), balance, accumulated torque. Offset compensation through the CP Control Point (0x2A66, op 0x0C) if the feature bit says it's supported. |
| `RideData` | new | Single source of truth: latest value + timestamp per source (trainer power/cadence/speed, Power2Max power/cadence/balance/torque). Stale after 3 s. Running statistics for calibration. |
| `PowerOutput` | new | Decides what Zwift sees: power source + scale factor, cadence source, fallback to the trainer when the Power2Max is stale. Every path to Zwift goes through it: the Zwift async riding data, the emulated Indoor Bike Data, **and** the trainer notifications forwarded as-is today (CPS/IBD payloads get the power and cadence fields rewritten). |
| `Telemetry` | new | Samples every value at 1 Hz (setting: 1/2/4 Hz) into a RAM ring buffer with sequence numbers; records events. Serves `/log?since=<seq>`. |
| `DirConManager` | changed | Uses `PowerOutput` instead of `TrainerControl::getPower()`. Emits events to `Telemetry`. Virtual-shifting cadence comes from `PowerOutput` (Power2Max cadence when fresh). |
| `TrainerControl` | changed | ERG target can be corrected by `PowerOutput` (power match). Reads FTMS feature bits and logs them (spin-down support etc.). |
| Web UI | changed | Status: Power2Max row and live trainer/Power2Max ratio. Settings: Power2Max pairing (scan list, stored address), power source, scale factors, cadence source. New `/logger` page. |

### Logging to the PC (`/logger` page)

**On the bridge:**
- 1 Hz sample row, packed to about 48 bytes. Phase 0 measured only 67–75 KB free while
  riding (largest block 35–49 KB), so the buffer is **5 minutes (about 15 KB)**,
  allocated once at boot. That still covers Chrome's once-a-minute throttling of hidden
  tabs five times over.
- Event rows go into a separate small buffer.
- `/log?since=N` returns every row after sequence N as CSV text, so the page catches up
  after any gap. The response reports when rows were overwritten before the page could
  fetch them.

**On the PC:**
- Open `http://<bridge>/logger` in Chrome or Edge and click *Start*. Pick the file once;
  the page then appends to it continuously through the File System Access API, so
  nothing builds up in browser memory. A *Download* fallback covers browsers without
  that API.
- Fetching runs in a Web Worker. Chrome slows timers on hidden tabs to once a minute
  after 5 minutes, which matters while Zwift is full screen. The 5-minute buffer
  covers that either way.
- Each row gets the PC's clock time, so a log lines up with the Zwift activity FIT
  file (Documents\Zwift\Activities) and a head unit's FIT file.
- The page shows rows written, gaps and the file name. A *Marker* button adds a note
  row ("start ERG test", "spindown done").

**Sample row columns (first cut):**

| Group | Columns |
|---|---|
| Time | `pc_time`, `uptime_ms`, `seq` |
| Trainer | `tr_power`, `tr_cadence`, `tr_cadence_src`, `tr_speed`, `tr_rssi`, `tr_age_ms` |
| Power2Max | `pm_power`, `pm_cadence`, `pm_balance`, `pm_torque`, `pm_rssi`, `pm_age_ms` |
| Sent to Zwift | `out_power`, `out_cadence`, `out_source`, `out_scale` |
| Zwift | `mode`, `grade`, `smoothed_grade`, `gear`, `gear_ratio`, `erg_target` |
| Model | `model_power`, `drag_power`, `trainer_cw`, `residual_drag` |
| To the trainer | `cmd_type`, `cmd_grade`, `cmd_cw`, `cmd_target`, `blocked_writes` |
| Health | `free_heap`, `packets_ftms`, `packets_cps`, `packets_pm` |

Event rows: `pc_time, uptime_ms, seq, type, detail`, for example `shift,36x15 (11/24)`,
`zwift_grade,4.20`, `trainer_cmd,Grade 1.80 % Cw 0.14`, `pm_connected,-61 dBm`,
`pm_zero_offset,…`, `marker,start ERG test`.

An offline analysis page (`tools/analyse.html`, opened from disk on the PC) loads one
or more CSVs and plots power from both meters, their ratio against time/power/cadence,
and the steady segments used for calibration.

## Calibration approach

**1. Measure (phase 3).** Use steady segments only: at least 10 s with cadence within
±3 rpm and power within ±5 %, because the two meters average differently (1 Hz vs about
4 Hz). For each segment, R = trainer ÷ Power2Max. Look at R against:

| R varies with… | Points to |
|---|---|
| Nothing, constant | A slope error in one meter. Can't tell which without a third reference (head-unit ANT+ recording from another meter, or a borrowed pedal meter). |
| Power, more at low power | A zero-offset error. Check the Power2Max zero (coast 2 s, or trigger offset compensation) and the trainer spindown. |
| Flywheel speed / virtual gear | The trainer's internal resistance model, often temperature-related. |
| Time in the first 10–20 min | Trainer warm-up drift. Spindown after warming up and compare. |

**2. Choose what Zwift sees (phase 4).** The setting `Power to Zwift` has three options:
- *Trainer* (v1 behaviour).
- *Power2Max*, falling back to the trainer if the Power2Max goes quiet for 3 s.
- *Trainer × factor*. The factor is learned from steady segments and shown on the
  status page; it is only stored when you click *Use this factor*, so it can't drift on
  its own.

There's also a manual scale factor per meter, and `Cadence to Zwift` (Power2Max when
fresh, otherwise the trainer).

**3. Close the loop (phase 5).**
- **ERG power match:** with Power2Max selected, the target sent to the trainer is
  Zwift's target × the learned trainer/Power2Max ratio, plus a slow correction (about a
  10 s time constant, ±15 % limit). The Power2Max then shows what Zwift asked for.
- **Zero/spindown helpers:** a *Zero Power2Max* button (if CP offset compensation is
  supported) and *Trainer spindown* (if FTMS spin-down control is supported; otherwise
  instructions for the Saris app). Both are logged as events.
- The virtual-shifting Calibration panel compares the simulated power with the selected
  power source.

## Phases

| Phase | Scope | Done when |
|---|---|---|
| 0. Groundwork | Branch, free-heap and NimBLE connection budget, list what Zwift subscribes to in VS mode, capture the Power2Max's services and CP features. One diagnostic build for you to run. | We know RAM per buffer row, which notification paths carry power to Zwift, and what the Power2Max supports. |
| 1. Logging | `Telemetry`, `/log`, `/logger` page, events, trainer-only columns. Useful before the Power2Max is connected. | A 1-hour ride logs with no gaps while Zwift is full screen. |
| 2. Power2Max link | `BLELink` refactor, `PowerMeter`, pairing in Settings, reconnect after sleep, status row, columns in the log. | Both meters logged for a full ride; the Power2Max reconnects after a 5-minute stop without touching anything. |
| 3. Analysis | `tools/analyse.html`, steady-segment detection, R plots. Test rides: warm-up, ERG steps 150/200/250/300 W at 70/90 rpm, a free ride. | We know which kind of error the ~10 % gap is. |
| 4. Selectable output | `PowerOutput`, rewriting the forwarded notifications, fallback, cadence source, scale factors, learned factor with *Use this factor*. | Zwift shows the chosen source; unplugging the Power2Max falls back within 3 s. |
| 5. Power match and helpers | ERG power match, zero and spindown helpers, VS calibration panel on the selected source. | In ERG at 200 W, the Power2Max averages 200 ± 3 W after 30 s. |

Each phase is a pre-release `v2.0.0-alpha.N-ftms` that you can install over the network
(and roll back to `v1.6.1-ftms` the same way). Settings get new fields, so the first v2
install resets settings once; v2 will show the old values to re-enter.

## Risks

| Risk | Mitigation |
|---|---|
| A second BLE connection makes the trainer link less stable (one radio, plus scanning) | Scan only while the Power2Max is missing, with a low duty cycle; longer connection interval for the 1 Hz Power2Max; RSSI and drops logged; trainer link has priority. |
| RAM | Size the buffer from measured free heap; packed binary rows; turn the logger off in Settings if needed. |
| Rewriting forwarded trainer notifications breaks something in Zwift | Off unless *Power to Zwift* isn't *Trainer*; unit tests for every rewritten payload; phase 0 confirms which characteristics Zwift reads. |
| Power2Max BLE behaviour differs from the standard (e.g. no offset compensation over BLE) | Feature bits are read, not assumed; buttons hidden when unsupported. |
| Browser throttling or a closed tab loses data | Sequence numbers and a 5-minute buffer; the page reports gaps; logger state on the status page. |

## Decisions (2026-11-22)

- Zwift PC has Chrome and Edge: the logger writes straight to a file.
- 1 Hz sampling; faster rates later only if diagnostics need them.
- A head unit is available to record the Power2Max over ANT+ during test rides.
- The power2max app login fails, so the bridge reads the meter's firmware version itself
  over Bluetooth (Device Information Service) in the phase 0 probe.

## Phase 0 diagnostic build (`v2.0.0-alpha.0-ftms`)

- `/probe` page (linked as *Diagnostics* at the bottom of the status page):
  - *Take Zwift snapshot*: every characteristic Zwift uses, with subscriptions,
    notifications sent to Zwift, writes and reads, plus mode and heap.
  - *Probe power meter*: 12 s scan, picks the Power2Max (name, else strongest Cycling
    Power device that isn't the trainer), connects as a second connection, reads device
    information, CP features, sensor location and battery, lists all attributes, records
    30 s of measurements (raw and decoded: power, balance, torque, crank data, cadence),
    disconnects. Reports heap before/connected/after and whether the trainer stayed
    connected.
  - *Copy report*: both results as one JSON to paste back.
- Full Cycling Power Measurement parser (balance, torque, offset indicator, energy) and
  CP feature names in `lib/TrainerProtocol`, with tests.
- Fix: the trainer reconnect created a new Bluetooth client every time without freeing
  the old one.
- Footer credits Jürgen Leber and links this fork for bug reports.

## Phase 0 results (2026-11-22)

From the diagnostics report (`v2.0.0-alpha.0-ftms`, Hammer 07268, Zwift in SIM + virtual
shifting):

**Power2Max**

| | |
|---|---|
| Name / address | `P2MNG 109052`, `cb:57:07:63:7e:6c` |
| Device info | Saxonar GmbH, model P0004-8-D, hardware HW_REV_D1, software 01.01.00/f0/537, bootloader D013/38, battery 100 % |
| Sensor location | 15 = spider |
| CP features (0x110789) | pedal balance, crank revolutions, accumulated energy, offset compensation indicator, **offset compensation**, **enhanced offset compensation**, content masking, torque based |
| Not offered | accumulated torque, wheel data |
| Measurements | 1 Hz. Flags 0x0023 (balance, left reference, crank data), every other packet 0x0823 (adds accumulated energy). When no new crank event happened it repeats the previous crank data. |
| Other services | Nordic UART (6E400001…, probably the power2max app's configuration channel), Nordic DFU (00001530…, firmware update: never touched), proprietary 0x4558 in the CPS service |
| Connection | Failed twice with 574 (HCI 0x3E, connection failed to be established) before connecting in 190 ms; RSSI −55 dBm |

Consequences:
- Zeroing over Bluetooth is supported (CP Control Point op 0x0C, enhanced 0x10), so phase 5
  can have a working *Zero Power2Max* button.
- Cadence comes from crank events (1/1024 s), steady at 84.9–85.3 rpm in the sample.
- Connection attempts need automatic retries (alpha.1 retries 4 times).

**Zwift**

Power and cadence reach Zwift by **three** paths at the same time, all at about 1 Hz:

| Path | Characteristic | Source |
|---|---|---|
| Zwift protocol riding data | 00000002-19ca-4651-86e5-fa29dcdd09d1 | Generated by the bridge from `TrainerControl` |
| FTMS Indoor Bike Data | 0x2AD2 | Forwarded unchanged from the trainer |
| Cycling Power Measurement | 0x2A63 | Forwarded unchanged from the trainer |

Phase 4 must replace power (and cadence) consistently in all three, or Zwift may mix
sources. Zwift is also subscribed to FTMS Status (0x2ADA) and the Control Point (0x2AD9),
so it receives the trainer's responses to the bridge's own commands (about 300 each per
ride segment). Harmless so far, noted for cleanup. Zwift subscribes to the Hammer's Wahoo
extension characteristic (A026E005…) but nothing arrives on it.

**Bridge**

- Second connection costs about 6 KB of heap; the trainer stayed connected and kept
  sending at 1 Hz during the 45 s probe.
- Free heap: 90 KB at the Zwift snapshot, 75.5 KB before the probe, 67 KB afterwards
  (largest block 35 KB). The probe's own results stay in memory (about 8 KB) until the
  next reboot, which explains part of it. Phase 1 logs free heap every second, so any
  slow leak in long rides shows up.

**Fixed in alpha.1:** *Copy report* didn't work (the browser clipboard API needs https;
now falls back to the older copy method, plus a *Download report* button); connection
retries.

## Phase 1: logger (`v2.0.0-alpha.2-ftms`)

**Bridge** (`src/Telemetry.cpp`):
- 1 Hz samples, 76 bytes each, 240 kept (4 minutes, 18 KB), plus 96 events × 48 bytes (5 KB).
  Both are allocated at boot, before Bluetooth starts.
- `GET /log/info`: version, boot id, buffer sizes, column names.
- `GET /log?s=<next sample>&e=<next event>`: chunked text, at most 120 rows of each per
  response, with `G` lines for overwritten rows and `M,1` when more is waiting.
- `POST /log/marker` (`text=…`).
- Events: boot (with reset reason), trainer connected/disconnected, FTMS control
  granted/refused/lost, failed trainer commands, Zwift connected/disconnected, mode
  changes, shifts, ERG targets, settings saved, probe results, markers.
- Status page shows whether a logger is fetching.

**Browser** (`/logger`): nothing to install.
- A Web Worker ticks every second, so Chrome's background-tab throttling doesn't apply.
- Rows go into IndexedDB as they arrive, so a reload or crash loses nothing that was
  already fetched; a recording that was running resumes when the page reopens.
- A bridge reboot and any gap are written into the log as events.
- *Download CSV* gives one file per recording: `pc_time,row,<41 sample columns>,event,detail`.
  `row` is `sample` or `event`, so a filter in Excel separates them.
- The File System Access API (writing straight to a file) needs https, which the bridge
  doesn't have, so the page doesn't use it.

## Phase 2: Power2Max link (`v2.0.0-alpha.3-ftms`)

- `src/PowerMeter.cpp`: one FreeRTOS task (core 0) does all radio work for the meter.
  - Connects directly to the stored address (3 s attempt, 3 s pause), no scanning, and
    only while the trainer is connected. NimBLE can't scan and initiate at the same time,
    so the trainer's reconnect scans keep priority.
  - Relaxed connection interval (80–120 ms) for the 1 Hz meter.
  - Subscribes to Cycling Power Measurement with a confirmed CCCD write; reads battery
    on connect and every 10 min; RSSI every 5 s.
  - Power, crank-event cadence (drops to 0 after 3 s without a revolution) and left-leg
    balance (converted from the meter's reference pedal).
- Pairing in *Settings > Power meter*: *Find power meters* (10 s scan for Cycling Power
  devices other than the trainer), *Use*, *Forget*, or enter the address. Stored in NVS
  (`shiftr-v2` namespace), applied without a reboot; existing settings are untouched.
- Status page: *Power meter* row (power, cadence, L/R balance, battery, signal) and
  *Trainer ÷ meter*, the 30 s ratio while both read over 50 W.
- Logger: `pm_*` columns filled; events for paired/forgotten, searching, connected (with
  attempts and battery), disconnected.
- The diagnostics probe pauses the meter task and refuses to run while the meter is
  connected.
- Power to Zwift is unchanged (still the trainer) until phase 4.

## First log (2026-11-22 16:00, 13 min, `alpha.3`)

- Data integrity: no missing samples, trainer and Power2Max both 1 packet/s, meter data
  never older than 1.1 s, power aligned at lag 0 (correlation 0.98).
- Heap: about 60 KB free with trainer, meter and Zwift connected; largest block steady at
  31.7 KB. No sign of a leak in this short ride.
- One 5.4 s main-loop stall, at the trainer (re)connect: v1 discovers the trainer's
  services in the main loop. Only on reconnects; candidate for moving into a task later.
- Event text over 39 characters is cut ("battery 1"): shortened in alpha.4.
- Cadence: trainer and Power2Max agree, median difference 0.2 rpm.
- Power, 10 s steady windows (n = 109, 83-501 W): trainer = 1.005 × Power2Max + 9.4 W.
  Close to a constant offset, not a scale error, and it grows with flywheel speed:
  −0.5 W at 20-30 km/h, +7.5 W at 30-35, +12 W at 35-40, +16 W at 40-45. That pattern
  fits the trainer's internal loss model (spindown calibration) better than a Power2Max
  scale error. Expected with perfect meters: trainer 2-4 % *below* the Power2Max.
- Second-to-second spread is mostly flywheel energy: the trainer reports brake power,
  so it reads high while the flywheel slows (ratio 1.23) and low while it speeds up
  (1.00). About 3.8 kg equivalent at flywheel speed.

Test plan for the next ride: spindown in the Saris app after a 10 min warm-up; coast 3 s
before each block (Power2Max auto zero); ERG blocks at the same power with two
different cadences (same power, different flywheel speed) to separate a power-dependent
error from a speed-dependent one.

## Comparison test (2026-11-23, Saris spindown, Power2Max 52/36 bike then Red 50/36 bike with Quarq)

ERG blocks from `tools/workouts`, 95 s per half-block after 25 s settling. The Hammerhead Karoo
recorded each meter over ANT+; after correcting its clock (+9 s) it matches the bridge's
Bluetooth readings within 0.0–0.9 %, so both radios read the meters identically.

| Block | Flywheel km/h | Trainer ÷ Power2Max | Trainer ÷ Quarq | Quarq ÷ Power2Max |
|---|---|---|---|---|
| 160 W, 70 rpm, 36T | 25 | 1.038 | 0.937 | 1.108 |
| 160 W, 95 rpm, 36T | 33 | 1.023 | 0.945 | 1.083 |
| 205 W, 70 rpm, 36T | 25 | 1.021 | 0.926 | 1.103 |
| 205 W, 95 rpm, 36T | 33 | 1.007 | 0.930 | 1.083 |
| 250 W, 70 rpm, 36T | 24-25 | 1.039 | 0.906 | 1.147 |
| 250 W, 95 rpm, 36T | 33-34 | 1.018 | 0.899 | 1.132 |
| 205 W, big ring, low cadence | 35-36 | 1.043 | 0.959 | 1.088 |
| 205 W, big ring, high cadence | 45-46 | 1.074 | 0.969 | 1.108 |

- **Quarq reads 10.6 % above the Power2Max on average (8–15 %)**, using the trainer as a
  go-between. Matches the rider's experience outdoors.
- The trainer reads relatively higher as flywheel speed rises: about +0.15–0.2 % per
  km/h against *both* meters, so that's the trainer, not either meter.
- With 2–4 % chain loss the trainer should read 0.96–0.98 × crank power. Against that,
  the Power2Max is about 4–6 % low or the Quarq about 4–8 % high, or a mix. A second
  trainer (KICKR CORE) would split it; ride the Red bike first next time to cancel
  trainer warm-up drift.
- Pedal balance: Power2Max 51–53 % left, Quarq 50–53 %; both are spider estimates, and the
  Karoo shows the same values as the bridge.
- Logging issues fixed in alpha.5: Zwift re-sends the ERG target every second, which
  logged 2,797 events and overflowed the event buffer (two gaps); now only changes are
  logged. The Power2Max took up to 7 minutes to reconnect while being pedalled: it only
  advertises for about a minute after waking. The search now listens 5 s per attempt with
  0.5 s pauses, and the status page explains letting it sleep and waking it.
- Bridge health over 70 min: heap 82–87 KB free, no leak; the only pause is the known
  5 s trainer reconnect.

Phase 4 direction: the rider's reference is the Quarq, so Zwift should get
*Power2Max × ~1.10* (Quarq-equivalent), falling back to the trainer with a speed-aware
factor when the Power2Max is missing.

## Race log (2026-11-24, 67 min pedalling, `alpha.5`)

- Steady stretches: trainer ÷ Power2Max 1.032 (1.045 at 20–30 km/h, 1.028 at 30–35 km/h), in
  line with the comparison test. Whole race: trainer 226 W, Power2Max 220 W, so
  Power2Max × 1.106 (Quarq scale) would have been 243 W.
- No missing samples, no loop stalls, heap 76–85 KB, Power2Max connected 97.6 % of the time
  the trainer was.
- **The bridge rebooted with a crash ("reset panic") at 17:07**, two hours before the race,
  with nobody riding. Cause unknown. Core dumps to flash are enabled in this framework, so
  alpha.6 adds `/crash` (summary), `/crash/dump` (ELF core dump) and `/crash/clear`, a crash
  section on the diagnostics page, and a boot event naming the crashed task. The alpha.5 and
  alpha.6 ELF files are kept for decoding.

## Crash 2026-11-24 17:07: cause and fix (`alpha.7`, `v1.6.2`)

Core dump (alpha.5, ELF SHA matches `bc87c5e5119ce11a`), task `nimble_host`:
`abort` ← `std::terminate` ← `__cxa_throw` ← `operator new` ←
`std::vector<NimBLEAdvertisedDevice>::push_back` ← `BTAdvertisedDeviceCallbacks::onResult`
(BTAdvertisedDeviceCallbacks.cpp:18) ← `NimBLEScan::handleGapEvent` ← advertising report.

Cause (inherited from upstream SHIFTR): while the trainer is off the bridge scans without end
and appended *every* advertisement report to `scannedDevices`, without checking the address
and without a limit. Phones and watches change their advertising data all the time, so the
controller's duplicate filter reports them again and again. After about 20 hours with the trainer
off (since the end of the 11-23 test) the vector had to grow again, `operator new` couldn't find
a big enough block, threw `bad_alloc` in the NimBLE task, and the ESP32 aborted. v1 has the same
bug; v2 just has less free heap, so it hits it sooner.

Fix:
- keep only devices with a name (the trainer is chosen by name, the settings page lists names);
- each address once;
- at most 24, with `reserve()` at start so the list never reallocates (pointers into it stay
  valid); the trainer can always take the last slot so a crowded room can't keep it out;
- a mutex between the NimBLE task (writer) and the main loop (readers);
- one static scan callback object instead of a new one per scan start (small leak).

v1.6.2 also gets the trainer reconnect client leak fix from v2 alpha.0.

## KICKR CORE vs Quarq (2026-11-25, Red bike, KICKR spindown, `alpha.7`)

Same workout; Power2Max bike not tested (no QR adapter). Karoo clock +3 s; Karoo vs bridge
0.999–1.007.

| Block | KICKR ÷ Quarq | Saris ÷ Quarq (Mon) | Saris ÷ Power2Max (Mon) |
|---|---|---|---|
| 160 W 70 / 95 rpm | 0.910 / 0.927 | 0.937 / 0.945 | 1.038 / 1.023 |
| 205 W 70 / 95 rpm | 0.911 / 0.922 | 0.926 / 0.930 | 1.021 / 1.007 |
| 250 W 70 / 95 rpm | 0.913 / 0.929 | 0.906 / 0.899 | 1.039 / 1.018 |
| 205 W big ring lo / hi | 0.945 / 0.938 | 0.959 / 0.969 | 1.043 / 1.074 |
| **Mean** | **0.924** | **0.934** | **1.033** |

- Two trainers from different makers agree on the Quarq within about 1 %.
- Drivetrain loss means a trainer should read 0.96–0.98 of crank power. Against that, the
  Quarq reads about 4–7 % high and the Power2Max about 4–7 % low. The truth is most likely
  between the two meters, about 5 % from each, if the trainers are right (each rated ±2 %).
- The ratio rises with cadence and big ring on both trainers and against both meters, so it
  is most likely drivetrain efficiency (lower chain tension at the same power), not a trainer
  error. This replaces the earlier reading of the Saris speed trend.
- Implication for phase 4: crank-equivalent power ≈ Power2Max × ~1.05 ≈ trainer ÷ ~0.97;
  Quarq scale ≈ Power2Max × 1.10.

Correction (2026-11-25): the Red bike's small ring is 37T, not 36T, so at the same cadence its
flywheel ran about 2.8 % faster than the Power2Max bike's. Measured flywheel speeds per block
differed by −2 % to +6 %, mostly from cadence. With the ratio's speed sensitivity (~0.0018 per
km/h, both bikes and both trainers), matching the speeds moves Saris ÷ Quarq from 0.9339 to
0.9332 and Quarq ÷ Power2Max from 1.1064 to 1.1072: no change to any conclusion. Power meters
measure at the spider, so chainring size doesn't affect their reading; the KICKR session used
only the Red bike.

## Phase 4: power to Zwift (`alpha.8`)

- `lib/Calculations/src/PowerCalibrator.*` (pure, tested): corrected meter = meter × scale;
  learned factor = EMA(crank) ÷ EMA(trainer) over steady samples (both fresh, > 60 W,
  > 50 rpm, flywheel speed steps < 0.54 km/h for 6 s), running mean for the first samples then a
  300 s time constant; prior = saved factor or 1/(1 − chain loss); drift warning after 120 s of
  evidence beyond ±4 %, clears below 3 %. Output: meter when fresh, else trainer × factor.
  ERG target ÷ factor.
- `src/PowerOutput.cpp`: inputs at 1 Hz, NVS settings (`po_mode`, `po_scale` 1.055,
  `po_loss` 3.0, `po_drift` 4.0, `po_factor`), events (`power_output`), endpoints
  `/power/settings` (GET/POST), `/power/reset`, `/trainer/release`, `/trainer/resume`.
- Zwift paths: Zwift async riding data and emulated IBD use the output; forwarded IBD (power
  + cadence) and CPS (power) payloads are rewritten
  (`TrainerProtocol::rewriteIndoorBikeData/rewriteCyclingPowerMeasurement`, tested).
- ERG, FTMS-emulation target power and the target-power virtual shifting mode use
  `trainerTargetFor()`. Virtual shifting uses the power meter's cadence when it is the source.
- Trainer release: no scanning while released; the power meter may connect then; on resume
  the learning resets (assumes a spindown happened).
- FTMS Fitness Machine Feature read at connect; spin-down control (target setting bit 15)
  reported in settings and as an event. A built-in spindown can follow if the Hammer has it.
- Logger: new columns `trainer_factor, drift_pct, drift_warning, trainer_released`;
  `out_source` can be `none`.
- Replay of real rides through the calibrator: Monday's Power2Max test and the 11-24 race
  gave no warnings; the learned factor stayed within ±3.1 % of the baseline.

## Ride 2026-11-26 (`alpha.8`): findings, fixes in `alpha.9`

- Power output: Power2Max × 1.055 to Zwift 89 % of the captured time, trainer fallback during the
  re-pairing at the start; output ÷ trainer 1.029 while pedalling. Learned factor 1.012–1.050,
  saved 1.0308 / 1.0179 / 1.0262, no drift warning. Heap 80–107 KB free.
- The Hammer reports FTMS target setting features 0x0000E00C: power, resistance, simulation,
  wheel circumference **and spin down control**, so a built-in spindown is possible.
- *To Zwift* lagged the Power2Max by up to a second: the output was recomputed once per second on
  a grid unrelated to the meter's packets. alpha.9 recomputes it every 100 ms
  (`Calibrator::compute`), learning stays at 1 Hz.
- **Logger lost 06:11–08:23** (2 h 12 min): the page stopped fetching exactly 5 min after Start
  and resumed without a reload when brought back, which is what Edge's sleeping tabs (efficiency
  mode) or Chrome's energy saver do to background tabs; they freeze the Web Worker too. The
  logging PC wasn't the one linked here, so the exact setting couldn't be checked. alpha.9: the
  page notices any pause over 20 s, logs a `logger_paused` event with its length and shows a
  warning with the fix; the instructions now say to run the logger in its own window.
- The old core dump is still stored (logged at every boot) until it is cleared.

## Built-in spindown (`alpha.10`)

- `TrainerProtocol`: `ftmsSpinDownControl()`, `parseSpinDownResponse()` (speed range in 0.01 km/h),
  `SpinDown` state machine (idle → starting → speed_up → coast → success/failed; 5 s answer
  timeout, 2 min procedure timeout, result shown 60 s; remembers a trainer-initiated request).
  Messages are fixed strings because the machine is updated inside spinlocks. Tests added (49).
- `TrainerControl`: `startSpinDown()` requires FTMS, spin-down support (target setting bit 15) and
  control; the start command goes out from the main loop; while active no other command is sent
  (Zwift's grade/ERG updates stay pending); the control-point response and Fitness Machine Status
  0x14 drive the machine; afterwards Start/Resume and the last command are re-sent and, on
  success, `PowerOutput::onTrainerRecalibrated()` resets the learned factor.
- Endpoints `/trainer/spindown`, `/trainer/spindown/cancel`; `/live` gains `sd_*`; status page
  shows step-by-step instructions with the live trainer speed; the drift warning and a
  trainer-initiated request offer *Spindown*; events `spindown`.
- Not yet tried on the Hammer: the exact speed range and status sequence it sends are logged as
  events on the first run.

## Stability review of alpha.10 and fixes (`alpha.11`)

Trigger: after a cold power-up the bridge needed several RESETs and Zwift didn't see it. Live
check from the PC once it was up: DirCon port 8080 open, mDNS answered 3/3 with the
`_wahoo-fitness-tnp` service, no core dump, reset reason power-on, so the bridge was healthy.
Most likely Zwift was started before the bridge and didn't rediscover it, and the RESETs are the
GPIO0 cold-boot quirk (alpha.8–10 were all installed over the network, so this was v2's first
cold start). A code review of everything since v1.6.2 found no boot-time crash or hang path.

Fixed bugs from the review:
- **Trainer search could stop for good** (B1, inherited, made likelier by v2): `doScan` returned
  `false` when another scan (power meter pairing, probe) was running, which removes the timer
  task; the trainer was then never searched for again until a reboot. Now it retries.
- **Timers touched from other tasks** (B2, inherited): the scan-end callback ran in whichever task
  stopped the scan (NimBLE host, or the power meter task inside `NimBLEClient::connect`), and the
  scan callback called `stopScan()`, both changing arduino-timer state, which isn't thread safe.
  Now the callback sets a flag and the main loop acts on it; `onResult` only stops the radio scan.
- **Power meter attempts listened continuously** (B3): the default connect scan window (16/16)
  meant 100 % receive for 5 s per attempt; now 60 ms / 30 ms.
- **Power meter could connect during the trainer's service discovery** (B4): `connected` is set in
  the connect callback, before discovery. New `isTrainerReady()` (after `onConnected` and the
  subscription restore) gates the meter's attempts and pairing scan.
- **Unlocked String/vector in PowerMeter** (B5): `scanError` and `found` now under `pairingMutex`,
  no allocation inside the spinlock.
- **Spindown** (B6): Zwift's pass-through control-point writes are blocked during a spin down in
  every mode, not only with the Zwift protocol; a "control not permitted" answer to the spin down
  drops control so it's requested again; an unparsable response is ignored.
- Not changed (rare, noted): NimBLE's client list is modified by `createClient`/`deleteClient` from
  different tasks without a lock (B7); the meter's client is now only created after the trainer is
  ready, which removes the realistic overlap.

## Ride 2026-11-27 (`alpha.10`, ERG workout) and fixes (`alpha.12`)

Log 14:25–15:27, 3615 samples, no gaps or stalls. ERG held the target: the corrected meter
(P2M × 1.055) was within ~1 % of the target in the work intervals (e.g. 364 × 1.055 = 384 W
for 380 W).

**Power meter reconnects.** Connected after 6 tries at start-up. It dropped at 14:28:16 (error 0)
after the cranks had been still since at least 14:27:30, so the meter went to sleep; it came back
after 54 tries at 14:33:18, three seconds after Zwift entered the ride (14:33:15), i.e. when the
cranks moved. A mid-ride drop (error 524, 15:23:24) reconnected on the first try in 8 s. The long
search was the meter sleeping, not attempts failing. During the 7 minutes of continuous-listen
searching the trainer's data age was unchanged (p95 919 ms vs 888 ms connected), so full
listening costs the trainer link little; the case worth protecting is a whole ride without the
meter (other bike, flat battery).

**Two-stage listening.** Attempts keep the alpha.5 timing (5 s, 0.5 s apart). Each attempt now
listens all the time (16/16) for the first 90 s of a search and again for 90 s whenever riding
starts after a stop of 30 s or more (the moment the meter wakes and advertises), and 30 ms of
every 60 ms otherwise. Events: `listening fully` / `listening half the time`, and the connected
event says which was used.

**Pairing needed 'Use' three times.** The settings page loaded the meter's state once after
'Use', so it showed "searching" and still listed the meter with its 'Use' button; each press
saved the pairing again and made the meter task drop the attempt and start over. Now a repeat
'Use' for the paired meter changes nothing, the found list is cleared after pairing, the paired
meter shows "in use", and the page refreshes the state every 2 s (try count, then connected with
battery and RSSI).

**False drift warning.** "+5.6 %: spindown advised" at 14:38:44, cleared 14:40:23. The meter/
trainer ratio was 1.17 in the first minute of pedalling and 1.10 in the second, then 0.99–1.06
for the rest (whole ride 1.024 against the 1.031 baseline, i.e. the trainer was fine). The
learner started as a plain running mean, so the first 30 s set the factor (1.0123 → 1.13).
Now: no learning in the first 120 s of riding (a stop of 60 s starts a new warm-up), and the
starting factor counts as 120 s of evidence. Replaying the 1 Hz logs through a copy of the
algorithm: 11-27 max drift 2.5 %, no warning (was 5.6 %, warning at 14:38:42, matching the
bridge's 14:38:44); 11-23 (Quarq bike with the P2M scale) and 11-25 (KICKR) still warn, as they
should; 11-24 and 11-26 unchanged, no warning. 3 new unit tests.

## Ride 2026-11-28 (`alpha.12`, 2 h SIM + virtual shifting) and fix (`alpha.13`)

Logger started ~7 min in; the 4-minute back-fill covers from 05:38, events from 05:31. 7162
samples, no gaps, one 5.3 s main-loop stall (below). Heap minimum 63 kB, largest block 43 kB.

- **Power meter:** first try at start-up (listening fully). The cranks stopped 06:06:17–06:08:02;
  the meter slept and dropped at 06:07:34, and reconnected at 06:08:08, 6 s after riding resumed
  (try 7, listening fully).
- **Calibration:** no drift warning. Factor 0.993–1.034, whole-ride meter/trainer ratio 1.015
  (baseline 1.031, drift −1.6 %). Lowest drift −3.7 % in the 10 minutes after the stop, when the
  ratio dipped to 0.98; cause unknown (meter wake-up or trainer temperature), worth watching.
- **Trainer reconnect mid-ride:** 06:17:21 at 160 W, back in 6 s, Zwift stayed connected and the
  meter kept supplying power. The trainer's connection and service discovery run in the main loop
  (inherited), so the loop paused 5.3 s and Zwift got no updates for that time.
- **Bug, introduced in alpha.11: trainer connected twice at start-up** (05:31:18 and 05:31:22, no
  disconnect between). `start()` and `setRemoteDeviceNameFilter()` both call `startScan()` at
  boot, which added two scan tasks. Up to alpha.10 the second found the scan running and removed
  itself; since the B1 fix it keeps retrying, so it waited all night, fired once the trainer had
  been found, started a new scan, and the second scan end scheduled a second connect task that
  replaced the fresh connection without telling `TrainerControl`. Harmless here (before Zwift
  connected) but not by design. Fixed: `startScan()` keeps a single scan task, `handleScanEnd()` a
  single connect task, `doConnect()` never replaces a working connection, and the rescan path in
  `doScan()` reports the disconnect.

## Ride 2026-11-30 (`alpha.13`, fans off) and fixes (`alpha.14`)

52 min, avg 191 W corrected meter, SIM + virtual shifting. One trainer connection at power-on
(alpha.13's fix works), meter on the first try, no gaps; the only stall is the trainer connect at
boot. Link health the same as 11-28 (trainer data age p95 874 ms, meter 944 ms, RSSI −61/−59).

**Heat:** no sign of it in the bridge or the radio links. The meter/trainer ratio started high and
fell during the ride: 1.06 for the first ~30 min, 1.05 to 19:45, then 1.00–1.03. 11-28 shows the
same shape, smaller (1.03 → 1.01). Overall 1.042 vs 1.014 on 11-28 at the same power (180–210 W:
1.044 vs 1.008). Learned factor 1.021–1.050, drift at most +1.8 %, no warning. Whether the
difference is temperature (it shrinks as things warm up, the opposite of what heat build-up
would do), lower cadence (80 vs 86 rpm) or something else can't be told from these logs.

**Crash in alpha.13** (found on the bridge: `/crash`, ELF hash `0e7f86f1b2dfd575` = alpha.13):
StoreProhibited after `operator new` failed in `NimBLEAdvertisedDevice()` in
`NimBLEScan::handleGapEvent`, NimBLE host task. The trainer scan ran until the trainer turned up;
NimBLE keeps scannable advertisers whose scan response it never got in its own result list
(with `maxResults = 0` it only erases a device after its callback ran), and phones rotate their
addresses, so a scan left running for hours with the trainer off filled the heap. Same signature
as the 11-25 dumps; the alpha.7 fix only covered SHIFTR's own list. Fix: trainer scans last 30 s,
which makes NimBLE clear its list, and the next one starts a second later; a scan that found
other devices but not the trainer goes straight back to scanning.

**Zwift doesn't see SHIFTR when the trainer is asleep.** Zwift finds DirCon devices by mDNS and
reads the `ble-service-uuids` TXT entry, which SHIFTR left empty until the trainer connected
(the bridge's own services were never listed because they're added before the callback). The TXT
record's TTL is 4500 s (checked from the PC), so a Zwift started before the trainer woke up keeps
the empty list. Fix: the trainer's services, characteristics and the values Zwift reads are saved
(NVS `tr_services`, at most once a minute, only when changed) and recreated at boot when the
saved trainer matches the configured name. The mDNS record lists the full set from boot (live
record now: Zwift `00000001-19ca…`, FTMS `0x1826`, CPS `0x1818`, Saris `c0f4013a…`), Zwift's
service discovery and reads are answered from the saved copy, its subscriptions are kept and
applied when the trainer connects, as after a mid-ride reconnect.

## Race 2026-12-01 (`alpha.14`) and fix (`alpha.15`)

73 min of log, avg 204 W, peak 925 W, SIM + virtual shifting. Meter on the first try twice, no
drift warning (−2.7 … −0.4 %), trainer data age p95 651 ms, meter 945 ms, heap ≥ 78 kB.

**Timeline of the incident.** 05:58:01 Zwift disconnected (Zwift crashed; the bridge's data was
normal up to that second, no stall). 05:58:55 the restarted Zwift connected. ~05:59:02 the bridge
rebooted: reset reason task watchdog. 05:59:04 boot, 6 remembered trainer services published;
05:59:06 Zwift reconnected (before the trainer, the alpha.14 change working as intended);
05:59:10 trainer, 05:59:11 control and virtual shifting back, 05:59:15 meter. Bridge outage ~9 s.

**Cause, from the core dump** (`/crash/dump` read from the PC, ELF hash `b4552f088b293140` =
alpha.14): the AsyncTCP task was in `NimBLERemoteDescriptor::writeValue` ←
`BTDeviceManager::changeBLENotify` ← `onCharacteristicSubscriptionChanged` ←
`Characteristic::addSubscription` (Zwift subscribing after its restart), while the loop task was
in `NimBLERemoteCharacteristic::writeValue` ← `TrainerControl::sendFTMS` (a control-point write).
Two blocking GATT requests on the same trainer connection from two tasks; the AsyncTCP task is
on the task watchdog (`CONFIG_ASYNC_TCP_USE_WDT`, 5 s) and didn't come back in time. The panic
is reported in IDLE0 because that is where the watchdog interrupt landed. Latent since
TrainerControl started writing the control point from the loop (v1 had only Zwift's writes);
it needs Zwift to (re)subscribe while the bridge is driving the trainer, i.e. a Zwift restart
mid-ride.

**Fix:** no GATT calls in the AsyncTCP task. Subscription changes and pass-through writes from
Zwift are queued and done by the main loop (`BTDeviceManager::processGattQueue`, up to 4 per
loop, dropped when the trainer disconnects; subscriptions are restored on connect as before).
Zwift's reads are answered from a cache filled at connect (every readable characteristic is read
then, in the loop) or remembered from the last connection.

## Ride 2026-12-02 (`alpha.15`) and fix (`alpha.16`)

87 min of log, SIM + virtual shifting throughout, no reboot (bridge up since the alpha.15 install
on 12-01 07:26, 35 h including a night with the trainer off: the 30 s scans hold), heap ≥ 76 kB.

- **Meter:** dropped at 18:41:23 while the cranks were still and slept; 73 tries over 6.7 min,
  then "listening fully" when riding started (18:48:02) and connected 4 s later.
- **Trainer unplugged** (rider's marker) 18:48:31, reconnected 18:49:28, control and shifting
  back at once, Zwift stayed connected. The loop paused 2.6 s at the disconnect (a control-point
  write waiting for the dead link) and 6.9 s during the reconnect, against 4.4–5.3 s before:
  alpha.15 read every readable characteristic during the connect. alpha.16 reads only values it
  doesn't know yet; remembered ones are refreshed from the queue afterwards, one per loop pass.
- **Output accuracy:** with the meter as source, Zwift's power equalled meter × 1.055 within 2 W
  in 97.5 % of samples; the rest are the 1 Hz log catching a new meter reading before the 100 ms
  output refresh. 19 samples of 0 W while the trainer still showed power: 5 short coasts (the
  meter's crank events stop too); the trainer's own power lags the flywheel.
- **Calibration:** meter/trainer 1.016–1.033 per 10 min, 1.025 overall; factor 1.016–1.035,
  drift −2.7 … +0.5 %, no warning.

## Rides 2026-12-03 (ERG workout) and 2026-12-04 (`alpha.16`)

Both clean: no reboot, no stall except the trainer connect itself, heap ≥ 65 kB. The trainer
reconnect pause is 5.0 s / 4.6 s (alpha.15: 6.9 s).

- **12-03:** the trainer dropped at 18:24:46 after ~10 min connected and idle (no riding yet; the
  trainer's own sleep) and reconnected 4 s after riding started; the meter woke with it (89
  tries, then connected 5 s later). ERG held the target: 5 s average of meter × 1.055 against the
  target, median +0.4 % (p10 −4.1 %, p90 +5.9 %); by target band within 1 % except recovery
  (145 W target, 149 W delivered). The trainer sends ~1 packet/s in ERG and several in SIM.
- **12-04:** meter/trainer 1.042–1.054 every 10 min, 1.047 overall, the highest so far; drift up
  to +2.0 %, no warning. The learned factor (1.046–1.050) followed it.
- **What the ratio depends on** (6 rides, steady samples after the first 10 min): about +1.7 % per
  100 W and −0.14 % per rpm; the larger part is a per-ride offset (−1.5 % on 11-28 to +2.1 % on
  12-04 after allowing for power and cadence), which the 300 s learning absorbs. No change made:
  Zwift gets the meter's power, and the factor only matters for the fallback and ERG targets.
