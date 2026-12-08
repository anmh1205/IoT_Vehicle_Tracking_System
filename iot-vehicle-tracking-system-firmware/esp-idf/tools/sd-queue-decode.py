#!/usr/bin/env python3
"""Decode copied IVTS SD queue segments and cursor checkpoints as JSON Lines."""

import argparse
import json
import struct
import sys
import zlib
from pathlib import Path

CURSOR_MAGIC = 0x51435532
LEGACY_CURSOR_MAGIC = 0x51435552
MAX_SEQUENCE_DISTANCE = 0x80000000
CURSOR_STRUCT = struct.Struct("<IIIII")
LEGACY_CURSOR_STRUCT = struct.Struct("<IIII")


def parse_cursor_file(path, slot):
    try:
        raw = path.read_bytes()
    except FileNotFoundError:
        return {"file": path.name, "valid": False, "reason": "missing"}
    if len(raw) < CURSOR_STRUCT.size:
        return {"file": path.name, "valid": False, "reason": "wrong_size", "size": len(raw)}
    magic, sequence, segment, offset, stored_crc = CURSOR_STRUCT.unpack(raw[:CURSOR_STRUCT.size])
    crc_ok = (zlib.crc32(raw[:16]) & 0xFFFFFFFF) == stored_crc
    valid = magic == CURSOR_MAGIC and sequence & 1 == slot and crc_ok
    reason = "valid" if valid else "invalid_magic" if magic != CURSOR_MAGIC else "wrong_slot" if sequence & 1 != slot else "crc_mismatch"
    return {"file": path.name, "valid": valid, "reason": reason, "sequence": sequence,
            "segment": segment, "offset": offset, "crc_ok": crc_ok}


def choose_cursor(directory):
    slots = [parse_cursor_file(directory / f"CURSOR{slot}.BIN", slot) for slot in range(2)]
    valid = [slot for slot in slots if slot["valid"]]
    selected = None
    if valid:
        if len(valid) == 1:
            selected = valid[0]
        else:
            first, second = valid
            distance = (second["sequence"] - first["sequence"]) & 0xFFFFFFFF
            selected = second if distance < MAX_SEQUENCE_DISTANCE else first
    if selected is None:
        legacy_path = directory / "CURSOR.BIN"
        try:
            raw = legacy_path.read_bytes()
        except FileNotFoundError:
            legacy = {"file": legacy_path.name, "valid": False, "reason": "missing"}
        else:
            if len(raw) < LEGACY_CURSOR_STRUCT.size:
                legacy = {"file": legacy_path.name, "valid": False, "reason": "wrong_size", "size": len(raw)}
            else:
                magic, segment, offset, stored_crc = LEGACY_CURSOR_STRUCT.unpack(raw[:LEGACY_CURSOR_STRUCT.size])
                crc_ok = (zlib.crc32(raw[:12]) & 0xFFFFFFFF) == stored_crc
                legacy = {"file": legacy_path.name, "valid": magic == LEGACY_CURSOR_MAGIC and crc_ok,
                          "reason": "valid" if magic == LEGACY_CURSOR_MAGIC and crc_ok else "invalid", "segment": segment,
                          "offset": offset, "crc_ok": crc_ok}
        if legacy["valid"]:
            selected = legacy
    return slots, selected


def segment_id(path):
    name = path.name
    if len(name) == 12 and name[0] == "Q" and name[8:] == ".BIN" and name[1:8].isdigit():
        return int(name[1:8])
    return None


def acknowledged(segment, offset, frame_size, cursor):
    if cursor is None:
        return None
    return segment < cursor["segment"] or (segment == cursor["segment"] and offset + frame_size <= cursor["offset"])


def decode_segment(path, segment, cursor):
    data = path.read_bytes()
    offset = 0
    results = []
    while offset < len(data):
        start = offset
        if len(data) - offset < 2:
            results.append({"type": "corrupt", "segment": segment, "offset": start, "status": "truncated_header",
                            "remaining_bytes": len(data) - offset})
            break
        magic, length = data[offset], data[offset + 1]
        if magic != 0xA5 or length == 0:
            results.append({"type": "corrupt", "segment": segment, "offset": start, "status": "invalid_header",
                            "magic": magic, "length": length})
            offset += 1
            continue
        frame_size = length + 6
        if len(data) - offset < frame_size:
            results.append({"type": "corrupt", "segment": segment, "offset": start, "status": "truncated_frame",
                            "declared_payload_length": length, "available_bytes": len(data) - offset})
            break
        frame = data[offset:offset + frame_size]
        stored_crc = int.from_bytes(frame[-4:], "little")
        computed_crc = zlib.crc32(frame[1:-4]) & 0xFFFFFFFF
        crc_ok = stored_crc == computed_crc
        acked = acknowledged(segment, start, frame_size, cursor)
        results.append({"type": "record", "segment": segment, "offset": start, "frame_size": frame_size,
                        "payload_length": length, "payload_hex": frame[2:-4].hex(), "crc_status": "ok" if crc_ok else "mismatch",
                        "stored_crc32": f"{stored_crc:08x}", "computed_crc32": f"{computed_crc:08x}",
                        "delivery": "corrupt" if not crc_ok else "acknowledged" if acked else "pending" if acked is False else "unknown",
                        "acknowledged": acked})
        offset += frame_size
    return results


def decode_directory(directory):
    directory = Path(directory)
    if not directory.is_dir():
        raise ValueError(f"not a queue directory: {directory}")
    slots, cursor = choose_cursor(directory)
    for slot in slots:
        yield {"type": "cursor", **slot}
    yield {"type": "cursor_selection", "selected": cursor}
    segments = sorted(((segment_id(path), path) for path in directory.iterdir()), key=lambda item: item[0] or -1)
    recognized = [(segment, path) for segment, path in segments if segment is not None and path.is_file()]
    record_count = 0
    for segment, path in recognized:
        try:
            for item in decode_segment(path, segment, cursor):
                if item["type"] == "record":
                    record_count += 1
                yield item
        except OSError as error:
            yield {"type": "corrupt", "segment": segment, "offset": 0, "status": "read_error", "detail": str(error)}
    yield {"type": "summary", "segment_count": len(recognized), "record_count": record_count,
           "cursor_selected": cursor is not None}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("queue_directory", type=Path, help="copied SD q/ directory (never the live mounted card)")
    args = parser.parse_args(argv)
    try:
        for item in decode_directory(args.queue_directory):
            print(json.dumps(item, sort_keys=True))
    except (OSError, ValueError) as error:
        parser.error(str(error))
    return 0


if __name__ == "__main__":
    sys.exit(main())
