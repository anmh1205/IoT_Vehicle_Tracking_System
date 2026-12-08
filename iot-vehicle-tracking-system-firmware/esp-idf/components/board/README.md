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

## Current board and IMU sampling

The current board uses an ESP32-S3 QFN56 without in-package flash or PSRAM. Firmware uses the external W25Q128 flash; neither `sdkconfig.defaults` nor `sdkconfig.portal.defaults` enables or requires SPIRAM. Board initialization no longer reserves GPIO33, GPIO35 or GPIO37 for the former ESP32-S3R8 package conflict.

The LIS3DSH runs at 25 Hz. The board task owns all axis reads and keeps the maximum vector delta between consecutive successful samples. The app atomically consumes that maximum when it builds a RAW record; the next interval starts immediately. A failed axis read drops the baseline, so the next successful sample only establishes a new baseline. INT1 continues to provide the motion flag and light-sleep wake. GPIO36 is not an RTC GPIO, so it cannot wake deep sleep; deep sleep uses the timer.

Modem RESET on GPIO35 drives the base of NPN Q4 (BC817), which pulls the SIM7600 RESET line low, so a high GPIO level asserts reset. The adapter configures GPIO35 as an output and holds it low (inactive), like the inverted PWRKEY on GPIO34/Q5. The modem recovery path already performs a guarded PWRKEY shutdown/start cycle after repeated link failures, so RESET is not pulsed. UART hardware flow control remains disabled: the reviewed legacy netlist has no CTS net, and the hardware `proj.txt` identifies GPIO21 as MCU-DTR while GPIO33 is unconnected. GPIO21 is unused by firmware. See the repository [pin map](../../../../docs/pinmap.md).

### Hardware history

Board v1 used an ESP32-S3R8 with octal PSRAM. Earlier firmware left GPIO33/35/37 undriven and disabled periodic IMU reads while investigating crashes on that board. The installed board has since changed to the no-PSRAM ESP32-S3; that mitigation and its associated R8 pin assumptions have been removed. The older Altium netlist export used for firmware reconciliation may predate hardware revision 1.2; verify the current revision's schematic and nets before a board spin.

### Always-on vehicle supply

P1 now receives constant +12 V. The board samples its ADC independently of ignition; IGN OFF does not imply supply removal. On low-voltage cutoff the board uses deep sleep with the timer as its only wake source, with IMU wake disarmed. Timer wake is at most 45 seconds; verify the remaining 15-second startup and sampling allowance on hardware. Boot performs an ADC read before modem/GNSS initialization; ordinary ADC sampling does not require the modem.
