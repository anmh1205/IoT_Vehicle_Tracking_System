"""Check factory setup artifacts against the firmware's deployed record format."""

import csv
import importlib.util
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

import pytest

from host_build import FIRMWARE


SCRIPT = FIRMWARE / "tools/generate_portal_setup.py"
SPEC = importlib.util.spec_from_file_location("generate_portal_setup", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
GENERATOR = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GENERATOR)


def firmware_crc32(payload):
    """Independent reflected CRC matching ivts_crc32(seed=0), not Python's writer."""
    crc = 0xffffffff
    for byte in payload:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xedb88320 if crc & 1 else 0)
    return crc ^ 0xffffffff


def test_record_layout_padding_and_factory_csv(tmp_path):
    record, handover, csv_path = GENERATOR.generate(tmp_path / "unit, one")
    raw = record.read_bytes()
    magic, version, size, checksum = struct.unpack("<IHHI", raw[:12])
    assert (magic, version, size, len(raw)) == (0x49565453, 1, 129, 141)
    payload = raw[12:]
    assert checksum == firmware_crc32(payload)
    credentials = json.loads(handover.read_text(encoding="utf-8"))
    for data, text in [(payload[:64], credentials["wifi_password"]),
                       (payload[64:], credentials["setup_secret"])]:
        assert data[:len(text)] == text.encode("ascii")
        assert data[len(text):] == bytes(len(data) - len(text))
    with csv_path.open(newline="", encoding="utf-8") as source:
        rows = list(csv.reader(source))
    assert rows == [
        ["key", "type", "encoding", "value"],
        ["ivts", "namespace", "", ""],
        ["portal_setup", "file", "binary", record.as_posix()],
    ]


def test_each_device_gets_distinct_suitable_secrets(tmp_path):
    seen = set()
    for number in range(3):
        _, handover, _ = GENERATOR.generate(tmp_path / f"device-{number}")
        credentials = json.loads(handover.read_text(encoding="utf-8"))
        password, secret = credentials["wifi_password"], credentials["setup_secret"]
        assert re.fullmatch(r"[A-Za-z0-9_-]{24}", password)
        assert re.fullmatch(r"[A-Za-z0-9_-]{32}", secret)
        assert password != secret
        assert password not in seen and secret not in seen
        seen.update((password, secret))


def test_existing_outputs_are_never_replaced(tmp_path):
    directory = tmp_path / "existing-device"
    paths = GENERATOR.generate(directory)
    before = {path: path.read_bytes() for path in paths}
    with pytest.raises(FileExistsError):
        GENERATOR.generate(directory)
    assert {path: path.read_bytes() for path in paths} == before
    empty = tmp_path / "existing-empty-directory"
    empty.mkdir()
    with pytest.raises(FileExistsError):
        GENERATOR.generate(empty)


def test_cli_prints_paths_without_printing_credentials(tmp_path):
    directory = tmp_path / "cli-device"
    result = subprocess.run([sys.executable, str(SCRIPT), "--output-dir", str(directory)],
                            check=True, capture_output=True, text=True, timeout=10)
    credentials = json.loads((directory / "setup.json").read_text(encoding="utf-8"))
    assert result.stdout.splitlines() == [str(directory / name) for name in GENERATOR.OUTPUT_NAMES]
    assert result.stderr == ""
    for field in ("wifi_password", "setup_secret"):
        assert credentials[field] not in result.stdout + result.stderr
    refused = subprocess.run([sys.executable, str(SCRIPT), "--output-dir", str(directory)],
                             capture_output=True, text=True, timeout=10)
    assert refused.returncode != 0
    for field in ("wifi_password", "setup_secret"):
        assert credentials[field] not in refused.stdout + refused.stderr


def test_repository_output_is_rejected_before_any_write():
    output = GENERATOR.repository_root() / "portal-setup-test-output-must-not-exist"
    assert not output.exists()
    with pytest.raises(ValueError, match="outside the repository"):
        GENERATOR.generate(output)
    assert not output.exists()


def test_cli_requires_an_explicit_output_directory():
    result = subprocess.run([sys.executable, str(SCRIPT)], capture_output=True, text=True, timeout=10)
    assert result.returncode != 0
    assert "--output-dir" in result.stderr
