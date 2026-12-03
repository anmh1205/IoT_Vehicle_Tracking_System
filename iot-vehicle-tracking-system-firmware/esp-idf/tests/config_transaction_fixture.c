/**
 * @file config_transaction_fixture.c
 * @brief Exercise transaction recovery against isolated durable record and cfg substitutes.
 *
 * Each process owns its fake flash. Failure injection covers every checkpoint and an
 * ambiguous write response; these tests do not establish electrical power-cut durability.
 */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "config/config_transaction.h"
#include "storage/nvs_store.h"

static unsigned char s_blob[STORAGE_RECORD_PAYLOAD_MAX];
static size_t s_blob_size;
static uint16_t s_blob_version;
static ivts_err_t s_load_error;
static ivts_config_t s_active;
static ivts_config_t s_base;
static ivts_config_t s_candidate;
static bool s_active_exists;
static unsigned s_record_writes;
static unsigned s_config_writes;
static unsigned s_fail_record_at;
static unsigned s_ambiguous_record_at;
static unsigned s_fail_config_at;

ivts_err_t storage_record_load(const char *key, uint16_t version, void *buffer, size_t len)
{
    assert(strcmp(key, "cfg_trial") == 0);
    if (s_load_error != IVTS_OK)
    {
        return s_load_error;
    }
    if (s_blob_size == 0u)
    {
        return IVTS_ERR_NOT_FOUND;
    }
    if (version != s_blob_version || len != s_blob_size)
    {
        return IVTS_ERR_VERSION;
    }
    memcpy(buffer, s_blob, len);
    return IVTS_OK;
}

ivts_err_t storage_record_save(const char *key, uint16_t version, const void *buffer, size_t len)
{
    assert(strcmp(key, "cfg_trial") == 0 && len <= sizeof s_blob);
    s_record_writes++;
    if (s_fail_record_at == s_record_writes)
    {
        return IVTS_ERR_IO;
    }
    memcpy(s_blob, buffer, len);
    s_blob_size = len;
    s_blob_version = version;
    return s_ambiguous_record_at == s_record_writes ? IVTS_ERR_IO : IVTS_OK;
}

ivts_err_t storage_config_save(const ivts_config_t *config)
{
    assert(ivts_config_validate(config, NULL, 0) == 0u);
    s_config_writes++;
    if (s_fail_config_at == s_config_writes)
    {
        return IVTS_ERR_IO;
    }
    s_active = *config;
    s_active_exists = true;
    return IVTS_OK;
}

static void init_config(ivts_config_t *config)
{
    ivts_config_defaults(config);
    strcpy(config->device_id, "fixture");
    strcpy(config->auth_token, "fixture-token");
    strcpy(config->mqtt_host, "broker.example");
    strcpy(config->apn, "internet");
    config->mqtt_port = 8883u;
    assert(ivts_config_validate(config, NULL, 0) == 0u);
}

static void reset_fixture(void)
{
    memset(s_blob, 0, sizeof s_blob);
    s_blob_size = 0;
    s_blob_version = 0;
    s_load_error = IVTS_OK;
    s_record_writes = 0;
    s_config_writes = 0;
    s_fail_record_at = 0;
    s_ambiguous_record_at = 0;
    s_fail_config_at = 0;
    init_config(&s_base);
    s_active = s_base;
    s_active_exists = true;
    s_candidate = s_base;
    strcpy(s_candidate.mqtt_host, "candidate.example");
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_ERR_NOT_FOUND);
    assert(!app_config_txn_pending() && !app_config_txn_trial());
    assert(app_config_txn_state() == APP_CONFIG_TXN_NONE && app_config_txn_id()[0] == '\0');
}

static ivts_config_t stage_and_boot(void)
{
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK);
    assert(app_config_txn_state() == APP_CONFIG_TXN_STAGED);
    assert(app_config_txn_pending() && !app_config_txn_trial());
    assert(s_config_writes == 0u && strcmp(s_active.mqtt_host, s_base.mqtt_host) == 0);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    assert(app_config_txn_state() == APP_CONFIG_TXN_TRIAL && app_config_txn_trial());
    assert(strcmp(boot.mqtt_host, s_candidate.mqtt_host) == 0);
    return boot;
}

