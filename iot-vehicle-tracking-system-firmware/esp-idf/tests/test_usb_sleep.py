import itertools
import subprocess

import pytest

from host_build import CORE, FIRMWARE, PLATFORM, build_fixture


@pytest.fixture(scope="module", params=[(1, 1), (1, 0), (0, 0)])
def executable(request, tmp_path_factory):
    supported, enabled = request.param
    build = tmp_path_factory.mktemp("usb-sleep")
    board = FIRMWARE / "components/board"
    executable = build / "usb-sleep-fixture"
    build_fixture(
        executable,
        [FIRMWARE / "tests/usb_sleep_fixture.c", board / "src/power/usb.c",
         CORE / "src/fsm/axes.c", CORE / "src/fsm/cutoff.c", CORE / "src/fsm/fsm.c",
         CORE / "src/fsm/fsm_states.c"],
        ["-I", FIRMWARE / "tests/stubs", "-I", board / "include", "-I", PLATFORM / "include",
         f"-DCONFIG_SOC_USB_SERIAL_JTAG_SUPPORTED={supported}", f"-DCONFIG_USJ_ENABLE_USB_SERIAL_JTAG={enabled}"],
    )
    return executable, supported and enabled


def test_usb_detection_debounce_and_unavailable(executable):
    binary, available = executable
    subprocess.run([binary, str(available)], check=True, timeout=5)


def test_low_voltage_cutoff_policy_and_hysteresis(executable):
    subprocess.run([executable[0], "cutoff"], check=True, timeout=5)


@pytest.mark.parametrize("enabled,usb,deep,heartbeat", list(itertools.product([0, 1], repeat=4)))
def test_fsm_sleep_selection(executable, enabled, usb, deep, heartbeat):
    subprocess.run([executable[0], *map(str, (enabled, usb, deep, heartbeat))], check=True, timeout=5)
