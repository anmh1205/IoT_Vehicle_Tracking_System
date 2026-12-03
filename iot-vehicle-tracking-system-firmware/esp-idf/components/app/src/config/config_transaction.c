/**
 * @file src/config/config_transaction.c
 * @brief Recoverable configuration trials without changing deployed cfg v3 bytes.
 *
 * Startup restores the ledger and consumes attempts before the modem sees a candidate.
 * The app task owns later transitions. Each durable phase is one bounded NVS record;
 * cfg promotion and the completion checkpoint are reconciled after a reset.
 */
#include "config/config_transaction.h"
#include <string.h>
#include "storage/nvs_store.h"

#define TXN_KEY "cfg_trial" /**< Separate from deployed configuration and ordering records. */
#define TXN_VERSION 1u /**< Ledger layout version; cfg retains its existing version. */
#define TXN_MAX_ATTEMPTS 2u /**< Durable boot budget for an unconfirmed candidate. */

/** @brief Frozen v1 transaction payload, wrapped by storage's version/length/CRC envelope. */
typedef struct
{
    uint8_t state;
    uint8_t attempts;
    uint8_t reserved[2];
    char id[APP_CONFIG_TXN_ID_MAX + 1u];
    ivts_config_t base;
    ivts_config_t candidate;
} config_txn_record_t;

_Static_assert(sizeof(config_txn_record_t) <= STORAGE_RECORD_PAYLOAD_MAX, "configuration trial fits NVS record");

static config_txn_record_t s_record; /**< Last readable durable ledger, owned by startup then app task. */
/* The same sole owner serializes scratch access; keep large records off the 4 KiB startup stack. */
static config_txn_record_t s_next;
static config_txn_record_t s_loaded;
static ivts_err_t s_ledger_error; /**< Unreadable or ambiguous storage prohibits competing writes. */
static bool s_trial_selected; /**< This boot has durably consumed an attempt and selected the candidate. */

/** @brief Copy text while clearing bytes after its first NUL; preserve an unterminated invalid base safely. */
static void copy_text(char *to, const char *from, size_t capacity)
{
    const char *end = memchr(from, '\0', capacity);
    size_t length = end == NULL ? capacity : (size_t)(end - from);
    memset(to, 0, capacity);
    memcpy(to, from, length);
}

/** @brief Copy values into zeroed padding without reading invalid boolean object representations. */
static void canonical_config(ivts_config_t *to, const ivts_config_t *from)
{
    memset(to, 0, sizeof *to);
#define COPY_TEXT(field) copy_text(to->field, from->field, sizeof to->field)
    COPY_TEXT(device_id);
    COPY_TEXT(auth_token);
    COPY_TEXT(mqtt_host);
    COPY_TEXT(mqtt_username);
    COPY_TEXT(mqtt_password);
    COPY_TEXT(apn);
    COPY_TEXT(obd_ble_addr);
#undef COPY_TEXT
#define COPY_VALUE(field) to->field = from->field
    COPY_VALUE(mqtt_port);
    COPY_VALUE(heartbeat_interval_s);
    COPY_VALUE(tracking_interval_s);
    COPY_VALUE(alarm_interval_s);
    COPY_VALUE(ignition_off_hold_ms);
    COPY_VALUE(alarm_timeout_s);
    COPY_VALUE(ota_min_battery_mv);
    COPY_VALUE(ignition_adc_threshold_mv);
    COPY_VALUE(tracking_interval_ms);
    COPY_VALUE(tracking_source);
#undef COPY_VALUE
    unsigned char value;
    memcpy(&value, &from->sleep_enabled, sizeof value);
    to->sleep_enabled = value != 0u;
    memcpy(&value, &from->imu_wakeup_enabled, sizeof value);
    to->imu_wakeup_enabled = value != 0u;
    memcpy(&value, &from->command_subscribe_enabled, sizeof value);
    to->command_subscribe_enabled = value != 0u;
}

