/**
 * @file portal_runtime_fixture.c
 * @brief Exercise the real local portal controller and durable transaction service.
 *
 * Isolated synchronous adapters model the app-task mailbox and flash outcomes. No Wi-Fi,
 * credentials, data or existing device is accessed. Each scenario runs in a fresh process.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "config/config_portal.h"
#include "config/config_transaction.h"
#include "config_portal/config_portal.h"
#include "device/device.h"
#include "session/telemetry.h"
#include "session/session_tracker.h"
#include "session/motion_alarm.h"
#include "storage/storage.h"
#include "obd/obd.h"
#include "ota/ota.h"
#include "esp_mac.h"
#include "ivts_core/payload/json_fields.h"
#include "ivts_core/fsm/fsm.h"

static ivts_config_t s_config;
static ivts_config_t s_active;
static ivts_telemetry_t s_telemetry;
static ivts_session_id_t s_session;
static uint64_t s_now = 1000u;
static bool s_provisioned = true;
static bool s_maintenance;
static bool s_local_service;
static bool s_setup_present = true;
static ivts_err_t s_adapter_init_result;
static bool s_running;
static uint64_t s_activity;
static bool s_obd_stopped = true;
static bool s_ota_busy;
static bool s_pending_image;
static bool s_command_blocks;
static bool s_command_pending;
static bool s_button_held;
static bool s_button_qualified;
static ivts_ignition_t s_request_ignition = IVTS_IGN_OFF;
static bool s_unflushed;
static bool s_publisher_busy;
static bool s_fail_config;
static bool s_fail_record;
static bool s_sd_ok = true;
static unsigned s_record_attempts;
static bool s_ambiguous_record;
static int s_ambiguous_phase = -1;
static uint32_t s_queue_count;
static unsigned s_starts;
static unsigned s_stops;
static unsigned s_obd_stops;
static unsigned s_config_writes;
static unsigned s_config_attempts;
static unsigned s_restarts;
static unsigned s_random_counter;
static unsigned char s_ledger[STORAGE_RECORD_PAYLOAD_MAX];
static size_t s_ledger_length;
static uint16_t s_ledger_version;
static config_portal_request_t s_mailbox;
static bool s_mailbox_pending;
static uint32_t s_next_ticket;
static char s_response[CONFIG_PORTAL_RESPONSE_MAX + 1u];
static int s_status;

uint64_t app_now(void) { return s_now; }
bool board_setup_button_pending(void) { return s_button_held || s_button_qualified; }
bool board_setup_button_take_request(void)
{
    bool request = s_button_qualified;
    s_button_qualified = false;
    return request;
}
const ivts_config_t *app_device_config(void) { return &s_config; }
void app_device_set_config(const ivts_config_t *config) { s_config = *config; }
bool app_device_is_provisioned(void) { return s_provisioned; }
bool app_link_is_broker_up(void) { return false; }
void app_device_set_maintenance_active(bool active) { s_maintenance = active; }
bool app_device_maintenance_active(void) { return s_maintenance; }
bool app_device_local_service_active(void) { return s_local_service; }
void app_device_set_local_service_active(bool active) { s_local_service = active; }
const ivts_telemetry_t *app_telemetry_view(void) { return &s_telemetry; }
bool app_fw_update_in_progress(void) { return s_ota_busy; }
bool ota_image_pending_verify(void) { return s_pending_image; }
const char *ota_running_version(void) { return "fixture-firmware"; }
bool app_cmd_blocks_sleep(void) { return s_command_blocks; }
bool app_cmd_pending(void) { return s_command_pending; }
bool app_publisher_is_busy(void) { return s_publisher_busy; }
bool app_session_has_unsent_boundary(void) { return false; }
const ivts_session_id_t *app_session_active_id(void) { return &s_session; }
bool app_alarm_has_unsent(void) { return false; }
uint32_t storage_queue_count(void) { return s_queue_count; }
bool storage_queue_has_unflushed_push(void) { return s_unflushed; }
bool storage_sd_ok(void) { return s_sd_ok; }
ivts_err_t obd_stop(void)
{
    s_obd_stops++;
    return IVTS_OK;
}
bool obd_is_stopped(void) { return s_obd_stopped; }

void platform_restart(const char *reason)
{
    assert(strcmp(reason, "portal_config") == 0);
    s_restarts++;
}

void esp_fill_random(void *buffer, size_t length)
{
    unsigned char *bytes = buffer;
    s_random_counter++;
    for (size_t i = 0; i < length; i++)
    {
        bytes[i] = (unsigned char)(s_random_counter + (unsigned)i);
    }
}

esp_err_t esp_read_mac(uint8_t *mac, int kind)
{
    assert(kind == ESP_MAC_WIFI_SOFTAP);
    static const uint8_t fixture_mac[6] = {0x02u, 0u, 0u, 0x12u, 0x34u, 0x56u};
    memcpy(mac, fixture_mac, sizeof fixture_mac);
    return ESP_OK;
}

ivts_err_t storage_record_load(const char *key, uint16_t version, void *buffer, size_t length)
{
    if (strcmp(key, "portal_setup") == 0)
    {
        if (!s_setup_present)
        {
            return IVTS_ERR_NOT_FOUND;
        }
        struct
        {
            char password[64];
            char setup_secret[65];
        } setup = {.password = "unique-fixture-wifi", .setup_secret = "unique-fixture-admin-secret"};
        assert(version == 1u && length == sizeof setup);
        memcpy(buffer, &setup, sizeof setup);
        return IVTS_OK;
    }
    assert(strcmp(key, "cfg_trial") == 0);
    if (s_ledger_length == 0u)
    {
        return IVTS_ERR_NOT_FOUND;
    }
    if (version != s_ledger_version || length != s_ledger_length)
    {
        return IVTS_ERR_VERSION;
    }
    memcpy(buffer, s_ledger, length);
    return IVTS_OK;
}

ivts_err_t storage_record_save(const char *key, uint16_t version, const void *buffer, size_t length)
{
    assert(strcmp(key, "cfg_trial") == 0 && length <= sizeof s_ledger);
    s_record_attempts++;
    if (s_fail_record)
    {
        return IVTS_ERR_IO;
    }
    memcpy(s_ledger, buffer, length);
    s_ledger_length = length;
    s_ledger_version = version;
    if (s_ambiguous_record || (int)*(const unsigned char *)buffer == s_ambiguous_phase)
    {
        s_ambiguous_record = false;
        s_ambiguous_phase = -1;
        return IVTS_ERR_IO;
    }
    return IVTS_OK;
}

ivts_err_t storage_config_save(const ivts_config_t *config)
{
    assert(ivts_config_validate(config, NULL, 0) == 0u);
    s_config_attempts++;
    if (s_fail_config)
    {
        return IVTS_ERR_IO;
    }
    s_active = *config;
    s_config_writes++;
    return IVTS_OK;
}

ivts_err_t config_portal_init(const config_portal_cfg_t *config)
{
    assert(strcmp(config->ssid, "IVTS-Setup-123456") == 0);
    assert(strcmp(config->password, "unique-fixture-wifi") == 0);
    assert(strcmp(config->setup_secret, "unique-fixture-admin-secret") == 0);
    return s_adapter_init_result;
}

ivts_err_t config_portal_start(void)
{
    s_starts++;
    s_running = true;
    s_activity = s_now;
    return IVTS_OK;
}

ivts_err_t config_portal_stop(void)
{
    if (s_running)
    {
        s_stops++;
    }
    s_running = false;
    return IVTS_OK;
}

bool config_portal_is_running(void) { return s_running; }
bool config_portal_is_stopping(void) { return false; }
uint64_t config_portal_last_activity_ms(void) { return s_activity; }

bool config_portal_take_request(config_portal_request_t *request)
{
    if (!s_mailbox_pending)
    {
        return false;
    }
    *request = s_mailbox;
    s_mailbox_pending = false;
    return true;
}

void config_portal_respond(uint32_t ticket, int status, const char *json)
{
    assert(ticket == s_mailbox.ticket && strlen(json) <= CONFIG_PORTAL_RESPONSE_MAX);
    s_status = status;
    strcpy(s_response, json);
}

static void tick(ivts_ignition_t ignition)
{
    s_telemetry.ignition = ignition;
    app_portal_tick(s_now, ignition);
}

static void setup(void)
{
    ivts_config_defaults(&s_config);
    strcpy(s_config.device_id, "fixture-1");
    strcpy(s_config.auth_token, "private-fixture-auth-token");
    strcpy(s_config.mqtt_host, "broker.example");
    strcpy(s_config.mqtt_username, "fixture-user");
    strcpy(s_config.mqtt_password, "private-fixture-mqtt-password");
    strcpy(s_config.apn, "internet");
    s_config.mqtt_port = 8883u;
    s_active = s_config;
    assert(ivts_config_validate(&s_config, NULL, 0) == 0u);
    assert(app_config_txn_boot(&s_config, false) == IVTS_ERR_NOT_FOUND);
    s_telemetry.ignition = IVTS_IGN_OFF;
    s_telemetry.motion = IVTS_MOTION_STATIONARY;
    s_telemetry.vehicle_mv = 12000u;
    s_telemetry.device_mv = 4100u;
}

static void open_portal(void)
{
    app_portal_init(true);
    app_portal_request();
    tick(IVTS_IGN_OFF);
    assert(s_running && app_portal_busy());
}

static void request(config_portal_operation_t operation, const char *body, const char *id)
{
    memset(&s_mailbox, 0, sizeof s_mailbox);
    s_mailbox.ticket = ++s_next_ticket;
    s_mailbox.operation = operation;
    if (body != NULL)
    {
        assert(strlen(body) <= CONFIG_PORTAL_BODY_MAX);
        strcpy(s_mailbox.body, body);
    }
    if (id != NULL)
    {
        assert(strlen(id) < sizeof s_mailbox.transaction_id);
        strcpy(s_mailbox.transaction_id, id);
    }
    s_mailbox_pending = true;
    s_activity = s_now;
    s_status = 0;
    s_response[0] = '\0';
    tick(s_request_ignition);
    assert(s_status != 0 && !s_mailbox_pending);
}

static void response_text(const char *key, char *text, size_t capacity)
{
    ivts_jtok_t tokens[96];
    int count = ivts_json_parse(s_response, strlen(s_response), tokens, 96u, 3u);
    assert(count > 0);
    ivts_json_obj_t object = {s_response, tokens, count, 0};
    assert(ivts_json_obj_get_str(&object, key, text, capacity));
}

static void revision(char text[33])
{
    request(CONFIG_PORTAL_CONFIG, NULL, NULL);
    assert(s_status == 200);
    response_text("revision", text, 33u);
}

static void patch(config_portal_operation_t operation, const char *version, const char *config)
{
    char body[1024];
    (void)snprintf(body, sizeof body, "{\"expected_revision\":\"%s\",\"config\":%s}", version, config);
    request(operation, body, NULL);
}

static void trial_boot(void)
{
    ivts_config_t candidate = s_config;
    strcpy(candidate.mqtt_host, "candidate.example");
    assert(app_config_txn_stage(&s_config, &candidate, "local-trial") == IVTS_OK);
    s_config = s_active;
    assert(app_config_txn_boot(&s_config, false) == IVTS_OK && app_config_txn_trial());
    assert(strcmp(s_active.mqtt_host, "broker.example") == 0);
}

static void lifecycle(void)
{
    app_portal_init(true);
    assert(!app_portal_busy() && !s_running);
    app_portal_request();
    assert(s_maintenance);
    assert(app_portal_reserves_radio());
    s_obd_stopped = false;
    tick(IVTS_IGN_UNKNOWN);
    tick(IVTS_IGN_ON);
    assert(s_starts == 0u);
    tick(IVTS_IGN_OFF);
    assert(s_obd_stops == 3u && s_starts == 0u);
    s_obd_stopped = true;
    s_ota_busy = true;
    tick(IVTS_IGN_ON);
    assert(s_starts == 1u && s_maintenance);
    s_ota_busy = false;
    s_pending_image = true;
    tick(IVTS_IGN_ON);
    assert(s_starts == 1u && s_stops == 0u);
    s_pending_image = false;
    tick(IVTS_IGN_UNKNOWN);
    assert(s_starts == 1u && app_portal_busy());
    tick(IVTS_IGN_OFF);
    assert(s_stops == 0u && s_maintenance);
}

static void repeated_activation(void)
{
    open_portal();
    for (unsigned index = 0; index < 10u; index++)
    {
        app_portal_request();
        tick(IVTS_IGN_OFF);
    }
    assert(s_starts == 1u);
    tick(IVTS_IGN_ON);
    assert(s_stops == 0u && app_portal_busy());
    tick(IVTS_IGN_OFF);
    assert(s_starts == 1u);
}

static void physical_entry(int state, int ignition)
{
    assert(state >= 0 && state < IVTS_ST_COUNT);
    assert(ignition >= 0 && ignition <= IVTS_IGN_ON);
    ivts_ignition_t ign = (ivts_ignition_t)ignition;
    app_portal_init(false);
    s_button_held = true;
    app_portal_poll_button();
    assert(s_maintenance && !app_portal_reserves_radio());
    tick(ign);
    assert(!s_running && s_starts == 0u);
    s_button_qualified = true;
    app_portal_poll_button();
    assert(app_portal_reserves_radio());
    tick(ign);
    assert(s_running && s_starts == 1u && s_maintenance);
    const ivts_fsm_cfg_t policy = {.tracking_ms = 1000u,
                                   .alarm_ms = 3000u,
                                   .alarm_timeout_ms = 300000u,
                                   .heartbeat_s = 60u,
                                   .status_ms = 60000u,
                                   .check_ign_max_ms = 5000u,
                                   .parked_settle_ms = 20000u,
                                   .awake_max_ms = 90000u,
                                   .sleep_enabled = true};
    ivts_fsm_t fsm = {.state = (ivts_fsm_state_t)state, .sleep_mode = IVTS_SLEEP_FAKE};
    ivts_fsm_in_t input = {.now = 100000u,
                           .ignition = ign,
                           .motion = IVTS_MOTION_STATIONARY,
                           .link_up = true,
                           .publish_idle = true,
                           .maintenance_active = app_portal_busy()};
    ivts_fsm_out_t output;
    ivts_fsm_step(&fsm, &policy, &input, &output);
    assert((output.actions & IVTS_ACT_SLEEP) == 0u);
    if (state == IVTS_ST_SLEEP)
    {
        assert(fsm.state == IVTS_ST_CHECK_IGN && (output.actions & IVTS_ACT_WAKE) != 0u);
    }
    s_button_held = false;
    app_portal_poll_button();
    tick(IVTS_IGN_ON);
    tick(IVTS_IGN_UNKNOWN);
    tick(IVTS_IGN_OFF);
    assert(s_stops == 0u && s_starts == 1u);
    s_request_ignition = ign;
    char current_revision[33];
    revision(current_revision);
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"heartbeat_interval_s\":300}");
    assert(s_status == 200 && s_config_writes == 1u && s_telemetry.ignition == ign);
}

static void unqualified_input(void)
{
    app_portal_init(false);
    s_button_held = true;
    app_portal_poll_button();
    tick(IVTS_IGN_ON);
    assert(s_maintenance && s_local_service && !s_running);
    s_button_held = false;
    app_portal_poll_button();
    tick(IVTS_IGN_ON);
    assert(!s_maintenance && !s_local_service && !s_running);
    s_button_qualified = true; /* A full hold remains qualified if released before the app polls. */
    app_portal_poll_button();
    tick(IVTS_IGN_ON);
    assert(s_running && s_starts == 1u);
}

