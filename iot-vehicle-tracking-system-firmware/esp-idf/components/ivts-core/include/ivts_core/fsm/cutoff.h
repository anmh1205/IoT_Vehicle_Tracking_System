#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "ivts_core/model/telemetry.h"

/** @brief App-owned low-voltage cutoff request with entry hysteresis. */
typedef struct
{
    bool requested;
    bool low_voltage_tracking;
    uint64_t low_voltage_since_ms;
} ivts_cutoff_t;

/** @brief Update cutoff request from a monotonic voltage sample and current ignition state. */
bool ivts_cutoff_on_sample(ivts_cutoff_t *state, ivts_ignition_t ignition, uint16_t vehicle_mv, uint64_t now_ms,
                           uint16_t threshold_mv, uint16_t hysteresis_mv, uint32_t debounce_ms);

/** @brief Keep a retained cutoff latch until a valid sample is strictly above ignition ON. */
bool ivts_cutoff_remains_active(bool latched, bool sample_valid, uint16_t vehicle_mv,
                                uint16_t ignition_threshold_mv);
