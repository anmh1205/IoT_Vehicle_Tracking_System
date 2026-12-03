/** @file config_portal.c
 * @brief Serialized maintenance and local configuration application on the app task.
 */
#include "sdkconfig.h"
#include "config/config_portal.h"
#if CONFIG_IVTS_PORTAL_ENABLE
#include "config/config_transaction.h"
#include "config_portal/config_portal.h"
#include "app_internal.h"
#include "board/board.h"
#include "command/command.h"
#include "device/device.h"
#include "fw/fw_update.h"
#include "session/telemetry.h"
#include "session/session_tracker.h"
#include "session/motion_alarm.h"
#include "publish/publish.h"
#include "storage/storage.h"
#include "modem/modem.h"
#include "obd/obd.h"
#include "ota/ota.h"
#include "platform/platform.h"
#include "platform/log.h"
#include "ivts_core/model/config_patch.h"
#include "ivts_core/payload/json_writer.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include <string.h>

#define PORTAL_IDLE_MS UINT64_C(300000)
#define PORTAL_TOTAL_MS UINT64_C(900000)
#define PORTAL_TRIAL_MS UINT64_C(300000)
static bool s_ready;
static bool s_requested;
static bool s_close;
static bool s_reboot;
static uint64_t s_opened_at;
static uint64_t s_request_deadline;
static uint64_t s_trial_deadline;
static uint64_t s_restart_at;
static uint64_t s_commit_retry_at;
static uint64_t s_cancel_retry_at;
static char s_revision[33];
static char s_last_policy_id[33];
static char s_reply[3073];
static config_portal_request_t s_request;

bool app_portal_identity_in_use(void)
{
    bool storage_unknown = false;
#if CONFIG_IVTS_SD_ENABLE
    storage_unknown = !storage_sd_ok();
#endif
    return storage_unknown || storage_queue_count() != 0u || storage_queue_has_unflushed_push() ||
           app_publisher_is_busy() || app_session_has_unsent_boundary() || app_session_active_id()->local_key != 0u ||
           app_alarm_has_unsent();
}

static bool identity_locked(void) { return app_device_config()->device_id[0] != '\0' && app_portal_identity_in_use(); }

bool app_portal_reserves_radio(void) { return s_requested || config_portal_is_running(); }

static bool configuration_available(void)
{
    return !app_fw_update_in_progress() && !ota_image_pending_verify() && !app_cmd_blocks_sleep();
}

static bool rollback_blocked(void)
{
    return app_config_txn_trial() && app_config_txn_identity_changed() && app_portal_identity_in_use();
}

static void random_id(char text[33])
{
    uint8_t bytes[16];
    static const char hex[] = "0123456789abcdef";
    esp_fill_random(bytes, sizeof bytes);
    for (size_t i = 0; i < sizeof bytes; i++)
    {
        text[2u * i] = hex[bytes[i] >> 4u];
        text[2u * i + 1u] = hex[bytes[i] & 15u];
    }
    text[32] = '\0';
}

void app_portal_request(void)
{
    if (s_ready && !s_requested && !config_portal_is_running() && !s_reboot)
    {
        s_requested = true;
        s_request_deadline = app_now() + PORTAL_IDLE_MS;
        app_device_set_maintenance_active(true);
        app_device_set_local_service_active(true);
    }
}

bool app_portal_busy(void)
{
    return (s_ready && board_setup_button_pending()) || s_requested || config_portal_is_running() ||
           app_config_txn_trial() || app_config_txn_state() == APP_CONFIG_TXN_STAGED ||
           app_config_txn_state() == APP_CONFIG_TXN_COMMITTING || app_config_txn_state() == APP_CONFIG_TXN_REVERTING ||
           s_reboot;
}

void app_portal_poll_button(void)
{
    if (board_setup_button_take_request())
    {
        app_portal_request();
    }
    app_device_set_maintenance_active(app_portal_busy() || app_config_txn_pending());
    app_device_set_local_service_active(app_portal_reserves_radio() || (s_ready && board_setup_button_pending()));
}

void app_portal_init(bool cold_boot)
{
    random_id(s_revision);
    s_trial_deadline = app_now() + PORTAL_TRIAL_MS;
    app_device_set_maintenance_active(app_config_txn_pending());
    /* Provision this separate record at manufacturing; credentials never enter normal config responses. */
    struct
    {
        char password[64];
        char setup_secret[65];
    } credentials = {0};
    if (storage_record_load("portal_setup", 1u, &credentials, sizeof credentials) != IVTS_OK)
    {
        IVTS_LOGW(APP_TAG, "portal disabled reason=setup_credentials_missing");
        return;
    }
    if (memchr(credentials.password, '\0', sizeof credentials.password) == NULL ||
        memchr(credentials.setup_secret, '\0', sizeof credentials.setup_secret) == NULL)
    {
        return;
    }
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK)
    {
        return;
    }
    char ssid[32];
    (void)snprintf(ssid, sizeof ssid, "IVTS-Setup-%02X%02X%02X", mac[3], mac[4], mac[5]);
    config_portal_cfg_t cfg = {
        .ssid = ssid, .password = credentials.password, .setup_secret = credentials.setup_secret};
    s_ready = config_portal_init(&cfg) == IVTS_OK;
    memset(&credentials, 0, sizeof credentials);
    if (s_ready && ((cold_boot && !app_device_is_provisioned()) || app_config_txn_trial()))
    {
        app_portal_request();
    }
}