static void firmware_overlap_expiry(void)
{
    trial_boot();
    open_portal();
    s_ota_busy = true;
    tick(IVTS_IGN_ON);
    assert(s_running && s_local_service);
    s_now += 900001u;
    tick(IVTS_IGN_ON);
    assert(!s_running && !s_local_service && s_maintenance);
    assert(app_config_txn_trial() && s_config_writes == 0u);
}

static void entry_during_firmware_work(int reason, bool trial)
{
    if (trial)
    {
        trial_boot();
    }
    s_ota_busy = reason == 0;
    s_pending_image = reason == 1;
    s_command_blocks = reason == 2;
    open_portal();
    char current_revision[33];
    revision(current_revision);
    tick(IVTS_IGN_ON);
    assert(s_running && s_stops == 0u);
    request(CONFIG_PORTAL_CONFIG, NULL, NULL);
    assert(s_status == 200 && strstr(s_response, "\"configuration_locked\":true") != NULL);
    request(CONFIG_PORTAL_STATUS, NULL, NULL);
    assert(s_status == 200);
    unsigned writes = s_record_attempts;
    patch(CONFIG_PORTAL_VALIDATE, current_revision, "{\"heartbeat_interval_s\":300}");
    assert(s_status == 423 && strstr(s_response, "configuration_busy") != NULL);
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"heartbeat_interval_s\":300}");
    assert(s_status == 423);
    request(CONFIG_PORTAL_CONFIRM, NULL, "local-trial");
    assert(s_status == 423);
    request(CONFIG_PORTAL_CANCEL, NULL, "local-trial");
    assert(s_status == 423 && s_config_writes == 0u && s_record_attempts == writes);
    if (!trial)
    {
        request(CONFIG_PORTAL_CLOSE, NULL, NULL);
        assert(s_status == 200);
        tick(IVTS_IGN_ON);
        assert(!s_running && !s_local_service && !s_maintenance);
    }
    s_ota_busy = s_pending_image = s_command_blocks = false;
    if (trial)
    {
        request(CONFIG_PORTAL_CONFIRM, NULL, "local-trial");
        assert(s_status == 200 && app_config_txn_state() == APP_CONFIG_TXN_COMMITTED);
    }
    else
    {
        app_portal_request();
        tick(IVTS_IGN_ON);
        assert(s_running && s_starts == 2u);
        patch(CONFIG_PORTAL_STAGE, current_revision, "{\"heartbeat_interval_s\":300}");
        assert(s_status == 200 && s_config_writes == 1u);
        request(CONFIG_PORTAL_CLOSE, NULL, NULL);
        assert(s_status == 200);
        tick(IVTS_IGN_ON);
        assert(!s_running && !s_maintenance);
    }
}

