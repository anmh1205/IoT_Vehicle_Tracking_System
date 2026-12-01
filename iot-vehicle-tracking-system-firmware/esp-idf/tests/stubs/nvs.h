/**
 * @file stubs/nvs.h
 * @brief Declare the NVS subset implemented by the in-memory record fixture.
 *
 * The host thread owns fake handles and committed values and calls the real record adapter
 * synchronously. Injected errors are scenario-controlled; no flash or existing user data is accessed.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef unsigned nvs_handle_t;
typedef enum
{
    NVS_READONLY,
    NVS_READWRITE
} nvs_open_mode_t;
enum
{
    ESP_ERR_NVS_NOT_FOUND = 100
};

/**
 * @brief Open the scenario-owned in-memory namespace using a fake handle.
 * @param name Borrowed namespace, task or lock name, as required by this hook.
 * @param mode Requested namespace access mode.
 * @param handle Fake handle or caller-owned output used by the scenario.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle);
/**
 * @brief Release a fake namespace handle without accessing flash.
 * @param handle Fake handle or caller-owned output used by the scenario.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void nvs_close(nvs_handle_t handle);
/**
 * @brief Complete or fail the scenario-defined NVS commit.
 * @param handle Fake handle or caller-owned output used by the scenario.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t nvs_commit(nvs_handle_t handle);
/**
 * @brief Read a stored fixture blob or report the scenario error.
 * @param handle Fake handle or caller-owned output used by the scenario.
 * @param key Borrowed NVS key string.
 * @param out Caller-owned output storage.
 * @param len Requested byte count or caller-owned in/out byte length.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *len);
/**
 * @brief Copy a fixture blob into the emulated NVS store.
 * @param handle Fake handle or caller-owned output used by the scenario.
 * @param key Borrowed NVS key string.
 * @param data Borrowed input bytes, copied when the scenario accepts the write.
 * @param len Requested byte count or caller-owned in/out byte length.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *data, size_t len);
/**
 * @brief Read the fixture boot-counter value or report the scenario error.
 * @param handle Fake handle or caller-owned output used by the scenario.
 * @param key Borrowed NVS key string.
 * @param out Caller-owned output storage.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t nvs_get_u32(nvs_handle_t handle, const char *key, uint32_t *out);
/**
 * @brief Set the fixture boot-counter value or report the scenario error.
 * @param handle Fake handle or caller-owned output used by the scenario.
 * @param key Borrowed NVS key string.
 * @param value Unsigned value to store.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t nvs_set_u32(nvs_handle_t handle, const char *key, uint32_t value);
