/**
 * @file src/fw/fw_update.c
 * @brief Application-side firmware update, reboot and confirmation policy.
 *
 * Boot restores pending context. The app task manages the job, confirmation and final report ACK.
 * The OTA worker calls the boot preparation hook to write a local record before partition
 * selection. The OTA adapter owns image download, flashing and boot metadata operations.
 */
#include "persist/persist.h"
#include "fw/fw_update.h"
#include <string.h>
#include "app_internal.h"
#include "device/device.h"
#include "session/telemetry.h"
#include "ivts_core/ota/confirm.h"
#include "platform/log.h"
#include "ivts_core/base/str.h"
#include "ota/ota.h"
#include "platform/platform.h"

/* Startup binds receipt storage. The app task owns the binding and update state afterward. */
static bool (*s_retain_receipt)(const char *id); /**< App-task callback retaining acceptance after terminal PUBACK. */
static uint64_t s_confirm_retry_at_ms; /**< App-owned confirmation retry deadline. */

/** @brief Runtime update state restored at startup and then owned by the app task. */
static struct
{
    bool has_health_ack; /**< A qualifying publish succeeds during this boot. */
    bool awaiting_confirmation; /**< The running image still requires a confirmation decision. */
    bool is_job_active; /**< The app awaits a terminal OTA worker phase. */
    bool awaiting_final_report_ack; /**< The context remains durable until a final report is acknowledged. */
    bool final_report_acked; /**< Retry local cleanup without resending after PUBACK in this boot. */
    bool has_confirm_ctx; /**< A prepared context needs removal after terminal PUBACK. */
    bool restore_deferred; /**< NVS read failed. Retry before publishing a result or accepting another job. */
    bool fw_report_needs_publish; /**< The current firmware report needs a submission attempt. */
    uint64_t nvs_retry_at_ms; /**< Earliest retry of OTA record access. */
    uint64_t reboot_at_ms; /**< Monotonic reboot deadline in milliseconds, or zero when idle. */
    ivts_ota_intent_t intent; /**< Last committed acceptance or terminal report. */
    ivts_ota_confirm_ctx_t confirm_ctx; /**< Context used to evaluate confirmation of the running image. */
    ivts_fw_status_t report; /**< Current report borrowed by the publisher on the app task. */
} s_update;

/** @brief Restore the running image's confirmation deadline and report identity. */
static void restore_pending_verify(const ivts_ota_confirm_ctx_t *saved)
{
    s_update.confirm_ctx = *saved;
    s_update.confirm_ctx.pending = true;
    if (s_update.confirm_ctx.timeout_s == 0u)
    {
        s_update.confirm_ctx.timeout_s = IVTS_OTA_CONFIRM_DEFAULT_S;
    }
    s_update.awaiting_confirmation = true;
    s_update.report.status = IVTS_OTA_ST_CONFIRMING;
    s_update.report.progress = IVTS_OTA_PCT_CONFIRMING;
    (void)ivts_str_copy(s_update.report.job_id, sizeof s_update.report.job_id, saved->job_id);
    (void)ivts_str_copy(s_update.report.target_version, sizeof s_update.report.target_version, saved->target_version);
    IVTS_LOGW(APP_TAG, "ota confirm state=PENDING_VERIFY version=%s timeout=%lus", saved->target_version,
              (unsigned long)s_update.confirm_ctx.timeout_s);
}

/** @brief Match the running image to the saved target, allowing records without a partition label. */
static bool image_landed(const ivts_ota_confirm_ctx_t *saved, const char *version, const char *partition)
{
    return saved->target_version[0] != '\0' && strcmp(saved->target_version, version) == 0 &&
           (saved->target_partition[0] == '\0' || strcmp(saved->target_partition, partition) == 0);
}

