# ESP-IDF utility tools

## Decode a copied SD offline queue

With the device powered off, copy the SD card's `q/` directory to a host
directory, then run:

```sh
python tools/sd-queue-decode.py /path/to/copied-sd/q
```

The tool emits JSON Lines: cursor slot validity and selection, each decoded
record's segment and byte offset, CRC result, payload bytes in hex, and whether
the frame is acknowledged or pending according to the selected checkpoint.
Firmware writes a checkpoint only every 16 successful pops or when the queue
empties, so "pending" can include records that were already delivered after the
last checkpoint; after a reboot the device resends them and the cloud de-duplicates
by `message_id`.
Corrupt and truncated frames are reported as JSON records; invalid headers are
scanned one byte at a time so a later frame can still be found. Without a valid
cursor, delivery status is `unknown`. This diagnostic reads a copy only and
does not repair it or change firmware storage.

The on-disk frame is `A5`, one-byte payload length, payload, then four-byte
little-endian CRC32 over the length and payload. Segment files are named
`Q0000000.BIN` through `Q9999999.BIN`. Sequenced cursor files are 20-byte
little-endian records containing magic `0x51435532`, sequence, segment, byte
offset, and CRC32 over the first 16 bytes. Sequence parity selects
`CURSOR0.BIN` or `CURSOR1.BIN`; when both are valid, firmware compares sequence
distance modulo 2^32. If both sequenced checkpoints are missing/invalid, firmware
can fall back to legacy `CURSOR.BIN`.

### Clearing the queue

Only with the device powered off, delete the copied or device card's queue
segment files `q/Q*.BIN` and cursor checkpoints `q/CURSOR0.BIN`,
`q/CURSOR1.BIN`, and (if present) legacy `q/CURSOR.BIN`. Do not remove other SD
files. Preserve a backup first if queued telemetry may matter.

On next boot, firmware creates `q/` if needed. With no segments, the discovered
head and tail default to segment 0; with no valid cursor, recovery starts at
segment 0 offset 0 and reports zero unread records. The next appended record
creates `Q0000000.BIN`. This behavior is implemented in `queue_store.c` and
`queue_rw.c`.

Run decoder tests with `python -m pytest tools/tests -q` from this project
directory.