static void redaction(void)
{
    open_portal();
    request(CONFIG_PORTAL_CONFIG, NULL, NULL);
    assert(s_status == 200);
    assert(strstr(s_response, "private-fixture-auth-token") == NULL);
    assert(strstr(s_response, "private-fixture-mqtt-password") == NULL);
    assert(strstr(s_response, "unique-fixture") == NULL);
    assert(strstr(s_response, "\"auth_token_set\":true") != NULL);
    assert(strstr(s_response, "\"mqtt_password_set\":true") != NULL);
    assert(strstr(s_response, "\"identity_locked\":false") != NULL);
    request(CONFIG_PORTAL_STATUS, NULL, NULL);
    assert(s_status == 200 && strstr(s_response, "private-fixture") == NULL);
    assert(strstr(s_response, "fixture-firmware") != NULL);
}

static void revision_conflict(void)
{
    open_portal();
    char old_revision[33];
    revision(old_revision);
    patch(CONFIG_PORTAL_STAGE, "stale", "{\"heartbeat_interval_s\":300}");
    assert(s_status == 409 && s_config_writes == 0u);
    patch(CONFIG_PORTAL_VALIDATE, old_revision, "{\"heartbeat_interval_s\":300}");
    assert(s_status == 200 && s_config_writes == 0u && s_config.heartbeat_interval_s == 120u);
    patch(CONFIG_PORTAL_STAGE, old_revision, "{\"heartbeat_interval_s\":300}");
    assert(s_status == 200 && s_config_writes == 1u && s_config.heartbeat_interval_s == 300u);
    char id[33];
    response_text("transaction_id", id, sizeof id);
    request(CONFIG_PORTAL_TRANSACTION, NULL, id);
    assert(s_status == 200 && strstr(s_response, "committed") != NULL);
    request(CONFIG_PORTAL_TRANSACTION, NULL, "different-id");
    assert(s_status == 404);
    patch(CONFIG_PORTAL_STAGE, old_revision, "{\"heartbeat_interval_s\":400}");
    assert(s_status == 409 && s_config.heartbeat_interval_s == 300u && s_config_writes == 1u);
}

