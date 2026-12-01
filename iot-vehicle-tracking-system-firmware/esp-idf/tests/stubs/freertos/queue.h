/**
 * @file stubs/freertos/queue.h
 * @brief Declare by-value queue operations implemented by host scenarios.
 *
 * Each fixture owns queue storage and its wait behavior on the host thread. Successful sends copy
 * events; these declarations do not create workers or supply real FreeRTOS synchronization.
 */
#pragma once
#include "freertos/FreeRTOS.h"

typedef void *QueueHandle_t;

/**
 * @brief Copy one item into the fixture queue or return its injected failure.
 * @param queue Scenario-owned queue handle.
 * @param item Item buffer copied to or from the scenario queue.
 * @param ticks Mock tick timeout interpreted by the fixture; milliseconds in these host builds.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
int xQueueSend(QueueHandle_t queue, const void *item, unsigned ticks);
/**
 * @brief Create or capture the scenario-owned queue storage.
 * @param length Queue capacity in items.
 * @param item_size Copied item size in bytes.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
QueueHandle_t xQueueCreate(unsigned length, unsigned item_size);
/**
 * @brief Receive a copied item, invoking the scenario wait hook when required.
 * @param queue Scenario-owned queue handle.
 * @param item Item buffer copied to or from the scenario queue.
 * @param ticks Mock tick timeout interpreted by the fixture; milliseconds in these host builds.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
int xQueueReceive(QueueHandle_t queue, void *item, unsigned ticks);
/**
 * @brief Clear the scenario queue according to its mocked reset behavior.
 * @param queue Scenario-owned queue handle.
 * @return Scenario-defined result, including any configured failure.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
BaseType_t xQueueReset(QueueHandle_t queue);
