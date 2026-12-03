/** @file src/setup_button.c
 * @brief Debounced BOOT input and an independent RTC wake source for local setup.
 */
#include "board_internal.h"
#include "board/board_hw.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_sleep.h"
#include <stdatomic.h>

#define BUTTON_DEBOUNCE_MS 30u
static bool s_enabled; /* Published before starting the board task. */
static bool s_raw_pressed; /* Debounce state is owned only by the board task. */
static bool s_stable_pressed;
static uint64_t s_changed_at;
static atomic_bool s_pending; /* Board publishes; the app consumes. */

static esp_err_t configure_input(void)
{
    esp_err_t error = rtc_gpio_deinit((gpio_num_t)BOARD_PIN_SETUP_BUTTON);
    if (error != ESP_OK)
    {
        return error;
    }
    const gpio_config_t input = {
        .pin_bit_mask = 1ULL << BOARD_PIN_SETUP_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&input);
}

esp_err_t board_setup_button_init(bool enabled)
{
    s_enabled = false;
    atomic_store(&s_pending, false);
    if (!enabled)
    {
        return ESP_OK;
    }
    esp_err_t error = configure_input();
    if (error != ESP_OK)
    {
        return error;
    }
    s_enabled = true;
    s_raw_pressed = gpio_get_level((gpio_num_t)BOARD_PIN_SETUP_BUTTON) == 0;
    s_stable_pressed = board_wake_cause() == BOARD_WAKE_SETUP && s_raw_pressed;
    s_changed_at = board_uptime_ms();
    if (board_wake_cause() == BOARD_WAKE_SETUP)
    {
        board_setup_button_note_wake();
    }
    return ESP_OK;
}

void board_setup_button_poll(uint64_t now_ms)
{
    if (!s_enabled)
    {
        return;
    }
    bool pressed = gpio_get_level((gpio_num_t)BOARD_PIN_SETUP_BUTTON) == 0;
    if (pressed != s_raw_pressed)
    {
        s_raw_pressed = pressed;
        s_changed_at = now_ms;
    }
    if (pressed != s_stable_pressed && now_ms - s_changed_at >= BUTTON_DEBOUNCE_MS)
    {
        s_stable_pressed = pressed;
        if (pressed)
        {
            atomic_store(&s_pending, true);
        }
    }
}

bool board_setup_button_take_request(void) { return atomic_exchange(&s_pending, false); }

bool board_setup_button_pending(void)
{
    return s_enabled && (atomic_load(&s_pending) || gpio_get_level((gpio_num_t)BOARD_PIN_SETUP_BUTTON) == 0);
}

esp_err_t board_setup_button_arm_wake(void)
{
    if (!s_enabled)
    {
        return ESP_OK;
    }
    esp_err_t error = rtc_gpio_pullup_en((gpio_num_t)BOARD_PIN_SETUP_BUTTON);
    if (error == ESP_OK)
    {
        error = rtc_gpio_pulldown_dis((gpio_num_t)BOARD_PIN_SETUP_BUTTON);
    }
    return error == ESP_OK ? esp_sleep_enable_ext0_wakeup((gpio_num_t)BOARD_PIN_SETUP_BUTTON, 0) : error;
}

void board_setup_button_restore(void)
{
    if (s_enabled)
    {
        (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT0);
        (void)configure_input();
    }
}

void board_setup_button_note_wake(void)
{
    /* Preserve a short wake press even if it has already been released before tasks resume. */
    if (s_enabled)
    {
        atomic_store(&s_pending, true);
    }
}
