/**
 * @file stubs/freertos/FreeRTOS.h
 * @brief Define minimal scheduler types and deterministic tick macros for host fixtures.
 *
 * Fixtures execute on one host thread, with milliseconds mapped directly to mock ticks.
 * The zero-valued infinite-wait sentinel is interpreted by each fixture; target scheduling is not modeled.
 */
#pragma once

typedef int BaseType_t;
typedef unsigned TickType_t;

#define pdFALSE 0 /**< Fixture false result. */
#define pdTRUE 1 /**< Fixture true result. */
#define portMAX_DELAY 0u /**< Zero-valued host sentinel interpreted by each fixture; not the target tick maximum. */
#define pdPASS 1 /**< Fixture task-creation success result. */
#define pdMS_TO_TICKS(ms) (ms) /**< Identity conversion: host fixtures use one mock tick per millisecond. */
#define portYIELD_FROM_ISR(woken) ((void)(woken)) /**< Consume the wake flag without running a scheduler. */
