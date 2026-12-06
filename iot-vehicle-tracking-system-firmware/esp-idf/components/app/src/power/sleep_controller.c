/**
 * @file src/power/sleep_controller.c
 * @brief Coordination of modem and BLE shutdown before board sleep.
 *
 * The app task keeps draining events during asynchronous modem shutdown. At completion or
 * timeout it rechecks radio, ignition and motion state, then enters or aborts sleep. It saves
 * RTC context before calling the board, which owns hardware sleep and wake configuration.
 */
#include "power/power.h"
#include "app_internal.h"
#include "device/device.h"
#include "persist/persist.h"
#include "session/telemetry.h"
#include "board/board.h"
#include "board/board_power.h"
#include "ivts_core/model/status.h"
#include "platform/log.h"
#include "modem/modem.h"
#include "obd/obd.h"
#include "sdkconfig.h"
#include "storage/nvs_store.h"

/** @brief Asynchronous part of sleep entry, owned by the app task. */
typedef enum
{
    APP_SLEEP_IDLE, /**< No modem shutdown request is pending. */
    SLEEP_STOPPING_RADIOS, /**< The app is checking for modem shutdown or its deadline. */
} app_sleep_phase_t;

/* The app task owns the pending phase, modem deadline and copied FSM request. */
static app_sleep_phase_t s_phase; /**< Current app-owned asynchronous sleep-entry phase. */
static uint64_t s_modem_stop_deadline_at_ms; /**< Maximum uptime to await modem shutdown before aborting sleep. */
static ivts_fsm_out_t s_sleep_request; /**< FSM output copied while the app waits for radio shutdown. */
static uint32_t s_dispatched_motion_seq; /**< Latest board motion sequence consumed by app dispatch. */
static uint32_t s_stopping_motion_seq; /**< Motion sequence at the start of radio shutdown. */
static ivts_wake_t s_abort_wake; /**< Wake reason latched while evaluating a pending sleep entry. */
static bool s_resume_link_pending; /**< Retry link enable until the modem queue accepts it. */
static bool s_suppress_link_resume; /**< Cutoff retries stay offline when a shutdown attempt aborts. */
static bool s_link_held_offline; /**< A rejected cutoff left the modem stopped until ignition ON. */

static bool is_cutoff_request(const ivts_fsm_out_t *out)
{
    return (out->actions & IVTS_ACT_CUTOFF) != 0u;
}

void app_sleep_on_motion(uint32_t motion_seq) { s_dispatched_motion_seq = motion_seq; }

/** @brief Latch ignition or armed motion observed by the app task while radios stop. */
static void app_sleep_check_abort(const ivts_fsm_out_t *out, ivts_axes_t *axes, const ivts_axes_cfg_t *axes_cfg)
{
    (void)ivts_axes_tick(axes, axes_cfg, app_now());
    if (out->sleep_arm_motion &&
        (axes->motion == IVTS_MOTION_MOVING || s_dispatched_motion_seq != s_stopping_motion_seq))
    {
        s_abort_wake = IVTS_WAKE_MOTION;
    }
    else if (axes->ign == IVTS_IGN_ON && s_abort_wake == IVTS_WAKE_OTHER)
    {
        s_abort_wake = IVTS_WAKE_IGNITION;
    }
}

/** @brief Resume the app task after a board wake, a simulated wake or an entry abort. */
static void app_sleep_resume_after_wake(ivts_fsm_t *fsm, ivts_wake_t why)
{
    if (fsm->state != IVTS_ST_CHECK_IGN)
    {
        ivts_fsm_woke(fsm, app_now(), why);
    }
    app_telemetry_set_device(IVTS_DEV_WAKING, IVTS_SLEEP_NONE);
    if (s_suppress_link_resume)
    {
        s_suppress_link_resume = false;
        s_resume_link_pending = false;
        s_link_held_offline = true;
    }
    else
    {
        s_resume_link_pending = app_device_is_provisioned() && modem_set_link(true) != IVTS_OK;
    }
}

void app_sleep_on_ignition_on(void)
{
    if (s_link_held_offline)
    {
        s_link_held_offline = false;
        s_resume_link_pending = app_device_is_provisioned() && modem_set_link(true) != IVTS_OK;
    }
}

void app_sleep_resume_simulated(ivts_fsm_t *fsm)
{
    const char *cause = fsm->wake == IVTS_WAKE_IGNITION ? "ignition"
                        : fsm->wake == IVTS_WAKE_MOTION ? board_wake_name(BOARD_WAKE_IMU)
                        : fsm->wake == IVTS_WAKE_TIMER  ? board_wake_name(BOARD_WAKE_TIMER)
                                                        : "other";
    IVTS_LOGI(APP_TAG, "sleep wake cause=%s", cause);
    app_sleep_resume_after_wake(fsm, fsm->wake);
}

/** @brief Pass the copied sleep policy and latest dispatched motion sequence to the board. */
static board_wake_t enter_hw_sleep(const ivts_fsm_out_t *out)
{
    board_sleep_req_t req = {
        .deep = (out->sleep_mode == IVTS_SLEEP_DEEP),
        .seconds = out->sleep_s,
        .arm_imu = out->sleep_arm_motion,
        .motion_seq = s_dispatched_motion_seq,
    };
    return board_sleep(&req);
}

