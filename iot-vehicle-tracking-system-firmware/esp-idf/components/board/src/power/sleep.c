/**
 * @file src/power/sleep.c
 * @brief ESP-IDF frequency scaling and explicit sleep entry.
 *
 * App startup configures idle light sleep. The app sleep controller enters explicit sleep after stopping
 * radios.
 * The wake adapter owns GPIO configuration and cause mapping. Latch service is paused through entry.
 * Light sleep returns to the caller. Successful deep sleep resumes at boot.
 */
#include "board_internal.h"
#include "board/board_hw.h"
#include "power/power.h"
#include "platform/log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "sdkconfig.h"

ivts_err_t board_set_auto_light_sleep(bool enabled)
{
#if CONFIG_PM_ENABLE
    /*
     * When automatic light sleep is enabled, the modem holds
     * ESP_PM_NO_LIGHT_SLEEP while it needs UART.
     */
    esp_pm_config_t pm = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = 40,
        .light_sleep_enable = enabled,
    };
    return board_err(esp_pm_configure(&pm));
#else
    (void)enabled;
    return IVTS_OK;
#endif
}

/**
 * @brief Discard previous wake sources before arming the timer from a seconds interval.
 */
static void arm_timer_wake(uint32_t seconds)
{
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    (void)esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000u);
}

/** @brief Check armed INT1 and unserviced work while paused, without sensor I2C. */
static bool board_sleep_has_pending_imu(bool is_imu_armed) { return is_imu_armed && board_task_imu_is_pending(); }

/** @brief Arm supported IMU wake and deep-sleep until reset, or return for pending motion. */
static board_wake_t board_sleep_enter_deep(uint32_t seconds, bool arm_imu)
{
    if (board_setup_button_arm_wake() != ESP_OK)
    {
        return BOARD_WAKE_OTHER;
    }
    bool imu_wake_enabled = arm_imu && board_motion_deep_wake_capable();
    if (imu_wake_enabled)
    {
        board_power_arm_imu_deep_wake();
    }
    else if (arm_imu)
    {
        IVTS_LOGW(BOARD_TAG, "sleep deep imu_wake=no reason=NOT_RTC_GPIO gpio=%d", BOARD_PIN_IMU_INT1);
    }
    IVTS_LOGI(BOARD_TAG, "sleep deep duration=%lus imu_wake=%s", (unsigned long)seconds,
              IVTS_LOG_YES(imu_wake_enabled));
    if (board_sleep_has_pending_imu(imu_wake_enabled))
    {
        return BOARD_WAKE_IMU;
    }
    if (board_setup_button_pending())
    {
        return BOARD_WAKE_SETUP;
    }
    esp_deep_sleep_start();
    return BOARD_WAKE_OTHER;
}

/** @brief Arm level wake while latch service is paused and restore edge IRQ on every return. */
static board_wake_t board_sleep_enter_light(bool arm_imu)
{
    esp_err_t error = arm_imu ? board_power_arm_imu_level_wake() : ESP_OK;
    if (error == ESP_OK)
    {
        error = board_setup_button_arm_wake();
    }
    bool pending = board_sleep_has_pending_imu(arm_imu);
    bool setup_pending = board_setup_button_pending();
    if (error == ESP_OK && !pending && !setup_pending)
    {
        error = esp_light_sleep_start();
    }
    if (arm_imu)
    {
        board_power_restore_imu_edge_irq();
    }
    if (pending)
    {
        return BOARD_WAKE_IMU;
    }
    if (setup_pending)
    {
        return BOARD_WAKE_SETUP;
    }
    if (error != ESP_OK)
    {
        if (board_sleep_has_pending_imu(arm_imu))
        {
            return BOARD_WAKE_IMU;
        }
        IVTS_LOGW(BOARD_TAG, "sleep light result=rejected err=%s", esp_err_to_name(error));
        return BOARD_WAKE_OTHER;
    }
    return board_power_read_wake_cause();
}

board_wake_t board_sleep(const board_sleep_req_t *req)
{
    if (req == NULL)
    {
        return BOARD_WAKE_OTHER;
    }
    if (board_setup_button_pending())
    {
        board_setup_button_note_wake();
        return BOARD_WAKE_SETUP;
    }
    uint32_t motion_seq;
    if (!board_task_pause_imu(&motion_seq))
    {
        return BOARD_WAKE_OTHER;
    }

    bool arm_imu = req->arm_imu && board_imu_ok();
    board_wake_t wake = BOARD_WAKE_IMU;
    if (motion_seq == req->motion_seq && !board_sleep_has_pending_imu(arm_imu))
    {
        arm_timer_wake(req->seconds);
        wake = req->deep ? board_sleep_enter_deep(req->seconds, arm_imu) : board_sleep_enter_light(arm_imu);
    }
    if (wake == BOARD_WAKE_SETUP)
    {
        board_setup_button_note_wake();
    }
    board_setup_button_restore();
    board_task_resume_imu();
    return wake;
}
