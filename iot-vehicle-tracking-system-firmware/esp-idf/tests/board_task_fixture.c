/**
 * @file board_task_fixture.c
 * @brief Exercise bounded latch backoff, independent delivery and sleep guards with simulated time.
 *
 * The host thread owns GPIO, notifications and the captured worker. Waits inject timed actions;
 * longjmp ends each run. These scenarios check deadlines and ownership, not FreeRTOS concurrency.
 */
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "board_internal.h"
#include "drivers/drivers.h"
#include "esp_sleep.h"
#include "freertos/task.h"
#include "power/power.h"

static void (*s_task)(void *);
static jmp_buf s_wait;
static uint64_t s_now_at_ms, s_end_at_ms;
static uint32_t s_notifications;
static unsigned s_wait_count;
static bool s_pin_high, s_keep_high;
static bool s_imu_ok = true;
static unsigned s_clear_failures;
static bool s_test_peak_samples;
static uint32_t s_adc_delay_ms, s_clear_delay_ms;
static uint64_t s_clears_at_ms[256], s_clear_done_at_ms[256], s_motion_at_ms[256], s_power_at_ms[128];
static size_t s_clear_count, s_axis_count, s_motion_count, s_power_count;
static unsigned s_emit_failures, s_emit_attempts;
static uint64_t s_emit_at_ms[256];
static uint32_t s_motion_seq;
static unsigned s_cap_logs, s_recovery_logs;
static uint64_t s_cap_at_ms, s_recovery_at_ms;
static unsigned s_timer_arms, s_light_sleeps, s_edge_restores, s_deep_sleeps, s_sleep_attempts;
static bool s_arm_irq, s_level_irq, s_reject_sleep, s_timer_with_irq, s_deep;
static uint64_t s_level_irq_at_ms;
static bool s_check_busy_sleep, s_check_delivery_sleep, s_preempt_notification;
static bool s_is_paused;
static board_wake_t s_expected_sleep_wake = BOARD_WAKE_TIMER;
static uint16_t s_power_sample_ms = 500u;
static bool s_button_enabled;
static unsigned s_button_polls;
static uint64_t s_last_button_at_ms;

typedef enum
{
    IRQ, /**< Assert and notify as the rising-edge ISR would. */
    LOW, /**< Drop the line without changing retry state. */
    HIGH, /**< Assert without a notification, as when edge IRQ is disabled for level wake. */
    NOTIFY, /**< Notify while low or high; notifications must survive until service is due. */
    IRQ_LOW_SLEEP, /**< Sleep before the worker consumes an IRQ whose pin has already dropped low. */
    RECOVER, /**< End the fault; only a subsequent successful service can reset the interval. */
    SLEEP, /**< Attempt sleep with the last app-dispatched sequence. */
    PAUSE,
    RESUME
} action_t;
typedef struct
{
    uint64_t at_ms;
    action_t action;
} timed_action_t;
static const timed_action_t *s_actions;
static size_t s_action_count, s_next_action;

void fixture_log_warning(const char *tag, const char *format, ...)
{
    assert(strcmp(tag, "board") == 0);
    if (strstr(format, "result=backoff_cap") != NULL)
    {
        s_cap_logs++;
        s_cap_at_ms = s_now_at_ms;
    }
    if (strstr(format, "result=recovered") != NULL)
    {
        s_recovery_logs++;
        s_recovery_at_ms = s_now_at_ms;
    }
}

static board_wake_t try_sleep(uint32_t seq)
{
    const board_sleep_req_t req = {.deep = s_deep, .seconds = 60u, .arm_imu = true, .motion_seq = seq};
    return board_sleep(&req);
}

/** @brief Perform an external action while the worker is waiting and owns no latch service. */
static void inject(action_t action)
{
    switch (action)
    {
    case IRQ:
        s_pin_high = true;
        board_task_notify_imu_from_isr();
        break;
    case LOW:
        s_pin_high = false;
        break;
    case HIGH:
        s_pin_high = true;
        break;
    case NOTIFY:
        board_task_notify_imu_from_isr();
        break;
    case IRQ_LOW_SLEEP:
        board_task_notify_imu_from_isr();
        s_pin_high = false;
        inject(SLEEP);
        break;
    case RECOVER:
        s_clear_failures = 0;
        s_keep_high = false;
        break;
    case SLEEP:
    {
        s_sleep_attempts++;
        size_t clears = s_clear_count;
        board_wake_t wake = try_sleep(s_motion_seq);
        assert(s_clear_count == clears); /* Sleep guards and wake configuration are GPIO-only. */
        assert(wake == s_expected_sleep_wake);
        break;
    }
    case PAUSE:
    {
        uint32_t seq;
        assert(board_task_pause_imu(&seq) && seq == s_motion_seq);
        s_is_paused = true;
        break;
    }
    case RESUME:
        assert(s_is_paused);
        s_is_paused = false;
        board_task_resume_imu();
        break;
    }
}

