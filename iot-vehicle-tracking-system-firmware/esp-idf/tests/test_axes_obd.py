import subprocess

from host_build import CORE, FIRMWARE, build_fixture


def test_ignition_follows_obd_link(tmp_path):
    executable = tmp_path / "axes-obd-fixture"
    build_fixture(executable, [FIRMWARE / "tests/axes_obd_fixture.c", CORE / "src/fsm/axes.c"])
    subprocess.run([executable], check=True, timeout=5)
