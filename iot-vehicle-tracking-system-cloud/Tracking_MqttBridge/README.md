# MQTT Bridge RAW telemetry

The Bridge subscribes to live `v1/+/rawdata` at QoS 0 and offline
`v1/+/rawdata/batch` at QoS 1. Deploy the Bridge and allow the batch subscription
and each tracker's device-scoped batch publish in the broker ACL before rolling
out firmware that uses the new topic.

A batch is UTF-8 JSON with the envelope `{"v":1,"records":[...]}`, up to 8,192
bytes including the envelope and 1–32 RAW objects in capture order. The firmware
keeps each batch within one capture boot and session. Each object carries its
own device ID, token and capture identity, just as on `rawdata`.

The Bridge rejects malformed or unsupported envelopes. Inside a valid envelope,
it runs each object through the single RAW schema, topic scope and device
authentication checks. It skips rejected objects and logs the accepted, rejected
and unfinished counts. Accepted records go through the shared telemetry history
path in array order. A resolved session can receive historical samples. Samples
without a resolved session are forwarded as unlinked history. Replay bypasses
live state changes, geofence checks and live alert evaluation. The backend uses
`live_mutation=false` to suppress live position events.

Firmware derives `metadata.message_id` from device ID, capture boot ID and
sequence. PostgreSQL session receipts deduplicate `(session_id, message_id)`
before updating aggregates. The backend inserts RAW history into `event_logs`
with `ON CONFLICT DO NOTHING` against the existing unique device/message index.
These constraints apply even when the same sample arrives in different batches
or through live RAW. The Bridge inserts the raw event log with
`ON CONFLICT DO NOTHING RETURNING`; it writes VictoriaMetrics only when that
insert creates a new `(device_id, message_id)` row. The Backend's matching
event-log insert remains conflict-safe. VictoriaLogs writes still run per
delivery.

The tracker advances its SD queue on the device-to-broker PUBACK, which is
independent of the broker-to-Bridge acknowledgment and does not confirm a
committed history row. For an accepted batch record, the Bridge propagates
raw history insertion errors so its QoS 1 delivery can be retried; successful
replays use the unique device/message index to avoid duplicate history rows.
This depends on broker session retention and redelivery. The backend's internal
RAW data topic remains QoS 0 and does not provide a durability acknowledgment.

## Superseded session closure

When a new session retires an older running session, the Bridge inserts a
`device_session_lifecycle_outbox` row in the same PostgreSQL transaction as the
retirement. Before publishing a replacement start, its handler drains every
pending closure for that device, in batches of at most 50. Session IDs do not
always encode retirement lineage when an existing identity is reused. The gate
tries three bounded sweeps; if a lease, retry backoff, or database failure keeps
a closure pending, the QoS1 handler fails without PUBACK and the persistent
broker session redelivers on reconnect. A replayed start with no in-memory
retired IDs still observes the durable barrier.
A restart recovery pass also runs before the persistent device MQTT subscription
resumes, and a five-second worker retries pending rows. Publish failures use
capped exponential backoff (up to five minutes); rows remain durable until the
internal session event receives its MQTT PUBACK.

Delivery is at least once: a process can lose its database update after the
broker accepted the publish. Retries therefore use the stable message ID
`superseded-session:<session_id>`. Backend auto-trip reconciliation also ignores
an end boundary after that deterministic device/session trip is already
completed, so an ambiguous publish cannot complete the trip twice. Apply
`Tracking_PostgreSQL/init/31-superseded-session-lifecycle-outbox.sql` before
deploying this Bridge version.
