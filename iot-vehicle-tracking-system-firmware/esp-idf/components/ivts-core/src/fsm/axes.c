/**
 * @file src/fsm/axes.c
 * @brief Ignition debounce, motion timeout and derived vehicle state logic.
 *
 * The app task invokes these routines for power and motion events, periodic
 * ticks and wake handling. The caller owns the axes and monotonic time. The
 * board handles sensing and the application FSM uses the derived states.
 */
#include "ivts_core/fsm/axes.h"

void ivts_axes_init(ivts_axes_t *a)
{
    a->ign = IVTS_IGN_UNKNOWN;
    a->candidate = IVTS_IGN_UNKNOWN;
    a->candidate_since = 0;
    a->motion = IVTS_MOTION_UNKNOWN;
    a->last_motion_ms = 0;
}

/** @brief Classify one OBD observation. UNKNOWN means it does not decide ignition. */
static ivts_ignition_t obd_raw_ignition(bool ble_connected, bool elm_ready, ivts_ecu_state_t ecu)
{
    if (!ble_connected)
    {
        return ecu == IVTS_ECU_DISCONNECTED ? IVTS_IGN_OFF : IVTS_IGN_UNKNOWN;
    }
    if (!elm_ready)
    {
        return IVTS_IGN_UNKNOWN;
    }
    switch (ecu)
    {
    case IVTS_ECU_LIVE:
        return IVTS_IGN_ON;
    case IVTS_ECU_STOPPED:
    case IVTS_ECU_NO_DATA:
        return IVTS_IGN_OFF;
    case IVTS_ECU_UNKNOWN:
    case IVTS_ECU_DISCONNECTED:
        break;
    }
    return IVTS_IGN_UNKNOWN;
}

bool ivts_axes_on_obd(ivts_axes_t *a, const ivts_axes_cfg_t *c, bool ble_connected, bool elm_ready,
                      ivts_ecu_state_t ecu, ivts_ms_t now)
{
    ivts_ignition_t raw = obd_raw_ignition(ble_connected, elm_ready, ecu);
    if (raw == IVTS_IGN_UNKNOWN)
    {
        /* Undecided: let a pending candidate keep running its hold interval. */
        raw = a->candidate;
        if (raw == IVTS_IGN_UNKNOWN)
        {
            return false;
        }
    }

    if (raw != a->candidate)
    {
        a->candidate = raw;
        a->candidate_since = now;
    }
    if (raw == a->ign)
    {
        return false;
    }
    /*
     * Apply the first reading immediately. Debounce later ignition
     * transitions.
     */
    uint32_t hold = (a->ign == IVTS_IGN_UNKNOWN) ? 0u : (raw == IVTS_IGN_ON) ? c->on_hold_ms : c->off_hold_ms;
    if (ivts_elapsed(now, a->candidate_since) >= hold)
    {
        a->ign = raw;
        return true;
    }
    return false;
}

bool ivts_axes_on_motion(ivts_axes_t *a, ivts_ms_t now)
{
    a->last_motion_ms = now;
    if (a->motion != IVTS_MOTION_MOVING)
    {
        a->motion = IVTS_MOTION_MOVING;
        return true;
    }
    return false;
}

bool ivts_axes_tick(ivts_axes_t *a, const ivts_axes_cfg_t *c, ivts_ms_t now)
{
    if (a->motion == IVTS_MOTION_MOVING && ivts_elapsed(now, a->last_motion_ms) >= c->motion_quiet_ms)
    {
        a->motion = IVTS_MOTION_STATIONARY;
        return true;
    }
    if (a->motion == IVTS_MOTION_UNKNOWN && now >= c->motion_quiet_ms)
    {
        a->motion = IVTS_MOTION_STATIONARY; /* Use uptime before the first interrupt. */
        return true;
    }
    return false;
}

ivts_vehicle_t ivts_axes_vehicle(const ivts_axes_t *a)
{
    bool moving = (a->motion == IVTS_MOTION_MOVING);
    bool still = (a->motion == IVTS_MOTION_STATIONARY);
    switch (a->ign)
    {
    case IVTS_IGN_ON:
        return moving ? IVTS_VEH_MOVING_ON : still ? IVTS_VEH_IDLING_ON : IVTS_VEH_UNKNOWN;
    case IVTS_IGN_OFF:
        return moving ? IVTS_VEH_ROLLING_IGN_OFF : still ? IVTS_VEH_PARKED_OFF : IVTS_VEH_UNKNOWN;
    case IVTS_IGN_UNKNOWN:
        break;
    }
    return moving ? IVTS_VEH_UNKNOWN_MOVING : still ? IVTS_VEH_UNKNOWN_STATIONARY : IVTS_VEH_UNKNOWN;
}
