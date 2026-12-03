/**
 * @file include/config_portal/config_portal.h
 * @brief Bounded SoftAP transport for app-owned configuration operations.
 *
 * Startup configures the adapter once. The app task starts/stops the portal and
 * takes copied requests; the HTTP worker owns sockets, authentication and its
 * response buffer. Configuration and persistence remain application concerns.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "ivts_core/base/err.h"

#define CONFIG_PORTAL_BODY_MAX 2048u /**< Maximum HTTP request body bytes, excluding NUL. */
#define CONFIG_PORTAL_RESPONSE_MAX 3072u /**< Maximum JSON reply bytes, excluding NUL. */
#define CONFIG_PORTAL_TRANSACTION_SIZE 33u /**< Lowercase hexadecimal transaction ID plus NUL. */

/** @brief Startup-only credentials copied by config_portal_init(). */
typedef struct
{
    const char *ssid; /**< Required 1..32-byte SSID, borrowed only for initialization. */
    const char *password; /**< Unique 12..63-byte printable WPA2 password. */
    const char *setup_secret; /**< Separate unique 16..64-byte printable setup secret. */
} config_portal_cfg_t;

/** @brief Operations transported to the sole application configuration owner. */
typedef enum
{
    CONFIG_PORTAL_STATUS,
    CONFIG_PORTAL_CONFIG,
    CONFIG_PORTAL_VALIDATE,
    CONFIG_PORTAL_STAGE,
    CONFIG_PORTAL_TRANSACTION,
    CONFIG_PORTAL_CONFIRM,
    CONFIG_PORTAL_CANCEL,
    CONFIG_PORTAL_CLOSE,
} config_portal_operation_t;

/** @brief Request copied into caller-owned storage by the application task. */
typedef struct
{
    uint32_t ticket; /**< Adapter-assigned correlation; never reuse a stale response ticket. */
    config_portal_operation_t operation;
    char body[CONFIG_PORTAL_BODY_MAX + 1u];
    char transaction_id[CONFIG_PORTAL_TRANSACTION_SIZE];
} config_portal_request_t;

/** @brief Initialize boot-lifetime mailbox and copy credentials. Call once before starting the app. */
ivts_err_t config_portal_init(const config_portal_cfg_t *config);
/** @brief Start a one-client WPA2 SoftAP, HTTP server and DNS redirector from the app task. */
ivts_err_t config_portal_start(void);
/** @brief Stop HTTP/DNS/Wi-Fi and revoke sessions. App task only; may wait for bounded network deadlines. */
ivts_err_t config_portal_stop(void);
/** @brief Read whether the portal owns radio/server resources, including incomplete shutdown. */
bool config_portal_is_running(void);
/** @brief Read whether shutdown has begun and must be retried before maintenance ownership is released. */
bool config_portal_is_stopping(void);
/** @brief Copy the monotonic time of the latest accepted login/authenticated API request. */
uint64_t config_portal_last_activity_ms(void);
/** @brief Take the pending request once without waiting; call from the app task. */
bool config_portal_take_request(config_portal_request_t *request);
/** @brief Copy an app-generated JSON response if its ticket is still outstanding. */
void config_portal_respond(uint32_t ticket, int http_status, const char *json);
