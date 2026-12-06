/**
 * @file src/nvs/nvs_store.c
 * @brief Versioned IVTS NVS envelope, device configuration and boot counter.
 *
 * App startup initializes NVS and reads device configuration. App and OTA tasks save typed records
 * synchronously.
 * Each operation owns its NVS handle and stack buffer. Blob writes commit before returning success.
 * App and core code own layout migrations and configuration policy.
 */
#include "storage_internal.h"
#include "platform/log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ivts_core/base/crc32.h"
#include "platform/platform.h"

#include <string.h>

#define NS "ivts" /**< NVS namespace for IVTS records. */
#define KEY_CFG "cfg" /**< NVS key for the configuration blob. */
#define KEY_BOOT "boot" /**< NVS key for the persistent boot counter. */
#define KEY_CUTOFF "cutoff" /**< Durable low-voltage cutoff latch. */
#define BLOB_MAGIC 0x49565453u /**< Numeric format identifier for an IVTS record envelope. */
#define CFG_VERSION 3u /**< Payload layout version with tracking provenance. */
#define CFG_V1_SIZE 422u /**< Deployed seconds-only layout, including trailing padding. */
#define CFG_V2_SIZE 428u /**< Deployed milliseconds layout without provenance. */
#define BLOB_PAYLOAD_MAX STORAGE_RECORD_PAYLOAD_MAX /**< Maximum payload bytes in the envelope buffer. */

_Static_assert(offsetof(ivts_config_t, command_subscribe_enabled) == 420u &&
                   offsetof(ivts_config_t, tracking_interval_s) == 406u &&
                   offsetof(ivts_config_t, tracking_interval_ms) == 424u &&
                   offsetof(ivts_config_t, tracking_source) == CFG_V2_SIZE && sizeof(ivts_config_t) == 432u,
               "deployed config prefix and v3 layout");

/** @brief Header stored before the payload and copied through a call-local NVS buffer. */
typedef struct
{
    uint32_t magic; /**< Envelope format identifier, checked before version or CRC. */
    uint16_t version; /**< Payload layout version. */
    uint16_t len; /**< Payload byte length, checked separately from the version. */
    uint32_t crc; /**< CRC32 of the payload bytes. */
} blob_hdr_t;

esp_err_t storage_nvs_init(void)
{
    /* Propagate an initialization error because NVS holds essential IVTS state. */
    return nvs_flash_init();
}

/**
 * @brief Write and commit a header and payload under @p key.
 * @retval ESP_ERR_INVALID_SIZE Payload exceeds the bounded record buffer.
 */
static esp_err_t blob_save(const char *key, uint16_t ver, const void *payload, size_t len)
{
    uint8_t buf[sizeof(blob_hdr_t) + BLOB_PAYLOAD_MAX];
    if (len > sizeof(buf) - sizeof(blob_hdr_t))
    {
        return ESP_ERR_INVALID_SIZE;
    }
    blob_hdr_t h = {BLOB_MAGIC, ver, (uint16_t)len, ivts_crc32(0, payload, len)};
    memcpy(buf, &h, sizeof h);
    memcpy(buf + sizeof h, payload, len);
    nvs_handle_t nh;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &nh);
    if (e != ESP_OK)
    {
        return e;
    }
    e = nvs_set_blob(nh, key, buf, sizeof h + len);
    if (e == ESP_OK)
    {
        e = nvs_commit(nh);
    }
    nvs_close(nh);
    return e;
}

ivts_err_t storage_record_save(const char *key, uint16_t version, const void *buffer, size_t len)
{
    if (key == NULL || buffer == NULL || len > BLOB_PAYLOAD_MAX)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    return platform_err_from_esp(blob_save(key, version, buffer, len));
}

