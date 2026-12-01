/**
 * @file stubs/nvs_flash.h
 * @brief Declare flash initialization as a fixture-supplied startup hook.
 *
 * Host scenarios implement initialization without opening device flash. Calls execute on the
 * fixture thread and return scenario-owned results; this header allocates no state.
 */
#pragma once
#include "esp_err.h"

/**
 * @brief Return the fixture result for NVS startup.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_err_t nvs_flash_init(void);
