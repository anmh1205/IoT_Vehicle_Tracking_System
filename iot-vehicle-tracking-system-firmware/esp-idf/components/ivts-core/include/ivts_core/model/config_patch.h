/** @file config_patch.h
 * @brief Strict local patches; transport and persistence remain outside core.
 */
#pragma once
#include "ivts_core/model/config.h"
#include "ivts_core/payload/json_fields.h"

/** Validate a partial local patch without modifying base. Empty secrets preserve existing values.
 * Returns NULL on success, otherwise a static offending field or validation error name.
 * Caller owns all data; no allocation, SDK calls or shared state.
 */
const char *ivts_config_patch(const ivts_config_t *base, const ivts_json_obj_t *patch, bool identity_locked,
                              ivts_config_t *candidate, bool *requires_reboot, bool *requires_obd_restart);
