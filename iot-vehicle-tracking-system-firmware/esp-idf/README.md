# Firmware IVTS cho ESP32-S3

Nạp môi trường ESP-IDF 6.1, rồi chạy từ thư mục này.

```sh
python -m pip install -r requirements-dev.txt
python -m pytest tests -q
IVTS_HOST_SANITIZE=1 python -m pytest tests -q
idf.py set-target esp32s3
idf.py build
idf.py size
```

Bộ kiểm thử host cần trình biên dịch C và chạy các fixture trên máy phát triển. Để kiểm tra payload với MQTT Bridge, build Bridge rồi đặt `IVTS_BRIDGE_VALIDATOR` trỏ đến `dist/validators/payload.validator.js`. Build ESP32-S3 kiểm tra khả năng biên dịch và kích thước phân vùng. Xác nhận hành vi RTC, IMU, modem, OBD, SD khi mất nguồn và OTA cần board thử nghiệm.

Giữ `sdkconfig` và `sdkconfig.old` cục bộ vì chúng có thể chứa thông tin xác thực. Các mặc định dùng chung nằm trong [sdkconfig.defaults](sdkconfig.defaults).

Đặt tên hàm theo `<component>_<module>_<động_từ>` và ghi đơn vị ở cuối tên biến (`_ms`, `_s`, `_mv`, `_mmps2`). Dùng `_at_ms` cho mốc thời gian và `_ms` cho khoảng thời gian. Dùng tên vị từ cho biến bool. Mỗi module sở hữu dữ liệu của mình. Dùng một header riêng cho mỗi module và viết đường dẫn include tính từ `src/`. Gom các source liên quan theo trách nhiệm và liệt kê tường minh trong CMake. Bảng [task](components/app/src/boot/task_table.h) quản lý priority và stack theo byte. [Platform](components/platform/include/platform/platform.h) cung cấp delay và mutex cho adapter. Kiểm thử [ranh giới include](tests/test_layers.py) giới hạn FreeRTOS và header SDK ở nơi sở hữu. Viết chú thích và Doxygen bằng tiếng Anh, ghi rõ ngữ cảnh task, thời gian chờ và vòng đời dữ liệu.

Các component có hướng dẫn riêng cho [app](components/app/README.md), [board](components/board/README.md), [modem](components/modem/README.md), [storage](components/storage/README.md), [OBD](components/obd/README.md), [OTA](components/ota/README.md), [ivts-core](components/ivts-core/README.md) và [platform](components/platform/README.md).

Xem [thiết kế và phần cứng](IVTS.md) để biết các hợp đồng lưu trữ, giao tiếp và nguồn điện.

The optional [ESP32 local configuration portal](documents/config-portal.md)
serves device identity and operating settings directly from the tracker and
saves them in NVS. It requires unique setup credentials and is disabled by
default until the documented hardware acceptance checks have passed.

## Board and IMU

The board uses an ESP32-S3 QFN56 without in-package flash or PSRAM and an external W25Q128 flash. The firmware defaults contain no SPIRAM configuration. The LIS3DSH runs at 25 Hz; the board task owns axis reads and maintains the maximum acceleration delta between consecutive RAW records. INT1 still supplies the motion flag and light-sleep wake. GPIO36 is not RTC-capable, so deep sleep wakes by timer.