static void successful_confirmation(void)
{
    (void)stage_and_boot();
    assert(app_config_txn_confirm() == IVTS_OK);
    assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTED && !app_config_txn_pending());
    assert(!app_config_txn_trial() && s_config_writes == 1u);
    assert(strcmp(s_active.mqtt_host, s_candidate.mqtt_host) == 0);
    assert(app_config_txn_confirm() == IVTS_OK && s_config_writes == 1u);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK && !app_config_txn_pending());
    assert(strcmp(boot.mqtt_host, s_candidate.mqtt_host) == 0);
}

static void attempt_budget(void)
{
    (void)stage_and_boot();
    ivts_config_t second = s_active;
    assert(app_config_txn_boot(&second, false) == IVTS_OK && app_config_txn_trial());
    assert(strcmp(second.mqtt_host, s_candidate.mqtt_host) == 0);
    ivts_config_t third = s_active;
    assert(app_config_txn_boot(&third, false) == IVTS_OK);
    assert(strcmp(third.mqtt_host, s_base.mqtt_host) == 0);
    assert(app_config_txn_state() == APP_CONFIG_TXN_REVERTED && !app_config_txn_pending());
    assert(!app_config_txn_trial() && s_config_writes == 0u);
    assert(app_config_txn_boot(&third, false) == IVTS_OK && !app_config_txn_trial());
}

static void failed_checkpoint(unsigned failure)
{
    if (failure == 1u)
    {
        s_fail_record_at = 1u;
        assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_ERR_IO);
        assert(!app_config_txn_pending() && s_blob_size == 0u);
        ivts_config_t boot = s_active;
        assert(app_config_txn_boot(&boot, false) == IVTS_ERR_NOT_FOUND);
        return;
    }
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK);
    if (failure == 2u)
    {
        s_fail_record_at = 2u;
        ivts_config_t boot = s_active;
        assert(app_config_txn_boot(&boot, false) == IVTS_ERR_IO);
        assert(strcmp(boot.mqtt_host, s_base.mqtt_host) == 0 && !app_config_txn_trial());
        assert(app_config_txn_state() == APP_CONFIG_TXN_STAGED && app_config_txn_pending());
        assert(app_config_txn_confirm() == IVTS_ERR_INVALID_STATE);
        s_fail_record_at = 0;
        assert(app_config_txn_boot(&boot, false) == IVTS_OK && app_config_txn_trial());
        return;
    }
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    s_fail_record_at = failure;
    assert(app_config_txn_confirm() == IVTS_ERR_IO);
    if (failure == 3u)
    {
        assert(s_config_writes == 0u && app_config_txn_state() == APP_CONFIG_TXN_TRIAL);
    }
    else
    {
        assert(failure == 4u && s_config_writes == 1u);
        assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTING);
        assert(strcmp(s_active.mqtt_host, s_candidate.mqtt_host) == 0);
        assert(app_config_txn_cancel(false) == IVTS_ERR_INVALID_STATE);
    }
    s_fail_record_at = 0;
    boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    if (failure == 3u)
    {
        assert(app_config_txn_trial());
        assert(app_config_txn_confirm() == IVTS_OK);
    }
    assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTED && !app_config_txn_pending());
}

static void promotion_write_failure(void)
{
    (void)stage_and_boot();
    s_fail_config_at = 1u;
    assert(app_config_txn_confirm() == IVTS_ERR_IO);
    assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTING && app_config_txn_pending());
    assert(app_config_txn_cancel(false) == IVTS_ERR_INVALID_STATE);
    assert(strcmp(s_active.mqtt_host, s_base.mqtt_host) == 0);
    s_fail_config_at = 2u;
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_ERR_IO);
    assert(strcmp(boot.mqtt_host, s_candidate.mqtt_host) == 0 && !app_config_txn_trial());
    s_fail_config_at = 0;
    boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    assert(strcmp(boot.mqtt_host, s_candidate.mqtt_host) == 0);
    assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTED);
}

