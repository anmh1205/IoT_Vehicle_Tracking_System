"""Exercise local ESP32 portal lifecycle and recovery without a network or device."""

from pathlib import Path
import subprocess
import tempfile

import pytest

from host_build import CORE, FIRMWARE, PLATFORM, build_fixture


@pytest.fixture(scope="module")
def portal_executable():
    components = FIRMWARE / "components"
    app = components / "app"
    tests = FIRMWARE / "tests"
    includes = [tests / "portal_stubs", tests / "stubs", app / "src", PLATFORM / "include"]
    includes += [components / name / "include" for name in ("config-portal", "storage", "modem", "obd", "ota", "board")]
    with tempfile.TemporaryDirectory() as directory:
        executable = Path(directory) / "portal-runtime-fixture"
        build_fixture(
            executable,
            [tests / "portal_runtime_fixture.c", app / "src/config/config_portal.c",
             app / "src/config/config_transaction.c", *sorted(CORE.joinpath("src").rglob("*.c"))],
            [flag for path in includes for flag in ("-I", path)],
        )
        yield executable


@pytest.mark.parametrize("case", [
    "lifecycle", "redaction", "revision", "stage_reboot", "confirm", "cancel_race",
    "timeout", "no_adapter", "init_failure", "ambiguous_stage", "commit_recovery",
    "close", "idle", "first_backlog", "identified_backlog",
    "ambiguous_confirm", "ambiguous_cancel", "identity_trial_backlog",
    "cancel_backoff", "identity_storage_unknown", "identity_timeout", "repeated_activation",
])
def test_portal_runtime(portal_executable, case):
    subprocess.run([portal_executable, case], check=True, timeout=5)


def test_maintenance_inhibits_all_sleep_modes(tmp_path):
    executable = tmp_path / "portal-fsm-fixture"
    build_fixture(
        executable,
        [FIRMWARE / "tests/portal_fsm_fixture.c", CORE / "src/fsm/fsm.c", CORE / "src/fsm/fsm_states.c"],
    )
    subprocess.run([executable], check=True, timeout=5)


def test_obd_resumes_after_a_delayed_driving_transition(tmp_path):
    app = FIRMWARE / "components/app"
    executable = tmp_path / "portal-obd-fixture"
    includes = [app / "src"]
    includes += [FIRMWARE / "components" / name / "include" for name in ("obd", "modem", "storage", "ota")]
    build_fixture(
        executable,
        [FIRMWARE / "tests/portal_obd_fixture.c", app / "src/runtime/fsm_actions.c"],
        [flag for path in includes for flag in ("-I", path)],
    )
    subprocess.run([executable], check=True, timeout=5)
