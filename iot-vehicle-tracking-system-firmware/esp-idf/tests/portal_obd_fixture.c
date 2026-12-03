/** @file portal_obd_fixture.c
 * @brief Verify OBD resumes after a maintenance gate delayed the driving transition.
 */
#include <assert.h>
#include "runtime/runtime.h"
#include "config/config_portal.h"
#include "power/power.h"
#include "device/device.h"
#include "publish/publish.h"
#include "command/command.h"
#include "obd/obd.h"

static bool s_request_pending = true;
static bool s_radio_owned;
static bool s_stopped = true;
static unsigned s_starts;
bool app_portal_busy(void) { return true; }
bool app_portal_reserves_radio(void) { return s_request_pending || s_radio_owned; }
bool obd_is_stopped(void) { return s_stopped; }
ivts_err_t obd_start(void)
{
    s_starts++;
    s_stopped = false;
    return IVTS_OK;
}
ivts_err_t obd_stop(void)
{
    s_stopped = true;
    return IVTS_OK;
}
void app_sleep_resume_simulated(ivts_fsm_t *fsm) { (void)fsm; }
void app_gnss_arbiter_set_period(bool active) { (void)active; }
void app_gnss_arbiter_apply(uint32_t actions, bool command)
{
    (void)actions;
    (void)command;
}
bool app_cmd_needs_gnss(void) { return false; }
void app_outbox_request_status(void) {}
void app_sleep_enter(const ivts_fsm_out_t *out, ivts_fsm_t *fsm, ivts_axes_t *axes, const ivts_axes_cfg_t *cfg)
{
    (void)out;
    (void)fsm;
    (void)axes;
    (void)cfg;
}
void app_outbox_tick(bool heartbeat) { (void)heartbeat; }
bool app_device_tracking_enabled(void) { return true; }
void app_replay_tick(void) {}
void app_messages_publish_live_record(void) {}

int main(void)
{
    ivts_fsm_t fsm = {.state = IVTS_ST_DRIVING};
    ivts_axes_t axes = {.ign = IVTS_IGN_ON};
    ivts_axes_cfg_t cfg = {0};
    ivts_fsm_out_t out = {.actions = IVTS_ACT_OBD_START};
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_starts == 0u);
    s_request_pending = false;
    s_radio_owned = true;
    out.actions = 0;
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_starts == 0u);
    s_radio_owned = false;
    out.actions = 0;
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_starts == 1u);
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_starts == 1u);
    fsm.state = IVTS_ST_PARKED;
    s_stopped = true;
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_starts == 1u);
    return 0;
}
