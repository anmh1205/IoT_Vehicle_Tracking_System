/**
 * @file stubs/esp_heap_caps.h
 * @brief Return deterministic heap statistics for app status tests.
 *
 * Inline substitutes ignore capability selection and return fixed byte counts on the calling host
 * thread. They own no mutable state and do not inspect or allocate real target memory.
 */
#pragma once
#include <stddef.h>

#define MALLOC_CAP_8BIT (1u << 2) /**< Capability bit accepted but ignored by fixed heap-statistic stubs. */

/**
 * @brief Return the fixed 128 KiB free-heap sample.
 * @param caps Ignored heap capability mask.
 * @return 131072 bytes.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
static inline size_t heap_caps_get_free_size(unsigned caps)
{
    (void)caps;
    return 128u * 1024u;
}
/**
 * @brief Return the fixed 96 KiB minimum-free-heap sample.
 * @param caps Ignored heap capability mask.
 * @return 98304 bytes.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
static inline size_t heap_caps_get_minimum_free_size(unsigned caps)
{
    (void)caps;
    return 96u * 1024u;
}
/**
 * @brief Return the fixed 64 KiB largest-block sample.
 * @param caps Ignored heap capability mask.
 * @return 65536 bytes.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
static inline size_t heap_caps_get_largest_free_block(unsigned caps)
{
    (void)caps;
    return 64u * 1024u;
}
