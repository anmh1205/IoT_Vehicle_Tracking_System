/**
 * @file src/boot/app_boot.c
 * @brief Ordered startup, persistent state recovery and boot identity.
 *
 * The startup task opens the event queue before starting producers and loads NVS before
 * resolving provisioning. It restores identity and OTA boot context before launching the
 * app task. Adapter initialization is delegated to wiring. The entry point handles restart.
 */
#include "persist/persist.h"
#include "boot/boot.h"
#include "session/motion_alarm.h"
#include "app_internal.h"
#include "board/board_power.h"
#include "board/board_sensors.h"
#include "command/command.h"
#include "device/device.h"
#include "platform/log.h"
#include "esp_system.h"
#include "fw/fw_update.h"
#include "ota/ota.h"
#include "ivts_core/base/str.h"
#include "ivts_core/fsm/cutoff.h"
#include "ivts_core/model/record.h"
#include "platform/platform.h"
#include "runtime/runtime.h"
#include "sdkconfig.h"
#include "config/config_transaction.h"
#include "config/config_portal.h"
#include "session/session_tracker.h"
#include "storage/storage.h"
#include "storage/nvs_store.h"
#include "sdkconfig.h"

#define BOOT_ID_ATTEMPTS 3u /**< Maximum counter allocation attempts on a cold boot. */
#define BOOT_ID_RETRY_MS 20u /**< Delay between failed counter allocations in milliseconds. */

/** @brief Fill empty deployment fields and report any default that does not fit. */
static bool fill_deploy_defaults(ivts_config_t *c)
{
    /** @brief Startup-local map from configuration buffers to deployment defaults. */
    const struct
    {
        char *dst; /**< Writable destination. */
        size_t size; /**< Capacity in bytes. */
        const char *value; /**< Static default text. */
    } fields[] = {
        {c->device_id, sizeof c->device_id, CONFIG_IVTS_DEFAULT_DEVICE_ID},
        {c->auth_token, sizeof c->auth_token, CONFIG_IVTS_DEFAULT_AUTH_TOKEN},
        {c->mqtt_host, sizeof c->mqtt_host, CONFIG_IVTS_MQTT_HOST},
        {c->apn, sizeof c->apn, CONFIG_IVTS_APN},
        {c->mqtt_username, sizeof c->mqtt_username, CONFIG_IVTS_MQTT_USER},
        {c->mqtt_password, sizeof c->mqtt_password, CONFIG_IVTS_MQTT_PASS},
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++)
    {
        if (fields[i].dst[0] == '\0' && ivts_str_copy(fields[i].dst, fields[i].size, fields[i].value) != IVTS_OK)
        {
            fields[i].dst[0] = '\0';
            ok = false;
        }
    }
    if (c->mqtt_port == 0u)
    {
        c->mqtt_port = (uint16_t)CONFIG_IVTS_MQTT_PORT;
    }
    return ok;
}

/** @brief Create the app event queue and log allocation failure. */
static bool init_event_queue(void)
{
    if (app_events_init())
    {
        return true;
    }
    IVTS_LOGE(APP_TAG, "init step=event_queue result=fail");
    return false;
}

/** @brief Restore command, tracking, session and alarm records before runtime starts. */
static void load_persisted_state(ivts_config_t *config)
{
    app_cmd_init();
    (void)storage_config_load(config, CONFIG_IVTS_CONFIRMED_V2_TRACKING_DEVICE_ID);
    bool tracking_enabled = app_device_tracking_enabled();
    (void)app_records_tracking_load(&tracking_enabled);
    app_device_set_tracking_enabled(tracking_enabled);
    app_session_restore();
    app_alarm_restore();
}

