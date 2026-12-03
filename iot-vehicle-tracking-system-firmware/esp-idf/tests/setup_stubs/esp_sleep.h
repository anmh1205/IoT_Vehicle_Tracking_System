#pragma once
#include <stdbool.h>
#include "driver/gpio.h"
#include "../stubs/esp_sleep.h"
#define BIT(value) (1u << (value))
enum
{
    ESP_SLEEP_WAKEUP_UNDEFINED = 1,
    ESP_SLEEP_WAKEUP_EXT0,
    ESP_SLEEP_WAKEUP_EXT1,
    ESP_SLEEP_WAKEUP_GPIO,
    ESP_SLEEP_WAKEUP_TIMER,
    ESP_EXT1_WAKEUP_ANY_HIGH
};
uint32_t esp_sleep_get_wakeup_causes(void);
esp_err_t esp_sleep_enable_ext0_wakeup(gpio_num_t pin, int level);
esp_err_t esp_sleep_enable_ext1_wakeup_io(uint64_t pins, int mode);
esp_err_t esp_sleep_enable_gpio_wakeup(void);
bool esp_sleep_is_valid_wakeup_gpio(gpio_num_t pin);