/** @brief Compare values rather than ABI padding or unused string tails. */
static bool same_config(const ivts_config_t *a, const ivts_config_t *b)
{
#define SAME_TEXT(field)                                   \
    if (strncmp(a->field, b->field, sizeof a->field) != 0) \
    {                                                      \
        return false;                                      \
    }
    SAME_TEXT(device_id);
    SAME_TEXT(auth_token);
    SAME_TEXT(mqtt_host);
    SAME_TEXT(mqtt_username);
    SAME_TEXT(mqtt_password);
    SAME_TEXT(apn);
    SAME_TEXT(obd_ble_addr);
#undef SAME_TEXT
#define SAME_VALUE(field)     \
    if (a->field != b->field) \
    {                         \
        return false;         \
    }
    SAME_VALUE(mqtt_port);
    SAME_VALUE(heartbeat_interval_s);
    SAME_VALUE(tracking_interval_s);
    SAME_VALUE(alarm_interval_s);
    SAME_VALUE(ignition_off_hold_ms);
    SAME_VALUE(alarm_timeout_s);
    SAME_VALUE(ota_min_battery_mv);
    SAME_VALUE(ignition_adc_threshold_mv);
    SAME_VALUE(tracking_interval_ms);
    SAME_VALUE(tracking_source);
#undef SAME_VALUE
    unsigned char left;
    unsigned char right;
#define SAME_FLAG(field)                     \
    memcpy(&left, &a->field, sizeof left);   \
    memcpy(&right, &b->field, sizeof right); \
    if ((left != 0u) != (right != 0u))       \
    {                                        \
        return false;                        \
    }
    SAME_FLAG(sleep_enabled);
    SAME_FLAG(imu_wakeup_enabled);
    SAME_FLAG(command_subscribe_enabled);
#undef SAME_FLAG
    return true;
}

/** @brief Validate all candidate fields, including values not checked by the shared policy validator. */
static bool valid_candidate(const ivts_config_t *config)
{
    if (config == NULL || config->tracking_source > IVTS_TRACKING_V2_UNKNOWN)
    {
        return false;
    }
    unsigned char flags[3];
    memcpy(&flags[0], &config->sleep_enabled, sizeof flags[0]);
    memcpy(&flags[1], &config->imu_wakeup_enabled, sizeof flags[1]);
    memcpy(&flags[2], &config->command_subscribe_enabled, sizeof flags[2]);
    if (flags[0] > 1u || flags[1] > 1u || flags[2] > 1u)
    {
        return false;
    }
    return ivts_config_validate(config, NULL, 0) == 0u;
}

/** @brief Permit a bounded log-safe transaction identifier. */
static bool valid_id(const char *id)
{
    if (id == NULL || id[0] == '\0')
    {
        return false;
    }
    for (size_t i = 0; i <= APP_CONFIG_TXN_ID_MAX; i++)
    {
        unsigned char ch = (unsigned char)id[i];
        if (ch == 0u)
        {
            return true;
        }
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' ||
              ch == '_'))
        {
            return false;
        }
    }
    return false;
}

/** @brief Validate the frozen ledger before any phase or candidate affects runtime. */
static ivts_err_t validate_record(const config_txn_record_t *record)
{
    if (record->state < APP_CONFIG_TXN_STAGED || record->state > APP_CONFIG_TXN_REVERTING ||
        record->reserved[0] != 0u || record->reserved[1] != 0u)
    {
        return IVTS_ERR_VERSION;
    }
    if (!valid_id(record->id) || !valid_candidate(&record->candidate) || record->attempts > TXN_MAX_ATTEMPTS ||
        (record->state == APP_CONFIG_TXN_STAGED && record->attempts != 0u) ||
        ((record->state == APP_CONFIG_TXN_TRIAL || record->state == APP_CONFIG_TXN_COMMITTING ||
          record->state == APP_CONFIG_TXN_COMMITTED) &&
         record->attempts == 0u) ||
        same_config(&record->base, &record->candidate))
    {
        return IVTS_ERR_INVALID_ARG;
    }
    return IVTS_OK;
}

/** @brief Reload after boot or a failed write whose durable outcome must not be guessed. */
static ivts_err_t reload_record(void)
{
    ivts_err_t result = storage_record_load(TXN_KEY, TXN_VERSION, &s_loaded, sizeof s_loaded);
    if (result == IVTS_OK)
    {
        result = validate_record(&s_loaded);
    }
    if (result == IVTS_OK)
    {
        s_record = s_loaded;
        s_ledger_error = IVTS_OK;
    }
    else if (result == IVTS_ERR_NOT_FOUND)
    {
        memset(&s_record, 0, sizeof s_record);
        s_ledger_error = IVTS_OK;
    }
    else
    {
        s_ledger_error = result;
    }
    return result;
}

