/**
 * @file stubs/esp_random.h
 * @brief Declare the random-number hook supplied by host scenarios.
 *
 * Fixtures choose whether random access returns a value or asserts an unexpected call. The host
 * thread owns that behavior; this declaration provides no entropy source or shared state.
 */
#pragma once
#include <stdint.h>

/**
 * @brief Supply or reject a random-number request according to the active scenario.
 * @return Scenario-defined unsigned value, unless the scenario asserts this call is forbidden.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
uint32_t esp_random(void);