static void stage_and_reboot(void)
{
    open_portal();
    char current_revision[33];
    revision(current_revision);
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"mqtt_host\":\"candidate.example\"}");
    assert(s_status == 202 && app_config_txn_state() == APP_CONFIG_TXN_STAGED);
    assert(s_config_writes == 0u && strcmp(s_config.mqtt_host, "broker.example") == 0);
    request(CONFIG_PORTAL_CONFIRM, NULL, "wrong-id");
    assert(s_status == 409 && s_config_writes == 0u);
    s_now += 3000u;
    s_unflushed = true;
    tick(IVTS_IGN_OFF);
    assert(s_restarts == 0u);
    s_unflushed = false;
    s_command_pending = true;
    tick(IVTS_IGN_OFF);
    assert(s_restarts == 0u);
    s_command_pending = false;
    s_publisher_busy = true;
    tick(IVTS_IGN_OFF);
    assert(s_restarts == 0u);
    s_publisher_busy = false;
    s_ota_busy = true;
    tick(IVTS_IGN_ON);
    assert(s_restarts == 0u);
    s_ota_busy = false;
    tick(IVTS_IGN_UNKNOWN);
    assert(s_restarts == 1u);
}

static void manual_confirmation(void)
{
    trial_boot();
    open_portal();
    request(CONFIG_PORTAL_CONFIRM, NULL, "wrong-id");
    assert(s_status == 404 && app_config_txn_trial());
    request(CONFIG_PORTAL_CONFIRM, NULL, "local-trial");
    assert(s_status == 200 && app_config_txn_state() == APP_CONFIG_TXN_COMMITTED);
    assert(s_config_writes == 1u && strcmp(s_active.mqtt_host, "candidate.example") == 0);
    request(CONFIG_PORTAL_CONFIRM, NULL, "local-trial");
    assert(s_status == 200 && s_config_writes == 1u);
}

