"""Keep first-party C/H sources aligned with the firmware's checked-in style."""
import os
from pathlib import Path
import shutil
import subprocess

import pytest

from host_build import FIRMWARE


ESP_CLANG_RELEASE = "esp-21.1.3_20260408"
ESP_CLANG_FORMAT = (
    Path.home() / f".espressif/tools/esp-clang/{ESP_CLANG_RELEASE}/esp-clang/bin/clang-format"
)


def _unverified_formatter(reason):
    if os.environ.get("IVTS_REQUIRE_FORMAT") == "1":
        pytest.fail(reason)
    pytest.skip(reason)


def test_first_party_c_and_headers_are_formatted():
    requested = os.environ.get("IVTS_CLANG_FORMAT") or str(ESP_CLANG_FORMAT)
    formatter = shutil.which(requested)
    if not formatter:
        _unverified_formatter(f"pinned Espressif clang-format {ESP_CLANG_RELEASE} is unavailable: {requested}")
    try:
        version = subprocess.run(
            [formatter, "--version"], text=True, capture_output=True, check=False, timeout=5,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        _unverified_formatter(f"cannot verify pinned Espressif clang-format {ESP_CLANG_RELEASE}: {error}")
    if (version.returncode != 0
            or not version.stdout.startswith("Espressif clang-format version 21.1.3 ")
            or f" {ESP_CLANG_RELEASE})" not in version.stdout):
        detected = (version.stdout + version.stderr).strip()
        _unverified_formatter(f"requires pinned Espressif clang-format {ESP_CLANG_RELEASE}; found: {detected}")
    sources = sorted(
        path
        for directory in ("components", "main", "tests")
        for path in (FIRMWARE / directory).rglob("*")
        if path.suffix in {".c", ".h"}
        and not {"build", "managed_components", "generated", "third_party", "vendor"}.intersection(path.parts)
    )
    result = subprocess.run(
        [formatter, "--dry-run", "--Werror", *map(str, sources)],
        cwd=FIRMWARE,
        text=True,
        capture_output=True,
        check=False,
    )
    assert result.returncode == 0, result.stdout + result.stderr


@pytest.mark.parametrize("required", [False, True])
@pytest.mark.parametrize("problem", ["missing", "unexecutable", "timeout", "wrong_version"])
def test_unverified_formatter_fails_only_when_required(monkeypatch, required, problem):
    monkeypatch.setenv("IVTS_REQUIRE_FORMAT", "1" if required else "0")
    monkeypatch.setenv("IVTS_CLANG_FORMAT", "fixture-clang-format")
    monkeypatch.setattr(shutil, "which", lambda _: None if problem == "missing" else "/fixture/clang-format")

    def version_check(*args, **kwargs):
        if problem == "unexecutable":
            raise OSError("fixture tool cannot execute")
        if problem == "timeout":
            raise subprocess.TimeoutExpired(args[0], 5)
        return subprocess.CompletedProcess(args[0], 0, "clang-format version 21.1.3\n", "")

    monkeypatch.setattr(subprocess, "run", version_check)
    outcome = pytest.fail.Exception if required else pytest.skip.Exception
    with pytest.raises(outcome, match="Espressif clang-format"):
        test_first_party_c_and_headers_are_formatted()
