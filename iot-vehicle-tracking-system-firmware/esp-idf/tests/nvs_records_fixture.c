/**
 * @file nvs_records_fixture.c
 * @brief Check NVS record envelopes and tracking configuration migrations with an in-memory store.
 *
 * The host thread owns committed blob bytes, boot-counter state and the fake NVS handle.
 * Synchronous calls exercise real storage encoding; corrupt envelopes and ambiguous migration provenance
 * must be handled explicitly without accessing an existing device dataset.
 */
/* Exercise the real NVS envelope and app intent codec with a call-local fake flash API. */
#include <assert.h>
#include <string.h>
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_system.h"
#include "persist/persist.h"
#include "storage/nvs_store.h"
#include "storage_internal.h"

static uint8_t s_blob[STORAGE_RECORD_PAYLOAD_MAX +
                      16u]; /**< Committed versioned-record bytes used by the in-memory NVS substitute. */
static size_t s_len; /**< Committed blob length in bytes; zero means the record is absent. */
static uint8_t s_pending_blob[sizeof s_blob]; /**< Uncommitted blob bytes staged by the NVS write substitute. */
static size_t s_pending_len; /**< Staged blob length in bytes, copied to committed storage only on successful commit. */
static bool s_commit_fails;
static unsigned s_commits;
static uint32_t s_boot_id = 70u;
static const char *s_expected_key = "ota_intent"; /**< Borrowed NVS key accepted by the current record scenario. */

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(strcmp(name, "ivts") == 0);
    *handle = (nvs_handle_t)mode;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    if (handle == NVS_READWRITE)
    {
        s_pending_len = 0;
    }
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == NVS_READWRITE);
    s_commits++;
    if (s_commit_fails)
    {
        return ESP_FAIL;
    }
    if (s_pending_len != 0u)
    {
        memcpy(s_blob, s_pending_blob, s_pending_len);
        s_len = s_pending_len;
    }
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *len)
{
    assert(handle == NVS_READONLY && strcmp(key, s_expected_key) == 0 && *len >= s_len);
    if (s_len == 0u)
    {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    memcpy(out, s_blob, s_len);
    *len = s_len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *data, size_t len)
{
    assert(handle == NVS_READWRITE && strcmp(key, s_expected_key) == 0 && len <= sizeof s_blob);
    memcpy(s_pending_blob, data, len);
    s_pending_len = len;
    return ESP_OK;
}

esp_err_t nvs_get_u32(nvs_handle_t handle, const char *key, uint32_t *out)
{
    (void)handle;
    assert(strcmp(key, "boot") == 0);
    *out = s_boot_id;
    return ESP_OK;
}

esp_err_t nvs_set_u32(nvs_handle_t handle, const char *key, uint32_t value)
{
    assert(handle == NVS_READWRITE && strcmp(key, "boot") == 0);
    s_boot_id = value;
    return ESP_OK;
}

int main(void)
{
    const ivts_ota_intent_t accepted = {
        .command_id = "28",
        .report = {.status = IVTS_OTA_ST_ASSIGNED, .job_id = "job-1", .target_version = "3.0.0"},
    };
    ivts_ota_intent_t loaded;
    assert(app_records_ota_intent_save(&accepted) == IVTS_OK && s_commits == 1u);
    assert(app_records_ota_intent_load(&loaded) == IVTS_OK);
    assert(strcmp(loaded.command_id, accepted.command_id) == 0);

    /* Force a short write and then a full-length write with a mismatched CRC. */
    s_len--;
    assert(app_records_ota_intent_load(&loaded) == IVTS_ERR_NOT_FOUND && loaded.command_id[0] == '\0');
    s_len++;
    s_blob[s_len - 1u] ^= 1u;
    loaded = accepted;
    assert(app_records_ota_intent_load(&loaded) == IVTS_ERR_NOT_FOUND && loaded.command_id[0] == '\0');

    s_commit_fails = true;
    assert(app_records_ota_intent_save(&accepted) == IVTS_ERR_IO && s_commits == 2u);

    uint32_t boot_id = 0;
    assert(storage_boot_id_next(&boot_id) == IVTS_ERR_IO && boot_id == 0u);
    assert(storage_boot_id_load(&boot_id) == IVTS_OK && boot_id == 71u);
    s_commit_fails = false;
    assert(storage_boot_id_save(74u) == IVTS_OK);
    assert(storage_boot_id_next(&boot_id) == IVTS_OK && boot_id == 75u);

    s_expected_key = "cfg";
    s_len = 0;
    ivts_config_t config;
    assert(storage_config_load(&config, NULL) == IVTS_ERR_NOT_FOUND && config.tracking_interval_ms == 500u);
    assert(config.tracking_source == IVTS_TRACKING_DEFAULT);
    strcpy(config.device_id, "fixture");
    strcpy(config.auth_token, "fixture");
    strcpy(config.mqtt_host, "broker.test");
    strcpy(config.apn, "example");
    config.mqtt_port = 1883u;
    config.heartbeat_interval_s = 60u;
    for (uint16_t seconds = 1u; seconds <= 7u; seconds += 6u)
    {
        config.tracking_interval_s = seconds;
        /* Submit the deployed prefix, including the v1 trailing pad. */
        assert(storage_record_save("cfg", 1u, &config, 422u) == IVTS_OK);
        unsigned commits = s_commits;
        ivts_config_t migrated;
        uint32_t expected_ms = seconds == 1u ? 500u : 7000u;
        assert(storage_config_load(&migrated, NULL) == IVTS_OK);
        assert(migrated.tracking_interval_ms == expected_ms && migrated.tracking_source == IVTS_TRACKING_MIGRATED &&
               migrated.heartbeat_interval_s == 60u && strcmp(migrated.device_id, "fixture") == 0);
        assert(s_commits == commits + 1u);
        assert(storage_config_load(&migrated, NULL) == IVTS_OK && s_commits == commits + 1u);
        assert(migrated.tracking_interval_ms == expected_ms && migrated.tracking_source == IVTS_TRACKING_MIGRATED);
    }

    /* A board that already ran v1->v2 can have the same image as an explicit v2 1000 ms command. */
    config.tracking_interval_s = 1u;
    config.tracking_interval_ms = 1000u;
    assert(storage_record_save("cfg", 2u, &config, 428u) == IVTS_OK);
    unsigned commits = s_commits;
    ivts_config_t migrated;
    assert(storage_config_load(&migrated, "other-device") == IVTS_OK);
    assert(migrated.tracking_interval_ms == 1000u && migrated.tracking_source == IVTS_TRACKING_V2_UNKNOWN);
    assert(s_commits == commits + 1u);

    /* Confirm the provenance for this device after its first v3 boot. A failed commit keeps the previous record. */
    s_commit_fails = true;
    assert(storage_config_load(&migrated, "fixture") == IVTS_OK);
    assert(migrated.tracking_interval_ms == 500u && migrated.tracking_source == IVTS_TRACKING_MIGRATED);
    s_commit_fails = false;
    assert(storage_config_load(&migrated, NULL) == IVTS_OK);
    assert(migrated.tracking_interval_ms == 1000u && migrated.tracking_source == IVTS_TRACKING_V2_UNKNOWN);
    assert(storage_config_load(&migrated, "fixture") == IVTS_OK);
    assert(migrated.tracking_interval_ms == 500u && migrated.tracking_source == IVTS_TRACKING_MIGRATED);
    commits = s_commits;
    assert(storage_config_load(&migrated, "fixture") == IVTS_OK && s_commits == commits);
    assert(migrated.tracking_interval_ms == 500u && migrated.tracking_source == IVTS_TRACKING_MIGRATED);

    /* An explicit v3 1000 ms command wins even when the board's confirmation is still configured. */
    migrated.tracking_interval_ms = 1000u;
    migrated.tracking_source = IVTS_TRACKING_CONFIG;
    assert(storage_config_save(&migrated) == IVTS_OK);
    commits = s_commits;
    assert(storage_config_load(&migrated, "fixture") == IVTS_OK && s_commits == commits);
    assert(migrated.tracking_interval_ms == 1000u && migrated.tracking_source == IVTS_TRACKING_CONFIG);

    /* A confirmed legacy default can also be upgraded directly from v2. */
    assert(storage_record_save("cfg", 2u, &config, 428u) == IVTS_OK);
    assert(storage_config_load(&migrated, "fixture") == IVTS_OK);
    assert(migrated.tracking_interval_ms == 500u && migrated.tracking_source == IVTS_TRACKING_MIGRATED);
    config.tracking_interval_ms = 7000u;
    config.tracking_interval_s = 7u;
    assert(storage_record_save("cfg", 2u, &config, 428u) == IVTS_OK);
    assert(storage_config_load(&migrated, "fixture") == IVTS_OK);
    assert(migrated.tracking_interval_ms == 7000u && migrated.tracking_source == IVTS_TRACKING_CONFIG);

    s_expected_key = "cutoff";
    s_len = 0u;
    bool cutoff = true;
    assert(storage_cutoff_load(&cutoff) == IVTS_OK && !cutoff);
    assert(storage_cutoff_save(true) == IVTS_OK);
    assert(storage_cutoff_load(&cutoff) == IVTS_OK && cutoff);
    assert(storage_cutoff_save(false) == IVTS_OK);
    assert(storage_cutoff_load(&cutoff) == IVTS_OK && !cutoff);
    return 0;
}

void storage_emit(const ivts_event_t *event)
{
    (void)event;
    assert(false);
}
int64_t esp_timer_get_time(void) { return 0; }
esp_err_t nvs_flash_init(void) { return ESP_OK; }
void esp_restart(void) { assert(false); }
