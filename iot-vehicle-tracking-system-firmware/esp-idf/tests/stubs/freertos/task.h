/**
 * @file stubs/freertos/task.h
 * @brief Declare task creation, wait and notification hooks for deterministic host scenarios.
 *
 * Fixtures capture task entry points and run them on the host thread. Mock waits advance scenario
 * time and may inject events; no FreeRTOS scheduler or independent target stack is created.
 */
#pragma once
#include <stdint.h>
#include "freertos/FreeRTOS.h"

typedef void *TaskHandle_t;

/**
 * @brief Capture a task entry point and creation parameters in the active fixture.
 * @param task Entry callback retained for host-thread execution.
 * @param name Borrowed task name checked by the scenario.
 * @param stack Requested target stack size in bytes.
 * @param arg Borrowed entry argument.
 * @param prio Requested target priority.
 * @param handle Fixture-defined task-handle destination, commonly NULL.
 * @return Fixture success or injected task-allocation failure.
 * @note Context: Host fixture thread; no independent task or target stack is created.
 */
int xTaskCreate(void (*task)(void *), const char *name, unsigned stack, void *arg, unsigned prio, void *handle);
/**
 * @brief Advance mock time or drive the scenario delay hook.
 * @param ticks Mock tick timeout interpreted by the fixture; milliseconds in these host builds.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void vTaskDelay(unsigned ticks);
/**
 * @brief Handle suspension through the scenario hook without a target scheduler.
 * @param task Captured task handle or entry callback.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void vTaskSuspend(TaskHandle_t task);
/**
 * @brief Consume a fixture task notification and drive the simulated wait.
 * @param clear_count Whether the notification count is cleared after consumption.
 * @param ticks Mock tick timeout interpreted by the fixture; milliseconds in these host builds.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
uint32_t ulTaskNotifyTake(BaseType_t clear_count, TickType_t ticks);
/**
 * @brief Notify the fixture task without invoking a target scheduler.
 * @param task Captured task handle or entry callback.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
BaseType_t xTaskNotifyGive(TaskHandle_t task);
/**
 * @brief Record a simulated ISR notification and its requested wake indication.
 * @param task Captured task handle or entry callback.
 * @param woken Caller-owned output for the simulated higher-priority-task wake flag.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *woken);

/** @brief Notification action used by board IRQ/resume bits in host fixtures. */
typedef enum
{
    eSetBits
} eNotifyAction;
/** @brief Set fixture notification bits without creating a host task. */
BaseType_t xTaskNotify(TaskHandle_t task, uint32_t value, eNotifyAction action);
/** @brief Set fixture ISR bits and record the requested wake indication. */
BaseType_t xTaskNotifyFromISR(TaskHandle_t task, uint32_t value, eNotifyAction action, BaseType_t *woken);
/** @brief Advance fixture time, copy notification bits, and clear the requested exit bits. */
BaseType_t xTaskNotifyWait(uint32_t entry_bits, uint32_t exit_bits, uint32_t *value, TickType_t ticks);
/** @brief Read fixture notification bits and clear only the specified mask. A zero mask only reads. */
uint32_t ulTaskNotifyValueClear(TaskHandle_t task, uint32_t bits);
