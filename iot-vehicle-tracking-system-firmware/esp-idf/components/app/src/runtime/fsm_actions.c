/**
 * @file src/runtime/fsm_actions.c
 * @brief Application effects requested by the platform-independent FSM.
 *
 * The app task reconciles GNSS, applies OBD requests and handles status intent before sleep.
 * When it continues running, it services the control outbox before live RAW capture and batched replay.
 * The FSM chooses the actions and adapters own hardware I/O.
 */
#include "runtime/runtime.h"
#include "app_internal.h"
#include "command/command.h"
#include "device/device.h"
#include "obd/obd.h"
#include "power/power.h"
#include "publish/publish.h"
#include "config/config_portal.h"
#include "storage/nvs_store.h"
#include "platform/log.h"

void app_fsm_actions_execute(const ivts_fsm_out_t *o, ivts_fsm_t *fsm, ivts_axes_t *axes,
                             const ivts_axes_cfg_t *axes_cfg)
{
    if (o->actions & IVTS_ACT_WAKE)
    {
        app_sleep_resume_simulated(fsm);
        return;
    }
    app_gnss_arbiter_set_period(fsm->state == IVTS_ST_DRIVING && axes->ign == IVTS_IGN_ON);
    app_gnss_arbiter_apply(o->actions, fsm->state != IVTS_ST_SLEEP && app_cmd_needs_gnss());
    /* Ignition is inferred from the OBD link, so the adapter must be sought in every awake state. Sleep
     * entry stops it; the portal reservation and sleep keep it down until wake. */
    bool awake_needs_obd = fsm->state != IVTS_ST_SLEEP && obd_is_stopped();
    if (((o->actions & IVTS_ACT_OBD_START) || awake_needs_obd) && !app_portal_reserves_radio())
    {
        (void)obd_start();
    }
    if (o->actions & IVTS_ACT_PUBLISH_STATUS)
    {
        app_outbox_request_status();
    }
    if (o->actions & IVTS_ACT_SLEEP)
    {
        if ((o->actions & IVTS_ACT_CUTOFF) != 0u && storage_cutoff_save(true) != IVTS_OK)
        {
            IVTS_LOGE("app", "cutoff latch result=fail action=keep_awake");
            fsm->state = IVTS_ST_PARKED;
            fsm->sleep_mode = IVTS_SLEEP_NONE;
            fsm->entered_ms = app_now();
            return;
        }
        /* A live capture still waiting for the publish slot must survive sleep on SD. */
        app_messages_park_pending_live();
        app_sleep_enter(o, fsm, axes, axes_cfg);
        return;
    }
    if (fsm->state == IVTS_ST_SLEEP)
    {
        return;
    }
    app_outbox_tick(fsm->state == IVTS_ST_HEARTBEAT || !app_device_tracking_enabled());
    if ((o->actions & IVTS_ACT_PUBLISH_RAW) && (fsm->state != IVTS_ST_DRIVING || app_device_tracking_enabled()))
    {
        app_messages_publish_live_record();
    }
    /* Live RAW leads; batched replay of the offline backlog alternates the slot with it. */
    app_messages_service_raw((o->actions & IVTS_ACT_REPLAY) != 0u);
}
