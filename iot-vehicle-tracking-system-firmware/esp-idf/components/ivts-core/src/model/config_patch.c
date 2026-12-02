/** @file config_patch.c
 * @brief Allowlisted local edits and application-effect classification.
 */
#include "ivts_core/model/config_patch.h"
#include <stddef.h>
#include <string.h>

typedef enum
{
    PATCH_STRING,
    PATCH_SECRET,
    PATCH_U16,
    PATCH_U32,
    PATCH_BOOL,
    PATCH_CLEAR
} patch_kind_t;
typedef struct
{
    const char *name;
    patch_kind_t kind;
    size_t offset;
    size_t capacity;
} patch_field_t;
#define FIELD(name, kind) {#name, kind, offsetof(ivts_config_t, name), sizeof(((ivts_config_t *)0)->name)}
static const patch_field_t fields[] = {
    FIELD(device_id, PATCH_STRING),
    FIELD(auth_token, PATCH_SECRET),
    FIELD(mqtt_host, PATCH_STRING),
    FIELD(mqtt_username, PATCH_STRING),
    FIELD(mqtt_password, PATCH_SECRET),
    FIELD(apn, PATCH_STRING),
    FIELD(obd_ble_addr, PATCH_STRING),
    FIELD(mqtt_port, PATCH_U16),
    FIELD(tracking_interval_ms, PATCH_U32),
    FIELD(heartbeat_interval_s, PATCH_U16),
    FIELD(alarm_interval_s, PATCH_U16),
    FIELD(ignition_off_hold_ms, PATCH_U16),
    FIELD(alarm_timeout_s, PATCH_U16),
    FIELD(ota_min_battery_mv, PATCH_U16),
    FIELD(ignition_adc_threshold_mv, PATCH_U16),
    FIELD(sleep_enabled, PATCH_BOOL),
    FIELD(imu_wakeup_enabled, PATCH_BOOL),
    {"clear_mqtt_password", PATCH_CLEAR, 0, 0},
};
#undef FIELD

const char *ivts_config_patch(const ivts_config_t *base, const ivts_json_obj_t *patch, bool identity_locked,
                              ivts_config_t *candidate, bool *requires_reboot, bool *requires_obd_restart)
{
    if (base == NULL || patch == NULL || candidate == NULL || requires_reboot == NULL || requires_obd_restart == NULL ||
        patch->index < 0 || patch->index >= patch->count || patch->tokens[patch->index].type != IVTS_JT_OBJ ||
        patch->tokens[patch->index].size == 0u)
    {
        return "config";
    }
    *candidate = *base;
    *requires_reboot = false;
    *requires_obd_restart = false;
    uint32_t seen = 0;
    bool clear_password = false;
    bool wrote_password = false;
    for (int i = patch->index + 1; i < patch->count; i++)
    {
        const ivts_jtok_t *key = &patch->tokens[i];
        if (key->parent != patch->index)
        {
            continue;
        }
        char name[48];
        if (ivts_json_get_str(patch->text, key, name, sizeof name) != IVTS_OK || i + 1 >= patch->count ||
            patch->tokens[i + 1].parent != patch->index || strlen(name) != (size_t)(key->end - key->start) ||
            memcmp(name, patch->text + key->start, strlen(name)) != 0)
        {
            return "field_name";
        }
        size_t field = 0;
        while (field < sizeof fields / sizeof fields[0] && strcmp(name, fields[field].name) != 0)
        {
            field++;
        }
        if (field == sizeof fields / sizeof fields[0])
        {
            return "unknown_field";
        }
        uint32_t bit = UINT32_C(1) << field;
        if ((seen & bit) != 0u)
        {
            return "duplicate_field";
        }
        seen |= bit;
        const patch_field_t *f = &fields[field];
        const ivts_jtok_t *value = &patch->tokens[++i];
        unsigned char *destination = (unsigned char *)candidate + f->offset;
        if (f->kind == PATCH_STRING || f->kind == PATCH_SECRET)
        {
            char text[IVTS_CFG_AUTH_TOKEN_SIZE];
            if (ivts_json_get_str(patch->text, value, text, f->capacity) != IVTS_OK)
            {
                return f->name;
            }
            if (f->kind == PATCH_SECRET && text[0] == '\0')
            {
                continue;
            }
            memset(destination, 0, f->capacity);
            memcpy(destination, text, strlen(text));
            wrote_password |= strcmp(f->name, "mqtt_password") == 0;
        }
        else if (f->kind == PATCH_BOOL || f->kind == PATCH_CLEAR)
        {
            bool parsed;
            if (ivts_json_get_bool(patch->text, value, &parsed) != IVTS_OK)
            {
                return f->name;
            }
            if (f->kind == PATCH_CLEAR)
            {
                clear_password = parsed;
            }
            else
            {
                memcpy(destination, &parsed, sizeof parsed);
            }
        }
        else
        {
            uint32_t parsed;
            if (ivts_json_get_u32(patch->text, value, &parsed) != IVTS_OK ||
                (f->kind == PATCH_U16 && parsed > UINT16_MAX))
            {
                return f->name;
            }
            if (f->kind == PATCH_U16)
            {
                uint16_t small = (uint16_t)parsed;
                memcpy(destination, &small, sizeof small);
            }
            else
            {
                memcpy(destination, &parsed, sizeof parsed);
                candidate->tracking_source = IVTS_TRACKING_CONFIG;
            }
        }
    }
    if (clear_password && wrote_password)
    {
        return "clear_mqtt_password";
    }
    if (clear_password)
    {
        memset(candidate->mqtt_password, 0, sizeof candidate->mqtt_password);
    }
    if (identity_locked && strcmp(base->device_id, candidate->device_id) != 0)
    {
        return "identity_locked";
    }
    if (!identity_locked && strcmp(base->device_id, candidate->device_id) != 0)
    {
        size_t n = strlen(candidate->device_id);
        if (n < 3u || n > IVTS_CFG_DEVICE_ID_MAX)
        {
            return "device_id";
        }
        for (size_t i = 0; i < n; i++)
        {
            char ch = candidate->device_id[i];
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' ||
                  ch == '-'))
            {
                return "device_id";
            }
        }
    }
    if (ivts_config_validate(candidate, NULL, 0) != 0u)
    {
        return "invalid_config";
    }
    *requires_reboot = strcmp(base->device_id, candidate->device_id) != 0 ||
                       strcmp(base->auth_token, candidate->auth_token) != 0 ||
                       strcmp(base->mqtt_host, candidate->mqtt_host) != 0 ||
                       strcmp(base->mqtt_username, candidate->mqtt_username) != 0 ||
                       strcmp(base->mqtt_password, candidate->mqtt_password) != 0 ||
                       strcmp(base->apn, candidate->apn) != 0 || base->mqtt_port != candidate->mqtt_port;
    *requires_obd_restart = strcmp(base->obd_ble_addr, candidate->obd_ble_addr) != 0;
    return NULL;
}
