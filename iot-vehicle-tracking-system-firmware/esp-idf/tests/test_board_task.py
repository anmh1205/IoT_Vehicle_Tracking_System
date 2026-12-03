import subprocess

import pytest

from host_build import FIRMWARE, PLATFORM, build_fixture


def build_board_fixture(executable, task_source=None):
    board = FIRMWARE / "components/board"
    tests = FIRMWARE / "tests"
    build_fixture(
        executable,
        [tests / "board_task_fixture.c", task_source or board / "src/board_task.c", board / "src/power/sleep.c"],
        ["-DIVTS_TEST_CAPTURE_WARN", "-I", tests / "stubs", "-I", board / "include", "-I", board / "src", "-I", PLATFORM / "include"],
    )


@pytest.fixture(scope="module")
def executable(tmp_path_factory):
    executable = tmp_path_factory.mktemp("board-task") / "board-task-fixture"
    build_board_fixture(executable)
    return executable


@pytest.mark.parametrize("case", [
    "power_only", "setup_button_cadence", "imu_unavailable_irq", "normal_motion", "clear_retry", "missed_edge", "missed_edge_max_adc", "skip_overdue_samples",
    "motion_delivery_retry", "persistent_high", "glitch_storm", "glitch_success_storm",
    "permanent_clear_failure", "cap_recovery", "failed_clear_low",
    "reviewer_sleep_gap", "backoff_pause", "backoff_pause_no_edge", "sleep_unconsumed_irq", "sleep_consuming_irq", "stuck_high_sleep_retry", "notify_low", "notify_paused",
    "sleep_service_deadline", "sleep_before", "sleep_during", "sleep_after", "sleep_arming",
    "sleep_timer_irq", "sleep_rejected_irq", "sleep_timer_low", "sleep_deep_abort", "sleep_deep_reset",
])
def test_board_task(executable, case):
    subprocess.run([executable, case], cwd=executable.parent, check=True, timeout=5)


@pytest.mark.parametrize(("old", "new", "cases"), [
    ("if (board_imu_ok() && atomic_load(&s_imu_state) != IMU_PAUSED)",
     "if (atomic_load(&s_imu_state) != IMU_PAUSED)", ["imu_unavailable_irq"]),
    (" || now_at_ms < latch->next_service_at_ms", "", ["normal_motion", "glitch_success_storm", "notify_paused"]),
    ("latch->interval_ms *= 2u;", "latch->interval_ms += 0u;",
     ["persistent_high", "glitch_storm", "permanent_clear_failure"]),
    ("latch->interval_ms = IMU_SERVICE_MAX_MS;", "latch->interval_ms = IMU_SERVICE_MAX_MS * 2u;",
     ["persistent_high", "glitch_storm", "permanent_clear_failure", "cap_recovery", "backoff_pause", "backoff_pause_no_edge"]),
    ("esp_err_t error = board_task_handle_imu_irq(now_at_ms, motion);",
     "if (latch->interval_ms == IMU_SERVICE_MAX_MS) { "
     "latch->next_service_at_ms = now_at_ms + IMU_SERVICE_MAX_MS; return false; } "
     "esp_err_t error = board_task_handle_imu_irq(now_at_ms, motion);",
     ["persistent_high", "glitch_storm", "permanent_clear_failure", "cap_recovery", "backoff_pause_no_edge"]),
    ("board_uptime_ms() + latch->interval_ms", "now_at_ms + latch->interval_ms", ["sleep_service_deadline"]),
    ("latch->interval_ms = IMU_SERVICE_MIN_MS;", "latch->interval_ms += 0u;",
     ["clear_retry", "cap_recovery", "backoff_pause_no_edge", "sleep_deep_reset"]),
    ("#define IMU_DELIVERY_RETRY_MS 50u", "#define IMU_DELIVERY_RETRY_MS 500u", ["motion_delivery_retry"]),
    ("atomic_store(&s_imu_service_pending, !is_recovered);", "atomic_store(&s_imu_service_pending, is_high);",
     ["failed_clear_low"]),
    ("(notifications & IMU_NOTIFY_IRQ) != 0u || atomic_load(&s_imu_service_pending)",
     "(notifications & 0u) != 0u || atomic_load(&s_imu_service_pending)",
     ["sleep_unconsumed_irq", "sleep_consuming_irq"]),
    ("xTaskNotifyWait(0, IMU_NOTIFY_RESUME", "xTaskNotifyWait(0, UINT32_MAX", ["sleep_consuming_irq"]),
    ("(void)xTaskNotify(s_task, IMU_NOTIFY_RESUME, eSetBits);", "(void)s_task;",
     ["notify_paused", "sleep_during", "sleep_arming", "sleep_timer_irq", "sleep_rejected_irq"]),
    ("next_gpio_check_at_ms < wake_at_ms", "false && next_gpio_check_at_ms < wake_at_ms",
     ["missed_edge_max_adc", "sleep_deep_reset"]),
    ("now_at_ms >= next_gpio_check_at_ms ||", "",
     ["missed_edge_max_adc", "sleep_deep_reset"]),
    ("if (lis3dsh_interrupt_level() == 1)", "if (false)",
     ["missed_edge_max_adc", "sleep_deep_reset"]),
    ("void board_task_resume_imu(void)\n{\n    atomic_store(&s_imu_state, IMU_IDLE);",
     "void board_task_resume_imu(void)\n{\n    atomic_store(&s_imu_state, IMU_PAUSED);",
     ["backoff_pause_no_edge", "sleep_during"]),
])
def test_board_bounds_reject_mutations(tmp_path, old, new, cases):
    """Each bound must reject a compiled implementation that removes or weakens it."""
    source = (FIRMWARE / "components/board/src/board_task.c").read_text()
    assert source.count(old) == 1
    mutated = tmp_path / "board_task.c"
    mutated.write_text(source.replace(old, new))
    executable = tmp_path / "mutated-board-task"
    build_board_fixture(executable, mutated)
    for case in cases:
        result = subprocess.run([executable, case], cwd=tmp_path, capture_output=True, timeout=5)
        assert result.returncode != 0, f"{case} accepted mutation: {new}"
