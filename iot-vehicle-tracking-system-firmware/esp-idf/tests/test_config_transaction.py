"""Check durable configuration selection and recovery without touching device flash."""

from pathlib import Path
import subprocess
import tempfile

import pytest

from host_build import CORE, FIRMWARE, build_fixture


@pytest.fixture(scope="module")
def transaction_executable():
    app = FIRMWARE / "components/app"
    storage = FIRMWARE / "components/storage"
    with tempfile.TemporaryDirectory() as directory:
        executable = Path(directory) / "config-transaction-fixture"
        build_fixture(
            executable,
            [FIRMWARE / "tests/config_transaction_fixture.c", app / "src/config/config_transaction.c",
             CORE / "src/model/config.c"],
            ["-I", app / "src", "-I", storage / "include"],
        )
        yield executable


@pytest.mark.parametrize("case", [
    "confirm", "attempt_budget", "checkpoint_1", "checkpoint_2", "checkpoint_3", "checkpoint_4",
    "promotion_failure", "cancel", "crc", "version", "read_io", "unknown_state", "bad_attempts",
    "stale_base", "stale_committing", "first_setup", "idempotent", "inputs", "canonical", "ambiguous_write", "identity_budget", "same_id_budget", "staged_identity_data",
    "rollback_identity_data", "rollback_checkpoint_failure", "keep_deferred_identity", "stale_reverting",
])
def test_config_transaction_recovery(transaction_executable, case):
    subprocess.run([transaction_executable, case], check=True, timeout=5)