static void cancel_restart_race(void)
{
    trial_boot();
    open_portal();
    char current_revision[33];
    revision(current_revision);
    request(CONFIG_PORTAL_CLOSE, NULL, NULL);
    assert(s_status == 409 && s_running);
    request(CONFIG_PORTAL_CANCEL, NULL, "local-trial");
    assert(s_status == 200 && app_config_txn_state() == APP_CONFIG_TXN_REVERTING);
    assert(strcmp(s_active.mqtt_host, "broker.example") == 0);
    revision(current_revision);
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"heartbeat_interval_s\":300}");
    assert(s_status == 409 && s_config_writes == 0u);
    s_now += 3000u;
    tick(IVTS_IGN_OFF);
    assert(s_restarts == 1u && strcmp(s_active.mqtt_host, "broker.example") == 0);
}

static void trial_timeout(unsigned failure)
{
    trial_boot();
    bool ready = failure == 0u;
    if (failure == 1u)
    {
        s_setup_present = false;
    }
    if (failure == 2u)
    {
        s_adapter_init_result = IVTS_ERR_FULL;
    }
    app_portal_init(true);
    tick(IVTS_IGN_OFF);
    assert(s_running == ready);
    s_now += 300001u;
    tick(IVTS_IGN_OFF);
    assert(app_config_txn_state() == APP_CONFIG_TXN_REVERTING && !app_config_txn_trial());
    assert(s_config_writes == 0u && s_restarts == 0u);
    s_now += 3000u;
    tick(IVTS_IGN_OFF);
    assert(s_restarts == 1u && strcmp(s_active.mqtt_host, "broker.example") == 0);
}