/** @brief Classify the OTA outcome from the running image and retained target. */
static void restore_after_reboot(const ivts_ota_confirm_ctx_t *saved)
{
    bool landed = image_landed(saved, ota_running_version(), ota_running_partition());
    s_update.report.status = landed ? IVTS_OTA_ST_SUCCESS : IVTS_OTA_ST_ROLLED_BACK;
    s_update.report.progress = landed ? IVTS_OTA_PCT_DONE : 0u;
    s_update.report.error = landed ? IVTS_OTA_E_NONE : IVTS_OTA_E_CONFIRM_TIMEOUT;
    (void)ivts_str_copy(s_update.report.job_id, sizeof s_update.report.job_id, saved->job_id);
    (void)ivts_str_copy(s_update.report.target_version, sizeof s_update.report.target_version, saved->target_version);
    s_update.awaiting_final_report_ack = true;
    IVTS_LOGW(APP_TAG, "ota result=%s target=%s running=%s job=%s", landed ? "success" : "rolled_back",
              saved->target_version, ota_running_version(), saved->job_id);
}

/** @brief Represent a boot with no pending update as a completed firmware report. */
static void restore_idle(void)
{
    s_update.report.status = IVTS_OTA_ST_SUCCESS;
    s_update.report.progress = IVTS_OTA_PCT_DONE;
}

/** @brief Reconcile durable acceptance and preparation records with the running image. */
static bool app_fw_update_restore(void)
{
    ivts_ota_confirm_ctx_t saved;
    ivts_err_t intent_result = app_records_ota_intent_load(&s_update.intent);
    ivts_err_t confirm_result = app_records_ota_confirm_ctx_load(&saved);
    if ((intent_result != IVTS_OK && intent_result != IVTS_ERR_NOT_FOUND) || confirm_result == IVTS_ERR_IO)
    {
        if (!s_update.restore_deferred && ota_image_pending_verify())
        {
            restore_pending_verify(&saved);
        }
        s_update.restore_deferred = true;
        IVTS_LOGW(APP_TAG, "ota restore result=nvs_read_failed retry=%ums", NVS_RETRY_MS);
        return false;
    }
    s_update.restore_deferred = false;
    s_update.awaiting_confirmation = false;
    s_update.awaiting_final_report_ack = false;
    s_update.report = s_update.intent.report;
    (void)ivts_str_copy(s_update.report.current_version, sizeof s_update.report.current_version, ota_running_version());
    (void)ivts_str_copy(s_update.report.partition, sizeof s_update.report.partition, ota_running_partition());
    s_update.fw_report_needs_publish = true;
    bool has_intent = s_update.intent.command_id[0] != '\0';
    bool has_matching_ctx = saved.pending && strcmp(saved.job_id, s_update.report.job_id) == 0 &&
                            strcmp(saved.target_version, s_update.report.target_version) == 0;
    s_update.has_confirm_ctx = saved.pending && (!has_intent || has_matching_ctx);
    if (has_intent && s_update.intent.report.status != IVTS_OTA_ST_ASSIGNED)
    {
        s_update.report = s_update.intent.report;
        s_update.awaiting_final_report_ack = true;
    }
    else if (ota_image_pending_verify())
    {
        if (has_intent &&
            (!has_matching_ctx || !image_landed(&saved, s_update.report.current_version, s_update.report.partition)))
        {
            /* Verify the running image without attributing it to an unprepared job. */
            saved = (ivts_ota_confirm_ctx_t){0};
        }
        restore_pending_verify(&saved);
    }
    else if (has_intent && !has_matching_ctx)
    {
        s_update.report.status = IVTS_OTA_ST_FAILED;
        s_update.report.error = IVTS_OTA_E_INTERRUPTED;
        s_update.awaiting_final_report_ack = true;
        IVTS_LOGW(APP_TAG, "ota result=interrupted command=%s job=%s", s_update.intent.command_id,
                  s_update.report.job_id);
    }
    else if (saved.pending)
    {
        restore_after_reboot(&saved);
    }
    else
    {
        restore_idle();
    }
    return true;
}

