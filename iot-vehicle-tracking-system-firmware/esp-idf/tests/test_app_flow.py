import json
from pathlib import Path
import subprocess
import tempfile

import pytest

from host_build import CORE, FIRMWARE, PLATFORM, build_fixture


def build_app_fixture(executable, replacements=None, flags=()):
    components = FIRMWARE / "components"
    app = components / "app"
    sources = [
        FIRMWARE / "tests/app_flow_fixture.c",
        *sorted((app / "src").rglob("*.c")),
        PLATFORM / "src/platform.c", PLATFORM / "src/platform_rtos.c", *sorted(CORE.joinpath("src").rglob("*.c")),
    ]
    build_fixture(
        executable,
        [(replacements or {}).get(source, source) for source in sources],
        [
            *flags, "-I", PLATFORM / "include", "-I", FIRMWARE / "tests/stubs",
            "-I", app / "src", "-I", CORE / "src/fsm",
            *[arg for name in ("app", "board", "modem", "obd", "ota", "storage")
              for arg in ("-I", components / name / "include")],
        ],
    )


@pytest.fixture(scope="module")
def executable():
    with tempfile.TemporaryDirectory() as directory:
        executable = Path(directory) / "app-flow-fixture"
        build_app_fixture(executable)
        yield executable


@pytest.mark.parametrize("case", [
    "raw_live_ack_error",
    "raw_live_overlap_failure",
    "raw_live_overlap_success",
    "raw_broker_down",
    "raw_publisher_busy",
    "raw_live_before_queue",
    "raw_boundary_before_live",
    "replay_and_control_order",
    "replay_batch_drains",
    "live_first_during_backlog",
    "ota_boot_normal",
    "ota_boot_landed",
    "ota_boot_landed_legacy",
    "ota_boot_rolled_back",
    "ota_confirm",
    "ota_confirm_with_intent",
    "ota_deadline",
    "ota_deadline_maintenance",
    "maintenance_ota_reboot",
    "maintenance_command_ack",
    "maintenance_command_timeout",
    "ota_intent_accept_save_error",
    "ota_intent_accept_start_error",
    "boot_id_retry",
    "boot_id_fallback",
    "boot_id_stale",
    "boot_id_wrap",
    "boot_id_absent",
    "command_receipts",
    "restart_ack",
    "restart_timeout",
    "sleep_blocked_by_ota",
    "sleep_blocked_by_location",
    "sleep_blocked_by_restart",
    "sleep_radio_timeout",
    "sleep_radio_motion",
    "setup_before_sleep",
    "setup_during_radio_stop",
    "sleep_dispatch_sequence",
    "usb_sleep_late_connection",
    "fake_sleep_ignition",
    "low_voltage_cutoff",
    "low_voltage_cranking_dip",
    "fake_sleep_motion",
    "fake_sleep_recovery",
    "fake_sleep_timer",
    "fake_sleep_abort",
    "fake_sleep_abort_on_ignition",
    "sleep_rejected_gnss_off_ignition",
    "sleep_rejected_gnss_off_motion",
    "subsecond_fsm",
    "subsecond_capture",
    "imu_interrupt_capture",
    "raw_rate_window",
])
def test_app_flow(executable, case):
    subprocess.run([executable, case], check=True, timeout=5)


@pytest.mark.parametrize(("relative", "old", "new"), [
    ("components/app/src/power/sleep_controller.c",
     "if (out->sleep_mode == IVTS_SLEEP_FAKE)", "if (false)"),
    ("components/ivts-core/src/fsm/fsm_states.c",
     "in->motion == IVTS_MOTION_MOVING && cfg->imu_wakeup_enabled", "false"),
    ("components/app/src/runtime/fsm_actions.c",
     "app_sleep_resume_simulated(fsm);", "(void)fsm;"),
])
def test_fake_sleep_recovery_rejects_mutations(tmp_path, relative, old, new):
    source = FIRMWARE / relative
    text = source.read_text()
    assert text.count(old) == 1
    mutated = tmp_path / source.name
    mutated.write_text(text.replace(old, new))
    executable = tmp_path / "mutated-app-flow"
    build_app_fixture(executable, {source: mutated})
    result = subprocess.run([executable, "fake_sleep_recovery"], cwd=tmp_path, capture_output=True, timeout=5)
    assert result.returncode != 0, f"FAKE sleep recovery accepted mutation: {new}"


@pytest.mark.parametrize("accepted", ["ota_intent_accept", "ota_intent_accept_before_receipt"])
def test_ota_intent_survives_reset_and_puback_window(executable, tmp_path, accepted):
    state = tmp_path / "nvs"
    subprocess.run([executable, accepted, state], check=True, timeout=5)
    first = json.loads(subprocess.check_output([executable, "ota_intent_publish", state], timeout=5))
    after_reset = json.loads(subprocess.check_output([executable, "ota_intent_ack", state], timeout=5))
    assert first["metadata"]["message_id"] == after_reset["metadata"]["message_id"]
    assert first["jobId"] == after_reset["jobId"] == "job-1"
    assert first["status"] == after_reset["status"] == "failed"
    assert first["error"] == after_reset["error"] == "interrupted"
    for _ in range(2):
        subprocess.run([executable, "ota_intent_cleaned", state], check=True, timeout=5)


def test_ota_boot_ignores_intent_rejected_by_crc(executable, tmp_path):
    state = tmp_path / "nvs"
    subprocess.run([executable, "ota_intent_accept", state], check=True, timeout=5)
    subprocess.run([executable, "ota_intent_corrupt", state], check=True, timeout=5)


@pytest.mark.parametrize("case,flags", [
    ("usb_sleep", []),
    ("usb_sleep_disabled", ["-DCONFIG_IVTS_FAKE_SLEEP_ON_USB=0"]),
    ("usb_sleep_forced", ["-DCONFIG_IVTS_FORCE_FAKE_SLEEP=1"]),
])
def test_usb_sleep_app_wiring(tmp_path, case, flags):
    components = FIRMWARE / "components"
    app = components / "app"
    binary = tmp_path / "usb-app-fixture"
    build_fixture(
        binary,
        [FIRMWARE / "tests/app_flow_fixture.c", *sorted((app / "src").rglob("*.c")),
         PLATFORM / "src/platform.c", PLATFORM / "src/platform_rtos.c", *sorted(CORE.joinpath("src").rglob("*.c"))],
        [*flags, "-DIVTS_TEST_CAPTURE_INFO", "-I", PLATFORM / "include", "-I", FIRMWARE / "tests/stubs",
         "-I", app / "src",
         *[arg for name in ("app", "board", "modem", "obd", "ota", "storage")
           for arg in ("-I", components / name / "include")]],
    )
    subprocess.run([binary, case], check=True, timeout=5)
