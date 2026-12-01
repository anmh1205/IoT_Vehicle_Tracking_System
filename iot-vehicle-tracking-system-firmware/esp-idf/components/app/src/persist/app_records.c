/**
 * @file src/persist/app_records.c
 * @brief Typed wrappers for versioned application records stored in NVS.
 *
 * Startup and the app task use synchronous NVS records. The OTA worker also saves confirmation
 * context before partition selection. These wrappers own keys, supported layouts and validation
 * of selected fields. The storage adapter owns the record envelope and flash I/O.
 */
#include "persist/persist.h"
#include "storage/nvs_store.h"

#include <string.h>

#define OTA_KEY "ota" /**< NVS key for the confirmation context. */
#define OTA_VERSION 3u /**< Current context layout version, which includes the target partition. */
#define OTA_INTENT_KEY "ota_intent" /**< OTA acceptance and terminal outbox record. */
#define OTA_INTENT_VERSION 1u /**< Layout version of ivts_ota_intent_t. */

_Static_assert(sizeof(ivts_cmd_receipts_t) == STORAGE_RECORD_PAYLOAD_MAX,
               "receipt layout must match the NVS blob limit");
_Static_assert(sizeof(ivts_restart_intent_t) == 65u, "restart intent layout must match NVS");

ivts_err_t app_records_ota_confirm_ctx_load(ivts_ota_confirm_ctx_t *out)
{
    if (out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof *out);
    ivts_err_t r = storage_record_load(OTA_KEY, OTA_VERSION, out, sizeof *out);
    /* The prior layout ends before the target-partition field, which stays zeroed. */
    if (r == IVTS_ERR_VERSION)
    {
        r = storage_record_load(OTA_KEY, 2u, out, offsetof(ivts_ota_confirm_ctx_t, target_partition));
    }
    return r;
}

ivts_err_t app_records_ota_confirm_ctx_save(const ivts_ota_confirm_ctx_t *p)
{
    if (p == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    return storage_record_save(OTA_KEY, OTA_VERSION, p, sizeof *p);
}

ivts_err_t app_records_ota_intent_load(ivts_ota_intent_t *out)
{
    if (out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    ivts_err_t r = storage_record_load(OTA_INTENT_KEY, OTA_INTENT_VERSION, out, sizeof *out);
    if (r == IVTS_OK && out->command_id[0] != '\0')
    {
        const ivts_fw_status_t *report = &out->report;
        if (memchr(out->command_id, '\0', sizeof out->command_id) == NULL ||
            memchr(report->job_id, '\0', sizeof report->job_id) == NULL || report->job_id[0] == '\0' ||
            memchr(report->target_version, '\0', sizeof report->target_version) == NULL ||
            report->target_version[0] == '\0' ||
            memchr(report->current_version, '\0', sizeof report->current_version) == NULL ||
            memchr(report->partition, '\0', sizeof report->partition) == NULL ||
            (report->status != IVTS_OTA_ST_ASSIGNED && report->status != IVTS_OTA_ST_FAILED &&
             report->status != IVTS_OTA_ST_SUCCESS && report->status != IVTS_OTA_ST_ROLLED_BACK))
        {
            r = IVTS_ERR_CRC;
        }
    }
    if (r != IVTS_OK)
    {
        memset(out, 0, sizeof *out);
    }
    return r == IVTS_ERR_CRC || r == IVTS_ERR_VERSION ? IVTS_ERR_NOT_FOUND : r;
}

ivts_err_t app_records_ota_intent_save(const ivts_ota_intent_t *intent)
{
    return storage_record_save(OTA_INTENT_KEY, OTA_INTENT_VERSION, intent, sizeof *intent);
}

ivts_err_t app_records_command_receipts_load(ivts_cmd_receipts_t *out)
{
    if (out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    ivts_err_t r = storage_record_load("cmd_receipts", 1, out, sizeof *out);
    if (r != IVTS_OK)
    {
        memset(out, 0, sizeof *out);
        return r;
    }
    if (out->next >= IVTS_CMD_RECEIPTS_COUNT)
    {
        return IVTS_ERR_CRC;
    }
    for (size_t i = 0; i < IVTS_CMD_RECEIPTS_COUNT; i++)
    {
        if (memchr(out->id[i], '\0', IVTS_CMD_ID_SIZE) == NULL)
        {
            return IVTS_ERR_CRC;
        }
    }
    return IVTS_OK;
}

ivts_err_t app_records_command_receipts_save(const ivts_cmd_receipts_t *receipts)
{
    if (receipts == NULL || receipts->next >= IVTS_CMD_RECEIPTS_COUNT)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    return storage_record_save("cmd_receipts", 1, receipts, sizeof *receipts);
}

ivts_err_t app_records_restart_intent_load(ivts_restart_intent_t *out)
{
    if (out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof *out);
    ivts_err_t r = storage_record_load("reboot_id", 2, out, sizeof *out);
    if (r == IVTS_ERR_VERSION)
    {
        r = storage_record_load("reboot_id", 1, out->id, sizeof out->id);
    }
    if (r == IVTS_OK && (memchr(out->id, '\0', sizeof out->id) == NULL ||
                         memchr(out->rollback_origin, '\0', sizeof out->rollback_origin) == NULL))
    {
        return IVTS_ERR_CRC;
    }
    return r;
}

ivts_err_t app_records_restart_intent_save(const ivts_restart_intent_t *intent)
{
    if (intent == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    return storage_record_save("reboot_id", 2, intent, sizeof *intent);
}

ivts_err_t app_records_tracking_load(bool *enabled)
{
    uint8_t value = 1;
    ivts_err_t r = storage_record_load("tracking", 1, &value, sizeof value);
    *enabled = value == 1u && (r == IVTS_OK || r == IVTS_ERR_NOT_FOUND);
    return r;
}

ivts_err_t app_records_tracking_save(bool enabled)
{
    uint8_t value = enabled ? 1u : 0u;
    return storage_record_save("tracking", 1, &value, sizeof value);
}

ivts_err_t app_records_session_load(ivts_session_state_t *state)
{
    ivts_err_t r = storage_record_load("session", 1, state, sizeof *state);
    if (r == IVTS_OK && state->count > IVTS_SESSION_OUTBOX_SIZE)
    {
        r = IVTS_ERR_INVALID_STATE;
    }
    if (r != IVTS_OK)
    {
        memset(state, 0, sizeof *state);
    }
    return r;
}

ivts_err_t app_records_session_save(const ivts_session_state_t *state)
{
    return storage_record_save("session", 1, state, sizeof *state);
}

ivts_err_t app_records_alarm_load(ivts_motion_alarm_t *alarm)
{
    ivts_err_t r = storage_record_load("motion_alarm", 1, alarm, sizeof *alarm);
    if (r != IVTS_OK)
    {
        memset(alarm, 0, sizeof *alarm);
    }
    return r;
}

ivts_err_t app_records_alarm_save(const ivts_motion_alarm_t *alarm)
{
    return storage_record_save("motion_alarm", 1, alarm, sizeof *alarm);
}