/** @brief Change the cached phase only after a successful checkpoint or an authoritative reread. */
static ivts_err_t save_record(const config_txn_record_t *next)
{
    ivts_err_t result = storage_record_save(TXN_KEY, TXN_VERSION, next, sizeof *next);
    if (result == IVTS_OK)
    {
        s_record = *next;
        s_ledger_error = IVTS_OK;
    }
    else
    {
        if (reload_record() == IVTS_OK && memcmp(&s_record, next, sizeof *next) == 0)
        {
            /* An authoritative reread confirms this exact checkpoint despite the failed response. */
            return IVTS_OK;
        }
    }
    return result;
}

bool app_config_txn_pending(void)
{
    return s_ledger_error != IVTS_OK || s_record.state == APP_CONFIG_TXN_STAGED ||
           s_record.state == APP_CONFIG_TXN_TRIAL || s_record.state == APP_CONFIG_TXN_COMMITTING ||
           s_record.state == APP_CONFIG_TXN_REVERTING;
}

bool app_config_txn_trial(void) { return s_trial_selected; }
app_config_txn_state_t app_config_txn_state(void) { return (app_config_txn_state_t)s_record.state; }
const char *app_config_txn_id(void) { return s_record.id; }

bool app_config_txn_identity_changed(void)
{
    return strncmp(s_record.base.device_id, s_record.candidate.device_id, sizeof s_record.base.device_id) != 0;
}

ivts_err_t app_config_txn_stage(const ivts_config_t *base, const ivts_config_t *candidate, const char *id)
{
    if (base == NULL || !valid_candidate(candidate) || !valid_id(id) || same_config(base, candidate))
    {
        return IVTS_ERR_INVALID_ARG;
    }
    if (s_ledger_error != IVTS_OK)
    {
        return s_ledger_error;
    }
    if (app_config_txn_pending())
    {
        return strcmp(s_record.id, id) == 0 && same_config(base, &s_record.base) &&
                       same_config(candidate, &s_record.candidate)
                   ? IVTS_OK
                   : IVTS_ERR_INVALID_STATE;
    }
    config_txn_record_t *next = &s_next;
    memset(next, 0, sizeof *next);
    next->state = APP_CONFIG_TXN_STAGED;
    memcpy(next->id, id, strlen(id) + 1u);
    canonical_config(&next->base, base);
    canonical_config(&next->candidate, candidate);
    ivts_err_t result = save_record(next);
    if (result == IVTS_OK)
    {
        s_trial_selected = false;
    }
    return result;
}

ivts_err_t app_config_txn_confirm(void)
{
    if (s_ledger_error != IVTS_OK)
    {
        return s_ledger_error;
    }
    if (s_record.state == APP_CONFIG_TXN_COMMITTED)
    {
        s_trial_selected = false;
        return IVTS_OK;
    }
    if (((s_record.state != APP_CONFIG_TXN_TRIAL && s_record.state != APP_CONFIG_TXN_REVERTING) || !s_trial_selected) &&
        s_record.state != APP_CONFIG_TXN_COMMITTING)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    s_next = s_record;
    config_txn_record_t *next = &s_next;
    if (next->state != APP_CONFIG_TXN_COMMITTING)
    {
        next->state = APP_CONFIG_TXN_COMMITTING;
        ivts_err_t result = save_record(next);
        if (result != IVTS_OK)
        {
            return result;
        }
    }
    ivts_err_t result = storage_config_save(&s_record.candidate);
    if (result != IVTS_OK)
    {
        return result;
    }
    next->state = APP_CONFIG_TXN_COMMITTED;
    result = save_record(next);
    if (result == IVTS_OK)
    {
        s_trial_selected = false;
    }
    return result;
}

ivts_err_t app_config_txn_cancel(bool identity_in_use)
{
    if (s_ledger_error != IVTS_OK)
    {
        return s_ledger_error;
    }
    if (s_record.state == APP_CONFIG_TXN_REVERTED)
    {
        s_trial_selected = false;
        return IVTS_OK;
    }
    if (s_record.state != APP_CONFIG_TXN_STAGED && s_record.state != APP_CONFIG_TXN_TRIAL &&
        s_record.state != APP_CONFIG_TXN_REVERTING)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    if (s_trial_selected && identity_in_use && app_config_txn_identity_changed())
    {
        return IVTS_ERR_INVALID_STATE;
    }
    if (s_record.state == APP_CONFIG_TXN_REVERTING)
    {
        s_trial_selected = false;
        return IVTS_OK;
    }
    s_next = s_record;
    config_txn_record_t *next = &s_next;
    next->state = APP_CONFIG_TXN_REVERTING;
    ivts_err_t result = save_record(next);
    if (result == IVTS_OK)
    {
        s_trial_selected = false;
    }
    return result;
}