The modem RESET output on GPIO35 drives inverting NPN Q4, so firmware holds it low (inactive). Repeated link failures already invoke the guarded PWRKEY shutdown/start recovery path, so RESET is not pulsed. UART hardware flow control is disabled. The reviewed legacy netlist contains no CTS net; the associated hardware `proj.txt` shows GPIO21 as MCU-DTR and GPIO33 as unconnected. GPIO21 is not used by firmware. See [board details](components/board/README.md), [RAW field semantics](components/ivts-core/README.md#imu-raw-field-semantics), and the [repository pin map](../../docs/pinmap.md).

History: board v1 used ESP32-S3R8 with octal PSRAM. Firmware once mitigated a suspected GPIO33-37 conflict by suppressing periodic IMU reads; that workaround no longer applies to the current no-PSRAM board. The legacy netlist export may predate hardware revision 1.2.

USB host detection uses ESP-IDF 6.1's `usb_serial_jtag_is_connected()` startup
monitor and needs no USB Serial/JTAG driver installation. The board holds positive
samples for 250 ms to tolerate short SOF gaps. The app samples it on every FSM tick
and selects FAKE sleep while connected when `CONFIG_IVTS_FAKE_SLEEP_ON_USB=y`
(the default). Unplugging restores the configured LIGHT/DEEP policy on the next
sleep cycle. A power-only connection or suspended host has no SOF traffic and is
not detected; the IDF monitor also initially assumes a connection until its first
ticks. Detection returns false if the USB module is disabled or unsupported.
`CONFIG_IVTS_FORCE_FAKE_SLEEP` overrides both USB presence and stored policy.
FAKE sleep still stops the radios. With the USB rule disabled, real sleep drops
the USB console/JTAG link; this is expected. Automatic light sleep remains disabled
at boot independently of these explicit FSM sleep choices.

## Vehicle supply and low-voltage cutoff

P1 is a constant, always-on +12 V battery input. Ignition is inferred from the
OBD link, not from voltage: ON needs a connected BLE link, a ready ELM327 and a live
ECU; BLE loss, ECU STOPPED or NO_DATA gives OFF, each debounced, and undecided states
(adapter connecting, ECU unclassified) leave it unchanged. The OBD session runs in
every awake state, so ignition ON after sleep is noticed on the next timer or motion
wake. The vehicle ADC only measures and reports `vehicle_battery` and feeds the
cutoff. IGN OFF closes the
current trip session and enters parked policy while the board remains powered; it
does not imply that vehicle power disappeared.

With IGN OFF, voltage must remain continuously below `CONFIG_IVTS_CUTOFF_THRESHOLD_MV`
(default 12,000 mV) for `CONFIG_IVTS_CUTOFF_DEBOUNCE_S` (default 30 s) before
requesting cutoff. Any sample at or above the cutoff threshold or ignition ON/UNKNOWN
restarts the debounce. A pending request clears at threshold plus
`CONFIG_IVTS_CUTOFF_HYST_MV` (default 500 mV) before cutoff entry. The app allows
the session boundary and publish/queue work to drain, then stops the radios and
enters deep sleep with timer wake only. `CONFIG_IVTS_CUTOFF_WAKE_S` defaults to
45 s and is capped at 45 s, reserving 15 s for sleep entry, reboot startup and ADC
acquisition within T5's 60 s sample interval. Confirm this budget on hardware. A
CRC-protected NVS latch survives brownout and reset;
on timer wake, startup reads the vehicle ADC before modem initialization. It stays
in cutoff through 13,000 mV and resumes normal startup only above `ignition_adc_threshold_mv`
(now only the latch-release level). The cutoff state is logged locally; no cloud status/event
field was added.

First-party C/H sources use `.clang-format`: Allman function/control braces,
mandatory control-body braces, four spaces and a 120-column limit. Include order
and Doxygen text are preserved. Run the ESP-IDF formatter from this directory:

```sh
IVTS_CLANG_FORMAT="$HOME/.espressif/tools/esp-clang/esp-21.1.3_20260408/esp-clang/bin/clang-format"
rg --files components main tests -g '*.c' -g '*.h' -0 | xargs -0 "$IVTS_CLANG_FORMAT" -i
python -m pytest tests/test_format.py -q
```

The format test uses only Espressif `esp-21.1.3_20260408` and checks its version
before running. `IVTS_CLANG_FORMAT` may point to that same release elsewhere.
It skips with a reason when the pinned formatter is missing or cannot be verified,
including on CI runners without that release; it never selects an unrelated PATH
formatter. Keep generated and third-party sources outside this
first-party source selection. The two aligned composition tables retain explicit
`clang-format off/on` regions around their initializer rows.
