# IVTS core

This component builds on the host and ESP32-S3 without SDK dependencies. Firmware tasks call its codecs, parsers and state transitions on data they own.

| Source | Responsibility |
| --- | --- |
| `src/base/` | Shared values, checksums and time conversions |
| `src/event/` | By-value event delivery |
| `src/model/` | Device configuration, versioned offline record codec and console status formatting |
| `src/payload/` | Bounded JSON and MQTT payload contracts |
| `src/fsm/` | Ignition and motion axes and application transitions |
| `src/ota/` | Manifest and version checks and image confirmation policy |

Public headers are under `include/ivts_core`. Change parked or heartbeat sleep policy in `src/fsm/fsm_states.c`. A new state also needs its enum, FSM test and app LED pattern. Add a payload builder to `src/payload` and cover its fields in the MQTT Bridge contract fixture. Record and configuration layout changes require compatibility with devices already deployed.

## IMU RAW field semantics

`rawdata.data.imu_accel_delta_mps2` is the **maximum magnitude of the change in the three-axis acceleration vector between consecutive successful LIS3DSH samples since the previous RAW record was built**. The sensor and board task sample at 25 Hz, matching the configured sensor ODR. The board task exclusively owns sensor reads and the previous-sample baseline. It atomically accumulates the maximum; RAW capture consumes and clears that value, so samples produced during serialization or delivery belong to the next record.

A failed axis read invalidates the baseline. The first successful sample after startup or a read failure establishes a baseline and contributes zero. Changes at or below the existing 20 mg noise threshold also contribute zero. Zero therefore does not prove that the vehicle was stationary. No value is synthesized from the motion state, interrupt level or configured threshold. INT1 independently supplies the motion flag and light-sleep wake.

The internal unit remains integer mm/s². `payload_raw.c` converts the captured record to m/s² with three decimal places, including zero. Live, offline and batch replay serialize the same captured value; the live snapshot cannot overwrite it. The MQTT Bridge field name/type and the IMU field encoding are unchanged. Separately, record version 3 adds capture-time GNSS and OBD sample ages, growing the encoded record from version 2's 81 bytes to 89 bytes. The codec still reads versions 1–3 and writes version 2 when sample ages are unavailable.

## Offline RAW MQTT batches

Firmware publishes queued RAW captures with QoS 1 on `v1/<device_id>/rawdata/batch`.
The UTF-8 JSON envelope is `{"v":1,"records":[...]}`. It contains 1–32 consecutive
records from one capture boot and one session and is at most 8,192 bytes on the wire.
Each element is a complete RAW object serialized by the single-record encoder
from its stored capture, with the same `metadata.message_id` on every retry.
Diagnostics available only at live capture are carried by the live single-record
path. Live samples use `v1/<device_id>/rawdata` when the publisher and queue are
clear. While replay is pending they are appended to the same FIFO. Ordinary
replay gives a lone queued record up to 600 ms to fill a batch at 2 Hz.
Boundary replay can send a lone record immediately.

The storage worker caches an ordered prefix and publishes one token for it.
The app stops the prefix before a session boundary, an undecodable record, or a
staged copy already acknowledged on the live path. It waits for an in-flight
live result before examining staged records. A matching PUBACK allows the
worker to pop exactly the sent prefix using its token and count. The alternating
SD checkpoint files remain the source of truth on reset, so an interrupted pop
or checkpoint can replay acknowledged records. Receivers deduplicate records by
device and message identity, independently of batch boundaries.

### Voltage cutoff policy

Ignition follows the OBD link (`ivts_axes_on_obd`): connected BLE, ready ELM327 and a live ECU is ON; BLE loss, ECU STOPPED or NO_DATA is OFF, with ON/OFF hold debounce, and undecided states change nothing. The app-side cutoff request enters below 12,000 mV with ignition OFF, clears an unentered request at 12,500 mV, and chooses timer-only deep sleep after safe boundary/publish work. A retained cutoff exits only above `ignition_adc_threshold_mv`. Threshold, request hysteresis and timer period are build-time Kconfig settings.