/** Complete rollback before selecting the base, or preserve the candidate that still owns pending data. */
static ivts_err_t finish_revert(ivts_config_t *config, bool identity_in_use)
{
    bool candidate_owned = s_record.attempts != 0u && app_config_txn_identity_changed();
    if (candidate_owned && identity_in_use)
    {
        *config = s_record.candidate;
        s_trial_selected = true;
        return IVTS_OK;
    }
    s_next = s_record;
    s_next.state = APP_CONFIG_TXN_REVERTED;
    ivts_err_t result = save_record(&s_next);
    if (result == IVTS_OK)
    {
        *config = s_record.base;
    }
    if (result != IVTS_OK && candidate_owned)
    {
        /* Until the rollback checkpoint is durable, any new records must keep the trial identity. */
        *config = s_next.candidate;
        s_trial_selected = true;
    }
    return result;
}

ivts_err_t app_config_txn_boot(ivts_config_t *config, bool identity_in_use)
{
    if (config == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    memset(&s_record, 0, sizeof s_record);
    s_ledger_error = IVTS_OK;
    s_trial_selected = false;
    ivts_err_t result = reload_record();
    if (result != IVTS_OK)
    {
        return result;
    }
    if (s_record.state == APP_CONFIG_TXN_COMMITTED || s_record.state == APP_CONFIG_TXN_REVERTED)
    {
        return IVTS_OK;
    }
    if (s_record.state == APP_CONFIG_TXN_REVERTING)
    {
        if (!same_config(config, &s_record.base))
        {
            s_ledger_error = IVTS_ERR_INVALID_STATE;
            return s_ledger_error;
        }
        return finish_revert(config, identity_in_use);
    }
    if (s_record.state == APP_CONFIG_TXN_COMMITTING)
    {
        if (!same_config(config, &s_record.base) && !same_config(config, &s_record.candidate))
        {
            s_ledger_error = IVTS_ERR_INVALID_STATE;
            return s_ledger_error;
        }
        bool already_promoted = same_config(config, &s_record.candidate);
        /* The durable decision already assigned ownership to the candidate, even if cfg retry fails. */
        *config = s_record.candidate;
        if (!already_promoted)
        {
            result = storage_config_save(&s_record.candidate);
            if (result != IVTS_OK)
            {
                return result;
            }
        }
        s_next = s_record;
        config_txn_record_t *next = &s_next;
        next->state = APP_CONFIG_TXN_COMMITTED;
        return save_record(next);
    }
    if (!same_config(config, &s_record.base))
    {
        /* A newer active config takes precedence over a stale trial, including after firmware downgrade. */
        s_next = s_record;
        s_next.state = APP_CONFIG_TXN_REVERTED;
        result = save_record(&s_next);
        return result == IVTS_OK ? IVTS_ERR_INVALID_STATE : result;
    }
    if (s_record.state == APP_CONFIG_TXN_STAGED && s_record.base.device_id[0] != '\0' && identity_in_use &&
        app_config_txn_identity_changed())
    {
        /* Data may arrive after staging but before restart. It still belongs to the base identity. */
        result = app_config_txn_cancel(false);
        if (result == IVTS_OK)
        {
            result = finish_revert(config, identity_in_use);
        }
        return result == IVTS_OK ? IVTS_ERR_INVALID_STATE : result;
    }
    if (s_record.attempts >= TXN_MAX_ATTEMPTS)
    {
        if (identity_in_use && app_config_txn_identity_changed())
        {
            /* Keep the identity of records captured during the trial; never replay them as the base ID. */
            *config = s_record.candidate;
            s_trial_selected = true;
            return IVTS_OK;
        }
        result = app_config_txn_cancel(false);
        return result == IVTS_OK ? finish_revert(config, identity_in_use) : result;
    }
    s_next = s_record;
    config_txn_record_t *next = &s_next;
    next->state = APP_CONFIG_TXN_TRIAL;
    next->attempts++;
    result = save_record(next);
    if (result == IVTS_OK)
    {
        *config = s_record.candidate;
        s_trial_selected = true;
    }
    return result;
}
