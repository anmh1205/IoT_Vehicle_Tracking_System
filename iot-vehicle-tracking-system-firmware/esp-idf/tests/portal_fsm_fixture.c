/** @file portal_fsm_fixture.c
 * @brief Maintenance prevents every parked/heartbeat sleep path and wakes simulated sleep.
 */
#include <assert.h>
#include <stdio.h>
#include "ivts_core/fsm/fsm.h"

static ivts_fsm_cfg_t policy(void)
{
    return (ivts_fsm_cfg_t){
        .tracking_ms = 500u,
        .alarm_ms = 3000u,
        .alarm_timeout_ms = 300000u,
        .heartbeat_s = 120u,
        .status_ms = 60000u,
        .check_ign_max_ms = 5000u,
        .parked_settle_ms = 20000u,
        .awake_max_ms = 90000u,
        .sleep_enabled = true,
        .imu_wakeup_enabled = true,
    };
}

static ivts_fsm_in_t observations(void)
{
    return (ivts_fsm_in_t){
        .now = 100000u,
        .ignition = IVTS_IGN_OFF,
        .motion = IVTS_MOTION_STATIONARY,
        .link_up = true,
        .link_expected = true,
        .publish_idle = true,
        .maintenance_active = true,
    };
}

static void inhibit_sleep(ivts_fsm_state_t state, bool simulated, bool usb)
{
    ivts_fsm_cfg_t cfg = policy();
    cfg.sleep_enabled = !simulated;
    ivts_fsm_in_t in = observations();
    in.usb_connected = usb;
    ivts_fsm_t fsm;
    ivts_fsm_init(&fsm, 0u, IVTS_WAKE_POWER_ON);
    fsm.state = state;
    fsm.entered_ms = 0u;
    fsm.status_sent = true;
    ivts_fsm_out_t out;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == state && (out.actions & IVTS_ACT_SLEEP) == 0u);
    /* This also exercises the exhausted awake-budget fallback, which must honor maintenance. */
    in.offline_record_count = 100u;
    in.control_pending = true;
    in.now += 100000u;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == state && (out.actions & IVTS_ACT_SLEEP) == 0u);
    in.maintenance_active = false;
    in.now++;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_SLEEP && (out.actions & IVTS_ACT_SLEEP) != 0u);
    assert(out.sleep_mode == (simulated || usb ? IVTS_SLEEP_FAKE : IVTS_SLEEP_LIGHT));
}

static void wake_simulated(void)
{
    ivts_fsm_cfg_t cfg = policy();
    cfg.sleep_enabled = false;
    ivts_fsm_in_t in = observations();
    in.now = 100u;
    in.maintenance_active = false;
    ivts_fsm_t fsm;
    ivts_fsm_init(&fsm, 0u, IVTS_WAKE_POWER_ON);
    fsm.state = IVTS_ST_SLEEP;
    fsm.sleep_mode = IVTS_SLEEP_FAKE;
    ivts_fsm_out_t out;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_SLEEP && out.actions == 0u);
    in.maintenance_active = true;
    in.now++;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_CHECK_IGN && (out.actions & IVTS_ACT_WAKE) != 0u);
    assert((out.actions & IVTS_ACT_SLEEP) == 0u && fsm.wake == IVTS_WAKE_OTHER);
    in.now++;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_PARKED);
    in.now += 200000u;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_PARKED && (out.actions & IVTS_ACT_SLEEP) == 0u);
}

int main(void)
{
    inhibit_sleep(IVTS_ST_PARKED, false, false);
    inhibit_sleep(IVTS_ST_PARKED, true, false);
    inhibit_sleep(IVTS_ST_PARKED, false, true);
    inhibit_sleep(IVTS_ST_HEARTBEAT, false, false);
    inhibit_sleep(IVTS_ST_HEARTBEAT, true, false);
    inhibit_sleep(IVTS_ST_HEARTBEAT, false, true);
    wake_simulated();
    puts("local portal FSM maintenance passed");
    return 0;
}