static const char *state_name(void)
{
    static const char *const states[] = {"none", "staged", "trial", "committing", "committed", "reverted", "reverting"};
    unsigned state = (unsigned)app_config_txn_state();
    return state < sizeof states / sizeof states[0] ? states[state] : "fault";
}

static void transaction_json(ivts_jw_t *w, uint64_t now)
{
    ivts_jw_str(w, "transaction_id", app_config_txn_id());
    ivts_jw_str(w, "state", state_name());
    ivts_jw_bool(w, "broker_connected", app_link_is_broker_up());
    ivts_jw_bool(w, "confirmed_locally", app_config_txn_state() == APP_CONFIG_TXN_COMMITTED);
    ivts_jw_bool(w, "can_confirm", app_config_txn_trial());
    bool blocked = rollback_blocked();
    ivts_jw_bool(w, "rollback_blocked", blocked);
    if (blocked)
    {
        ivts_jw_str(w, "error", "identity_data_pending");
    }
    ivts_jw_uint(w, "remaining_ms", app_config_txn_trial() && now < s_trial_deadline ? s_trial_deadline - now : 0u);
}

static void config_json(ivts_jw_t *w)
{
    const ivts_config_t *c = app_device_config();
    ivts_jw_str(w, "revision", s_revision);
    ivts_jw_bool(w, "auth_token_set", c->auth_token[0] != '\0');
    ivts_jw_bool(w, "mqtt_password_set", c->mqtt_password[0] != '\0');
    ivts_jw_bool(w, "identity_locked", identity_locked());
    ivts_jw_uint(w, "unassigned_record_count", c->device_id[0] == '\0' ? storage_queue_count() : 0u);
    ivts_jw_str(w, "pending_transaction_id", app_config_txn_pending() ? app_config_txn_id() : "");
    ivts_jw_str(w, "transaction_state", state_name());
    ivts_jw_bool(w, "configuration_locked", !configuration_available());
    ivts_jw_obj_begin(w, "config");
#define TEXT(field) ivts_jw_str(w, #field, c->field)
#define NUMBER(field) ivts_jw_uint(w, #field, c->field)
#define FLAG(field) ivts_jw_bool(w, #field, c->field)
    TEXT(device_id);
    TEXT(mqtt_host);
    TEXT(mqtt_username);
    TEXT(apn);
    TEXT(obd_ble_addr);
    NUMBER(mqtt_port);
    NUMBER(tracking_interval_ms);
    NUMBER(heartbeat_interval_s);
    NUMBER(alarm_interval_s);
    NUMBER(ignition_off_hold_ms);
    NUMBER(alarm_timeout_s);
    NUMBER(ota_min_battery_mv);
    NUMBER(ignition_adc_threshold_mv);
    FLAG(sleep_enabled);
    FLAG(imu_wakeup_enabled);
#undef TEXT
#undef NUMBER
#undef FLAG
    ivts_jw_obj_end(w);
}

