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

With the [current R8 PCB mitigation](../board/README.md#known-hardware-issue),
`rawdata.data.imu_accel_delta_mps2` means **peak delta observed at the last motion
interrupt service, or zero**. Each successful OUTS1 clear has one axis-vector
read. Service uses a completion-based 250–5000 ms backoff. A failed clear or
INT1 still high doubles the interval up to 5000 ms; retries continue at the cap.
Only a successful clear ending with INT1 low resets the interval to 250 ms.
GPIO lows, new notifications and sleep resume do not reset or shorten it.
Successive services need not be distinct physical latches; nearby interrupts
may coalesce. This is one observed delta, not a continuously sampled peak across
a motion burst or the interval between RAW captures. The latest
motion event replaces the previous observation, even when smaller or zero.
Power samples do not contribute. The app clears the value after RAW capture;
without a subsequent motion event the next capture reports zero.

The driver calculates the vector change from the previous usable interrupt
sample. The first sample, a missing/failed read, a baseline older than 20 seconds
or a change at or below the existing 20 mg noise threshold yields zero. Zero
therefore does not prove the vehicle was stationary. No value is synthesized
from the motion state, interrupt level, configured threshold or live status.
Continuous IMU delta telemetry is unavailable during the interim mitigation.

The internal unit remains integer mm/s². `payload_raw.c` converts the captured
record to m/s² with three decimal places, including zero. Live, offline and
batch replay serialize that captured value; a live snapshot cannot overwrite
it. The MQTT Bridge field name/type and the **IMU field encoding** are unchanged.
Separately, record version 3 adds capture-time GNSS and OBD sample ages, growing
the encoded record from version 2's 81 bytes to 89 bytes. The codec still reads
versions 1–3 and writes version 2 when sample ages are unavailable. Previously
captured queued records retain their original measurements.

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