static void cancel_trial(void)
{
    (void)stage_and_boot();
    s_fail_record_at = s_record_writes + 1u;
    assert(app_config_txn_cancel(false) == IVTS_ERR_IO && app_config_txn_pending());
    s_fail_record_at = 0;
    assert(app_config_txn_cancel(false) == IVTS_OK && app_config_txn_pending());
    assert(app_config_txn_cancel(false) == IVTS_OK && s_config_writes == 0u);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK && !app_config_txn_trial());
    assert(strcmp(boot.mqtt_host, s_base.mqtt_host) == 0);
}

static void malformed_ledger(ivts_err_t error)
{
    (void)stage_and_boot();
    s_load_error = error;
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == error && app_config_txn_pending());
    assert(!app_config_txn_trial() && strcmp(boot.mqtt_host, s_base.mqtt_host) == 0);
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-2") == error);
    assert(app_config_txn_cancel(false) == error && app_config_txn_confirm() == error);
    assert(s_config_writes == 0u);
}

static void stale_base(bool committing)
{
    (void)stage_and_boot();
    if (committing)
    {
        s_fail_config_at = 1u;
        assert(app_config_txn_confirm() == IVTS_ERR_IO);
        s_fail_config_at = 0;
    }
    strcpy(s_active.apn, "newer-active-apn");
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_ERR_INVALID_STATE);
    assert(strcmp(boot.apn, "newer-active-apn") == 0);
    assert(strcmp(s_active.mqtt_host, s_base.mqtt_host) == 0);
    assert(app_config_txn_pending() == committing);
    if (committing)
    {
        assert(app_config_txn_confirm() == IVTS_ERR_INVALID_STATE);
    }
}

static void first_provisioning(void)
{
    ivts_config_defaults(&s_base);
    s_active = s_base;
    s_active_exists = false;
    ivts_config_t boot = stage_and_boot();
    assert(ivts_config_validate(&boot, NULL, 0) == 0u && !s_active_exists);
    assert(app_config_txn_cancel(false) == IVTS_OK && !s_active_exists);
    boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK && boot.auth_token[0] == '\0');
    assert(app_config_txn_stage(&s_base, &s_candidate, "first-setup") == IVTS_OK);
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    assert(app_config_txn_confirm() == IVTS_OK && s_active_exists);
}

static void idempotent_stage(void)
{
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK);
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK && s_record_writes == 1u);
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-2") == IVTS_ERR_INVALID_STATE);
    assert(app_config_txn_confirm() == IVTS_ERR_INVALID_STATE);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK && s_record_writes == 2u);
}

static void validate_inputs(void)
{
    assert(app_config_txn_boot(NULL, false) == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_confirm() == IVTS_ERR_INVALID_STATE);
    assert(app_config_txn_cancel(false) == IVTS_ERR_INVALID_STATE);
    assert(app_config_txn_stage(NULL, &s_candidate, "id") == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_stage(&s_base, NULL, "id") == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_stage(&s_base, &s_candidate, NULL) == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_stage(&s_base, &s_candidate, "") == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_stage(&s_base, &s_candidate, "bad/id") == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_stage(&s_base, &s_candidate, "123456789012345678901234567890123") == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_stage(&s_base, &s_base, "id") == IVTS_ERR_INVALID_ARG);
    s_candidate.tracking_source = UINT8_MAX;
    assert(app_config_txn_stage(&s_base, &s_candidate, "id") == IVTS_ERR_INVALID_ARG);
    s_candidate.tracking_source = IVTS_TRACKING_CONFIG;
    unsigned char bad = 2u;
    memcpy(&s_candidate.sleep_enabled, &bad, sizeof bad);
    assert(app_config_txn_stage(&s_base, &s_candidate, "id") == IVTS_ERR_INVALID_ARG);
    assert(s_blob_size == 0u && s_config_writes == 0u);
}