/** @brief Apply deployment defaults and log configuration issues before admitting cloud access. */
static bool resolve_provisioning(ivts_config_t *config)
{
    /* A complete NVS/trial configuration owns even deliberately empty optional credentials. */
    if (ivts_config_validate(config, NULL, 0) == 0u)
    {
        return true;
    }
    bool defaults_ok = fill_deploy_defaults(config);
    ivts_cfg_issue_t config_issues[IVTS_CFG_F_COUNT];
    size_t config_issue_count = ivts_config_validate(config, config_issues, IVTS_CFG_F_COUNT);
    for (size_t i = 0; i < config_issue_count && i < IVTS_CFG_F_COUNT; i++)
    {
        IVTS_LOGW(APP_TAG, "config invalid field=%u reason=%u", (unsigned)config_issues[i].field,
                  (unsigned)config_issues[i].reason);
    }
    return defaults_ok && config_issue_count == 0u;
}

/** @brief Allocate a cold-boot ID past the counter and all recovered ordering references. */
static uint32_t app_boot_allocate_id(void)
{
    uint32_t boot_id = 0;
    ivts_err_t allocated = IVTS_ERR_IO;
    for (unsigned attempt = 0; attempt < BOOT_ID_ATTEMPTS; attempt++)
    {
        if (attempt != 0u)
        {
            platform_delay_ms(BOOT_ID_RETRY_MS);
        }
        allocated = storage_boot_id_next(&boot_id);
        if (allocated == IVTS_OK)
        {
            break;
        }
    }

    uint32_t newest = 0;
    uint32_t candidate;
    bool found = storage_queue_boot_watermark(&newest);
    if (app_session_boot_watermark(&candidate) && (!found || ivts_boot_id_is_after(candidate, newest)))
    {
        newest = candidate;
        found = true;
    }
    if (app_alarm_has_unsent() && (!found || ivts_boot_id_is_after(app_alarm_view()->boot_id, newest)))
    {
        newest = app_alarm_view()->boot_id;
        found = true;
    }
    if (allocated == IVTS_OK && (!found || ivts_boot_id_is_after(boot_id, newest)))
    {
        return boot_id;
    }
    if (allocated != IVTS_OK && storage_boot_id_load(&candidate) == IVTS_OK &&
        (!found || ivts_boot_id_is_after(candidate, newest)))
    {
        newest = candidate;
        found = true;
    }

    /* Without a readable reference, start at one. No recovered record can precede this boot. */
    boot_id = found ? newest + 1u : 1u;
    ivts_err_t saved = storage_boot_id_save(boot_id);
    IVTS_LOGW(APP_TAG, "boot identity=fallback id=%lu reference=%s allocation=%s checkpoint=%s", (unsigned long)boot_id,
              IVTS_LOG_YES(found), ivts_err_name(allocated), ivts_err_name(saved));
    return boot_id;
}

/** @brief Reuse a valid deep-sleep identity or allocate and retain a cold-boot identity. */
static void restore_boot_identity(void)
{
    uint32_t seq = 0;
    uint32_t boot_id = 0;
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP || !app_rtc_ctx_load(&boot_id, &seq))
    {
        boot_id = app_boot_allocate_id();
        app_rtc_ctx_save(boot_id, 0, 0);
    }
    app_device_set_boot_id(boot_id);
}

/** @brief Recheck a retained cutoff before modem initialization and sleep with timer wake only. */
static bool boot_cutoff_gate(uint16_t ignition_threshold_mv)
{
    bool latched = false;
    ivts_err_t latch_result = storage_cutoff_load(&latched);
    uint16_t vehicle_mv = 0u;
    uint16_t device_mv = 0u;
    ivts_err_t sample_result = board_power_read(&vehicle_mv, &device_mv);
    if (latch_result != IVTS_OK)
    {
        IVTS_LOGW(APP_TAG, "cutoff latch result=%s action=continue_boot", ivts_err_name(latch_result));
        latched = false;
    }
    bool enter = ivts_cutoff_remains_active(latched, sample_result == IVTS_OK, vehicle_mv, ignition_threshold_mv);
    if (!enter)
    {
        if (latched && sample_result == IVTS_OK && vehicle_mv > ignition_threshold_mv)
        {
            (void)storage_cutoff_save(false);
        }
        return false;
    }

    if (sample_result == IVTS_OK)
    {
        app_session_tick(IVTS_IGN_OFF, app_device_tracking_enabled(), app_device_boot_id());
        app_rtc_ctx_save(app_device_boot_id(), app_msg_seq_current(), IVTS_ST_SLEEP);
    }
    IVTS_LOGW(APP_TAG, "cutoff enter vehicle=%umV sample=%s wake=%us", (unsigned)vehicle_mv,
              ivts_err_name(sample_result), (unsigned)CONFIG_IVTS_CUTOFF_WAKE_S);
    const board_sleep_req_t request = {
        .deep = true,
        .seconds = CONFIG_IVTS_CUTOFF_WAKE_S,
        .arm_imu = false,
    };
    (void)board_sleep(&request);
    /* A successful deep sleep never returns. If entry was rejected, keep the modem uninitialized. */
    return true;
}

