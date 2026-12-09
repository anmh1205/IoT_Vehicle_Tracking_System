/**
 * @file include/ivts_core/fsm/axes.h
 * @brief Ignition, motion and inferred vehicle-state axes from sensor inputs.
 *
 * The app task updates its own axes from board events and timer ticks.
 * The helpers borrow the supplied policy and time, update only the caller's
 * state, and leave hardware reads and event delivery to their callers.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "ivts_core/base/time.h"
#include "ivts_core/model/telemetry.h"

/** @brief Caller-owned ignition debounce and motion timing policy. */
typedef struct
{
    uint32_t on_hold_ms; /**< Stable interval before transition to ignition ON. */
    uint32_t off_hold_ms; /**< Stable interval before transition to ignition OFF. */
    uint32_t motion_quiet_ms; /**< Time without a motion interrupt before switching to STATIONARY. */
} ivts_axes_cfg_t;

/** @brief Mutable axis state owned by the app task. */
typedef struct
{
    ivts_ignition_t ign; /**< Debounced ignition value. */
    ivts_ignition_t candidate; /**< Most recent raw ignition candidate. */
    ivts_ms_t candidate_since; /**< Monotonic milliseconds when this candidate first appears. */
    ivts_motion_t motion; /**< Motion state inferred from interrupts and the quiet interval. */
    ivts_ms_t last_motion_ms; /**< Timestamp of the most recent motion interrupt. */
} ivts_axes_t;

/**
 * @brief Initialize ignition and motion to UNKNOWN.
 * @param[out] a Required app-owned state. All fields are initialized.
 *
 * @note Context: App task. Blocking: non-blocking.
 */
void ivts_axes_init(ivts_axes_t *a);

/**
 * @brief Apply the latest OBD Bluetooth, ELM327 and ECU observation to ignition.
 *
 * ON requires a connected BLE link, a ready ELM327 and a live ECU. OFF is a disconnected BLE link, or a
 * ready ELM327 whose ECU reports STOPPED or NO_DATA. Every other combination (for example the adapter
 * still connecting or the ECU not yet classified) is undecided: it never starts a transition and does not
 * cancel one already pending. Call it on every power tick as well as on link changes so the hold interval
 * can elapse without a new OBD event.
 *
 * The first decided observation sets ignition immediately. Later candidates must persist across the
 * configured hold interval.
 *
 * @param[in,out] a Required initialized axis state.
 * @param c Required borrowed hold settings.
 * @param ble_connected True when the OBD BLE link is connected.
 * @param elm_ready True when the ELM327 accepted its initialization.
 * @param ecu Latest ECU state reported by the OBD adapter.
 * @param now Current monotonic milliseconds since boot.
 * @retval true The debounced ignition changes.
 * @retval false Ignition is unchanged. The candidate and its start time can still change.
 *
 * @note Context: App task. Blocking: non-blocking.
 */
bool ivts_axes_on_obd(ivts_axes_t *a, const ivts_axes_cfg_t *c, bool ble_connected, bool elm_ready,
                      ivts_ecu_state_t ecu, ivts_ms_t now);

/**
 * @brief Record an IMU motion interrupt.
 * @param[in,out] a Required initialized axis state.
 * @param now Motion observation time in monotonic milliseconds since boot.
 * @retval true Motion changes to MOVING.
 * @retval false Motion is already MOVING. The last interrupt timestamp still updates.
 *
 * @note Context: App task. Blocking: non-blocking.
 */
bool ivts_axes_on_motion(ivts_axes_t *a, ivts_ms_t now);

/**
 * @brief Expire motion after the configured quiet interval.
 *
 * Before the first interrupt, UNKNOWN becomes STATIONARY when uptime reaches the quiet interval.
 *
 * @param[in,out] a Required initialized axis state.
 * @param c Required borrowed settings containing the quiet interval.
 * @param now Current monotonic milliseconds since boot.
 * @retval true Motion changes to STATIONARY.
 * @retval false Motion is unchanged.
 *
 * @note Context: App task. Blocking: non-blocking.
 */
bool ivts_axes_tick(ivts_axes_t *a, const ivts_axes_cfg_t *c, ivts_ms_t now);

/**
 * @brief Combine ignition and motion into the reported vehicle state.
 * @param a Required initialized axis state, borrowed for the call.
 * @return Combined vehicle state, including values for unknown ignition or motion.
 *
 * @note Context: App task. Blocking: non-blocking.
 */
ivts_vehicle_t ivts_axes_vehicle(const ivts_axes_t *a);