int xTaskCreate(void (*task)(void *), const char *name, unsigned stack, void *arg, unsigned prio, void *handle)
{
    assert(strcmp(name, "board") == 0 && arg == NULL && stack > 0u && prio > 0u);
    s_task = task;
    *(TaskHandle_t *)handle = &s_task;
    return pdPASS;
}

BaseType_t xTaskNotify(TaskHandle_t task, uint32_t value, eNotifyAction action)
{
    assert(task == &s_task && action == eSetBits);
    s_notifications |= value;
    return pdPASS;
}

BaseType_t xTaskNotifyFromISR(TaskHandle_t task, uint32_t value, eNotifyAction action, BaseType_t *woken)
{
    *woken = pdTRUE;
    return xTaskNotify(task, value, action);
}

BaseType_t xTaskNotifyWait(uint32_t entry_bits, uint32_t exit_bits, uint32_t *value, TickType_t ticks)
{
    assert(entry_bits == 0u);
    assert(s_imu_ok || ticks > 0u); /* An unavailable IMU must never select a non-blocking wait. */
    assert(++s_wait_count < 100000u); /* Reject busy loops that never advance simulated time. */
    if (s_check_delivery_sleep && s_emit_attempts == 1u)
    {
        s_check_delivery_sleep = false;
        assert(!s_pin_high && try_sleep(0) == BOARD_WAKE_IMU && s_timer_arms == 0u);
    }
    uint64_t wake_at_ms = s_now_at_ms + ticks;
    while (s_notifications == 0u && s_next_action < s_action_count && s_actions[s_next_action].at_ms <= wake_at_ms &&
           s_actions[s_next_action].at_ms <= s_end_at_ms)
    {
        assert(s_actions[s_next_action].at_ms >= s_now_at_ms);
        s_now_at_ms = s_actions[s_next_action].at_ms;
        inject(s_actions[s_next_action++].action);
        if (s_now_at_ms > wake_at_ms)
        {
            wake_at_ms = s_now_at_ms;
        }
    }
    if (s_notifications == 0u)
    {
        if (wake_at_ms > s_end_at_ms)
        {
            longjmp(s_wait, 1);
        }
        s_now_at_ms = wake_at_ms;
    }
    *value = s_notifications;
    s_notifications &= ~exit_bits;
    if (s_preempt_notification && s_now_at_ms == 200u)
    {
        /* Model app preemption between the wait returning an IRQ and publication of pending work. */
        s_preempt_notification = false;
        assert(!s_pin_high && try_sleep(s_motion_seq) == BOARD_WAKE_IMU && s_timer_arms == 0u);
    }
    return *value != 0u ? pdTRUE : pdFALSE;
}

uint32_t ulTaskNotifyValueClear(TaskHandle_t task, uint32_t bits)
{
    assert(task == &s_task);
    uint32_t previous = s_notifications;
    s_notifications &= ~bits;
    return previous;
}

uint64_t board_uptime_ms(void) { return s_now_at_ms; }
bool board_imu_ok(void) { return s_imu_ok; }
int lis3dsh_interrupt_level(void) { return s_pin_high ? 1 : 0; }
const char *esp_err_to_name(esp_err_t error)
{
    (void)error;
    return "host fixture";
}

