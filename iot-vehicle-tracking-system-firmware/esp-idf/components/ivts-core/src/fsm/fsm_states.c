/**
 * @file src/fsm/fsm_states.c
 * @brief State-specific transitions, sleep predicates and requested effects.
 *
 * The app task runs these handlers through the FSM dispatcher. The handlers
 * update only app-owned state and output flags. Timing is driven by supplied
 * observations, and the app executes effects outside the FSM.
 */
#include "fsm/fsm_internal.h"

/** @brief Enter a state and reset its one-shot status and RAW scheduling markers. */
static void go(ivts_fsm_t *f, ivts_fsm_out_t *out, ivts_fsm_state_t s, ivts_ms_t now)
{
    f->state = s;
    f->sleep_mode = IVTS_SLEEP_NONE;
    f->entered_ms = now;
    f->status_sent = false;
    f->raw_period_ms = 0;
    out->changed = true;
}

/** @brief Request RAW at the configured interval, starting on the first step in the state. */
static void periodic_raw(ivts_fsm_t *f, ivts_fsm_out_t *out, ivts_ms_t now, uint32_t period_ms)
{
    if (period_ms == 0u)
    {
        return;
    }
    if (f->raw_period_ms == 0u)
    {
        f->next_raw_at_ms = now;
    }
    else if (f->raw_period_ms != period_ms)
    {
        f->next_raw_at_ms = f->next_raw_at_ms - f->raw_period_ms + period_ms;
    }
    f->raw_period_ms = period_ms;
    if (now < f->next_raw_at_ms)
    {
        return;
    }
    out->actions |= IVTS_ACT_PUBLISH_RAW;
    /* Keep the phase across late ticks. Drop missed slots and skip a nearly adjacent deadline. */
    f->next_raw_at_ms = now + period_ms - (now - f->next_raw_at_ms) % period_ms;
    if (f->next_raw_at_ms - now < period_ms / 2u)
    {
        f->next_raw_at_ms += period_ms;
    }
}

/** @brief Request status once per state entry and record when the request occurs. */
static void status_once(ivts_fsm_t *f, ivts_fsm_out_t *out, ivts_ms_t now)
{
    if (!f->status_sent)
    {
        out->actions |= IVTS_ACT_PUBLISH_STATUS;
        f->status_sent = true;
        f->last_status_ms = now;
    }
}

/** @brief Check whether pending work or an expected broker connection requires staying awake. */
static bool drained(const ivts_fsm_in_t *in)
{
    if (in->ota_active || in->maintenance_active || !in->publish_idle)
    {
        return false;
    }
    return in->link_up ? in->offline_record_count == 0u && !in->control_pending : !in->link_expected;
}

/** @brief Select a sleep mode that supports the requested wake sources. */
static void enter_sleep(ivts_fsm_t *f, const ivts_fsm_cfg_t *c, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    go(f, out, IVTS_ST_SLEEP, in->now);
    out->actions |= IVTS_ACT_SLEEP | IVTS_ACT_GNSS_OFF;
    out->sleep_s = c->heartbeat_s;
    if (!c->sleep_enabled || in->usb_connected)
    {
        out->sleep_mode = IVTS_SLEEP_FAKE;
        out->sleep_arm_motion = c->imu_wakeup_enabled;
    }
    else if (c->imu_wakeup_enabled && !c->deep_wake_on_motion)
    {
        /*
         * The IMU interrupt GPIO cannot wake deep sleep on this board.
         */
        out->sleep_mode = IVTS_SLEEP_LIGHT;
        out->sleep_arm_motion = true;
    }
    else
    {
        out->sleep_mode = IVTS_SLEEP_DEEP;
        out->sleep_arm_motion = c->imu_wakeup_enabled;
    }
    f->sleep_mode = out->sleep_mode;
}

/** @brief Enter timer-only cutoff sleep after the app has closed and drained session work. */
static void enter_cutoff_sleep(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in,
                               ivts_fsm_out_t *out)
{
    go(fsm, out, IVTS_ST_SLEEP, in->now);
    out->actions |= IVTS_ACT_SLEEP | IVTS_ACT_GNSS_OFF | IVTS_ACT_CUTOFF;
    out->sleep_mode = IVTS_SLEEP_DEEP;
    out->sleep_s = cfg->cutoff_wake_s;
    out->sleep_arm_motion = false;
    fsm->sleep_mode = IVTS_SLEEP_DEEP;
}

