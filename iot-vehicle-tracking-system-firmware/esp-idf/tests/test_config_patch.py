"""Exercise strict portal patches using the real portable JSON parser and validation."""

from pathlib import Path
import subprocess
import tempfile

import pytest

from host_build import CORE, FIRMWARE, build_fixture


@pytest.fixture(scope="module")
def patch_executable():
    with tempfile.TemporaryDirectory() as directory:
        executable = Path(directory) / "config-patch-fixture"
        build_fixture(
            executable,
            [FIRMWARE / "tests/config_patch_fixture.c", CORE / "src/model/config_patch.c",
             CORE / "src/model/config.c", CORE / "src/payload/json_reader.c",
             CORE / "src/payload/json_fields.c"],
        )
        yield executable


@pytest.mark.parametrize("case", [
    "unknown_duplicate", "escaped_keys", "strict_types", "numeric_ranges", "secrets",
    "locked_identity", "initial_identity", "effects", "strings", "invalid_views",
])
def test_local_config_patch(patch_executable, case):
    subprocess.run([patch_executable, case], check=True, timeout=5)