void app_fw_update_restore_at_boot(bool (*retain_receipt)(const char *id))
{
    s_retain_receipt = retain_receipt;
    memset(&s_update, 0, sizeof s_update);
    s_confirm_retry_at_ms = 0;
    if (!app_fw_update_restore())
    {
        s_update.nvs_retry_at_ms = app_now() + NVS_RETRY_MS;
    }
}

/**
 * @brief Apply OTA worker status and schedule a reboot when requested.
 */
static void app_fw_update_on_progress(const ivts_event_t *ev)
{
    s_update.report.status = ev->u.ota_progress.phase;
    s_update.report.progress = ev->u.ota_progress.pct;
    s_update.report.error = (uint8_t)ev->u.ota_progress.err;
    s_update.fw_report_needs_publish = true;
    if (ev->u.ota_progress.phase == IVTS_OTA_ST_REBOOTING)
    {
        s_update.is_job_active = false;
        s_update.has_confirm_ctx = true;
        s_update.reboot_at_ms = app_now() + OTA_REBOOT_DELAY_MS;
    }
    else if (ev->u.ota_progress.phase == IVTS_OTA_ST_FAILED)
    {
        s_update.is_job_active = false;
        s_update.has_confirm_ctx = ev->u.ota_progress.err == IVTS_OTA_E_SET_BOOT;
        s_update.awaiting_final_report_ack = true;
    }
}

/** @brief Mark the image valid or schedule a retry, then prepare its terminal report. */
static void accept_running_image(uint64_t uptime_ms)
{
    if (ota_mark_valid() == IVTS_OK)
    {
        s_update.awaiting_confirmation = false;
        s_update.awaiting_final_report_ack = s_update.confirm_ctx.job_id[0] != '\0';
        s_update.report.status = IVTS_OTA_ST_SUCCESS;
        s_update.report.progress = IVTS_OTA_PCT_DONE;
        if (s_update.intent.command_id[0] != '\0' && !s_update.awaiting_final_report_ack)
        {
            s_update.report = s_update.intent.report;
            s_update.report.status = IVTS_OTA_ST_FAILED;
            s_update.report.error = IVTS_OTA_E_INTERRUPTED;
            s_update.awaiting_final_report_ack = true;
        }
        (void)ivts_str_copy(s_update.report.current_version, sizeof s_update.report.current_version,
                            ota_running_version());
        (void)ivts_str_copy(s_update.report.partition, sizeof s_update.report.partition, ota_running_partition());
        s_update.fw_report_needs_publish = true;
        IVTS_LOGI(APP_TAG, "ota confirm result=valid version=%s uptime=%llums", ota_running_version(),
                  (unsigned long long)uptime_ms);
    }
    else
    {
        s_confirm_retry_at_ms = uptime_ms + OTA_MARK_VALID_RETRY_MS;
        IVTS_LOGW(APP_TAG, "ota confirm result=mark_valid_failed retry=%ums", (unsigned)OTA_MARK_VALID_RETRY_MS);
    }
}

/** @brief Request rollback on confirmation expiry and delay another attempt if it returns. */
static void rollback_running_image(uint64_t uptime_ms)
{
    IVTS_LOGE(APP_TAG, "ota confirm result=timeout action=rollback");
    (void)ota_rollback_and_reboot();
    s_confirm_retry_at_ms = uptime_ms + OTA_ROLLBACK_RETRY_MS;
}

void app_fw_update_confirm_tick(void)
{
    if (!s_update.awaiting_confirmation)
    {
        return;
    }
    uint64_t uptime = app_now();
    if (uptime < s_confirm_retry_at_ms)
    {
        return;
    }
    bool trusted;
    uint64_t now = app_clock_unix_ms_or_zero(&trusted);
    bool healthy = app_link_is_broker_up() && s_update.has_health_ack;
    switch (ivts_ota_confirm_decide(&s_update.confirm_ctx, healthy, now, trusted, uptime))
    {
    case IVTS_CONFIRM_ACCEPT:
        accept_running_image(uptime);
        break;
    case IVTS_CONFIRM_ROLLBACK:
        rollback_running_image(uptime);
        break;
    case IVTS_CONFIRM_WAIT:
        break;
    }
}