/** @brief Enter DRIVING, request OBD and optionally request GNSS activation. */
static void enter_driving(ivts_fsm_t *fsm, ivts_fsm_out_t *out, ivts_ms_t now, bool start_gnss)
{
    go(fsm, out, IVTS_ST_DRIVING, now);
    out->actions |= IVTS_ACT_OBD_START;
    if (start_gnss)
    {
        out->actions |= IVTS_ACT_GNSS_ON;
    }
}

/** @brief Enter ALARM and request GNSS activation. */
static void enter_alarm(ivts_fsm_t *fsm, ivts_fsm_out_t *out, ivts_ms_t now)
{
    go(fsm, out, IVTS_ST_ALARM, now);
    out->actions |= IVTS_ACT_GNSS_ON;
}

/** @brief Allow sleep after settling when drained or when the awake budget expires while idle. */
static bool parked_may_sleep(const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_ms_t in_state)
{
    return in_state >= cfg->parked_settle_ms && (drained(in) || (in_state >= cfg->awake_max_ms && in->publish_idle)) &&
           !in->ota_active && !in->maintenance_active;
}

/** @brief Give the heartbeat request a later step to drain during the normal awake window. */
static bool heartbeat_may_sleep(const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, const ivts_fsm_out_t *out,
                                ivts_ms_t in_state)
{
    return !in->maintenance_active &&
           ((drained(in) && in_state > 0u && (out->actions & IVTS_ACT_PUBLISH_STATUS) == 0u) ||
            (in_state >= cfg->awake_max_ms && in->publish_idle && !in->ota_active));
}

/** @brief Enter ignition checking and request GNSS after FSM initialization. */
static void step_init(ivts_fsm_t *fsm, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    go(fsm, out, IVTS_ST_CHECK_IGN, in->now);
    out->actions |= IVTS_ACT_GNSS_ON;
}

/** @brief Wait for ignition or its deadline, then prioritize motion over a timer heartbeat. */
static void step_check_ign(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    if (in->ignition == IVTS_IGN_ON)
    {
        enter_driving(fsm, out, in->now, true);
        return;
    }
    ivts_ms_t in_state = ivts_elapsed(in->now, fsm->entered_ms);
    if (in->ignition != IVTS_IGN_OFF && in_state < cfg->check_ign_max_ms)
    {
        return;
    }
    /* A low battery cutoff takes priority after ignition is confirmed off. */
    if (in->cutoff_requested)
    {
        go(fsm, out, IVTS_ST_PARKED, in->now);
    }
    /* Give motion priority over a timer wake once ignition is off or its check expires. */
    else if (fsm->wake == IVTS_WAKE_MOTION || in->motion == IVTS_MOTION_MOVING)
    {
        enter_alarm(fsm, out, in->now);
    }
    else if (fsm->wake == IVTS_WAKE_TIMER)
    {
        go(fsm, out, IVTS_ST_HEARTBEAT, in->now);
    }
    else
    {
        go(fsm, out, IVTS_ST_PARKED, in->now);
    }
}

/** @brief Schedule driving RAW and status, or stop OBD when ignition turns off. */
static void step_driving(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    if (in->ignition == IVTS_IGN_OFF)
    {
        go(fsm, out, IVTS_ST_PARKED, in->now);
        out->actions |= IVTS_ACT_OBD_STOP;
        return;
    }
    periodic_raw(fsm, out, in->now, cfg->tracking_ms);
    if (!fsm->status_sent || ivts_elapsed(in->now, fsm->last_status_ms) >= cfg->status_ms)
    {
        out->actions |= IVTS_ACT_PUBLISH_STATUS;
        fsm->status_sent = true;
        fsm->last_status_ms = in->now;
    }
}

/** @brief Prioritize ignition and low-voltage cutoff before parked motion and sleep policy. */
static void step_parked(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    if (in->ignition == IVTS_IGN_ON)
    {
        enter_driving(fsm, out, in->now, true);
        return;
    }
    ivts_ms_t in_state = ivts_elapsed(in->now, fsm->entered_ms);
    if (in->cutoff_requested &&
        (drained(in) || (in_state >= cfg->awake_max_ms && in->publish_idle)))
    {
        enter_cutoff_sleep(fsm, cfg, in, out);
        return;
    }
    if (!in->cutoff_requested && in->motion == IVTS_MOTION_MOVING && in_state > 0u)
    {
        enter_alarm(fsm, out, in->now);
        return;
    }
    status_once(fsm, out, in->now);
    if (parked_may_sleep(cfg, in, in_state))
    {
        enter_sleep(fsm, cfg, in, out);
    }
}

