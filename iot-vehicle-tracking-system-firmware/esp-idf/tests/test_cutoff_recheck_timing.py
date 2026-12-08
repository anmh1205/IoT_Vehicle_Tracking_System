"""Protect the cutoff timer budget and its route to the hardware wake request."""

import re
from pathlib import Path


FIRMWARE = Path(__file__).resolve().parents[1]
T5_MAX_SAMPLE_INTERVAL_S = 60
SLEEP_AND_SAMPLE_ALLOWANCE_S = 15


def test_cutoff_recheck_timer_leaves_t5_startup_and_sample_budget():
    kconfig = (FIRMWARE / "components/app/Kconfig.projbuild").read_text(encoding="utf-8")
    match = re.search(
        r"config IVTS_CUTOFF_WAKE_S\s+(.*?)(?=\n    config |\Z)", kconfig, re.DOTALL
    )
    assert match, "cutoff wake timer must remain configurable"
    setting = match.group(1)
    bounds = re.search(r"range\s+(\d+)\s+(\d+)", setting)
    default = re.search(r"default\s+(\d+)", setting)
    assert bounds and default
    maximum_s = int(bounds.group(2))
    default_s = int(default.group(1))

    assert default_s <= maximum_s
    assert maximum_s + SLEEP_AND_SAMPLE_ALLOWANCE_S <= T5_MAX_SAMPLE_INTERVAL_S

    app_config = (FIRMWARE / "components/app/src/boot/app_config.c").read_text(encoding="utf-8")
    boot = (FIRMWARE / "components/app/src/boot/app_boot.c").read_text(encoding="utf-8")
    fsm = (FIRMWARE / "components/ivts-core/src/fsm/fsm_states.c").read_text(encoding="utf-8")
    assert ".cutoff_wake_s = CONFIG_IVTS_CUTOFF_WAKE_S" in app_config
    assert ".seconds = CONFIG_IVTS_CUTOFF_WAKE_S" in boot
    assert "out->sleep_s = cfg->cutoff_wake_s" in fsm
