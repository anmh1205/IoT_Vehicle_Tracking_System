/**
 * @file stubs/esp_err_name.h
 * @brief Declare the fixture-supplied ESP error-name lookup.
 *
 * Host scenarios provide the returned string and retain its storage. Calls run synchronously on
 * the fixture thread; this header neither allocates state nor invokes the SDK.
 */
#pragma once
#include "esp_err.h"

/**
 * @brief Return fixture-owned text for an emulated ESP error.
 * @param error Emulated ESP error code.
 * @return Borrowed fixture-owned error string.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
const char *esp_err_to_name(esp_err_t error);
