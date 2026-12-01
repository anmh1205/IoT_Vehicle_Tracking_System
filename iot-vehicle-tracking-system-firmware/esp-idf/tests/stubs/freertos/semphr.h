/**
 * @file freertos/semphr.h
 * @brief Deterministic FreeRTOS mutex substitute for single-threaded host fixtures.
 *
 * The fixture uses distinct objects for platform mutex allocations. It asserts
 * each lock and release pair without emulating target scheduling.
 */
#pragma once
#include <assert.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"

typedef bool *SemaphoreHandle_t;

/**
 * @brief Allocate a distinct initially unlocked boolean slot for a fixture mutex.
 * @return A distinct pointer to an unlocked boolean; asserts if its fixed pool is exhausted.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    static bool held[32]; /**< Per-translation-unit fixture mutex pool, initially unlocked. */
    static unsigned used; /**< Next unused slot; fixture lifetime allocations are not reclaimed. */
    assert(used < sizeof held / sizeof held[0]);
    return &held[used++];
}

/**
 * @brief Assert an unlocked fixture mutex and mark it held.
 * @param mutex Fixture-owned boolean mutex slot.
 * @param ticks Mock tick timeout interpreted by the fixture; milliseconds in these host builds.
 * @return pdTRUE after acquiring the slot; asserts if it is already held.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
static inline int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned ticks)
{
    (void)ticks;
    assert(!*mutex);
    *mutex = true;
    return pdTRUE;
}

/**
 * @brief Assert a held fixture mutex and release it.
 * @param mutex Fixture-owned boolean mutex slot.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
static inline void xSemaphoreGive(SemaphoreHandle_t mutex)
{
    assert(*mutex);
    *mutex = false;
}