static void ambiguous_stage(void)
{
    open_portal();
    char current_revision[33];
    revision(current_revision);
    s_ambiguous_record = true;
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"mqtt_host\":\"candidate.example\"}");
    assert(s_status == 202 && app_config_txn_state() == APP_CONFIG_TXN_STAGED);
    char id[33];
    response_text("transaction_id", id, sizeof id);
    assert(id[0] != '\0' && strcmp(id, app_config_txn_id()) == 0);
    request(CONFIG_PORTAL_CONFIG, NULL, NULL);
    char pending[33];
    response_text("pending_transaction_id", pending, sizeof pending);
    assert(strcmp(pending, id) == 0 && strstr(s_response, "\"transaction_state\":\"staged\"") != NULL);
    request(CONFIG_PORTAL_STATUS, NULL, NULL);
    response_text("pending_transaction_id", pending, sizeof pending);
    assert(strcmp(pending, id) == 0 && s_config_writes == 0u);
    s_now += 3000u;
    tick(IVTS_IGN_OFF);
    assert(s_restarts == 1u);
}

static void committing_recovery(void)
{
    trial_boot();
    s_fail_config = true;
    assert(app_config_txn_confirm() == IVTS_ERR_IO);
    assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTING);
    s_config = s_active;
    assert(app_config_txn_boot(&s_config, false) == IVTS_ERR_IO && !app_config_txn_trial());
    assert(strcmp(s_config.mqtt_host, "candidate.example") == 0);
    app_portal_init(false);
    unsigned attempts = s_config_attempts;
    tick(IVTS_IGN_OFF);
    assert(s_config_attempts == attempts + 1u && app_config_txn_state() == APP_CONFIG_TXN_COMMITTING);
    s_now += 4999u;
    tick(IVTS_IGN_OFF);
    assert(s_config_attempts == attempts + 1u && app_portal_busy());
    s_now++;
    s_fail_config = false;
    tick(IVTS_IGN_OFF);
    assert(s_config_attempts == attempts + 2u && app_config_txn_state() == APP_CONFIG_TXN_COMMITTED);
    assert(strcmp(s_active.mqtt_host, "candidate.example") == 0);
    /* Completing a retried commit decision schedules a controlled restart. */
    assert(app_portal_busy() && s_restarts == 0u);
    s_now += 3000u;
    tick(IVTS_IGN_OFF);
    assert(s_restarts == 1u);
}

