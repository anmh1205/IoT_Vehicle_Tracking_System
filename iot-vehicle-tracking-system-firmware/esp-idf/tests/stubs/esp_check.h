/**
 * @file stubs/esp_check.h
 * @brief Provide the return-on-false guard and error-name hook used by host fixtures.
 *
 * Fixture code evaluates guards synchronously on its host thread. The macro preserves the error
 * return path while omitting SDK logging; error-name storage belongs to the fixture implementation.
 */
#pragma once
#include "esp_err.h"

#define ESP_RETURN_ON_FALSE(condition, error, ...) \
    do                                             \
    {                                              \
        if (!(condition))                          \
        {                                          \
            return (error);                        \
        }                                          \
    } while (0)

/**
 * @brief Return fixture-owned text for an emulated ESP error.
 * @param error Emulated ESP error code.
 * @return Borrowed fixture-owned error string.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
const char *esp_err_to_name(esp_err_t error);