static void status_json(ivts_jw_t *w, uint64_t now)
{
    const ivts_telemetry_t *t = app_telemetry_view();
    ivts_jw_str(w, "firmware", ota_running_version());
    ivts_jw_uint(w, "uptime_ms", now);
    ivts_jw_bool(w, "provisioned", app_device_is_provisioned());
    ivts_jw_str(w, "pending_transaction_id", app_config_txn_pending() ? app_config_txn_id() : "");
    ivts_jw_str(w, "transaction_state", state_name());
    ivts_jw_bool(w, "configuration_locked", !configuration_available());
    ivts_jw_uint(w, "portal_remaining_ms",
                 now < s_opened_at + PORTAL_TOTAL_MS ? s_opened_at + PORTAL_TOTAL_MS - now : 0u);
    ivts_jw_uint(w, "ignition", (unsigned)t->ignition);
    ivts_jw_uint(w, "motion", (unsigned)t->motion);
    ivts_jw_uint(w, "vehicle_mv", t->vehicle_mv);
    ivts_jw_uint(w, "device_mv", t->device_mv);
    ivts_jw_bool(w, "broker_connected", app_link_is_broker_up());
    ivts_jw_bool(w, "gnss_fix", t->gnss.fix_valid);
    ivts_jw_bool(w, "obd_connected", t->obd_ble_connected);
    ivts_jw_bool(w, "sd_ok", storage_sd_ok());
    ivts_jw_uint(w, "queue_pending", storage_queue_count());
    ivts_jw_uint(w, "heap_free_bytes", heap_caps_get_free_size(MALLOC_CAP_8BIT));
    ivts_jw_uint(w, "heap_min_bytes", heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
}

static const char *patch_request(ivts_config_t *candidate, bool *restart, bool *obd)
{
    ivts_jtok_t tokens[96];
    int n = ivts_json_parse(s_request.body, strlen(s_request.body), tokens, 96u, 2u);
    if (n <= 0 || tokens[0].type != IVTS_JT_OBJ || (tokens[0].size != 2u && tokens[0].size != 3u))
    {
        return "malformed";
    }
    ivts_json_obj_t root = {s_request.body, tokens, n, 0};
    char revision[33];
    if (!ivts_json_obj_get_str(&root, "expected_revision", revision, sizeof revision) ||
        strcmp(revision, s_revision) != 0)
    {
        return "revision_conflict";
    }
    int index = ivts_json_find(root.text, tokens, n, 0, "config");
    ivts_json_obj_t patch = {root.text, tokens, n, index};
    bool adopt = false;
    if (tokens[0].size == 3u && !ivts_json_obj_get_bool(&root, "adopt_unassigned_records", &adopt))
    {
        return "malformed";
    }
    const ivts_config_t *base = app_device_config();
    bool locked = identity_locked();
    const char *error = ivts_config_patch(base, &patch, locked, candidate, restart, obd);
    if (error == NULL && base->device_id[0] == '\0' && storage_queue_count() != 0u && !adopt)
    {
        return "unassigned_backlog_requires_adoption";
    }
    return error;
}

static void handle_request(uint64_t now)
{
    if (!config_portal_take_request(&s_request))
    {
        return;
    }
    ivts_jw_t w;
    ivts_jw_init(&w, s_reply, sizeof s_reply);
    ivts_jw_obj_begin(&w, NULL);
    int status = 200;
    const char *error = NULL;
    bool mutation = s_request.operation == CONFIG_PORTAL_VALIDATE || s_request.operation == CONFIG_PORTAL_STAGE ||
                    s_request.operation == CONFIG_PORTAL_CONFIRM || s_request.operation == CONFIG_PORTAL_CANCEL;
    if (mutation && !configuration_available())
    {
        status = 423;
        error = "configuration_busy";
    }
    else if (s_request.operation == CONFIG_PORTAL_STATUS)
    {
        status_json(&w, now);
    }
    else if (s_request.operation == CONFIG_PORTAL_CONFIG)
    {
        config_json(&w);
    }
    else if (s_request.operation == CONFIG_PORTAL_TRANSACTION)
    {
        if (s_last_policy_id[0] != '\0' && strcmp(s_request.transaction_id, s_last_policy_id) == 0)
        {
            ivts_jw_str(&w, "transaction_id", s_last_policy_id);
            ivts_jw_str(&w, "state", "committed");
        }
        else if (strcmp(s_request.transaction_id, app_config_txn_id()) != 0)
        {
            error = "transaction_not_found";
            status = 404;
        }
        else
        {
            transaction_json(&w, now);
        }
    }
    else if (s_request.operation == CONFIG_PORTAL_CLOSE)
    {
        if (app_config_txn_pending() || s_reboot)
        {
            error = "transaction_pending";
            status = 409;
        }
        else
        {
            s_close = true;
            ivts_jw_bool(&w, "closed", true);
        }
    }
    else if (s_request.operation == CONFIG_PORTAL_CONFIRM || s_request.operation == CONFIG_PORTAL_CANCEL)
    {
        if (s_reboot)
        {
            error = "restart_pending";
            status = 409;
        }
        else if (strcmp(s_request.transaction_id, app_config_txn_id()) != 0)
        {
            error = "transaction_not_found";
            status = 404;
        }
        else
        {
            bool cancel = s_request.operation == CONFIG_PORTAL_CANCEL;
            bool blocked = cancel && rollback_blocked();
            ivts_err_t result = cancel ? app_config_txn_cancel(app_portal_identity_in_use()) : app_config_txn_confirm();
            if (result != IVTS_OK)
            {
                error = blocked ? "identity_data_pending" : "persist_failed";
                status = blocked ? 409 : 503;
            }
            else
            {
                random_id(s_revision);
                if (cancel)
                {
                    s_reboot = true;
                    s_restart_at = now + 2500u;
                }
                transaction_json(&w, now);
            }
        }
    }
    else
    {
        ivts_config_t candidate;
        bool restart = false, obd = false;
        if (app_config_txn_pending() || s_reboot)
        {
            error = "transaction_pending";
            status = 409;
        }
        else
        {
            error = patch_request(&candidate, &restart, &obd);
        }
        if (error != NULL && status == 200)
        {
            status = strcmp(error, "revision_conflict") == 0 ? 409 : 422;
        }
        if (error == NULL && s_request.operation == CONFIG_PORTAL_VALIDATE)
        {
            ivts_jw_bool(&w, "valid", true);
            ivts_jw_bool(&w, "requires_reboot", restart || obd);
            ivts_jw_bool(&w, "requires_obd_restart", obd);
        }
        else if (error == NULL)
        {
            char id[33];
            random_id(id);
            if (restart || obd)
            {
                ivts_err_t staged = app_config_txn_stage(app_device_config(), &candidate, id);
                bool recovered =
                    app_config_txn_state() == APP_CONFIG_TXN_STAGED && strcmp(app_config_txn_id(), id) == 0;
                if (staged != IVTS_OK && !recovered)
                {
                    error = "persist_failed";
                    status = 503;
                }
                else
                {
                    s_reboot = true;
                    s_restart_at = now + 2500u;
                    status = 202;
                    transaction_json(&w, now);
                }
            }
            else if (storage_config_save(&candidate) != IVTS_OK)
            {
                error = "persist_failed";
                status = 503;
            }
            else
            {
                app_device_set_config(&candidate);
                random_id(s_revision);
                memcpy(s_last_policy_id, id, sizeof id);
                ivts_jw_str(&w, "transaction_id", id);
                ivts_jw_str(&w, "state", "committed");
            }
            ivts_jw_bool(&w, "requires_reboot", restart || obd);
        }
    }
    if (error != NULL)
    {
        ivts_jw_str(&w, "error", error);
    }
    ivts_jw_obj_end(&w);
    if (ivts_jw_finish(&w, NULL) != IVTS_OK)
    {
        (void)snprintf(s_reply, sizeof s_reply, "{\"error\":\"response_too_large\"}");
        status = 500;
    }
    config_portal_respond(s_request.ticket, status, s_reply);
    memset(&s_request, 0, sizeof s_request);
}

void app_portal_tick(uint64_t now, ivts_ignition_t ignition)
{
    (void)ignition; /* Physical maintenance entry is available in every operating mode. */
    bool safe = configuration_available();
    if (s_requested && now >= s_request_deadline)
    {
        s_requested = false;
    }
    if (s_ready && s_requested)
    {
        (void)obd_stop();
        if (obd_is_stopped())
        {
            if (config_portal_start() == IVTS_OK)
            {
                s_opened_at = now;
            }
            s_requested = false;
        }
    }
    if (config_portal_is_running())
    {
        if (s_close || config_portal_is_stopping() || now >= s_opened_at + PORTAL_TOTAL_MS ||
            now >= config_portal_last_activity_ms() + PORTAL_IDLE_MS)
        {
            s_close = config_portal_stop() != IVTS_OK;
        }
        else
        {
            handle_request(now);
        }
    }
    if (safe && app_config_txn_state() == APP_CONFIG_TXN_COMMITTING && now >= s_commit_retry_at)
    {
        if (app_config_txn_confirm() == IVTS_OK)
        {
            s_reboot = true;
            s_restart_at = now + 2500u;
        }
        s_commit_retry_at = now + 5000u;
    }
    if (app_config_txn_trial() && now >= s_trial_deadline && safe && now >= s_cancel_retry_at)
    {
        if (app_config_txn_cancel(app_portal_identity_in_use()) == IVTS_OK)
        {
            s_reboot = true;
            s_restart_at = now + 2500u;
        }
        s_cancel_retry_at = now + 5000u;
    }
    if (s_reboot && safe && now >= s_restart_at && !storage_queue_has_unflushed_push() && !app_cmd_pending() &&
        !app_publisher_is_busy())
    {
        (void)config_portal_stop();
        platform_restart("portal_config");
    }
    app_device_set_maintenance_active(app_portal_busy() || app_config_txn_pending());
    app_device_set_local_service_active(app_portal_reserves_radio() || (s_ready && board_setup_button_pending()));
}
#else
void app_portal_init(bool cold_boot) { (void)cold_boot; }
void app_portal_tick(uint64_t now_ms, ivts_ignition_t ignition)
{
    (void)now_ms;
    (void)ignition;
}
void app_portal_request(void) {}
void app_portal_poll_button(void) {}
bool app_portal_busy(void) { return false; }
bool app_portal_reserves_radio(void) { return false; }
bool app_portal_identity_in_use(void) { return false; }
#endif
