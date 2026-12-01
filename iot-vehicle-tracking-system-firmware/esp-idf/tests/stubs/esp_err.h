/**
 * @file stubs/esp_err.h
 * @brief Declare the minimal ESP error vocabulary used by the host fixtures.
 *
 * These integer constants support fixture comparisons and SDK-to-IVTS translation. They are not a
 * binary SDK ABI and own no mutable state; scenario implementations choose their injected errors.
 */
#pragma once

typedef int esp_err_t;
enum
{
    ESP_OK,
    ESP_FAIL,
    ESP_ERR_INVALID_ARG,
    ESP_ERR_INVALID_STATE,
    ESP_ERR_TIMEOUT,
    ESP_ERR_NOT_FOUND,
    ESP_ERR_NO_MEM,
    ESP_ERR_INVALID_SIZE,
};

/**
 * @brief Return fixture-owned text for an emulated ESP error.
 * @param error Emulated ESP error code.
 * @return Borrowed fixture-owned error string.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
const char *esp_err_to_name(esp_err_t error);