esp_err_t esp_sleep_disable_wakeup_source(int source)
{
    assert(source == ESP_SLEEP_WAKEUP_ALL);
    return ESP_OK;
}
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t duration_us)
{
    assert(duration_us == 60000000u);
    s_timer_arms++;
    return ESP_OK;
}
esp_err_t board_power_arm_imu_level_wake(void)
{
    if (s_arm_irq)
    {
        assert(!s_pin_high);
        s_pin_high = true; /* Edge IRQ has been disabled. */
        s_arm_irq = false;
    }
    return ESP_OK;
}
void board_power_restore_imu_edge_irq(void) { s_edge_restores++; }
void board_setup_button_poll(uint64_t now_ms)
{
    assert(s_button_enabled && now_ms - s_last_button_at_ms == 20u);
    s_last_button_at_ms = now_ms;
    s_button_polls++;
}
bool board_setup_button_pending(void) { return false; }
esp_err_t board_setup_button_arm_wake(void) { return ESP_OK; }
void board_setup_button_restore(void) {}
esp_err_t esp_light_sleep_start(void)
{
    assert(!s_pin_high);
    s_light_sleeps++;
    if (s_level_irq)
    {
        assert(s_level_irq_at_ms >= s_now_at_ms);
        s_now_at_ms = s_level_irq_at_ms;
        s_pin_high = true; /* No edge notification; resume must inspect the active level. */
        s_level_irq = false;
    }
    return s_reject_sleep ? ESP_ERR_TIMEOUT : ESP_OK;
}
board_wake_t board_power_read_wake_cause(void)
{
    return s_pin_high && !s_timer_with_irq ? BOARD_WAKE_IMU : BOARD_WAKE_TIMER;
}
bool board_motion_deep_wake_capable(void) { return s_deep; }
void board_power_arm_imu_deep_wake(void) { assert(board_power_arm_imu_level_wake() == ESP_OK); }
void esp_deep_sleep_start(void)
{
    assert(!s_pin_high);
    s_deep_sleeps++;
    longjmp(s_wait, 1); /* Successful deep sleep resets the worker rather than resuming it. */
}

esp_err_t lis3dsh_clear_interrupt(uint8_t *outs)
{
    assert(!s_is_paused && s_clear_count < sizeof s_clears_at_ms / sizeof s_clears_at_ms[0]);
    s_clears_at_ms[s_clear_count] = s_now_at_ms;
    s_now_at_ms += s_clear_delay_ms;
    s_clear_delay_ms = 0;
    s_clear_done_at_ms[s_clear_count++] = s_now_at_ms;
    if (s_clear_failures > 0u)
    {
        s_clear_failures--;
        return ESP_ERR_TIMEOUT;
    }
    *outs = 1;
    s_pin_high = s_keep_high;
    return ESP_OK;
}
uint32_t lis3dsh_sample_delta(void)
{
    s_axis_count++;
    if (s_test_peak_samples)
    {
        static const uint32_t deltas[] = {0u, 100u, 300u, 200u, 500u};
        return deltas[s_axis_count - 1u < sizeof deltas / sizeof deltas[0] ? s_axis_count - 1u : 0u];
    }
    return 100u;
}
ivts_err_t board_power_read(uint16_t *vehicle_mv, uint16_t *device_mv)
{
    *vehicle_mv = 12000;
    *device_mv = 4200;
    s_now_at_ms += s_adc_delay_ms;
    s_adc_delay_ms = 0;
    return IVTS_OK;
}

static ivts_err_t on_event(void *ctx, const ivts_event_t *event)
{
    (void)ctx;
    if (event->type == IVTS_EV_MOTION_IRQ)
    {
        assert(event->u.motion_irq.pin_level <= 1u && s_emit_attempts < 256u);
        s_emit_at_ms[s_emit_attempts++] = s_now_at_ms;
        if (s_check_busy_sleep)
        {
            s_check_busy_sleep = false;
            assert(try_sleep(s_motion_seq) == BOARD_WAKE_OTHER && s_timer_arms == 0u);
        }
        if (s_emit_failures > 0u)
        {
            s_emit_failures--;
            return IVTS_ERR_FULL;
        }
        assert(event->u.motion_irq.seq == s_motion_seq + 1u && s_motion_count < 256u);
        s_motion_seq = event->u.motion_irq.seq;
        s_motion_at_ms[s_motion_count++] = s_now_at_ms;
    }
    else
    {
        assert(event->type == IVTS_EV_POWER_SAMPLE);
        assert(s_power_count < 128u);
        s_power_at_ms[s_power_count++] = event->ts_ms;
    }
    return IVTS_OK;
}