static void close_and_idle(bool idle)
{
    open_portal();
    if (!idle)
    {
        request(CONFIG_PORTAL_CLOSE, NULL, NULL);
        assert(s_status == 200 && s_running);
        s_now += 100u;
    }
    else
    {
        s_now += 300001u;
    }
    tick(IVTS_IGN_OFF);
    assert(!s_running && !app_portal_busy() && !s_maintenance);
}

static void first_setup_backlog(void)
{
    s_provisioned = false;
    s_config.device_id[0] = '\0';
    s_queue_count = 3u;
    open_portal();
    char current_revision[33];
    revision(current_revision);
    assert(strstr(s_response, "\"identity_locked\":false") != NULL);
    assert(strstr(s_response, "\"unassigned_record_count\":3") != NULL);
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"device_id\":\"new-device\"}");
    assert(s_status == 422 && strstr(s_response, "unassigned_backlog_requires_adoption") != NULL);
    assert(app_config_txn_state() == APP_CONFIG_TXN_NONE && s_config_writes == 0u);
    char body[256];
    (void)snprintf(body, sizeof body,
                   "{\"expected_revision\":\"%s\",\"config\":{\"device_id\":\"new-device\"},"
                   "\"adopt_unassigned_records\":true}",
                   current_revision);
    request(CONFIG_PORTAL_STAGE, body, NULL);
    assert(s_status == 202 && app_config_txn_state() == APP_CONFIG_TXN_STAGED && s_queue_count == 3u);
}

static void identified_backlog(void)
{
    s_provisioned = false;
    s_queue_count = 3u;
    open_portal();
    char current_revision[33];
    revision(current_revision);
    assert(strstr(s_response, "\"identity_locked\":true") != NULL);
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"device_id\":\"different-id\"}");
    assert(s_status == 422 && strstr(s_response, "identity_locked") != NULL);
    assert(s_config_writes == 0u && s_queue_count == 3u);
}

static void ambiguous_terminal(bool cancel)
{
    trial_boot();
    open_portal();
    char id[33];
    strcpy(id, app_config_txn_id());
    s_ambiguous_phase = cancel ? APP_CONFIG_TXN_REVERTING : APP_CONFIG_TXN_COMMITTED;
    request(cancel ? CONFIG_PORTAL_CANCEL : CONFIG_PORTAL_CONFIRM, "{}", id);
    assert(s_status == 200);
    assert(!app_config_txn_trial() && app_config_txn_pending() == cancel);
    if (cancel)
    {
        char current_revision[33];
        revision(current_revision);
        patch(CONFIG_PORTAL_STAGE, current_revision, "{\"heartbeat_interval_s\":180}");
        assert(s_status == 409);
    }
}

static void identity_trial_backlog(void)
{
    ivts_config_t candidate = s_config;
    strcpy(candidate.device_id, "candidate-device");
    assert(app_config_txn_stage(&s_config, &candidate, "identity-trial") == IVTS_OK);
    s_config = s_active;
    assert(app_config_txn_boot(&s_config, false) == IVTS_OK);
    s_queue_count = 2u; /* New records were captured under the trial identity. */
    open_portal();
    request(CONFIG_PORTAL_CANCEL, "{}", "identity-trial");
    assert(s_status == 409 && app_config_txn_trial());
    assert(strcmp(s_config.device_id, "candidate-device") == 0);
    assert(strcmp(s_active.device_id, "fixture-1") == 0);
    s_queue_count = 0u;
    request(CONFIG_PORTAL_CANCEL, "{}", "identity-trial");
    assert(s_status == 200 && !app_config_txn_trial());
}

static void cancel_retry_backoff(void)
{
    trial_boot();
    open_portal();
    s_fail_record = true;
    s_now += 300001u;
    tick(IVTS_IGN_OFF);
    unsigned attempts = s_record_attempts;
    tick(IVTS_IGN_OFF);
    assert(s_record_attempts == attempts && app_config_txn_trial());
    s_now += 5000u;
    tick(IVTS_IGN_OFF);
    assert(s_record_attempts == attempts + 1u);
    s_fail_record = false;
    s_now += 5000u;
    tick(IVTS_IGN_OFF);
    assert(!app_config_txn_trial() && app_config_txn_state() == APP_CONFIG_TXN_REVERTING);
}

