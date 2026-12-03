#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef int gpio_num_t;
enum
{
    GPIO_MODE_INPUT,
    GPIO_PULLUP_DISABLE,
    GPIO_PULLUP_ENABLE,
    GPIO_PULLDOWN_DISABLE,
    GPIO_INTR_DISABLE,
    GPIO_INTR_HIGH_LEVEL,
    GPIO_INTR_POSEDGE
};
typedef struct
{
    uint64_t pin_bit_mask;
    int mode, pull_up_en, pull_down_en, intr_type;
} gpio_config_t;
esp_err_t gpio_config(const gpio_config_t *config);
int gpio_get_level(gpio_num_t pin);
esp_err_t gpio_intr_disable(gpio_num_t pin);
esp_err_t gpio_wakeup_enable(gpio_num_t pin, int mode);
esp_err_t gpio_wakeup_disable(gpio_num_t pin);
esp_err_t gpio_set_intr_type(gpio_num_t pin, int mode);
esp_err_t gpio_intr_enable(gpio_num_t pin);
