/**
 * @file src/board_task.c
 * @brief ADC sampling and latched IMU interrupt handling on the board task.
 *
 * Board startup publishes the task settings. The ISR only notifies the task. The sleep adapter can
 * pause latch service. The task bounds latch I/O separately from power sampling and motion delivery
 * retries. Notifications can coalesce. Events are borrowed by the sink.
 * The app interprets motion and power. Initialization reapplies hardware settings after reset.
 */
#include "board_internal.h"
#include "drivers/drivers.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "platform/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>

static TaskHandle_t s_task; /**< Startup publishes the handle for the ISR and app. */
static board_cfg_t s_cfg; /**< Startup writes once. The board task reads the copy. */

#define IMU_SERVICE_MIN_MS 250u /**< Minimum quiet time after any latch I2C service attempt. */
#define IMU_SERVICE_MAX_MS 5000u /**< Maximum retry and GPIO discovery interval, with no terminal failure state. */
#define IMU_DELIVERY_RETRY_MS 50u /**< Retry captured motion delivery without accessing I2C. */
#define IMU_SAMPLE_PERIOD_MS 40u /**< LIS3DSH configured output rate is 25 Hz. */
#define IMU_NOTIFY_IRQ (1u << 0) /**< An ISR notification requests service even if INT1 is already low. */
#define IMU_NOTIFY_RESUME (1u << 1) /**< Wake the worker after a sleep pause without inventing an IRQ. */

/** @brief Board-task-owned backoff retained across notifications and sleep pauses. */
typedef struct
{
    uint64_t next_service_at_ms; /**< Earliest next I2C service, measured from the previous completion. */
    uint32_t interval_ms; /**< Doubles on failure or persistent high; resets only on successful clear and low. */
} board_imu_latch_t;

enum
{
    IMU_IDLE, /**< Latch service can be claimed by the worker or sleep entry. */
    IMU_SERVICING, /**< The board task owns latch clearing and event delivery. */
    IMU_PAUSED /**< Sleep entry owns the pause until abort or light-sleep return. */
};
/* The worker owns the motion sequence. Sleep may copy it only after acquiring the pause. */
static atomic_uint s_imu_state; /**< Atomic ownership phase shared by board latch service and app sleep entry. */
static atomic_bool s_imu_service_pending; /**< Retain unserviced IRQs/failures, including while sleep owns the pause. */
static uint32_t s_motion_seq; /**< Board-task counter identifying consumed IMU latches. */
static atomic_uint s_imu_delta_peak_mmps2; /**< Peak sample delta since the app built its previous RAW record. */

uint32_t board_imu_delta_take(void) { return atomic_exchange(&s_imu_delta_peak_mmps2, 0u); }

/** @brief Sample axes on the board task and atomically retain the largest delta until RAW capture. */
static void board_task_sample_imu(void)
{
    uint32_t delta = lis3dsh_sample_delta();
    unsigned peak = atomic_load(&s_imu_delta_peak_mmps2);
    while (delta > peak && !atomic_compare_exchange_weak(&s_imu_delta_peak_mmps2, &peak, delta))
    {
    }
}

