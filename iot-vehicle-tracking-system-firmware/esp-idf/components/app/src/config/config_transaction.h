/**
 * @file src/config/config_transaction.h
 * @brief Durable configuration trial and promotion owned by startup and the app task.
 *
 * The existing cfg record remains authoritative until confirmation. A separate versioned
 * record holds the previous and proposed configurations. Call boot after loading cfg and
 * resolving deployment defaults, before composing the modem. Runtime calls are serialized
 * by the app task; callers must prohibit other configuration writes while pending.
 */
#pragma once

#include <stdbool.h>
#include "ivts_core/base/err.h"
#include "ivts_core/model/config.h"

#define APP_CONFIG_TXN_ID_MAX 32u /**< Maximum transaction identifier length, excluding NUL. */

/** @brief Stable values encoded in the configuration transaction v1 record. */
typedef enum
{
    APP_CONFIG_TXN_NONE = 0,
    APP_CONFIG_TXN_STAGED,
    APP_CONFIG_TXN_TRIAL,
    APP_CONFIG_TXN_COMMITTING,
    APP_CONFIG_TXN_COMMITTED,
    APP_CONFIG_TXN_REVERTED,
    APP_CONFIG_TXN_REVERTING,
} app_config_txn_state_t;

/**
 * @brief Restore a transaction and select the boot configuration.
 *
 * A trial consumes its durable attempt before replacing config. At most two automatic attempts
 * are admitted. Pending records keep their trial identity beyond that budget until drained
 * or explicitly confirmed. Rollback is checkpointed at boot before selecting the base.
 * Interrupted confirmation is completed only if cfg still matches the base
 * or candidate. On error, config is unchanged, except that a successful cfg promotion
 * remains selected when only its completion checkpoint fails.
 *
 * @param[in,out] config Loaded active cfg with deployment defaults resolved.
 * @param identity_in_use Pending records/session or unknown configured storage protect their identity.
 * @retval IVTS_ERR_NOT_FOUND No transaction exists; this is normal on existing devices.
 * @note Context: Startup before workers use config. Blocking: synchronous NVS I/O.
 */
ivts_err_t app_config_txn_boot(ivts_config_t *config, bool identity_in_use);

/**
 * @brief Persist a validated candidate without changing cfg.
 * @param base Current configuration, which may be unprovisioned.
 * @param candidate Valid proposed configuration; cannot be equivalent to base.
 * @param id Nonempty ASCII alphanumeric, hyphen or underscore identifier, up to 32 bytes.
 * @note Context: App task. Blocking: synchronous NVS I/O. An identical pending request is idempotent.
 */
ivts_err_t app_config_txn_stage(const ivts_config_t *base, const ivts_config_t *candidate, const char *id);

/**
 * @brief Confirm a booted trial, checkpointing the decision before promoting cfg.
 * @note Context: App task. Blocking: synchronous NVS I/O. COMMITTED is idempotent.
 */
ivts_err_t app_config_txn_confirm(void);

/**
 * @brief Request rollback of a stage or trial; boot checkpoints completion before selecting the base.
 * @param identity_in_use True prevents cancelling an identity already used by pending records.
 * @note Context: App task. Blocking: synchronous NVS I/O. REVERTING/REVERTED are idempotent.
 * A durable COMMITTING decision cannot be cancelled.
 */
ivts_err_t app_config_txn_cancel(bool identity_in_use);

/** Whether this ledger changes the identity used to encode queued records. */
bool app_config_txn_identity_changed(void);

/** @brief True for a pending transaction or unreadable ledger; blocks competing config writes. */
bool app_config_txn_pending(void);
/** @brief True only when this boot successfully selected a durably counted trial. */
bool app_config_txn_trial(void);
/** @brief Return the last readable durable phase. Context: startup, then app task only. */
app_config_txn_state_t app_config_txn_state(void);
/** @brief Borrow the last readable transaction ID; empty if no readable record exists. */
const char *app_config_txn_id(void);
