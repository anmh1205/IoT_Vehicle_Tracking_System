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

## Known hardware issue

The current bare ESP32-S3R8 PCB routes CTS/PWRKEY/RESET/INT1/INT2 to GPIO33–37,
which are occupied by in-package octal PSRAM even with PSRAM disabled. Repeated
LIS3DSH axis polling correlated with crashes in the lead's hardware A/B tests;
the electrical mechanism has not been measured. The interim firmware removes
periodic IMU reads and leaves unused GPIO33/35/37 as inputs with no pulls or
interrupts. INT1 motion events and light-sleep wake remain enabled. Each successful
OUTS1 clear has one axis read. Service uses a completion-based 250–5000 ms
backoff: success with INT1 low resets to 250 ms; failure or INT1 still high doubles
the interval, capped at 5000 ms. Retries never stop, and entering the cap/recovering
logs once per transition. There is no attempt budget, permanent suppression or
retained low/edge evidence. Notifications request service even with INT1 low;
sleep resume preserves deadlines and does not invent motion. Motion delivery
retries remain independent at 50 ms, and ADC sampling keeps its own cadence.
An independent GPIO check discovers missed edges within 5000 ms even with the
maximum 10000 ms ADC period, subject to worker scheduling and preceding event delivery.
A glitch storm whose clears always succeed and end low stays bounded at four
services per second; failed/still-high service decays to one per five seconds.
The backoff adds at most five seconds to recovery once the bus works, subject to
worker scheduling, I2C latency and acceptance of the preceding event.

Sleep refuses pending/unserviced motion or armed INT1 high. Level wake covers
assertions while the edge ISR is disabled, and abort/wake resumes service without
resetting backoff. A permanently high INT1 continues to abort armed sleep; the app
retries later under the existing policy. Capped I2C does not guarantee low total
board current while this fault prevents sleep; hardware power measurements remain
necessary. Continuous IMU delta telemetry is unavailable;
`imu_accel_delta_mps2` reports only the last interrupt's observed delta, or zero.

The PCB must move all five signals to free GPIOs, or use a compatible ESP32-S3
without PSRAM or an R2-class quad-PSRAM part. Tie LIS3DSH SDO/SA0 to a fixed level
and correct the schematic sheet name `LIS3DH.pdf`, which actually shows LIS3DSH.
See the [board issue, evidence, pad defaults and access inventory](components/board/README.md#known-hardware-issue)
and the [RAW field semantics](components/ivts-core/README.md#imu-raw-field-semantics).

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
