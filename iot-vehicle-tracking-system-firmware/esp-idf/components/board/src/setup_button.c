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
#define BUTTON_HOLD_MS 3000u
static bool s_enabled; /* Published before starting the board task. */
static bool s_raw_pressed; /* Debounce state is owned only by the board task. */
static bool s_stable_pressed;
static uint64_t s_changed_at;
static uint64_t s_pressed_at;
static bool s_hold_valid;
static bool s_fired;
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
    s_stable_pressed = false;
    s_changed_at = board_uptime_ms();
    /* A wake reason alone never qualifies setup: observe a full hold after GPIO becomes readable. */
    s_pressed_at = s_changed_at;
    s_hold_valid = s_raw_pressed;
    s_fired = false;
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
        s_hold_valid = pressed;
        if (pressed)
        {
            s_pressed_at = now_ms;
        }
    }
    if (pressed != s_stable_pressed && now_ms - s_changed_at >= BUTTON_DEBOUNCE_MS)
    {
        s_stable_pressed = pressed;
        if (!pressed)
        {
            s_fired = false;
        }
    }
    if (pressed && s_stable_pressed && s_hold_valid && !s_fired && now_ms - s_pressed_at >= BUTTON_HOLD_MS)
    {
        atomic_store(&s_pending, true);
        s_fired = true;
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