static void canonical_comparison(void)
{
    ivts_config_t noisy = s_base;
    memset(noisy.device_id + strlen(noisy.device_id) + 1u, 0xa5, sizeof noisy.device_id - strlen(noisy.device_id) - 1u);
    unsigned char *bytes = (unsigned char *)&noisy;
    for (size_t i = offsetof(ivts_config_t, command_subscribe_enabled) + sizeof(bool);
         i < offsetof(ivts_config_t, tracking_interval_ms); i++)
    {
        bytes[i] = 0xa5u;
    }
    for (size_t i = offsetof(ivts_config_t, tracking_source) + sizeof noisy.tracking_source; i < sizeof noisy; i++)
    {
        bytes[i] = 0xa5u;
    }
    assert(app_config_txn_stage(&s_base, &noisy, "same") == IVTS_ERR_INVALID_ARG);
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK);
    assert(app_config_txn_boot(&noisy, false) == IVTS_OK && app_config_txn_trial());
    assert(strcmp(noisy.mqtt_host, s_candidate.mqtt_host) == 0);
}

static void ambiguous_write(void)
{
    s_ambiguous_record_at = 1u;
    assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK);
    assert(app_config_txn_pending() && app_config_txn_state() == APP_CONFIG_TXN_STAGED);
    assert(app_config_txn_stage(&s_base, &s_candidate, "other") == IVTS_ERR_INVALID_STATE);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK && app_config_txn_trial());
    s_ambiguous_record_at = s_record_writes + 2u;
    assert(app_config_txn_confirm() == IVTS_OK);
    assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTED && !app_config_txn_pending() && !app_config_txn_trial());
    boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK && strcmp(boot.mqtt_host, s_candidate.mqtt_host) == 0);
}

static void identity_attempt_budget(bool change_identity)
{
    if (change_identity)
    {
        strcpy(s_candidate.device_id, "candidate-device");
    }
    assert(app_config_txn_stage(&s_base, &s_candidate, "identity-budget") == IVTS_OK);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    boot = s_active;
    assert(app_config_txn_boot(&boot, true) == IVTS_OK);
    unsigned checkpoints = s_record_writes;
    boot = s_active;
    assert(app_config_txn_boot(&boot, true) == IVTS_OK);
    if (change_identity)
    {
        assert(app_config_txn_trial() && s_record_writes == checkpoints);
        assert(strcmp(boot.device_id, "candidate-device") == 0);
        assert(app_config_txn_cancel(true) == IVTS_ERR_INVALID_STATE);
        boot = s_active;
        assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    }
    assert(!app_config_txn_trial() && app_config_txn_state() == APP_CONFIG_TXN_REVERTED);
    assert(strcmp(boot.device_id, s_base.device_id) == 0);
    assert(strcmp(boot.mqtt_host, s_base.mqtt_host) == 0);
}

static void staged_identity_data(void)
{
    strcpy(s_candidate.device_id, "candidate-device");
    assert(app_config_txn_stage(&s_base, &s_candidate, "staged-identity") == IVTS_OK);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, true) == IVTS_ERR_INVALID_STATE);
    assert(strcmp(boot.device_id, s_base.device_id) == 0);
    assert(app_config_txn_state() == APP_CONFIG_TXN_REVERTED && !app_config_txn_pending());
}

static void rollback_identity_data(bool checkpoint_failure)
{
    strcpy(s_candidate.device_id, "candidate-device");
    (void)stage_and_boot();
    assert(app_config_txn_cancel(false) == IVTS_OK);
    assert(app_config_txn_state() == APP_CONFIG_TXN_REVERTING);
    if (checkpoint_failure)
    {
        s_fail_record_at = s_record_writes + 1u;
    }
    ivts_config_t boot = s_active;
    ivts_err_t result = app_config_txn_boot(&boot, !checkpoint_failure);
    assert(result == (checkpoint_failure ? IVTS_ERR_IO : IVTS_OK));
    assert(app_config_txn_trial() && app_config_txn_pending());
    assert(strcmp(boot.device_id, "candidate-device") == 0);
    assert(app_config_txn_cancel(true) == IVTS_ERR_INVALID_STATE);
    s_fail_record_at = 0;
    boot = s_active;
    assert(app_config_txn_boot(&boot, false) == IVTS_OK);
    assert(strcmp(boot.device_id, s_base.device_id) == 0);
    assert(app_config_txn_state() == APP_CONFIG_TXN_REVERTED && !app_config_txn_pending());
    /* Data created after rollback belongs to the base; a later boot must never resurrect the candidate. */
    assert(app_config_txn_boot(&boot, true) == IVTS_OK);
    assert(strcmp(boot.device_id, s_base.device_id) == 0);
}