void IRAM_ATTR board_task_notify_imu_from_isr(void)
{
    BaseType_t woken = pdFALSE;
    if (s_task != NULL)
    {
        (void)xTaskNotifyFromISR(s_task, IMU_NOTIFY_IRQ, eSetBits, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

bool board_task_imu_is_pending(void)
{
    /* Check the notification before its published copy: the worker publishes before clearing IRQ bits. */
    uint32_t notifications = s_task != NULL ? ulTaskNotifyValueClear(s_task, 0) : 0u;
    return (notifications & IMU_NOTIFY_IRQ) != 0u || atomic_load(&s_imu_service_pending) ||
           lis3dsh_interrupt_level() == 1;
}

bool board_task_pause_imu(uint32_t *motion_seq)
{
    unsigned expected = IMU_IDLE;
    if (!atomic_compare_exchange_strong(&s_imu_state, &expected, IMU_PAUSED))
    {
        return false;
    }
    *motion_seq = s_motion_seq;
    return true;
}

void board_task_resume_imu(void)
{
    atomic_store(&s_imu_state, IMU_IDLE);
    /* Recheck a latched IRQ or retry after abort/wake, even when the edge ISR was disabled. */
    if (board_imu_ok() && s_task != NULL)
    {
        (void)xTaskNotify(s_task, IMU_NOTIFY_RESUME, eSetBits);
    }
}

/**
 * @brief Clear the IMU latch and fill a motion event on success.
 * @param now_at_ms Monotonic service start time.
 * @param[out] event Board-task-owned event retained until the sink accepts it.
 * @return SDK result of clearing the latch.
 * @note Context: Board task. Each I2C read may wait up to 100 ms for the bus and 50 ms for the transfer.
 */
static esp_err_t board_task_handle_imu_irq(uint64_t now_at_ms, ivts_event_t *event)
{
    uint8_t outs = 0;
    esp_err_t error = lis3dsh_clear_interrupt(&outs);
    if (error != ESP_OK)
    {
        return error;
    }
    *event = (ivts_event_t){.type = IVTS_EV_MOTION_IRQ, .ts_ms = now_at_ms};
    event->u.motion_irq.seq = ++s_motion_seq;
    event->u.motion_irq.pin_level = (uint8_t)lis3dsh_interrupt_level();
    IVTS_LOGD(BOARD_TAG, "imu irq outs1=0x%02x pin=%u", outs, event->u.motion_irq.pin_level);
    return ESP_OK;
}

/**
 * @brief Service pending motion with bounded backoff and no terminal state.
 * @return True when a motion event was captured for independent delivery retries.
 * @note Context: Board task with IMU_SERVICING ownership. Notifications and GPIO lows never shorten
 *       the deadline. A failed clear remains pending even if the pin drops before the next attempt.
 */
static bool board_task_service_imu(board_imu_latch_t *latch, uint64_t now_at_ms, ivts_event_t *motion)
{
    if (lis3dsh_interrupt_level() == 1)
    {
        atomic_store(&s_imu_service_pending, true);
    }
    if (!atomic_load(&s_imu_service_pending) || now_at_ms < latch->next_service_at_ms)
    {
        return false;
    }

    esp_err_t error = board_task_handle_imu_irq(now_at_ms, motion);
    bool is_high = lis3dsh_interrupt_level() == 1;
    bool is_recovered = error == ESP_OK && !is_high;
    if (is_recovered)
    {
        if (latch->interval_ms == IMU_SERVICE_MAX_MS)
        {
            IVTS_LOGI(BOARD_TAG, "imu irq result=recovered interval=%ums", IMU_SERVICE_MIN_MS);
        }
        latch->interval_ms = IMU_SERVICE_MIN_MS;
    }
    else
    {
        if (error != ESP_OK && latch->interval_ms == IMU_SERVICE_MIN_MS)
        {
            IVTS_LOGW(BOARD_TAG, "imu irq clear result=fail err=%s", esp_err_to_name(error));
        }
        if (latch->interval_ms < IMU_SERVICE_MAX_MS)
        {
            latch->interval_ms *= 2u;
            if (latch->interval_ms >= IMU_SERVICE_MAX_MS)
            {
                latch->interval_ms = IMU_SERVICE_MAX_MS;
                IVTS_LOGW(BOARD_TAG, "imu irq result=backoff_cap interval=%ums pin=%u err=%s", IMU_SERVICE_MAX_MS,
                          (unsigned)is_high, esp_err_to_name(error));
            }
        }
    }
    latch->next_service_at_ms = board_uptime_ms() + latch->interval_ms;
    atomic_store(&s_imu_service_pending, !is_recovered);
    return error == ESP_OK;
}

/** @brief Read only the ADC on the power cadence and lend the sample event to the sink. */
static void board_task_sample_power(uint64_t now_at_ms)
{
    uint16_t vehicle_mv = 0;
    uint16_t device_mv = 0;
    if (board_power_read(&vehicle_mv, &device_mv) != IVTS_OK)
    {
        IVTS_LOGW(BOARD_TAG, "adc sample result=fail");
        return;
    }

    ivts_event_t event = {.type = IVTS_EV_POWER_SAMPLE, .ts_ms = now_at_ms};
    event.u.power.vehicle_mv = vehicle_mv;
    event.u.power.device_mv = device_mv;
    IVTS_LOGD(BOARD_TAG, "adc sample vehicle=%umV device=%umV", vehicle_mv, device_mv);
    (void)ivts_sink_emit(&s_cfg.sink, &event); /* Best effort. The next power sample supersedes a drop. */
}

/**
 * @brief Own the sampling and retry deadlines on the board task.
 * @note Notification waits end at the earlier deadline, subject to tick granularity. A missed sample
 *       period is skipped when sensor I/O or scheduling delays overrun the next deadline.
 */
static void board_task_run(void *arg)
{
    (void)arg;
    const uint32_t sample_period_ms = s_cfg.power_sample_ms;
    uint64_t next_sample_at_ms = board_uptime_ms() + sample_period_ms;
    uint64_t next_imu_sample_at_ms = board_uptime_ms() + IMU_SAMPLE_PERIOD_MS;
    uint64_t next_gpio_check_at_ms = board_uptime_ms() + IMU_SERVICE_MAX_MS;
    uint64_t next_button_at_ms = board_uptime_ms() + BOARD_BUTTON_POLL_MS;
    board_imu_latch_t latch = {.interval_ms = IMU_SERVICE_MIN_MS};
    uint64_t delivery_retry_at_ms = 0;
    bool is_motion_pending = false;
    ivts_event_t motion;
    for (;;)
    {
        uint64_t now_at_ms = board_uptime_ms();
        uint64_t wake_at_ms = next_sample_at_ms;
        if (board_imu_ok() && atomic_load(&s_imu_state) != IMU_PAUSED && next_imu_sample_at_ms < wake_at_ms)
        {
            wake_at_ms = next_imu_sample_at_ms;
        }
        if (s_cfg.setup_button_enabled && next_button_at_ms < wake_at_ms)
        {
            wake_at_ms = next_button_at_ms;
        }
        if (board_imu_ok() && atomic_load(&s_imu_state) != IMU_PAUSED)
        {
            if (!is_motion_pending && next_gpio_check_at_ms < wake_at_ms)
            {
                wake_at_ms = next_gpio_check_at_ms;
            }
            if (is_motion_pending && delivery_retry_at_ms < wake_at_ms)
            {
                wake_at_ms = delivery_retry_at_ms;
            }
            else if (!is_motion_pending && atomic_load(&s_imu_service_pending) && latch.next_service_at_ms < wake_at_ms)
            {
                wake_at_ms = latch.next_service_at_ms;
            }
        }
        uint32_t wait_ms = now_at_ms < wake_at_ms ? (uint32_t)(wake_at_ms - now_at_ms) : 0u;
        TickType_t wait_ticks = pdMS_TO_TICKS(wait_ms);
        uint32_t notifications = 0;
        /* Keep IRQ bits visible to the sleep guard until their pending work is published. */
        (void)xTaskNotifyWait(0, IMU_NOTIFY_RESUME, &notifications, wait_ms > 0u && wait_ticks == 0u ? 1u : wait_ticks);
        if ((notifications & IMU_NOTIFY_IRQ) != 0u)
        {
            atomic_store(&s_imu_service_pending, true);
            (void)ulTaskNotifyValueClear(s_task, IMU_NOTIFY_IRQ);
        }
        now_at_ms = board_uptime_ms();

        if (s_cfg.setup_button_enabled && now_at_ms >= next_button_at_ms)
        {
            board_setup_button_poll(now_at_ms);
            next_button_at_ms = now_at_ms + BOARD_BUTTON_POLL_MS;
        }

        bool is_delivery_due = is_motion_pending && now_at_ms >= delivery_retry_at_ms;
        bool is_imu_sample_due = board_imu_ok() && now_at_ms >= next_imu_sample_at_ms;
        bool is_latch_check_due =
            !is_motion_pending &&
            (notifications > 0u || now_at_ms >= next_sample_at_ms || now_at_ms >= next_gpio_check_at_ms ||
             (atomic_load(&s_imu_service_pending) && now_at_ms >= latch.next_service_at_ms));
        unsigned expected = IMU_IDLE;
        if (board_imu_ok() && (is_imu_sample_due || is_delivery_due || is_latch_check_due) &&
            atomic_compare_exchange_strong(&s_imu_state, &expected, IMU_SERVICING))
        {
            bool is_motion_captured = false;
            if (is_imu_sample_due)
            {
                board_task_sample_imu();
                next_imu_sample_at_ms += IMU_SAMPLE_PERIOD_MS;
                now_at_ms = board_uptime_ms();
                if (next_imu_sample_at_ms <= now_at_ms)
                {
                    next_imu_sample_at_ms = now_at_ms + IMU_SAMPLE_PERIOD_MS;
                }
            }
            if (!is_motion_pending && is_latch_check_due)
            {
                is_motion_pending = board_task_service_imu(&latch, now_at_ms, &motion);
                is_motion_captured = is_motion_pending;
                next_gpio_check_at_ms = board_uptime_ms() + IMU_SERVICE_MAX_MS;
                delivery_retry_at_ms = 0;
            }
            if (is_motion_pending && (is_delivery_due || is_motion_captured))
            {
                /* Keep one captured event across retries. A new INT1 stays latched until delivery. */
                is_motion_pending = ivts_sink_emit(&s_cfg.sink, &motion) != IVTS_OK;
                delivery_retry_at_ms = board_uptime_ms() + IMU_DELIVERY_RETRY_MS;
            }
            atomic_store(&s_imu_state, IMU_IDLE);
            now_at_ms = board_uptime_ms();
        }
        if (now_at_ms >= next_sample_at_ms)
        {
            board_task_sample_power(now_at_ms);
            next_sample_at_ms += sample_period_ms;
            now_at_ms = board_uptime_ms();
            if (next_sample_at_ms <= now_at_ms)
            {
                next_sample_at_ms = now_at_ms + sample_period_ms;
            }
        }
    }
}

void board_task_configure(const board_cfg_t *cfg) { s_cfg = *cfg; }

esp_err_t board_task_start(void)
{
    BaseType_t ok = xTaskCreate(board_task_run, "board", s_cfg.task_stack, NULL, s_cfg.task_prio, &s_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, BOARD_TAG, "task");
    return ESP_OK;
}
