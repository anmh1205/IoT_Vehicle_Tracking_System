import importlib.util
import struct
import zlib
from pathlib import Path


SCRIPT = Path(__file__).resolve().parents[1] / "sd-queue-decode.py"
SPEC = importlib.util.spec_from_file_location("sd_queue_decode", SCRIPT)
DECODER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DECODER)


def frame(payload):
    body = bytes([len(payload)]) + payload
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return b"\xa5" + body + struct.pack("<I", crc)


def cursor(sequence, segment, offset):
    body = struct.pack("<IIII", 0x51435532, sequence, segment, offset)
    return body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def test_decodes_codec_test_vector_exactly(tmp_path):
    # Matches tests/test_reliability.py::test_queue_frame_codec_matches_disk_format.
    expected = bytes.fromhex("a50361626322e894f9")
    assert frame(b"abc") == expected
    (tmp_path / "Q0000000.BIN").write_bytes(expected)
    (tmp_path / "CURSOR0.BIN").write_bytes(cursor(2, 0, len(expected)))
    records = [item for item in DECODER.decode_directory(tmp_path) if item["type"] == "record"]
    assert records[0]["crc_status"] == "ok"
    assert records[0]["delivery"] == "acknowledged"


def test_selects_wraparound_newest_checkpoint_and_pending_frame(tmp_path):
    payload = b"x"
    encoded = frame(payload)
    (tmp_path / "Q0000001.BIN").write_bytes(encoded)
    (tmp_path / "CURSOR1.BIN").write_bytes(cursor(0xFFFFFFFF, 1, 0))
    (tmp_path / "CURSOR0.BIN").write_bytes(cursor(0xFFFFFFFE, 0, 0))
    selected = DECODER.choose_cursor(tmp_path)[1]
    assert selected["file"] == "CURSOR1.BIN"
    records = [item for item in DECODER.decode_directory(tmp_path) if item["type"] == "record"]
    assert records[0]["delivery"] == "pending"


def test_reports_bad_crc_and_truncated_frame_without_raising(tmp_path):
    valid = bytearray(frame(b"abc"))
    valid[-1] ^= 0x80
    (tmp_path / "Q0000000.BIN").write_bytes(bytes(valid) + b"\xa5\x04\x01")
    items = list(DECODER.decode_directory(tmp_path))
    assert any(item.get("crc_status") == "mismatch" for item in items)
    assert any(item.get("status") == "truncated_frame" for item in items)


def test_invalid_cursor_leaves_acknowledgement_unknown(tmp_path):
    encoded = frame(b"x")
    (tmp_path / "Q0000000.BIN").write_bytes(encoded)
    (tmp_path / "CURSOR0.BIN").write_bytes(b"bad")
    records = [item for item in DECODER.decode_directory(tmp_path) if item["type"] == "record"]
    assert records[0]["acknowledged"] is None
    assert records[0]["delivery"] == "unknown"
