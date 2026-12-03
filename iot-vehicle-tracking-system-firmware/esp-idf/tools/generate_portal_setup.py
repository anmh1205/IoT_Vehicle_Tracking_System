#!/usr/bin/env python3
"""Generate one tracker's local setup secrets and a factory NVS merge input.

The CSV contains only the ``ivts/portal_setup`` record. It is an input to a
factory's complete NVS image, not an image to flash over an existing tracker's
NVS partition. This tool never flashes, opens a serial port, or overwrites data.
Keep the output directory private: setup.json contains the device's credentials.
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import os
from pathlib import Path
import secrets
import struct
import zlib


MAGIC = 0x49565453
VERSION = 1
PASSWORD_CAPACITY = 64
SECRET_CAPACITY = 65
OUTPUT_NAMES = ("portal_setup.bin", "setup.json", "nvs.csv")


def repository_root() -> Path:
    """Locate the owning checkout, including worktrees whose .git is a file."""
    for parent in Path(__file__).resolve().parents:
        if (parent / ".git").exists():
            return parent
    # The shipped layout is <repository>/<firmware>/esp-idf/tools/<script>.
    return Path(__file__).resolve().parents[3]


def _nul_padded(value: str, capacity: int) -> bytes:
    raw = value.encode("ascii")
    if not raw or len(raw) >= capacity:
        raise ValueError("Generated credential does not fit its NVS field")
    return raw + bytes(capacity - len(raw))


def _write_private(path: Path, contents: bytes) -> None:
    """Exclusive creation protects existing files and symlinks from replacement."""
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(descriptor, "wb") as output:
        output.write(contents)
        output.flush()
        os.fsync(output.fileno())


def generate(output_directory: Path) -> tuple[Path, Path, Path]:
    """Create a new external directory; return artifact paths, never the secrets."""
    directory = output_directory.expanduser().resolve()
    if directory.is_relative_to(repository_root()):
        raise ValueError("Credential output directory must be outside the repository")
    # Refusing an existing directory also prevents mixing two devices' outputs.
    directory.mkdir(mode=0o700, parents=True, exist_ok=False)

    # Different byte counts yield different text lengths, so the two independent
    # secrets cannot accidentally be equal. URL-safe text fits WPA2/portal bounds.
    password = secrets.token_urlsafe(18)  # 24 ASCII characters, 144 random bits.
    setup_secret = secrets.token_urlsafe(24)  # 32 ASCII characters, 192 random bits.
    payload = _nul_padded(password, PASSWORD_CAPACITY) + _nul_padded(setup_secret, SECRET_CAPACITY)
    envelope = struct.pack("<IHHI", MAGIC, VERSION, len(payload), zlib.crc32(payload)) + payload
    record_path, handover_path, csv_path = (directory / name for name in OUTPUT_NAMES)

    handover = {
        "format": "ivts.portal_setup.v1",
        "wifi_password": password,
        "setup_secret": setup_secret,
        "record_file": record_path.name,
    }
    csv_text = io.StringIO(newline="")
    writer = csv.writer(csv_text, lineterminator="\n")
    writer.writerow(("key", "type", "encoding", "value"))
    writer.writerow(("ivts", "namespace", "", ""))
    # An absolute path is intentional: Espressif's generator may be invoked from
    # a different working directory. csv.writer handles spaces/commas correctly.
    writer.writerow(("portal_setup", "file", "binary", record_path.as_posix()))
    _write_private(record_path, envelope)
    _write_private(handover_path, (json.dumps(handover, indent=2) + "\n").encode("utf-8"))
    _write_private(csv_path, csv_text.getvalue().encode("utf-8"))
    return record_path, handover_path, csv_path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", required=True, type=Path,
                        help="New private directory outside the repository; existing directories are refused")
    arguments = parser.parse_args()
    try:
        paths = generate(arguments.output_dir)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    for path in paths:
        print(path)


if __name__ == "__main__":
    main()
