/** @file config_portal.h
 * @brief App-task ownership of maintenance, local configuration and trial verification.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "ivts_core/model/telemetry.h"

/** Initialize after device configuration, identity and adapters are composed. */
void app_portal_init(bool cold_boot);
/** Consume qualified physical input and reserve maintenance before command/OTA reboot polling. */
void app_portal_poll_button(void);
/** Service a bounded local mailbox and maintenance deadlines from the app task. */
void app_portal_tick(uint64_t now_ms, ivts_ignition_t ignition);
/** Queue a BOOT-button/USB service request from any operating mode. */
void app_portal_request(void);
/** True while maintenance/trial/restart owns runtime and configuration. */
bool app_portal_busy(void);
/** Reserve the radio while opening/open/stopping, independent of a closed configuration trial. */
bool app_portal_reserves_radio(void);
/** Pending data or unknown configured storage that prevents changing its device identity. */
bool app_portal_identity_in_use(void);