/** @brief Schedule alarm samples until ignition turns on or the quiet timeout permits parking. */
static void step_alarm(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    if (in->ignition == IVTS_IGN_ON)
    {
        enter_driving(fsm, out, in->now, false);
        return;
    }
    if (in->cutoff_requested)
    {
        go(fsm, out, IVTS_ST_PARKED, in->now);
        out->actions |= IVTS_ACT_OBD_STOP;
        return;
    }
    periodic_raw(fsm, out, in->now, cfg->alarm_ms);
    status_once(fsm, out, in->now);
    /* Measure the minimum alarm duration from entry and require motion to clear before exit. */
    if (in->motion != IVTS_MOTION_MOVING && ivts_elapsed(in->now, fsm->entered_ms) >= cfg->alarm_timeout_ms)
    {
        go(fsm, out, IVTS_ST_PARKED, in->now);
    }
}

/** @brief Request heartbeat status and wait for drain or the awake budget before sleep. */
static void step_heartbeat(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    if (in->ignition == IVTS_IGN_ON)
    {
        enter_driving(fsm, out, in->now, true);
        return;
    }
    if (in->cutoff_requested)
    {
        go(fsm, out, IVTS_ST_PARKED, in->now);
        return;
    }
    if (in->motion == IVTS_MOTION_MOVING)
    {
        enter_alarm(fsm, out, in->now);
        return;
    }
    status_once(fsm, out, in->now);
    if (heartbeat_may_sleep(cfg, in, out, ivts_elapsed(in->now, fsm->entered_ms)))
    {
        enter_sleep(fsm, cfg, in, out);
    }
}

/** @brief Poll simulated sleep for ignition, armed motion, timer expiry or restored real-sleep policy. */
static void step_sleep(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    /* The simulated path is polled. The app handles hardware wake or reboot. */
    if (fsm->sleep_mode != IVTS_SLEEP_FAKE)
    {
        return;
    }
    bool motion_wake = in->motion == IVTS_MOTION_MOVING && cfg->imu_wakeup_enabled;
    if (in->ignition == IVTS_IGN_ON || (cfg->sleep_enabled && !in->usb_connected) || motion_wake ||
        in->maintenance_active)
    {
        ivts_wake_t wake = in->ignition == IVTS_IGN_ON ? IVTS_WAKE_IGNITION
                           : motion_wake               ? IVTS_WAKE_MOTION
                                                       : IVTS_WAKE_OTHER;
        ivts_fsm_woke(fsm, in->now, wake);
        out->actions |= IVTS_ACT_WAKE;
        out->changed = true;
    }
    else if (ivts_elapsed(in->now, fsm->entered_ms) >= (ivts_ms_t)cfg->heartbeat_s * 1000u)
    {
        ivts_fsm_woke(fsm, in->now, IVTS_WAKE_TIMER);
        out->actions |= IVTS_ACT_WAKE;
        out->changed = true;
    }
}

void ivts_fsm_run_state(ivts_fsm_t *fsm, const ivts_fsm_cfg_t *cfg, const ivts_fsm_in_t *in, ivts_fsm_out_t *out)
{
    switch (fsm->state)
    {
    case IVTS_ST_INIT:
        step_init(fsm, in, out);
        break;
    case IVTS_ST_CHECK_IGN:
        step_check_ign(fsm, cfg, in, out);
        break;
    case IVTS_ST_DRIVING:
        step_driving(fsm, cfg, in, out);
        break;
    case IVTS_ST_PARKED:
        step_parked(fsm, cfg, in, out);
        break;
    case IVTS_ST_ALARM:
        step_alarm(fsm, cfg, in, out);
        break;
    case IVTS_ST_HEARTBEAT:
        step_heartbeat(fsm, cfg, in, out);
        break;
    case IVTS_ST_SLEEP:
        step_sleep(fsm, cfg, in, out);
        break;
    case IVTS_ST_COUNT:
        go(fsm, out, IVTS_ST_CHECK_IGN, in->now);
        break;
    }
}
