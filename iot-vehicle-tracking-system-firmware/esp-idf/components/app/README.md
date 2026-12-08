# App

The app task drains by-value events, refreshes telemetry and runs the FSM. Boot creates the event queue before starting producers. The entry point is `app_start()`.

| Source | Responsibility |
| --- | --- |
| `src/app.c`, `src/app_internal.h` | App entry point and shared declarations |
| `src/boot/` | Startup order, policy mapping, adapter wiring and the shared six-task specification |
| `src/runtime/` | Task creation, queue ownership, dispatch, diagnostics and FSM effects |
| `src/session/` | Sensor snapshots and RAW capture, session boundaries and durable alarms |
| `src/fw/` | Firmware update orchestration and confirmation |
| `src/power/` | Radio shutdown, sleep decisions and status LED patterns |
| `src/command/` | Cloud command dispatch, durable receipts and completion |
| `src/publish/` | Payload construction, one in-flight publish, ACK routing and ordered replay |
| `src/persist/` | Typed NVS records, deep-sleep context and sequence allocation |
| `src/device/` | Device identity and policy, broker availability, GNSS demand and clock access |

For a new command, add a handler, register it in the table in `command/cmd_inbox.c` and exercise it in the command fixture. Add editable configuration fields in `command/cmd_config.c` and apply policy in `boot/app_config.c`. Route a new component event through `runtime/app_dispatch.c` to its owner.

For a new payload, add its builder to ivts-core, add its send function in `publish/messages.c` and register its ACK callback in `boot/app_wiring.c`. Control priority and the gate that keeps a boundary behind older RAW records both live in `publish/outbox.c`.

### OTA acceptance and recovery

The app commits a versioned, CRC-checked `ota_intent` record with the command ID, cloud `jobId` and target version before starting the worker or checkpointing a successful command receipt. An intent write failure returns `failed` with `response: "persist_failed"` on `commands/ack`. A committed intent counts as acceptance. If task creation subsequently fails, the accepted job reports `failed` with `error: "ota_start_failed"` on `firmware`.

After a reset, the running image and matching boot preparation record drive normal confirmation, success or rollback. An accepted job with no matching preparation record reports `failed` with `error: "interrupted"` and the original `jobId`. Partial downloads are discarded. The firmware topic carries the deployment job ID, and the intent links it to the original command ID. The app commits the terminal snapshot and original boot ID and sequence before publishing. A reset before local cleanup can retransmit the same logical result. The Bridge deduplicates the firmware log update by message ID. After broker PUBACK, the app clears the preparation record, ensures the command receipt is durable and clears the intent.

### Cold-boot identity

Cold boot tries the NVS counter up to three times with 20 ms between attempts. If allocation fails or the counter lags recovered records, the app logs a warning and uses the next ID after the newest usable NVS counter, SD queue, session or alarm reference. The comparison uses the same unsigned wraparound order as replay. The app attempts to checkpoint the chosen ID to NVS, and subsequent cold boots check recovered records again even when counter allocation succeeds.

When every reference is absent or unreadable, allocation starts at one. There are no recovered records to order against in that boot. If the checkpoint and all other durable evidence of the allocation are lost, the device cannot distinguish that allocation on a later cold boot. A valid deep-sleep wake continues from RTC context.

### Driving sample period

New configurations use a 500 ms driving RAW period. `update_config` accepts `tracking_interval_ms` from 200 to 3,600,000 and still accepts `tracking_interval_s` from 1 to 3,600. Milliseconds take precedence when both fields are present. An NVS v1 value equal to the old 1 s default upgrades to 500 ms. Other v1 values retain their duration.

The deployed v2 layout could store the same bytes for a migrated 1 s value and an explicit 1000 ms command. v3 preserves those ambiguous values by default. Set `CONFIG_IVTS_CONFIRMED_V2_TRACKING_DEVICE_ID` to the stored device ID when its history confirms the 1000 ms value originated in migration and no later command set it explicitly. This also works after an initial v3 boot has preserved the ambiguous value. Explicit tracking updates commit the interval and its provenance together. The startup and config apply log shows the effective interval. The `status net` line shows scheduled RAW captures from the trailing 60 seconds, including live and queued records. Replays and on-demand locations do not count toward the sampling rate.

The app skips missed sampling slots and keeps each capture's original identity when live delivery falls behind. Offline record v3 adds capture-time GNSS and OBD ages. The reader also accepts v1 and v2. OBD values still expire after 30 s or on disconnect. RAW estimates subsecond UTC from monotonic time within a trusted DS3231M second so two samples in one second can retain distinct timestamps.

At 500 ms, the offline queue receives up to 7,200 records per hour at 95 bytes per framed record (684,000 bytes/hour). The 16-entry storage request queue can absorb about eight seconds of pushes when otherwise empty. Each 32 KiB segment fits 344 full records. The 512-segment default gives about 24.5 hours at 500 ms or 9.8 hours at 200 ms. An existing build configured for 256 segments has half that capacity. Replay keeps one QoS 1 publish in flight and drains the backlog while driving only when end-to-end completion exceeds the capture rate.

### Vehicle power and cutoff

P1 is an always-on +12 V battery input. IGN OFF is an ADC-derived state transition, not a power-loss event; the session tracker closes the session and the FSM applies parked policy. Below `CONFIG_IVTS_CUTOFF_THRESHOLD_MV` (12,000 mV default) with IGN OFF continuously for `CONFIG_IVTS_CUTOFF_DEBOUNCE_S` (30 seconds default), the FSM requests cutoff after session/publish work drains or the existing awake deadline permits sleep. Samples at or above the cutoff threshold and ignition ON/UNKNOWN restart the debounce. The app persists a CRC-checked NVS latch, stops modem/OBD radios, and selects deep sleep with timer-only wake (`CONFIG_IVTS_CUTOFF_WAKE_S`, default 45 seconds, maximum 45; verify the 15-second startup and sampling allowance on hardware). Boot enforces only an existing retained latch; unlatched low-voltage boots go through runtime debounce, and a latch read error is logged and treated as unset. Timer-wake startup samples the ADC before modem initialization and remains in cutoff until voltage rises above the configured ignition threshold. The 500 mV request hysteresis clears an unentered cutoff request at 12,500 mV; a latched cutoff still requires voltage above 13,000 mV to resume.