/** @brief Raise each firmware tag to DEBUG when enabled by the build. */
static void apply_log_levels(void)
{
#if CONFIG_IVTS_LOG_DEBUG
    static const char *const tags[] = IVTS_LOG_TAGS;
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++)
    {
        esp_log_level_set(tags[i], ESP_LOG_DEBUG);
    }
#endif
}

bool app_boot_init(void)
{
    apply_log_levels();
    if (!init_event_queue())
    {
        return false;
    }
    ivts_sink_t sink = app_events_sink();
    if (!app_wiring_init_board(sink) || !app_wiring_init_storage(sink))
    {
        return false;
    }

    ivts_config_t config = {0};
    load_persisted_state(&config);
    bool provisioned = resolve_provisioning(&config);
#if CONFIG_IVTS_PORTAL_ENABLE
    ivts_err_t transaction = app_config_txn_boot(&config, app_portal_identity_in_use());
    if (transaction != IVTS_OK && transaction != IVTS_ERR_NOT_FOUND)
    {
        IVTS_LOGW(APP_TAG, "config trial recovery=%s", ivts_err_name(transaction));
        if (app_config_txn_pending())
        {
            /* Do not capture data under an uncertain identity while recovery still needs a checkpoint. */
            return false;
        }
    }
    provisioned = resolve_provisioning(&config);
#endif
    restore_boot_identity();
    if (boot_cutoff_gate(config.ignition_adc_threshold_mv))
    {
        return false;
    }
    /*
     * Disable automatic light sleep. The app sleep controller coordinates
     * modem and BLE shutdown before asking the board to sleep.
     */
    ivts_err_t e = board_set_auto_light_sleep(false);
    if (e != IVTS_OK)
    {
        IVTS_LOGW(APP_TAG, "init step=power_management result=%s", ivts_err_name(e));
    }
    app_config_apply(&config);
    if (!app_wiring_init_modem(sink, &config, provisioned))
    {
        return false;
    }
    app_wiring_init_obd(sink, &config);
    if (!app_wiring_init_ota(sink))
    {
        return false;
    }

    app_device_set_config(&config);
    app_device_bind_config_handler(app_config_apply);
    app_fw_update_restore_at_boot(app_cmd_retain_receipt);
    app_wiring_register_acks();
    app_portal_init(esp_reset_reason() != ESP_RST_DEEPSLEEP);
    IVTS_LOGI(APP_TAG, "firmware version=%s partition=%s pending_verify=%s", ota_running_version(),
              ota_running_partition(), IVTS_LOG_YES(ota_image_pending_verify()));
    IVTS_LOGI(APP_TAG, "device id=%s boot_id=%lu provisioned=%s tracking=%s broker=%s:%u",
              config.device_id[0] != '\0' ? config.device_id : "-", (unsigned long)app_device_boot_id(),
              IVTS_LOG_YES(provisioned), IVTS_LOG_YES(app_device_tracking_enabled()),
              config.mqtt_host[0] != '\0' ? config.mqtt_host : "-", (unsigned)config.mqtt_port);
    IVTS_LOGI(APP_TAG, "init result=ok sd=%s queue=%lu", IVTS_LOG_OK(storage_sd_ok()),
              (unsigned long)storage_queue_count());
    return true;
}
