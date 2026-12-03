"""Exercise physical-input semantics, sleep boundaries and setup wake classification."""
import subprocess

import pytest

from host_build import FIRMWARE, PLATFORM, build_fixture


@pytest.fixture(scope="module")
def button_executable(tmp_path_factory):
    board = FIRMWARE / "components/board"
    executable = tmp_path_factory.mktemp("setup-button") / "setup-button-fixture"
    includes = [FIRMWARE / "tests/setup_stubs", FIRMWARE / "tests/stubs",
                board / "include", board / "src", PLATFORM / "include"]
    build_fixture(executable, [FIRMWARE / "tests/setup_button_fixture.c", board / "src/setup_button.c",
                              board / "src/power/sleep.c", board / "src/power/wake.c"],
                  [flag for path in includes for flag in ("-I", path)])
    return executable


@pytest.mark.parametrize("case", ["debounce", "disabled", "light", "timer", "light_race", "deep_race",
                                  "light_fail", "deep_fail", "deep_entry", "deep_released", "deep_held",
                                  "classification", "hold_threshold", "hold_uptime64", "short_release",
                                  "release_bounce", "sleep_preparation", "light_held", "hold_zero", "qualified_release"])
def test_setup_button(button_executable, case):
    subprocess.run([button_executable, case], check=True, timeout=5)
