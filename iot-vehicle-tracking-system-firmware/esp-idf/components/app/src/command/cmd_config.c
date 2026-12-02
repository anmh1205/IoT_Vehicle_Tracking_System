/**
 * @file src/command/cmd_config.c
 * @brief Validation and application of fields writable through cloud commands.
 *
 * The app task calls this handler through the command table. The editable-field table controls
 * which typed fields the draft accepts. Commit the complete candidate before applying runtime
 * policy. The command inbox owns receipt checkpoints and ACK retry.
 */
#include "command/command.h"
#include <stddef.h>
#include <string.h>
#include "device/device.h"
#include "storage/storage.h"
#include "sdkconfig.h"
#if CONFIG_IVTS_PORTAL_ENABLE
#include "device/device.h"
#endif

/** @brief JSON value types accepted by the editable policy map. */
typedef enum
{
    CMD_CONFIG_U16, /**< Unsigned 16-bit number. */
    CMD_CONFIG_BOOL /**< JSON boolean. */
} cmd_config_kind_t;

/** @brief Immutable policy field map read by the app task. */
static const struct
{
    const char *key; /**< Static JSON field name. */
    cmd_config_kind_t kind; /**< Type used to parse and copy the field. */
    size_t offset; /**< Byte offset in the candidate configuration. */
} k_policy_fields[] = {
    // clang-format off
    { "heartbeat_interval_s",      CMD_CONFIG_U16,  offsetof(ivts_config_t, heartbeat_interval_s) },
    { "alarm_interval_s",          CMD_CONFIG_U16,  offsetof(ivts_config_t, alarm_interval_s) },
    { "alarm_timeout_s",           CMD_CONFIG_U16,  offsetof(ivts_config_t, alarm_timeout_s) },
    { "ignition_off_hold_ms",       CMD_CONFIG_U16,  offsetof(ivts_config_t, ignition_off_hold_ms) },
    { "ota_min_battery_mv",        CMD_CONFIG_U16,  offsetof(ivts_config_t, ota_min_battery_mv) },
    { "ignition_adc_threshold_mv", CMD_CONFIG_U16,  offsetof(ivts_config_t, ignition_adc_threshold_mv) },
    { "sleep_enabled",            CMD_CONFIG_BOOL, offsetof(ivts_config_t, sleep_enabled) },
    { "imu_wakeup_enabled",       CMD_CONFIG_BOOL, offsetof(ivts_config_t, imu_wakeup_enabled) },
    // clang-format on
};

/** @brief Parse one mapped field before writing its typed value into the candidate. */
static bool apply_policy_field(const ivts_json_obj_t *params, const char *key, cmd_config_kind_t kind,
                               unsigned char *destination)
{
    if (kind == CMD_CONFIG_U16)
    {
        uint64_t parsed;
        if (!ivts_json_obj_get_u64(params, key, UINT16_MAX, &parsed))
        {
            return false;
        }
        uint16_t value = (uint16_t)parsed;
        memcpy(destination, &value, sizeof value);
    }
    else
    {
        bool value;
        if (!ivts_json_obj_get_bool(params, key, &value))
        {
            return false;
        }
        memcpy(destination, &value, sizeof value);
    }
    return true;
}

const char *cmd_config_handle(const cmd_envelope_t *command)
{
#if CONFIG_IVTS_PORTAL_ENABLE
    if (app_device_maintenance_active())
    {
        return "config_busy";
    }
#endif
    ivts_config_t config = *app_device_config();
    bool present = false;
    uint64_t period;
    if (ivts_json_obj_has(&command->params, "tracking_interval_ms"))
    {
        if (!ivts_json_obj_get_u64(&command->params, "tracking_interval_ms", IVTS_CFG_TRACKING_MS_MAX, &period))
        {
            return "invalid_config";
        }
        config.tracking_interval_ms = (uint32_t)period;
        config.tracking_source = IVTS_TRACKING_CONFIG;
        present = true;
    }
    else if (ivts_json_obj_has(&command->params, "tracking_interval_s"))
    {
        if (!ivts_json_obj_get_u64(&command->params, "tracking_interval_s", IVTS_CFG_TRACKING_S_MAX, &period) ||
            period < IVTS_CFG_TRACKING_S_MIN)
        {
            return "invalid_config";
        }
        config.tracking_interval_s = (uint16_t)period;
        config.tracking_interval_ms = (uint32_t)period * 1000u;
        config.tracking_source = IVTS_TRACKING_CONFIG;
        present = true;
    }
    for (size_t i = 0; i < sizeof k_policy_fields / sizeof k_policy_fields[0]; i++)
    {
        const char *key = k_policy_fields[i].key;
        if (!ivts_json_obj_has(&command->params, key))
        {
            continue;
        }
        if (!apply_policy_field(&command->params, key, k_policy_fields[i].kind,
                                (unsigned char *)&config + k_policy_fields[i].offset))
        {
            return "invalid_config";
        }
        present = true;
    }
    if (!present || ivts_config_validate(&config, NULL, 0) != 0u)
    {
        return "invalid_config";
    }
    if (storage_config_save(&config) != IVTS_OK)
    {
        return "persist_failed";
    }
    app_device_set_config(&config);
    return NULL;
}