/** @brief Mark the current firmware report for another submission. */
static void on_report_failed(void) { s_update.fw_report_needs_publish = true; }

/** @brief Record successful firmware delivery as confirmation health evidence. */
static void confirm_health_from_report(void) { s_update.has_health_ack = true; }

/** @brief Make the pending update reboot eligible immediately after its report ACK. */
static void release_reboot_after_report(void) { s_update.reboot_at_ms = app_now(); }

/** @brief Retain the terminal identity before publishing, then retire records after PUBACK. */
static bool app_fw_update_service_final_report(void)
{
    bool has_intent = s_update.intent.command_id[0] != '\0';
    if (!s_update.final_report_acked)
    {
        if (!has_intent || s_update.intent.report.status != IVTS_OTA_ST_ASSIGNED)
        {
            return true;
        }
        ivts_ota_intent_t terminal = s_update.intent;
        terminal.report = s_update.report;
        terminal.boot_id = app_device_boot_id();
        terminal.seq = app_msg_seq_next();
        if (app_records_ota_intent_save(&terminal) != IVTS_OK)
        {
            return false;
        }
        s_update.intent = terminal;
        return true;
    }

    if (s_update.has_confirm_ctx)
    {
        const ivts_ota_confirm_ctx_t empty = {0};
        if (app_records_ota_confirm_ctx_save(&empty) != IVTS_OK)
        {
            return false;
        }
        s_update.has_confirm_ctx = false;
    }
    if (has_intent)
    {
        /* A reset can occur after acceptance but before the inbox checkpoints its receipt. */
        const ivts_ota_intent_t empty = {0};
        if (!s_retain_receipt(s_update.intent.command_id) || app_records_ota_intent_save(&empty) != IVTS_OK)
        {
            return false;
        }
        s_update.intent = empty;
    }
    s_update.awaiting_final_report_ack = false;
    s_update.final_report_acked = false;
    return true;
}

void app_fw_update_on_report_acked(bool ok)
{
    /* A newer pending report keeps an older ACK from releasing reboot or clearing retained context. */
    if (!ok)
    {
        on_report_failed();
    }
    else if (s_update.awaiting_confirmation)
    {
        confirm_health_from_report();
    }
    else if (!s_update.fw_report_needs_publish && s_update.reboot_at_ms != 0u)
    {
        release_reboot_after_report();
    }
    else if (!s_update.fw_report_needs_publish && s_update.awaiting_final_report_ack)
    {
        s_update.final_report_acked = true;
        s_update.nvs_retry_at_ms = 0;
    }
}

const char *app_fw_update_try_start(const char *command_id, const ivts_ota_cmd_t *cmd)
{
    if (strcmp(s_update.intent.command_id, command_id) == 0)
    {
        return NULL;
    }
    if (!cmd->force && strcmp(cmd->version, ota_running_version()) == 0)
    {
        return "already_running";
    }
    if (app_telemetry_view()->ignition != IVTS_IGN_OFF && !cmd->force)
    {
        return "unsafe_runtime_window";
    }
    if (app_fw_update_in_progress() || s_update.awaiting_final_report_ack || s_update.restore_deferred || ota_running())
    {
        return "ota_busy";
    }
    if (app_telemetry_view()->device_mv < app_device_config()->ota_min_battery_mv)
    {
        return "low_battery";
    }

    ivts_ota_intent_t intent = {0};
    (void)ivts_str_copy(intent.command_id, sizeof intent.command_id, command_id);
    (void)ivts_str_copy(intent.report.job_id, sizeof intent.report.job_id, cmd->job_id);
    (void)ivts_str_copy(intent.report.target_version, sizeof intent.report.target_version, cmd->version);
    if (app_records_ota_intent_save(&intent) != IVTS_OK)
    {
        return "persist_failed";
    }
    s_update.intent = intent;
    s_update.report = intent.report;
    (void)ivts_str_copy(s_update.report.current_version, sizeof s_update.report.current_version, ota_running_version());
    (void)ivts_str_copy(s_update.report.partition, sizeof s_update.report.partition, ota_running_partition());
    ivts_err_t e = ota_start(cmd, app_telemetry_view()->device_mv, app_device_config()->ota_min_battery_mv);
    s_update.is_job_active = e == IVTS_OK;
    if (e != IVTS_OK)
    {
        s_update.report.status = IVTS_OTA_ST_FAILED;
        s_update.report.error = IVTS_OTA_E_START;
        s_update.fw_report_needs_publish = true;
        s_update.awaiting_final_report_ack = true;
    }
    return NULL;
}