static void run_board(const timed_action_t *actions, size_t count, uint64_t end_at_ms)
{
    s_actions = actions;
    s_action_count = count;
    s_end_at_ms = end_at_ms;
    const board_cfg_t cfg = {.setup_button_enabled = s_button_enabled,
                             .sink = {.fn = on_event},
                             .power_sample_ms = s_power_sample_ms,
                             .task_stack = 2048,
                             .task_prio = 1};
    board_task_configure(&cfg);
    assert(board_task_start() == ESP_OK);
    if (setjmp(s_wait) == 0)
    {
        s_task(NULL);
    }
    for (size_t i = 1; i < s_clear_count; i++)
    {
        assert(s_clears_at_ms[i] - s_clear_done_at_ms[i - 1u] >= 250u);
    }
}
#define RUN(actions, end) run_board(actions, sizeof(actions) / sizeof((actions)[0]), end)

/** @brief Exact gaps reject loss of doubling, cap, deadline, or continued retries at the cap. */
static void assert_backoff(void)
{
    static const uint64_t expected[] = {100, 600, 1600, 3600, 7600, 12600, 17600, 22600};
    assert(s_clear_count == sizeof expected / sizeof expected[0]);
    for (size_t i = 0; i < s_clear_count; i++)
    {
        assert(s_clears_at_ms[i] == expected[i]);
    }
    assert(s_cap_logs == 1u && s_cap_at_ms == 7600u && s_recovery_logs == 0u);
    assert(s_power_count == 48u && s_power_at_ms[47] == 24000u);
}