ivts_err_t storage_record_load(const char *key, uint16_t ver, void *payload, size_t len)
{
    uint8_t buf[sizeof(blob_hdr_t) + BLOB_PAYLOAD_MAX];
    if (key == NULL || payload == NULL || len > BLOB_PAYLOAD_MAX)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    size_t n = sizeof buf;
    nvs_handle_t nh;
    esp_err_t e = nvs_open(NS, NVS_READONLY, &nh);
    if (e == ESP_ERR_NVS_NOT_FOUND)
    {
        return IVTS_ERR_NOT_FOUND;
    } /* The IVTS namespace has not been created. */
    if (e != ESP_OK)
    {
        return IVTS_ERR_IO;
    }
    e = nvs_get_blob(nh, key, buf, &n);
    nvs_close(nh);
    if (e == ESP_ERR_NVS_NOT_FOUND)
    {
        return IVTS_ERR_NOT_FOUND;
    }
    if (e != ESP_OK)
    {
        return IVTS_ERR_IO;
    }
    blob_hdr_t h;
    if (n < sizeof h)
    {
        return IVTS_ERR_CRC;
    }
    memcpy(&h, buf, sizeof h);
    if (h.magic != BLOB_MAGIC)
    {
        return IVTS_ERR_CRC;
    }
    if (h.version != ver || h.len != len || n != sizeof h + len)
    {
        return IVTS_ERR_VERSION;
    }
    if (ivts_crc32(0, buf + sizeof h, len) != h.crc)
    {
        return IVTS_ERR_CRC;
    }
    memcpy(payload, buf + sizeof h, len);
    return IVTS_OK;
}

/** @brief Load the frozen v1 or v2 prefix and translate it in caller-owned storage. */
static ivts_err_t storage_config_read_legacy(ivts_config_t *out)
{
    memset(out, 0, sizeof *out);
    ivts_err_t result = storage_record_load(KEY_CFG, 2u, out, CFG_V2_SIZE);
    if (result == IVTS_OK)
    {
        /* The v2 migration and an explicit 1000 ms update could write identical bytes. */
        out->tracking_source =
            out->tracking_interval_s == IVTS_CFG_DEFAULT_TRACKING_S && out->tracking_interval_ms == 1000u
                ? IVTS_TRACKING_V2_UNKNOWN
                : IVTS_TRACKING_CONFIG;
        return IVTS_OK;
    }
    if (result != IVTS_ERR_VERSION)
    {
        return result;
    }
    result = storage_record_load(KEY_CFG, 1u, out, CFG_V1_SIZE);
    if (result != IVTS_OK)
    {
        return result;
    }
    out->tracking_interval_ms = out->tracking_interval_s == IVTS_CFG_DEFAULT_TRACKING_S
                                    ? IVTS_CFG_DEFAULT_TRACKING_MS
                                    : (uint32_t)out->tracking_interval_s * 1000u;
    out->tracking_source = IVTS_TRACKING_MIGRATED;
    return IVTS_OK;
}

