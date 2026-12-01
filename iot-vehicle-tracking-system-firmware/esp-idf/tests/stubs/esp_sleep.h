/**
 * @file stubs/esp_sleep.h
 * @brief Declare sleep and wake-source hooks replaced by the board host fixture.
 *
 * The single-threaded fixture records arming and entry calls instead of suspending hardware.
 * Scenario state owns the results; declarations preserve SDK argument units and signatures.
 */
#pragma once
#include <stdint.h>
#include "esp_err.h"

enum
{
    ESP_SLEEP_WAKEUP_ALL
};
/**
 * @brief Record clearing a simulated wake source before sleep entry.
 * @param source Wake-source selector supplied by the sleep adapter.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t esp_sleep_disable_wakeup_source(int source);
/**
 * @brief Record the requested timer interval without programming hardware.
 * @param duration_us Requested timer duration in microseconds.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t duration_us);
/**
 * @brief Record a light-sleep entry and return the scenario result.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t esp_light_sleep_start(void);
/**
 * @brief Handle a deep-sleep request according to the active host scenario.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void esp_deep_sleep_start(void);