int main(int argc, const char *argv[])
{
    assert(argc == 2 || argc == 3);
    if (strcmp(argv[1], "imu_peak_sampling") == 0)
    {
        s_test_peak_samples = true;
        run_board(NULL, 0u, 200u);
        assert(s_axis_count == 5u);
        assert(board_imu_delta_take() == 500u);
        assert(board_imu_delta_take() == 0u);
    }
    else if (argc == 3)
    {
        /* exec starts a second boot with fresh worker ownership, pending bits, sequence and backoff.
         * Model INT1 asserting before the new task handle is published: its notification is lost. */
        assert(strcmp(argv[1], "sleep_deep_reset") == 0 && strcmp(argv[2], "wake") == 0);
        static const timed_action_t actions[] = {{5600, IRQ}, {5800, SLEEP}};
        s_power_sample_ms = 10000u;
        s_pin_high = true;
        s_clear_failures = 1;
        board_task_notify_imu_from_isr();
        assert(s_notifications == 0u);
        RUN(actions, 6000);
        assert(s_clear_count == 3u && s_motion_count == 2u && s_motion_seq == 2u);
        assert(s_clears_at_ms[0] == 5000u && s_clears_at_ms[1] == 5500u && s_clears_at_ms[2] == 5750u);
        assert(!s_pin_high);
        assert(s_sleep_attempts == 1u && s_light_sleeps == 1u && s_edge_restores == 1u);
        assert(s_deep_sleeps == 0u && s_power_count == 0u);
    }
    else if (strcmp(argv[1], "setup_button_cadence") == 0)
    {
        s_button_enabled = true;
        s_imu_ok = false;
        s_power_sample_ms = 10000u;
        run_board(NULL, 0, 1000u);
        assert(s_button_polls == 50u && s_power_count == 0u && s_clear_count == 0u);
    }
    else if (strcmp(argv[1], "power_only") == 0)
    {
        run_board(NULL, 0, 1500);
        assert(s_power_count == 3u && s_clear_count == 0u && s_axis_count == 37u);
    }
    else if (strcmp(argv[1], "imu_unavailable_irq") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {600, NOTIFY}};
        s_imu_ok = false;
        s_power_sample_ms = 10000u;
        RUN(actions, 20000);
        assert(s_next_action == s_action_count && s_notifications == 0u && s_pin_high);
        assert(s_clear_count == 0u && s_axis_count == 0u && s_motion_count == 0u);
        assert(s_power_count == 2u && s_power_at_ms[0] == 10000u && s_power_at_ms[1] == 20000u);
    }
    else if (strcmp(argv[1], "normal_motion") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {101, IRQ}, {351, IRQ}, {601, IRQ}};
        RUN(actions, 1000);
        assert(s_clear_count == 4u && s_motion_count == 4u);
        for (size_t i = 0; i < s_clear_count; i++)
        {
            assert(s_clears_at_ms[i] == 100u + i * 250u);
        }
    }
    else if (strcmp(argv[1], "clear_retry") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {1700, IRQ}};
        s_clear_failures = 2;
        RUN(actions, 2000);
        assert(s_clear_count == 4u && s_clears_at_ms[1] == 600u && s_clears_at_ms[2] == 1600u);
        assert(s_clears_at_ms[3] == 1850u && s_motion_count == 2u && !s_pin_high);
    }
    else if (strcmp(argv[1], "missed_edge") == 0)
    {
        s_pin_high = true;
        run_board(NULL, 0, 1000);
        assert(s_clear_count == 1u && s_motion_at_ms[0] == 500u && s_power_count == 2u);
    }
    else if (strcmp(argv[1], "missed_edge_max_adc") == 0)
    {
        /* Repeated HIGHs have no notification, including after an idle discovery check. */
        static const timed_action_t actions[] = {{100, HIGH}, {15001, HIGH}};
        s_power_sample_ms = 10000u;
        RUN(actions, 25000);
        assert(s_clear_count == 2u && s_motion_count == 2u && !s_pin_high);
        assert(s_clears_at_ms[0] == 5000u && s_clears_at_ms[1] == 20000u);
        assert(s_clears_at_ms[0] - 100u <= 5000u && s_clears_at_ms[1] - 15001u <= 5000u);
        assert(s_power_count == 2u && s_power_at_ms[0] == 10000u && s_power_at_ms[1] == 20000u);
    }
    else if (strcmp(argv[1], "skip_overdue_samples") == 0)
    {
        s_adc_delay_ms = 1300;
        run_board(NULL, 0, 2300);
        assert(s_motion_count == 0u && s_power_count == 2u);
        assert(s_power_at_ms[0] == 500u && s_power_at_ms[1] == 2300u);
    }
    else if (strcmp(argv[1], "motion_delivery_retry") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {125, IRQ}, {175, NOTIFY}};
        s_emit_failures = 2;
        s_check_delivery_sleep = true;
        s_check_busy_sleep = true;
        RUN(actions, 1000);
        assert(s_clear_count == 2u && s_clears_at_ms[1] == 350u && s_motion_count == 2u);
        assert(s_emit_attempts == 4u && s_emit_at_ms[0] == 100u && s_emit_at_ms[1] == 150u);
        assert(s_emit_at_ms[2] == 200u && s_emit_at_ms[3] == 350u);
    }
    else if (strcmp(argv[1], "persistent_high") == 0 || strcmp(argv[1], "permanent_clear_failure") == 0 ||
             strcmp(argv[1], "glitch_storm") == 0)
    {
        timed_action_t actions[4801] = {{100, IRQ}};
        size_t count = 1;
        s_keep_high = true;
        if (strcmp(argv[1], "permanent_clear_failure") == 0)
        {
            s_clear_failures = 10000;
        }
        if (strcmp(argv[1], "glitch_storm") == 0)
        {
            /* Every clear leaves high; brief lows and coalesced IRQs cannot reset backoff. */
            for (size_t i = 1; i < sizeof actions / sizeof actions[0]; i++)
            {
                actions[i] = (timed_action_t){100u + i * 5u, i % 2u == 0u ? IRQ : LOW};
            }
            count = sizeof actions / sizeof actions[0];
        }
        run_board(actions, count, 24000);
        assert_backoff();
        assert(s_motion_count == (s_clear_failures > 0u ? 0u : s_clear_count));
    }
    else if (strcmp(argv[1], "glitch_success_storm") == 0)
    {
        timed_action_t actions[2001];
        for (size_t i = 0; i < sizeof actions / sizeof actions[0]; i++)
        {
            actions[i] = (timed_action_t){100u + i * 5u, i % 2u == 0u ? IRQ : LOW};
        }
        RUN(actions, 10100);
        assert(s_clear_count == 41u && s_motion_count == 41u && s_cap_logs == 0u);
        for (size_t i = 0; i < s_clear_count; i++)
        {
            assert(s_clears_at_ms[i] == 100u + i * 250u);
        }
    }
    else if (strcmp(argv[1], "cap_recovery") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {8000, RECOVER}, {8001, LOW}, {8002, IRQ}, {12700, IRQ}};
        s_keep_high = true;
        RUN(actions, 13000);
        assert(s_clear_count == 7u && s_clears_at_ms[5] == 12600u && s_clears_at_ms[6] == 12850u);
        assert(s_motion_at_ms[5] - 8002u <= 5000u && !s_pin_high);
        assert(s_cap_logs == 1u && s_recovery_logs == 1u && s_recovery_at_ms == 12600u);
    }
    else if (strcmp(argv[1], "failed_clear_low") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {200, LOW}, {300, SLEEP}};
        s_clear_failures = 2;
        s_expected_sleep_wake = BOARD_WAKE_IMU;
        RUN(actions, 2000);
        assert(s_clear_count == 3u && s_clears_at_ms[1] == 600u && s_clears_at_ms[2] == 1600u);
        assert(s_motion_count == 1u && s_motion_at_ms[0] == 1600u && !s_pin_high);
        assert(s_timer_arms == 0u);
    }
    else if (strcmp(argv[1], "reviewer_sleep_gap") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {700, LOW}, {750, SLEEP}, {800, HIGH}, {1700, RECOVER}};
        /* Two failures precede the sleep-observed low; a third fails after the new level assertion.
         * New backoff replaces the old 100/350/600 ms deadlines with 100/600/1600 ms. Pending work
         * now rejects entry even while low, so the reviewer's level-wake gap cannot discard it. */
        s_clear_failures = 3;
        s_expected_sleep_wake = BOARD_WAKE_IMU;
        RUN(actions, 4000);
        assert(s_clear_count == 4u && s_clears_at_ms[1] == 600u && s_clears_at_ms[2] == 1600u);
        assert(s_motion_count == 1u && s_motion_at_ms[0] == 3600u && s_motion_at_ms[0] - 800u <= 5000u);
        assert(s_sleep_attempts == 1u && s_timer_arms == 0u && s_light_sleeps == 0u && !s_pin_high);
    }
    else if (strcmp(argv[1], "backoff_pause") == 0 || strcmp(argv[1], "backoff_pause_no_edge") == 0)
    {
        timed_action_t actions[] = {{100, IRQ},  {8000, PAUSE},  {8100, RECOVER}, {8150, LOW},
                                    {8200, IRQ}, {8250, RESUME}, {12700, IRQ}};
        if (strcmp(argv[1], "backoff_pause_no_edge") == 0)
        {
            actions[4].action = HIGH;
        }
        s_clear_failures = 10000;
        RUN(actions, 13000);
        assert(s_clear_count == 7u && s_motion_count == 2u && s_motion_at_ms[0] == 12600u);
        assert(s_clears_at_ms[6] == 12850u); /* Recovery restores the 250 ms interval after the pause. */
        assert(s_motion_at_ms[0] - 8200u <= 5000u && s_recovery_logs == 1u && !s_pin_high);
    }
    else if (strcmp(argv[1], "stuck_high_sleep_retry") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {8000, SLEEP}, {13000, SLEEP}, {18000, SLEEP}};
        s_keep_high = true;
        s_expected_sleep_wake = BOARD_WAKE_IMU;
        RUN(actions, 24000);
        assert_backoff();
        assert(s_sleep_attempts == 3u && s_timer_arms == 0u && s_light_sleeps == 0u);
    }
    else if (strcmp(argv[1], "sleep_consuming_irq") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {200, NOTIFY}};
        s_preempt_notification = true;
        RUN(actions, 1000);
        assert(!s_preempt_notification && s_clear_count == 2u && s_clears_at_ms[1] == 350u);
        assert(s_timer_arms == 0u && s_motion_count == 2u);
    }
    else if (strcmp(argv[1], "sleep_unconsumed_irq") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {200, IRQ_LOW_SLEEP}};
        s_expected_sleep_wake = BOARD_WAKE_IMU;
        RUN(actions, 1000);
        assert(s_clear_count == 2u && s_clears_at_ms[1] == 350u && s_motion_count == 2u);
        assert(s_timer_arms == 0u && !s_pin_high);
    }
    else if (strcmp(argv[1], "notify_low") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {200, NOTIFY}, {210, SLEEP}};
        s_expected_sleep_wake = BOARD_WAKE_IMU;
        RUN(actions, 1000);
        assert(s_clear_count == 2u && s_clears_at_ms[1] == 350u && s_motion_count == 2u);
        assert(s_timer_arms == 0u && !s_pin_high);
    }
    else if (strcmp(argv[1], "notify_paused") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {200, PAUSE}, {210, NOTIFY}, {300, RESUME}};
        RUN(actions, 1000);
        assert(s_clear_count == 2u && s_clears_at_ms[1] == 350u && s_motion_count == 2u);
        assert(!s_pin_high);
    }
    else if (strcmp(argv[1], "sleep_service_deadline") == 0)
    {
        static const timed_action_t actions[] = {{100, IRQ}, {200, SLEEP}, {250, RECOVER}};
        s_keep_high = true;
        s_clear_delay_ms = 75u;
        s_expected_sleep_wake = BOARD_WAKE_IMU;
        RUN(actions, 1000);
        assert(s_clear_count == 2u && s_clears_at_ms[1] == 675u && s_motion_count == 2u);
        assert(s_timer_arms == 0u && !s_pin_high);
    }
    else if (strncmp(argv[1], "sleep_", 6u) == 0)
    {
        /* Recover from a transient clear failure, then inject genuine motion around sleep entry. */
        timed_action_t actions[] = {{100, IRQ}, {700, SLEEP}, {950, IRQ}};
        s_clear_failures = 1;
        if (strcmp(argv[1], "sleep_before") == 0)
        {
            s_expected_sleep_wake = BOARD_WAKE_IMU;
            actions[1] = (timed_action_t){650, IRQ};
            actions[2] = (timed_action_t){700, SLEEP};
        }
        else if (strcmp(argv[1], "sleep_during") == 0 || strcmp(argv[1], "sleep_timer_irq") == 0 ||
                 strcmp(argv[1], "sleep_rejected_irq") == 0)
        {
            s_expected_sleep_wake = strcmp(argv[1], "sleep_timer_irq") == 0 ? BOARD_WAKE_TIMER : BOARD_WAKE_IMU;
            s_level_irq = true;
            s_level_irq_at_ms = 750;
            s_timer_with_irq = strcmp(argv[1], "sleep_timer_irq") == 0;
            s_reject_sleep = strcmp(argv[1], "sleep_rejected_irq") == 0;
        }
        else if (strcmp(argv[1], "sleep_arming") == 0 || strcmp(argv[1], "sleep_deep_abort") == 0)
        {
            s_expected_sleep_wake = BOARD_WAKE_IMU;
            s_arm_irq = true;
            s_deep = strcmp(argv[1], "sleep_deep_abort") == 0;
        }
        else
        {
            assert(strcmp(argv[1], "sleep_after") == 0 || strcmp(argv[1], "sleep_timer_low") == 0 ||
                   strcmp(argv[1], "sleep_deep_reset") == 0);
            s_deep = strcmp(argv[1], "sleep_deep_reset") == 0;
            if (strcmp(argv[1], "sleep_timer_low") == 0)
            {
                actions[2] = (timed_action_t){950, SLEEP};
            }
        }
        RUN(actions, 1500);
        assert(s_clears_at_ms[0] == 100u && s_clears_at_ms[1] == 600u);
        if (strcmp(argv[1], "sleep_deep_reset") == 0)
        {
            assert(s_deep_sleeps == 1u && s_now_at_ms == 700u);
            assert(s_clear_count == 2u && s_motion_count == 1u && s_motion_seq == 1u);
            assert(s_timer_arms == 1u && s_light_sleeps == 0u && s_edge_restores == 0u);
            execl(argv[0], argv[0], "sleep_deep_reset", "wake", (char *)NULL);
            abort();
        }
        if (strcmp(argv[1], "sleep_timer_low") == 0)
        {
            assert(s_clear_count == 2u && s_motion_count == 1u); /* Resume with low must not invent motion. */
        }
        else
        {
            assert(s_motion_count >= 2u && s_motion_at_ms[1] <= 1200u);
            assert(s_clears_at_ms[2] == (strcmp(argv[1], "sleep_after") == 0 ? 950u : 850u));
            assert(s_motion_at_ms[1] - 650u <= 5000u && !s_pin_high);
        }
        if (strcmp(argv[1], "sleep_before") == 0)
        {
            assert(s_timer_arms == 0u && s_light_sleeps == 0u);
        }
        if (s_level_irq_at_ms > 0u)
        {
            assert(s_light_sleeps == 1u && s_edge_restores == 1u);
        }
    }
    else
    {
        abort();
    }
    for (size_t i = 0; i < s_power_count && strcmp(argv[1], "skip_overdue_samples") != 0; i++)
    {
        assert(s_power_at_ms[i] == (i + 1u) * s_power_sample_ms);
    }
    return 0;
}
