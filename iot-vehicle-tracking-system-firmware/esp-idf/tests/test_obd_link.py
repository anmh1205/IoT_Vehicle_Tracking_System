import subprocess

from host_build import CORE, FIRMWARE, PLATFORM, build_fixture


def test_obd_disconnect_retries_during_ble_wait(tmp_path):
    executable = tmp_path / "obd-link-fixture"
    obd = FIRMWARE / "components/obd"
    tests = FIRMWARE / "tests"
    build_fixture(
        executable,
        [tests / "obd_link_fixture.c", obd / "src/obd_task.c", obd / "src/obd_session.c",
         obd / "src/obd_elm327.c", CORE / "src/base/backoff.c"],
        ["-I", tests / "stubs", "-I", obd / "include", "-I", obd / "src", "-I", PLATFORM / "include"],
    )
    subprocess.run([executable], cwd=tmp_path, check=True, timeout=5)