/** @brief Finish the common radio handshake and start the hardware or simulated wait. */
static void finish_sleep_request(const ivts_fsm_out_t *out, bool stopped, ivts_fsm_t *fsm, ivts_axes_t *axes,
                                 const ivts_axes_cfg_t *axes_cfg)
{
    if (stopped)
    {
        (void)app_link_update(IVTS_LINK_DOWN);
    }
    app_sleep_check_abort(out, axes, axes_cfg);
    bool ble_stopped = obd_is_stopped();
    if (!ble_stopped)
    {
        IVTS_LOGW(APP_TAG, "sleep defer reason=ble_running");
    }
    bool maintenance_blocks = app_device_maintenance_active() && !is_cutoff_request(out);
    if (!stopped || !ble_stopped || s_abort_wake != IVTS_WAKE_OTHER || maintenance_blocks)
    {
        if (is_cutoff_request(out))
        {
            (void)storage_cutoff_save(false);
            s_suppress_link_resume = s_abort_wake != IVTS_WAKE_IGNITION;
        }
        IVTS_LOGW(APP_TAG, "sleep abort reason=%s",
                  maintenance_blocks                    ? "maintenance"
                  : s_abort_wake == IVTS_WAKE_MOTION   ? "motion"
                  : !stopped                           ? "modem_running"
                  : s_abort_wake == IVTS_WAKE_IGNITION ? "ignition_on"
                                                       : "ble_running");
        app_sleep_resume_after_wake(fsm, s_abort_wake);
        return;
    }

#if CONFIG_IVTS_FAKE_SLEEP_ON_USB
    /* A host may arrive while the asynchronous radio shutdown is in progress. Re-run FSM policy. */
    if (!is_cutoff_request(out) && out->sleep_mode != IVTS_SLEEP_FAKE && board_usb_is_connected())
    {
        IVTS_LOGI(APP_TAG, "sleep abort reason=usb_connected");
        app_sleep_resume_after_wake(fsm, IVTS_WAKE_OTHER);
        return;
    }
#endif
    fsm->entered_ms = app_now();
    app_rtc_ctx_save(app_device_boot_id(), app_msg_seq_current(), (uint8_t)fsm->state);
    app_telemetry_set_device(IVTS_DEV_SLEEPING, out->sleep_mode);
    IVTS_LOGI(APP_TAG, "sleep enter mode=%s duration=%lus imu_wake=%s state=%s seq=%lu",
              ivts_sleep_mode_name(out->sleep_mode), (unsigned long)out->sleep_s, IVTS_LOG_YES(out->sleep_arm_motion),
              ivts_fsm_state_name(fsm->state), (unsigned long)app_msg_seq_current());
    if (out->sleep_mode == IVTS_SLEEP_FAKE)
    {
        return;
    }

    board_wake_t cause = enter_hw_sleep(out);
    IVTS_LOGI(APP_TAG, "sleep wake cause=%s", board_wake_name(cause));
    if (is_cutoff_request(out))
    {
        /* Deep cutoff sleep must not reconnect if the board rejects entry and returns. */
        s_suppress_link_resume = true;
    }
    app_sleep_resume_after_wake(fsm, cause == BOARD_WAKE_IMU     ? IVTS_WAKE_MOTION
                                     : cause == BOARD_WAKE_TIMER ? IVTS_WAKE_TIMER
                                                                 : IVTS_WAKE_OTHER);
}

void app_sleep_enter(const ivts_fsm_out_t *out, ivts_fsm_t *fsm, ivts_axes_t *axes, const ivts_axes_cfg_t *axes_cfg)
{
    s_abort_wake = IVTS_WAKE_OTHER;
    s_stopping_motion_seq = s_dispatched_motion_seq;
    bool retain = out->sleep_mode != IVTS_SLEEP_DEEP && CONFIG_IVTS_MODEM_RETAIN_MAX_SLEEP_S > 0 &&
                  out->sleep_s <= CONFIG_IVTS_MODEM_RETAIN_MAX_SLEEP_S;
    (void)obd_stop();
    if (modem_is_stopped())
    {
        finish_sleep_request(out, true, fsm, axes, axes_cfg);
    }
    else if (modem_request_sleep(retain) != IVTS_OK)
    {
        finish_sleep_request(out, false, fsm, axes, axes_cfg);
    }
    else
    {
        app_gnss_arbiter_invalidate();
        s_sleep_request = *out;
        s_modem_stop_deadline_at_ms = app_now() + MODEM_STOP_WAIT_MS;
        s_phase = SLEEP_STOPPING_RADIOS;
    }
}

bool app_sleep_poll(ivts_fsm_t *fsm, ivts_axes_t *axes, const ivts_axes_cfg_t *axes_cfg, uint64_t now_ms)
{
    if (s_phase != SLEEP_STOPPING_RADIOS)
    {
        if (s_resume_link_pending && modem_set_link(true) == IVTS_OK)
        {
            s_resume_link_pending = false;
        }
        return false;
    }

    app_sleep_check_abort(&s_sleep_request, axes, axes_cfg);
    bool stopped = modem_is_stopped();
    if (!stopped && now_ms < s_modem_stop_deadline_at_ms &&
        (!app_device_maintenance_active() || is_cutoff_request(&s_sleep_request)))
    {
        return true;
    }
    s_phase = APP_SLEEP_IDLE;
    if (!stopped)
    {
        IVTS_LOGW(APP_TAG, "sleep defer reason=modem_not_stopped wait=%ums", (unsigned)MODEM_STOP_WAIT_MS);
    }
    finish_sleep_request(&s_sleep_request, stopped, fsm, axes, axes_cfg);
    return true;
}
