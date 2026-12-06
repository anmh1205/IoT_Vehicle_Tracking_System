#include "ivts_core/fsm/cutoff.h"
#include <stddef.h>

bool ivts_cutoff_on_sample(ivts_cutoff_t *state, ivts_ignition_t ignition, uint16_t vehicle_mv,
                           uint64_t now_ms, uint16_t threshold_mv, uint16_t hysteresis_mv, uint32_t debounce_ms)
{
    if (state == NULL)
    {
        return false;
    }
    if (ignition == IVTS_IGN_ON)
    {
        state->requested = false;
        state->low_voltage_tracking = false;
    }
    else if (ignition == IVTS_IGN_OFF)
    {
        if (vehicle_mv < threshold_mv)
        {
            if (!state->requested)
            {
                if (!state->low_voltage_tracking)
                {
                    state->low_voltage_since_ms = now_ms;
                    state->low_voltage_tracking = true;
                }
                if (now_ms - state->low_voltage_since_ms >= debounce_ms)
                {
                    state->requested = true;
                }
            }
        }
        else
        {
            state->low_voltage_tracking = false;
            if ((uint32_t)vehicle_mv >= (uint32_t)threshold_mv + hysteresis_mv)
            {
                state->requested = false;
            }
        }
    }
    else
    {
        state->low_voltage_tracking = false;
    }
    return state->requested;
}

bool ivts_cutoff_remains_active(bool latched, bool sample_valid, uint16_t vehicle_mv,
                                uint16_t ignition_threshold_mv)
{
    return latched && (!sample_valid || vehicle_mv <= ignition_threshold_mv);
}
