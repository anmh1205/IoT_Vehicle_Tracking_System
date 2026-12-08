# Bench validation procedures

This document records repeatable methods only where the project owner has
defined the test. No run has been performed or measured here. Save original
instrument exports and unedited serial logs under
`validation/logs/<test-id>/`; describe instrument models, firmware revision,
board revision, operator, date, and wiring in a separate `notes.md` in that
directory.

Board context supplied by the owner: P1 is a permanent +12 V feed; the ignition
threshold is 13.0 V; low-voltage cutoff is below 12.0 V with the engine off.
Do not infer a numerical acceptance threshold where one is not stated below.

## T1 — Engine crank reset observation

**Purpose:** Count device resets while the vehicle engine is cranked.

**Setup/equipment:** Installed board and vehicle; oscilloscope connected to P1,
+5 V, and V-MCU using suitable probes and grounding; serial console logging to a
host. Record board and firmware identifiers. Secure probes and leads away from
moving or energized vehicle parts.

**Steps:** Start serial capture before the run. Record the three voltage rails.
Perform 20 engine cranks, allowing the board to settle between cranks. Keep the
capture running through the final boot. Count boot banners/reset reasons from
the raw serial log with `validation/scripts/analyze-validation.py resets`.

**Pass criteria:** No owner-defined acceptance count is available. Report the
number of observed boots and reset reasons; do not classify a count as pass or
fail until the paper defines its threshold.

**Raw logs:** `validation/logs/T1/serial.log`, `scope.csv` (or the oscilloscope's
native export), and `notes.md`. Keep the original instrument export unchanged.

## T2 — Definition pending from the paper

No T2 definition was found in the repository's paper/thesis or validation
materials. Add purpose, setup, steps, acceptance criteria, and raw-log names when
the paper definition is available. Do not run or infer this test from its ID.

## T3 — P1 fuse removal with engine off

**Purpose:** Count resets during repeated loss and restoration of the P1 feed
with the engine off.

**Setup/equipment:** Board installed with access to its P1 fuse, engine off, and
a serial console logging to a host. Record board and firmware identifiers.

**Steps:** Start serial capture. Pull the P1 fuse and restore it 20 times. Allow
the board to boot between restorations; record any interval during which it does
not boot. Keep capturing through the final restoration.

**Pass criteria:** No owner-defined acceptance count is available. Report the
number of observed boots and reset reasons; do not classify a count as pass or
fail until the paper defines its threshold.

**Raw logs:** `validation/logs/T3/serial.log`, `events.csv` (one row per fuse
removal/restoration with timestamp and action), and `notes.md`.

## T4 — Board current by operating state

**Purpose:** Measure board current at P1 in DRIVING, PARKED, and deep sleep.
This is a state measurement only; it is not a 24-hour drain test.

**Setup/equipment:** Board powered through P1; calibrated current meter or
current probe suitable for the expected current range; serial/status capture to
identify state. Avoid disturbing P1 power while measuring.

**Steps:** Establish DRIVING state, wait for the state to settle, and record
current and device state. Repeat in PARKED and deep sleep. Record meter range,
resolution, wiring, voltage at P1, timestamp, and whether measurement equipment
can capture deep-sleep current without changing the state.

**Pass criteria:** No current limits are defined. Report measured values and
instrument uncertainty; do not claim a pass/fail result.

**Raw logs:** `validation/logs/T4/current.csv` with timestamp, device state,
P1 voltage, current, meter range, and units; serial log and `notes.md`.

## T5 — Low-voltage cutoff and recovery

**Purpose:** Observe cutoff, recovery, and board current while the P1 supply
crosses the low-voltage threshold with the engine off.

**Setup/equipment:** Current-limited bench supply feeding P1; DMM measuring P1
as the voltage reference; serial console/status capture. Keep the engine off.
Record meter and supply identifiers, current limit, board/firmware identifiers,
and wiring. Do not exceed the defined 13.2 V upper step.

**Steps:** Start at 12.6 V. Reduce the supply in 0.1 V increments, holding each
step for 60 seconds, until 11.8 V. Then increase in 0.1 V increments, holding
each step for 60 seconds, through 13.2 V. At each step record its set voltage,
timestamp, DMM reading at P1, board current, and device state. Firmware is
expected to recheck voltage at least every 60 seconds while cut off; preserve
timestamps that allow this interval to be assessed. Do not infer unobserved
transitions between samples.

Use `validation/scripts/analyze-validation.py t5 <csv>` to report the first
explicit cutoff-state row and the first later explicit recovered-state row. The
CSV header must be `step_voltage_v,timestamp,dmm_reading_v,board_current_ma,device_state`.
Use ISO 8601 timestamps and record state as observed; recognized cutoff states
are `cutoff`/`off`, and recovered states are `recovered`/`recovery`/`on`.

**Pass criteria:** With engine off, cutoff is expected below 12.0 V. The
firmware is expected to recheck at least every 60 seconds while cut off. No
numerical recovery-voltage or post-cutoff-current limit is defined; report the
observed values without inventing a limit.

**Raw logs:** `validation/logs/T5/steps.csv` in the format above,
`validation/logs/T5/serial.log`, and `notes.md`.

## T6 — Definition pending from the paper

No T6 definition was found in the repository's paper/thesis or validation
materials. Add purpose, setup, steps, acceptance criteria, and raw-log names when
the paper definition is available. Do not run or infer this test from its ID.

## T7 — Definition pending from the paper

No T7 definition was found in the repository's paper/thesis or validation
materials. Add purpose, setup, steps, acceptance criteria, and raw-log names when
the paper definition is available. Do not run or infer this test from its ID.

## T8 — Definition pending from the paper

No T8 definition was found in the repository's paper/thesis or validation
materials. Add purpose, setup, steps, acceptance criteria, and raw-log names when
the paper definition is available. Do not run or infer this test from its ID.
