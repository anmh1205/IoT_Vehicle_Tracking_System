/**
 * @file stubs/modem_link_test.h
 * @brief Declare GPIO, PM and scheduler substitutes for modem recovery scenarios.
 *
 * The host thread owns fake GPIO levels, lock handles and task queues. These declarations and
 * guards replace target I/O while preserving call signatures and explicit error-return paths.
 */
#pragma once

#include <assert.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

/**
 * @brief Inspect a queued item without consuming it in the modem fixture.
 * @param queue Scenario-owned queue handle.
 * @param item Item buffer copied to or from the scenario queue.
 * @param ticks Mock tick timeout interpreted by the fixture; milliseconds in these host builds.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
int xQueuePeek(QueueHandle_t queue, void *item, unsigned ticks);
/**
 * @brief Create a fixture semaphore for the mocked modem RPC completion.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
SemaphoreHandle_t xSemaphoreCreateBinary(void);
/**
 * @brief Release the fixture completion semaphore.
 * @param semaphore Fixture-owned completion semaphore.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void vSemaphoreDelete(SemaphoreHandle_t semaphore);

#define ESP_RETURN_ON_FALSE(condition, error, tag, ...) \
    do                                                  \
    {                                                   \
        (void)(tag);                                    \
        if (!(condition))                               \
        {                                               \
            return (error);                             \
        }                                               \
    } while (0)
#define ESP_RETURN_ON_ERROR(expression, tag, ...) \
    do                                            \
    {                                             \
        (void)(tag);                              \
        esp_err_t result = (expression);          \
        if (result != ESP_OK)                     \
        {                                         \
            return result;                        \
        }                                         \
    } while (0)

#define GPIO_MODE_OUTPUT 1 /**< Output-only GPIO mode recognized by modem transport assertions. */
typedef struct
{
    uint64_t pin_bit_mask; /**< Requested GPIO outputs as a 64-bit pin mask. */
    int mode; /**< Fixture GPIO mode; transport requests output. */
} gpio_config_t;
/**
 * @brief Record or validate modem output GPIO setup in the active scenario.
 * @param config Borrowed GPIO configuration checked by the scenario.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t gpio_config(const gpio_config_t *config);
/**
 * @brief Record the requested modem control-pin output level.
 * @param pin Requested GPIO number.
 * @param level Requested output level.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t gpio_set_level(int pin, int level);

#define ESP_PM_NO_LIGHT_SLEEP 1 /**< PM lock kind recognized by the modem fixture. */
typedef bool *esp_pm_lock_handle_t;
/**
 * @brief Create the fixture-owned power-management lock handle.
 * @param type Requested power-lock type.
 * @param arg Borrowed task argument retained by the fixture when needed.
 * @param name Borrowed namespace, task or lock name, as required by this hook.
 * @param lock Fixture-owned PM lock handle or caller-owned handle output.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t esp_pm_lock_create(int type, int arg, const char *name, esp_pm_lock_handle_t *lock);
/**
 * @brief Record acquisition of the fixture power-management lock.
 * @param lock Fixture-owned PM lock handle or caller-owned handle output.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t lock);
/**
 * @brief Record release of the fixture power-management lock.
 * @param lock Fixture-owned PM lock handle or caller-owned handle output.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t lock);
