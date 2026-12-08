# ESP32-S3 board pin map

This table reconciles `components/board/include/board/board_hw.h` with the legacy Altium export at `iot-vehicle-tracking-system-firmware/esp-idf-legacy/documents/hardware-specs/iot-vehicle-tracking-system-main-netlist.NET` and the hardware project text at `iot-vehicle-tracking-system-hardware/iot-vehicle-tracking-system-main/proj.txt`. The cited `.NET` export is legacy and may predate hardware revision 1.2. The table identifies export ambiguities instead of treating generic net labels as confirmed signal names. GPIO RTC-capable range and strapping notes refer to ESP32-S3 capabilities.

| GPIO | Net name in cited sources | `board_hw.h` macro | Direction | Peripheral / use | RTC and notes |
| ---: | --- | --- | --- | --- | --- |
| 0 | `BOOT-IO0` | `BOARD_PIN_SETUP_BUTTON` | Input | BOOT/setup button | RTC-capable; strapping pin. Active low. |
| 1 | `I2C0-SCL` | `BOARD_PIN_I2C_SCL` | Open-drain | Shared RTC and IMU I2C clock | RTC-capable. Netlist connects U6 pin 6. |
| 2 | `I2C0-SDA` | `BOARD_PIN_I2C_SDA` | Open-drain | Shared RTC and IMU I2C data | RTC-capable. Netlist connects U6 pin 7. |
| 3 | `Unresolved: board ADC macro; no matching labeled net confirmed in this export` | `BOARD_PIN_ADC_VEHICLE` | Analog input | Vehicle supply ADC | RTC-capable and strapping pin. **Mismatch/unverified:** netlist export has generic `Net...` names and does not establish this macro's net. |
| 4 | `Unresolved: board ADC macro; no matching labeled net confirmed in this export` | `BOARD_PIN_ADC_DEVICE` | Analog input | Device supply ADC | RTC-capable. **Mismatch/unverified:** netlist export has generic `Net...` names and does not establish this macro's net. |
| 7 | `SD-DAT2` | `BOARD_PIN_SD_D2` | Bidirectional | SDMMC data 2 | RTC-capable. Netlist connects U6 pin 12. |
| 8 | `SD-DAT3` | `BOARD_PIN_SD_D3` | Bidirectional | SDMMC data 3 | RTC-capable. Netlist connects U6 pin 13. |
| 9 | `SD-CMD` | `BOARD_PIN_SD_CMD` | Bidirectional | SDMMC command | RTC-capable. Netlist connects U6 pin 14. |
| 10 | `SD-CLK` | `BOARD_PIN_SD_CLK` | Output | SDMMC clock | RTC-capable. Netlist connects U6 pin 15. |
| 11 | `SD-DAT0` | `BOARD_PIN_SD_D0` | Bidirectional | SDMMC data 0 | RTC-capable. Netlist connects U6 pin 16. |
| 12 | `SD-DAT1` | `BOARD_PIN_SD_D1` | Bidirectional | SDMMC data 1 | RTC-capable. Netlist connects U6 pin 17. |
| 13 | `SD-CD` | `BOARD_PIN_SD_CD` | Input | SD card detect | RTC-capable. Netlist connects U6 pin 18. |
| 15 | `USER-LED` | `BOARD_PIN_LED` | Output | User LED | RTC-capable. Netlist connects U6 pin 21. |
| 17 | `SIM-TX` (modem-side); MCU-side net is not labeled clearly in this export | `BOARD_PIN_MODEM_TX` | Output | UART1 TX to modem | RTC-capable. **Mismatch/unverified:** GPIO assignment comes from firmware; netlist shows modem SIM-TX through Q3 but does not label the MCU-side GPIO net. |
| 18 | `SIM-RX` (modem-side); MCU-side net is not labeled clearly in this export | `BOARD_PIN_MODEM_RX` | Input | UART1 RX from modem | RTC-capable. **Mismatch/unverified:** GPIO assignment comes from firmware; netlist shows modem SIM-RX through Q2 but does not label the MCU-side GPIO net. |
| 21 | `SIM-DTR` / `MCU-DTR` in `proj.txt` | `BOARD_PIN_MODEM_DTR` | Unused | Modem DTR; not configured or used by firmware | RTC-capable. **Mismatch:** old firmware called this `BOARD_PIN_MODEM_RTS`; the reviewed project identifies it as DTR. UART flow control is disabled. |
| 34 | `PWR-KEY` (through transistor); MCU-side net is generic in `.NET` | `BOARD_PIN_MODEM_PWRKEY` | Output | Modem power control through NPN Q5 (BC817, R57 base resistor, R53 base pull-down); GPIO high asserts PWRKEY | Not RTC-capable. U6 pin 39. `BOARD_MODEM_PWRKEY_INVERTED` selects the inverted level. |
| 35 | `RESET` (through transistor); MCU-side net is generic in `.NET` | `BOARD_PIN_MODEM_RESET` | Output, held low | Modem RESET through NPN Q4 (BC817, R56 base resistor, R52 base pull-down); GPIO high asserts reset | Not RTC-capable. U6 pin 40. `BOARD_MODEM_RESET_INVERTED` selects the inactive low level. Existing recovery uses guarded PWRKEY cycling and does not pulse RESET. |
| 36 | `NetU6_41`, identified as `IMU-INT1` in `proj.txt` | `BOARD_PIN_IMU_INT1` | Input | LIS3DSH active-high latched INT1; motion flag and light-sleep wake | **Not RTC-capable**, so it cannot wake deep sleep. The generic `.NET` label is a documented net-name mismatch. |
| 37 | `NetU6_42`, identified as `IMU-INT2` in `proj.txt` | `BOARD_PIN_IMU_INT2` | Unused input | LIS3DSH INT2 | Not RTC-capable. The generic `.NET` label is a documented net-name mismatch. |

## Reconciled modem flow control

GPIO33 is unconnected in the reviewed hardware `proj.txt` and has no board macro. The firmware's former `BOARD_PIN_MODEM_CTS=33` assignment did not match the reviewed sources. GPIO21 is MCU-DTR, not MCU-RTS. The cited netlist contains modem `SIM-RTS` only on the SIM7600 side and no CTS net. The modem UART already uses `UART_HW_FLOWCTRL_DISABLE`; no firmware client depends on RTS/CTS, so hardware flow control remains disabled and GPIO21 is left unused.

The legacy `.NET` export and `proj.txt` are not proof of revision 1.2 connectivity. Confirm unresolved MCU-side ADC/UART/control nets against the revision 1.2 schematic or board before changing pin assignments.
