"""Link-down releases the PM lock after the shutdown pulse, and PWRKEY restarts
wait for the guard to expire. Queued starts keep the stopped snapshot false,
retries honor backoff, and AT commands that require a result line and OK wait
for both in either order.
"""

from pathlib import Path
import subprocess

import pytest

from host_build import CORE, FIRMWARE, PLATFORM, build_fixture


@pytest.fixture(scope="module")
def modem_fixture(tmp_path_factory, request):
    build = tmp_path_factory.mktemp("modem-link")
    stubs = FIRMWARE / "tests" / "stubs"
    (build / "driver").mkdir()
    for header in ("esp_check.h", "esp_pm.h", "driver/gpio.h"):
        (build / header).symlink_to(stubs / "modem_link_test.h")

    modem = FIRMWARE / "components" / "modem"
    src = modem / "src"
    executable = build / "modem-link-fixture"
    build_fixture(
        executable,
        [FIRMWARE / "tests" / "modem_link_fixture.c", src / "modem.c", src / "modem_task.c",
         src / "services/link.c", src / "services/gnss.c", src / "transport/modem_power.c", src / "mqtt/mqtt_session.c",
         src / "mqtt/mqtt_rx.c", src / "at/at_parser.c", src / "at/at_engine.c",
         *([src / "at/at_dispatch.c"] if request.param else []), CORE / "src/base/backoff.c",
         CORE / "src/base/civil.c", CORE / "src/base/str.c"],
        ["-D_POSIX_C_SOURCE=200809L", "-DCONFIG_PM_ENABLE=1", "-DIVTS_TEST_CAPTURE_INFO", "-DIVTS_TEST_CAPTURE_WARN", "-I", build, "-I", stubs,
         "-I", modem / "include", "-I", src, "-I", PLATFORM / "include",
         *(["-DIVTS_TEST_REAL_DISPATCH"] if request.param else [])],
    )
    return executable


DISPATCH_CASES = {
    "retained_reset", "reset_cfun_timeout", "reset_cfun_error", "reset_cfun_malformed",
    "shutdown_rx_immediate", "shutdown_rx_delayed", "shutdown_reset_guard", "repeated_connection_loss",
    "shutdown_reset_before_pulse", "shutdown_reset_during_pulse", "startup_reset_after_pulse",
    "shutdown_reset_before_silent", "startup_reset_after_silent", "shutdown_reset_before_rx", "startup_reset_after_retry",
    "repeated_subscription_loss", "repeated_subscription_loss_idle", "uart_fifo",
    "repeated_signal_loss", "mixed_sub_connect_reinit", "mixed_sub_connect_eighth",
    "retained_rx_stress", "power_reset_reasons",
    "retained_fake_resume", "retained_light_resume", "probe_urc_timeout", "probe_any_byte",
    "probe_urc_with_ok", "probe_retry", "powered_resume", "dead_modem",
}

GNSS_STOP_CASES = {
    "adopted_stop_delayed", "adopted_stop_error", "adopted_stop_timeout", "adopted_stop_error_off",
    "adopted_stop_stuck", "adopted_stop_query_timeout", "adopted_stop_query_malformed", "adopted_stop_rf_failure",
}

DISPATCH_CASES |= GNSS_STOP_CASES


MOCK_CASES = [
    *sorted(GNSS_STOP_CASES),
    "link_up_queue_full",
    "restart_defers_power_pulse",
    "registration_restart_backoff",
    "sync_failure_power_cycle",
    "connlost_during_signal",
    "connlost_during_subscribe",
    "connlost_during_connect",
    "mqtt_final_before_ok",
    "mqtt_ok_before_final",
    "mqtt_final_error_before_error",
    "mqtt_missing_ok_times_out",
    "httpread_final_only",
    "cold_readiness_poll",
    "mqtt_stale_recovers",
    "mqtt_stale_retry_fails",
    "gnss_adoption_and_retention",
    "gnss_start_modes",
    "gnss_first_start_xtra",
    "gnss_first_start_without_link",
    "gnss_driving_rate",
    "gnss_mqtt_budget",
    "gnss_constellation_parser",
    "gnss_constellation_selection",
    "gnss_constellation_fallback",
    "gnss_fix_loss_debounce",
    "gnss_constellation_unparseable",
]


@pytest.mark.parametrize("case,modem_fixture", [
    *((case, False) for case in MOCK_CASES),
    *((case, True) for case in sorted(DISPATCH_CASES)),
], indirect=["modem_fixture"], scope="module")
def test_modem_link_and_at_responses(modem_fixture: Path, case: str):
    subprocess.run([modem_fixture, case], cwd=modem_fixture.parent, check=True, timeout=5)
