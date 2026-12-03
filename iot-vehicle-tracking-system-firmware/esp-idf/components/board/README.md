# Board

| Source | Responsibility |
| --- | --- |
| `include/board` | Public setup, RTC, power and sensor APIs, plus the dedicated PCB pin map |
| `src/board.c`, `src/board_task.c` | Driver wiring, ADC sampling and latched IMU events |
| `src/setup_button.c` | GPIO0 debounce, a retained setup request and independent EXT0 wake |
| `src/drivers/` | I2C device registry, timed transaction lock, DS3231M, LIS3DSH, calibrated ADC and host-testable conversions |
| `src/power/` | Sleep entry, wake-source configuration and wake reason |

App wiring initializes the board and supplies the event sink. The IMU ISR wakes the board task. That task reads and clears the latched interrupt and sends the motion event. RTC and IMU transactions share the platform mutex in `src/drivers/i2c_bus.c`.

PCB wiring changes go in `include/board/board_hw.h`. For a new I2C sensor, add its driver and private declarations under `src/drivers/`, test any conversion in `src/drivers/drivers_calc.c` and wire the driver in `src/board.c`.

## Known hardware issue

The lead identified the installed bare chip through esptool as `Embedded PSRAM
8MB (AP_3v3)`: ESP32-S3R8 with in-package octal PSRAM. The PCB also has external
W25Q128 flash. Disabling PSRAM in `sdkconfig` does not remove its package wiring.
[Espressif's hardware guidelines](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32s3/schematic-checklist.html#in-package-flash-and-psram)
reserve GPIO33–37 on R8 parts. The
[ESP32S3 schematic](../../../../iot-vehicle-tracking-system-hardware/iot-vehicle-tracking-system-main/Documents/ESP32S3.pdf)
routes all five to external circuitry:

| Net | GPIO | Interim handling |
| --- | --- | --- |
| MCU-CTS, modem output to ESP | 33 | Input, no pulls, interrupts disabled |
| MCU-PWKEY, modem power control | 34 | Existing PWRKEY behavior retained |
| MCU-RESET, modem reset control | 35 | Input, no pulls, interrupts disabled; never drive |
| IMU-INT1, active-high latched motion | 36 | Existing edge IRQ and light-sleep wake retained |
| IMU-INT2, unused sensor output | 37 | Input, no pulls, interrupts disabled |

MCU-RTS is GPIO21; hardware flow control is unused and this mitigation leaves it
untouched. GPIO36 is bare-chip package pin 41, not a module pin. Deep-sleep motion
wake remains unavailable on GPIO36; deep sleep uses the timer and, when the
configuration portal is enabled, active-low BOOT/GPIO0 wake. Setup wake does not
represent motion. Hold BOOT for 3 seconds after startup; a short wake press does
not open setup. Continue holding after sleep wake. Holding it across reset selects the
ROM download mode.

### Evidence and limits

The lead reported memory-corruption-like crashes within minutes of FAKE sleep
cycles, and earlier during traffic: Cache error, IllegalInstruction,
InstrFetch/Load/StoreProhibited and interrupt watchdog with Core 0 idle. In A/B
runs of about 15 minutes each, 500 ms LIS3DSH axis polling crashed every run;
disabling the IMU produced no crashes. Initialization plus INT1 ISR without
periodic axis reads produced no crashes over seven cycles. DS3231 reads at the
same 2 Hz produced no crashes. Removing the ISR, integer math, 100 kHz I2C, PM
disabled, a larger ISR stack and a 12 V supply did not prevent crashes. IMU reads
returned no I2C errors.

The pin conflict is a hardware design fault. These observations support reducing
IMU accesses as an interim mitigation; they do not establish the electrical
mechanism or prove long-term stability of this firmware change. No electrical
coupling or contention mechanism has been measured.

### Pad defaults and interim mitigation

The [ESP32-S3 datasheet, Table 2-1 and note 6](https://documentation.espressif.com/esp32-s3_datasheet_en.pdf#page=17)
shows no input-enable or weak-pull setting at reset for GPIO33–37, and input
enabled with no weak pulls after reset. Board initialization explicitly selects
GPIO input mode with outputs, pulls and interrupts disabled for GPIO33/35/37.
This avoids driving the CTS/INT2 peripheral outputs or asserting modem RESET.
SIM7600 Series Hardware Design, section 3.2.3, specifies an internal RESET
pull-up; no ESP pull is added. This does not force a logic level on CTS or INT2
when their peripheral is unpowered. IDF 6.1's `gpio_config()` applies the explicit
settings; `gpio_reset_pin()` is unsuitable because it enables a pull-up.

The power cadence samples only ADC voltages and sets its reserved IMU delta to
zero. The board checks INT1 on notification, deferred service or power tick, and
on an independent GPIO deadline at most 5000 ms after the previous check. Missed
edges therefore do not wait for the ADC period, even at its 10000 ms maximum.
GPIO checks perform no sensor I2C unless latch service is pending and due.
All latch service attempts, including failed OUTS1 clears,
share a minimum 250 ms interval after I2C completes; notifications, sleep resume
and power ticks cannot bypass it. A successful OUTS1 clear captures a motion
event with one axis read. OUTS1 and GPIO level do not prove that successive
services represent distinct physical latches, so this is not a once-per-latch
measurement guarantee. Nearby interrupts may coalesce.

Latch service uses bounded backoff with no terminal state. Its interval starts at
250 ms. After each OUTS1 attempt (and the one axis read on success), a successful
clear with INT1 now low resets the interval to 250 ms. A failed clear or INT1 still
high doubles it, capped at 5000 ms. The next deadline is completion time plus that
interval. Only reaching the cap logs `imu irq result=backoff_cap`; the first
successful clear ending low after the cap logs `imu irq result=recovered`.
Persistent high and permanent clear failures keep retrying every five seconds,
without an attempt budget or a low/edge evidence state machine.

A notification requests service even if INT1 is already low. Deferred notifications
and failed clears remain pending until serviced successfully with the line low.
GPIO lows, new edges, power ticks and sleep resume never shorten a service deadline.
The ISR only sets an IRQ notification bit. Sleep checks unconsumed IRQ bits too;
the worker publishes pending work before clearing those bits. Sleep resume sets
a separate wakeup bit, so resuming with no outstanding work and INT1 low performs no sensor I2C.

Service attempts are at least 250 ms apart after completion (at most four per
second). Unsuccessful or still-high service decays to one attempt per five seconds,
even during brief low/high glitches. By the specified reset rule, a glitch storm
whose every clear succeeds and ends low remains bounded at four per second; it
cannot be distinguished from repeated normal motion. Once the bus can clear the
latch, the backoff adds at most five seconds before the next service, subject to
worker scheduling, bounded I2C latency and acceptance of the preceding event.
No GPIO transition evidence is required to recover.

Sleep owns the existing atomic pause through entry and light-sleep return. Entry
refuses service in progress, an event not yet dispatched by the app, an unserviced
IRQ/failed clear, or armed INT1 high. The guard is checked again after level-wake
setup; an assertion after that check wakes light sleep by level, without needing
an edge ISR. Every abort/wake restores edge IRQs and resumes the worker without
resetting its backoff. Timer wake with INT1 high also requests service. FAKE sleep
leaves the worker/ISR running; successful deep sleep resets the worker at boot.

A stuck-high INT1 continues to abort armed sleep and the app retries later using
its existing sleep policy. Capped sensor I2C limits retries but does not guarantee
low total board power while the fault prevents sleep. There is no timeout that
silently discards motion or enters sleep with the active level-wake source high;
hardware soak and current measurements are still required for this PCB fault.

Captured-event delivery retries every 50 ms independently of the I2C deadline
and backoff, reusing the original event without a sensor read. A new INT1
stays latched until that event is accepted. Axis-read failures produce zero and
are not retried for that service. ADC sampling retains its own deadline during
notification storms, clear failures and capped retries. The app uses only motion-event observations;
status and diagnostics read cached telemetry. The cost is loss of continuous
IMU delta telemetry. See [RAW semantics](../ivts-core/README.md#imu-raw-field-semantics).

### Remaining IMU I2C accesses

All accesses are in `src/drivers/lis3dsh.c`; each transfer has a 100 ms mutex wait
and 50 ms I2C timeout. Initialization has no periodic retry loop.

| Trigger | Access |
| --- | --- |
| Board initialization, IMU enabled | Probe primary address, then alternate only if needed; register the responding device and read WHO_AM_I (`0x0F`) |
| Initialization, after identification | Write CTRL1 (`0x21`) to disable SM1; CTRL4 (`0x20`), CTRL5 (`0x24`), CTRL6 (`0x25`) to configure sensor sampling |
| Initialization, after 100 ms settling | One six-byte X/Y/Z read (`0x28`–`0x2D`) to choose the gravity-axis mask |
| Initialization, after mask selection | Write THRS1_1 (`0x57`), MASK1_B (`0x59`), MASK1_A (`0x5A`), ST1_1 (`0x40`), ST1_2 (`0x41`), SETT1 (`0x5B`), CTRL3 (`0x23`); enable SM1 through CTRL1 (`0x21`); read OUTS1 (`0x5F`) once |
| INT1 high, IRQ notification, or pending failed clear, including after sleep resume | Read OUTS1 (`0x5F`); after success, one six-byte axis read (`0x28`–`0x2D`) with no axis-read retry. Completion-based backoff of 250–5000 ms, reset only by successful clear with INT1 low; retries never stop |

Sensor-internal 25 Hz sampling is retained for SM1 motion detection; it is not
host I2C polling. The sleep-entry pause/check and wake-source setup use GPIO and pending notifications
only, with no sensor I2C access. App ticks, power ticks with INT1 low,
status, diagnostics and event-delivery retries perform no IMU I2C unless latch service is independently due.

### Required PCB revision

Move CTS/PWRKEY/RESET/INT1/INT2 to free GPIOs, or select a compatible ESP32-S3
without PSRAM or an R2 quad-PSRAM part (Espressif identifies ESP32-S3RH2 as the
R2 successor). Check all package, supply and boot constraints for the chosen
part. R2-class quad PSRAM does not occupy GPIO33–37; R8 octal PSRAM does.

Tie LIS3DSH SDO/SA0 (pin 7), currently unconnected, to a fixed valid level for a
deterministic I2C address. The schematic file
[`LIS3DH.pdf`](../../../../iot-vehicle-tracking-system-hardware/iot-vehicle-tracking-system-main/Documents/LIS3DH.pdf)
is named for LIS3DH but shows LIS3DSH. Correct the sheet/BOM naming to match the
fitted device; firmware expects LIS3DSH WHO_AM_I `0x3F`.