void app_fw_update_poll(uint64_t now_ms)
{
    ivts_event_t progress;
    if (ota_progress_take(&progress))
    {
        app_fw_update_on_progress(&progress);
    }
    if (now_ms >= s_update.nvs_retry_at_ms)
    {
        if ((s_update.restore_deferred && !app_fw_update_restore()) ||
            (s_update.awaiting_final_report_ack && !app_fw_update_service_final_report()))
        {
            s_update.nvs_retry_at_ms = now_ms + NVS_RETRY_MS;
        }
    }
    if (s_update.reboot_at_ms != 0u && now_ms >= s_update.reboot_at_ms && !app_device_local_service_active())
    {
        platform_restart("ota_reboot");
    }
}

bool app_fw_update_in_progress(void)
{
    return s_update.is_job_active || s_update.awaiting_confirmation || s_update.reboot_at_ms != 0u;
}

bool app_fw_update_blocks_restart(bool rollback)
{
    return s_update.is_job_active || (!rollback && s_update.awaiting_confirmation) || s_update.reboot_at_ms != 0u;
}

void app_fw_update_cancel_confirmation(void) { s_update.awaiting_confirmation = false; }

bool app_fw_update_prioritizes_report(void) { return s_update.reboot_at_ms != 0u || s_update.awaiting_confirmation; }

bool app_fw_update_report_needs_publish(void)
{
    return s_update.fw_report_needs_publish && !s_update.restore_deferred &&
           (!s_update.awaiting_final_report_ack || s_update.intent.command_id[0] == '\0' ||
            s_update.intent.report.status != IVTS_OTA_ST_ASSIGNED);
}

bool app_fw_update_report_identity(uint32_t *boot_id, uint32_t *seq)
{
    if (s_update.intent.command_id[0] == '\0' || s_update.intent.report.status == IVTS_OTA_ST_ASSIGNED)
    {
        return false;
    }
    *boot_id = s_update.intent.boot_id;
    *seq = s_update.intent.seq;
    return true;
}

const ivts_fw_status_t *app_fw_update_report(void) { return &s_update.report; }

void app_fw_update_report_sent(void) { s_update.fw_report_needs_publish = false; }

void app_fw_update_note_health_ack(void) { s_update.has_health_ack = true; }

ivts_err_t app_fw_update_prepare_boot(const ivts_ota_cmd_t *cmd, const char *partition)
{
    ivts_ota_confirm_ctx_t pending = {.pending = true, .timeout_s = cmd->confirm_timeout_s};
    bool trusted;
    uint64_t now = app_clock_unix_ms_or_zero(&trusted);
    /* Without trusted UTC at installation, the next boot can enforce the timeout using uptime. */
    if (trusted)
    {
        pending.deadline_unix_ms = now + (uint64_t)pending.timeout_s * 1000u;
    }
    (void)ivts_str_copy(pending.job_id, sizeof pending.job_id, cmd->job_id);
    (void)ivts_str_copy(pending.target_version, sizeof pending.target_version, cmd->version);
    (void)ivts_str_copy(pending.target_partition, sizeof pending.target_partition, partition);
    return app_records_ota_confirm_ctx_save(&pending);
}
