/** @file portal_obd_fixture.c
 * @brief Verify OBD resumes after a maintenance gate delayed the driving transition,
 * and that a cutoff whose latch cannot be stored keeps the board awake.
 */
#include <assert.h>
#include "runtime/runtime.h"
#include "config/config_portal.h"
#include "power/power.h"
#include "device/device.h"
#include "publish/publish.h"
#include "command/command.h"
#include "obd/obd.h"
#include "storage/nvs_store.h"
#include "app_internal.h"

static bool s_request_pending = true;
static bool s_radio_owned;
static bool s_stopped = true;
static unsigned s_starts;
static unsigned s_sleep_enters;
static ivts_err_t s_cutoff_save_result = IVTS_OK;
uint64_t app_now(void) { return 4242u; }
ivts_err_t storage_cutoff_save(bool active)
{
    assert(active);
    return s_cutoff_save_result;
}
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
    s_sleep_enters++;
}
void app_outbox_tick(bool heartbeat) { (void)heartbeat; }
bool app_device_tracking_enabled(void) { return true; }
void app_messages_publish_live_record(void) {}
void app_messages_service_raw(bool replay_ready) { (void)replay_ready; }
void app_messages_park_pending_live(void) {}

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
    /* Ignition is inferred from OBD, so a parked device keeps looking for the adapter. */
    fsm.state = IVTS_ST_PARKED;
    axes.ign = IVTS_IGN_OFF;
    s_stopped = true;
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_starts == 2u);
    /* Sleep owns the radio until wake. */
    fsm.state = IVTS_ST_SLEEP;
    s_stopped = true;
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_starts == 2u);

    fsm = (ivts_fsm_t){.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_DEEP};
    out.actions = IVTS_ACT_SLEEP | IVTS_ACT_CUTOFF;
    s_cutoff_save_result = IVTS_ERR_FAIL;
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_sleep_enters == 0u);
    assert(fsm.state == IVTS_ST_PARKED && fsm.sleep_mode == IVTS_SLEEP_NONE && fsm.entered_ms == 4242u);
    s_cutoff_save_result = IVTS_OK;
    fsm = (ivts_fsm_t){.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_DEEP};
    app_fsm_actions_execute(&out, &fsm, &axes, &cfg);
    assert(s_sleep_enters == 1u);
    return 0;
}