static void unavailable_identity_storage(void)
{
    s_sd_ok = false;
    open_portal();
    char current_revision[33];
    revision(current_revision);
    assert(strstr(s_response, "\"identity_locked\":true") != NULL);
    patch(CONFIG_PORTAL_STAGE, current_revision, "{\"device_id\":\"replacement-device\"}");
    assert(s_status == 422 && strstr(s_response, "identity_locked") != NULL);
}

static void identity_timeout(void)
{
    ivts_config_t candidate = s_config;
    strcpy(candidate.device_id, "candidate-device");
    assert(app_config_txn_stage(&s_config, &candidate, "identity-timeout") == IVTS_OK);
    s_config = s_active;
    assert(app_config_txn_boot(&s_config, false) == IVTS_OK);
    open_portal();
    s_queue_count = 2u;
    s_now += 300001u;
    tick(IVTS_IGN_OFF);
    assert(app_config_txn_trial() && s_restarts == 0u);
    app_portal_request();
    tick(IVTS_IGN_OFF);
    request(CONFIG_PORTAL_TRANSACTION, NULL, "identity-timeout");
    assert(strstr(s_response, "\"rollback_blocked\":true") != NULL);
    s_queue_count = 0u;
    s_now += 5000u;
    tick(IVTS_IGN_OFF);
    assert(app_config_txn_state() == APP_CONFIG_TXN_REVERTING);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    setup();
    const char *name = argv[1];
    int state, ignition;
    if (sscanf(name, "physical_%d_%d", &state, &ignition) == 2)
    {
        physical_entry(state, ignition);
    }
    else if (sscanf(name, "firmware_work_%d_%d", &state, &ignition) == 2)
    {
        entry_during_firmware_work(state, ignition != 0);
    }
    else if (strcmp(name, "unqualified_input") == 0)
    {
        unqualified_input();
    }
    else if (strcmp(name, "firmware_overlap_expiry") == 0)
    {
        firmware_overlap_expiry();
    }
    else if (strcmp(name, "repeated_activation") == 0)
    {
        repeated_activation();
    }
    else if (strcmp(name, "cancel_backoff") == 0)
    {
        cancel_retry_backoff();
    }
    else if (strcmp(name, "identity_storage_unknown") == 0)
    {
        unavailable_identity_storage();
    }
    else if (strcmp(name, "identity_timeout") == 0)
    {
        identity_timeout();
    }
    else if (strcmp(name, "ambiguous_confirm") == 0 || strcmp(name, "ambiguous_cancel") == 0)
    {
        ambiguous_terminal(strcmp(name, "ambiguous_cancel") == 0);
    }
    else if (strcmp(name, "identity_trial_backlog") == 0)
    {
        identity_trial_backlog();
    }
    else if (strcmp(name, "lifecycle") == 0)
    {
        lifecycle();
    }
    else if (strcmp(name, "redaction") == 0)
    {
        redaction();
    }
    else if (strcmp(name, "revision") == 0)
    {
        revision_conflict();
    }
    else if (strcmp(name, "stage_reboot") == 0)
    {
        stage_and_reboot();
    }
    else if (strcmp(name, "confirm") == 0)
    {
        manual_confirmation();
    }
    else if (strcmp(name, "cancel_race") == 0)
    {
        cancel_restart_race();
    }
    else if (strcmp(name, "timeout") == 0)
    {
        trial_timeout(0u);
    }
    else if (strcmp(name, "no_adapter") == 0)
    {
        trial_timeout(1u);
    }
    else if (strcmp(name, "init_failure") == 0)
    {
        trial_timeout(2u);
    }
    else if (strcmp(name, "ambiguous_stage") == 0)
    {
        ambiguous_stage();
    }
    else if (strcmp(name, "commit_recovery") == 0)
    {
        committing_recovery();
    }
    else if (strcmp(name, "close") == 0)
    {
        close_and_idle(false);
    }
    else if (strcmp(name, "idle") == 0)
    {
        close_and_idle(true);
    }
    else if (strcmp(name, "first_backlog") == 0)
    {
        first_setup_backlog();
    }
    else if (strcmp(name, "identified_backlog") == 0)
    {
        identified_backlog();
    }
    else
    {
        assert(!"unknown fixture case");
    }
    printf("local portal runtime: %s passed\n", name);
    return 0;
}
