/**
 * @file stubs/esp_timer.h
 * @brief Declare the microsecond clock hook supplied by deterministic host scenarios.
 *
 * Each fixture owns its clock and advances it during mock waits or explicit scenario steps.
 * This header creates no timer or thread; monotonic behavior is determined by the scenario.
 */
#pragma once
#include <stdint.h>

/**
 * @brief Read the fixture-controlled microsecond clock.
 * @return Scenario clock value in microseconds.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
int64_t esp_timer_get_time(void);