static void keep_deferred_identity(void)
{
    strcpy(s_candidate.device_id, "candidate-device");
    (void)stage_and_boot();
    assert(app_config_txn_cancel(false) == IVTS_OK);
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, true) == IVTS_OK);
    assert(app_config_txn_state() == APP_CONFIG_TXN_REVERTING && app_config_txn_trial());
    assert(app_config_txn_confirm() == IVTS_OK);
    assert(strcmp(s_active.device_id, "candidate-device") == 0);
    assert(app_config_txn_state() == APP_CONFIG_TXN_COMMITTED && !app_config_txn_pending());
}

static void stale_reverting(void)
{
    (void)stage_and_boot();
    assert(app_config_txn_cancel(false) == IVTS_OK);
    strcpy(s_active.apn, "newer-active-apn");
    ivts_config_t boot = s_active;
    assert(app_config_txn_boot(&boot, true) == IVTS_ERR_INVALID_STATE);
    assert(strcmp(boot.apn, "newer-active-apn") == 0);
    assert(app_config_txn_pending() && !app_config_txn_trial());
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    reset_fixture();
    const char *name = argv[1];
    if (strcmp(name, "stale_reverting") == 0)
    {
        stale_reverting();
    }
    else if (strcmp(name, "keep_deferred_identity") == 0)
    {
        keep_deferred_identity();
    }
    else if (strcmp(name, "staged_identity_data") == 0)
    {
        staged_identity_data();
    }
    else if (strcmp(name, "rollback_identity_data") == 0 || strcmp(name, "rollback_checkpoint_failure") == 0)
    {
        rollback_identity_data(strcmp(name, "rollback_checkpoint_failure") == 0);
    }
    else if (strcmp(name, "identity_budget") == 0 || strcmp(name, "same_id_budget") == 0)
    {
        identity_attempt_budget(strcmp(name, "identity_budget") == 0);
    }
    else if (strcmp(name, "confirm") == 0)
    {
        successful_confirmation();
    }
    else if (strcmp(name, "attempt_budget") == 0)
    {
        attempt_budget();
    }
    else if (strncmp(name, "checkpoint_", 11u) == 0)
    {
        unsigned failure = (unsigned)(name[11] - '0');
        failed_checkpoint(failure);
    }
    else if (strcmp(name, "promotion_failure") == 0)
    {
        promotion_write_failure();
    }
    else if (strcmp(name, "cancel") == 0)
    {
        cancel_trial();
    }
    else if (strcmp(name, "crc") == 0 || strcmp(name, "version") == 0 || strcmp(name, "read_io") == 0)
    {
        malformed_ledger(strcmp(name, "crc") == 0       ? IVTS_ERR_CRC
                         : strcmp(name, "version") == 0 ? IVTS_ERR_VERSION
                                                        : IVTS_ERR_IO);
    }
    else if (strcmp(name, "unknown_state") == 0 || strcmp(name, "bad_attempts") == 0)
    {
        assert(app_config_txn_stage(&s_base, &s_candidate, "trial-1") == IVTS_OK);
        s_blob[strcmp(name, "unknown_state") == 0 ? 0u : 1u] = UINT8_MAX;
        ivts_config_t boot = s_active;
        assert(app_config_txn_boot(&boot, false) != IVTS_OK && app_config_txn_pending());
        assert(strcmp(boot.mqtt_host, s_base.mqtt_host) == 0 && s_config_writes == 0u);
    }
    else if (strcmp(name, "stale_base") == 0 || strcmp(name, "stale_committing") == 0)
    {
        stale_base(strcmp(name, "stale_committing") == 0);
    }
    else if (strcmp(name, "first_setup") == 0)
    {
        first_provisioning();
    }
    else if (strcmp(name, "idempotent") == 0)
    {
        idempotent_stage();
    }
    else if (strcmp(name, "inputs") == 0)
    {
        validate_inputs();
    }
    else if (strcmp(name, "canonical") == 0)
    {
        canonical_comparison();
    }
    else if (strcmp(name, "ambiguous_write") == 0)
    {
        ambiguous_write();
    }
    else
    {
        assert(!"unknown fixture case");
    }
    printf("config transaction: %s passed\n", name);
    return 0;
}
