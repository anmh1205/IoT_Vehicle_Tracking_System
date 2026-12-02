/** @file esp_random.h
 * @brief Deterministic entropy hook supplied by the local controller fixture.
 */
#pragma once
#include <stddef.h>
void esp_fill_random(void *buffer, size_t length);