ivts_err_t storage_config_load(ivts_config_t *out, const char *confirmed_v2_device_id)
{
    if (out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    ivts_err_t r = storage_record_load(KEY_CFG, CFG_VERSION, out, sizeof *out);
    bool checkpoint = r == IVTS_ERR_VERSION;
    if (checkpoint)
    {
        r = storage_config_read_legacy(out);
    }
    if (r == IVTS_OK)
    {
        if (out->tracking_source == IVTS_TRACKING_V2_UNKNOWN && out->tracking_interval_ms == 1000u &&
            out->tracking_interval_s == IVTS_CFG_DEFAULT_TRACKING_S && confirmed_v2_device_id != NULL &&
            confirmed_v2_device_id[0] != '\0' &&
            strncmp(out->device_id, confirmed_v2_device_id, sizeof out->device_id) == 0)
        {
            out->tracking_interval_ms = IVTS_CFG_DEFAULT_TRACKING_MS;
            out->tracking_source = IVTS_TRACKING_MIGRATED;
            checkpoint = true;
        }
        if (out->tracking_interval_ms < IVTS_CFG_TRACKING_MS_MIN ||
            out->tracking_interval_ms > IVTS_CFG_TRACKING_MS_MAX || out->tracking_source > IVTS_TRACKING_V2_UNKNOWN)
        {
            r = IVTS_ERR_INVALID_ARG;
        }
        else if (checkpoint)
        {
            /* The interval and provenance share one CRC-checked NVS commit. */
            ivts_err_t saved = storage_config_save(out);
            IVTS_LOGI(STORAGE_TAG, "config migrate version=3 result=%s", ivts_err_name(saved));
        }
    }
    if (r != IVTS_OK)
    {
        ivts_config_defaults(out);
        if (r != IVTS_ERR_NOT_FOUND)
        {
            ivts_event_t ev = {.type = IVTS_EV_CONFIG_CORRUPT, .ts_ms = platform_uptime_ms()};
            ev.u.config_corrupt.err = (int32_t)r;
            storage_emit(&ev);
            IVTS_LOGW(STORAGE_TAG, "config load result=%s action=defaults", ivts_err_name(r));
        }
    }
    return r;
}

ivts_err_t storage_config_save(const ivts_config_t *cfg)
{
    if (cfg == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    /* Use the core rules to reject an invalid configuration before persisting it. */
    if (cfg->tracking_source > IVTS_TRACKING_V2_UNKNOWN || ivts_config_validate(cfg, NULL, 0) != 0u)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    return storage_record_save(KEY_CFG, CFG_VERSION, cfg, sizeof *cfg);
}

ivts_err_t storage_boot_id_next(uint32_t *out)
{
    if (out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    nvs_handle_t nh;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &nh);
    if (e != ESP_OK)
    {
        return platform_err_from_esp(e);
    }
    uint32_t v = 0;
    e = nvs_get_u32(nh, KEY_BOOT, &v);
    if (e == ESP_ERR_NVS_NOT_FOUND)
    {
        v = 0;
        e = ESP_OK;
    }
    if (e == ESP_OK)
    {
        v++;
        e = nvs_set_u32(nh, KEY_BOOT, v);
        if (e == ESP_OK)
        {
            e = nvs_commit(nh);
        }
    }
    nvs_close(nh);
    if (e == ESP_OK)
    {
        *out = v;
    }
    return platform_err_from_esp(e);
}

ivts_err_t storage_boot_id_load(uint32_t *out)
{
    if (out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    nvs_handle_t nh;
    esp_err_t e = nvs_open(NS, NVS_READONLY, &nh);
    if (e == ESP_ERR_NVS_NOT_FOUND)
    {
        return IVTS_ERR_NOT_FOUND;
    }
    if (e != ESP_OK)
    {
        return platform_err_from_esp(e);
    }
    uint32_t boot_id;
    e = nvs_get_u32(nh, KEY_BOOT, &boot_id);
    nvs_close(nh);
    if (e == ESP_ERR_NVS_NOT_FOUND)
    {
        return IVTS_ERR_NOT_FOUND;
    }
    if (e == ESP_OK)
    {
        *out = boot_id;
    }
    return platform_err_from_esp(e);
}

ivts_err_t storage_boot_id_save(uint32_t boot_id)
{
    nvs_handle_t nh;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &nh);
    if (e != ESP_OK)
    {
        return platform_err_from_esp(e);
    }
    e = nvs_set_u32(nh, KEY_BOOT, boot_id);
    if (e == ESP_OK)
    {
        e = nvs_commit(nh);
    }
    nvs_close(nh);
    return platform_err_from_esp(e);
}

ivts_err_t storage_cutoff_load(bool *active)
{
    if (active == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    uint8_t value = 0u;
    ivts_err_t error = storage_record_load(KEY_CUTOFF, 1u, &value, sizeof value);
    if (error == IVTS_ERR_NOT_FOUND)
    {
        *active = false;
        return IVTS_OK;
    }
    if (error == IVTS_OK)
    {
        *active = value == 1u;
    }
    return error;
}

ivts_err_t storage_cutoff_save(bool active)
{
    uint8_t value = active ? 1u : 0u;
    return storage_record_save(KEY_CUTOFF, 1u, &value, sizeof value);
}
