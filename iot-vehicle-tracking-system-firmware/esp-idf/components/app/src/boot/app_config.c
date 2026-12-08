/**
 * @file src/boot/app_config.c
 * @brief Mapping from device configuration and board capabilities to runtime policy.
 *
 * Startup and the runtime configuration callback use this mapper. It derives the axes and FSM
 * settings and hands the app runtime a copy. The caller owns device configuration validation
 * and persistence. The FSM owns policy decisions based on the resulting thresholds.
 */
#include "boot/boot.h"
#include "app_internal.h"
#include "board/board.h"
#include "platform/log.h"
#include "runtime/runtime.h"
#include "sdkconfig.h"

void app_config_apply(const ivts_config_t *c)
{
    bool real_sleep = c->sleep_enabled;
#if CONFIG_IVTS_FORCE_FAKE_SLEEP
    real_sleep = false;
#endif
    const ivts_axes_cfg_t axes_cfg = {
        .on_threshold_mv = c->ignition_adc_threshold_mv,
        .hysteresis_mv = CONFIG_IVTS_IGNITION_HYST_MV,
        .on_hold_ms = CONFIG_IVTS_IGNITION_ON_HOLD_MS,
        .off_hold_ms = c->ignition_off_hold_ms,
        .motion_quiet_ms = MOTION_QUIET_MS,
    };
    const ivts_fsm_cfg_t fsm_cfg = {
        .tracking_ms = c->tracking_interval_ms,
        .alarm_ms = (uint32_t)c->alarm_interval_s * 1000u,
        .alarm_timeout_ms = (uint32_t)c->alarm_timeout_s * 1000u,
        .heartbeat_s = c->heartbeat_interval_s,
        .status_ms = STATUS_PERIOD_MS,
        .check_ign_max_ms = CHECK_IGN_MAX_MS,
        .parked_settle_ms = PARKED_SETTLE_MS,
        .awake_max_ms = AWAKE_MAX_MS,
        .cutoff_wake_s = CONFIG_IVTS_CUTOFF_WAKE_S,
        .sleep_enabled = real_sleep,
        .imu_wakeup_enabled = c->imu_wakeup_enabled && board_imu_ok(),
        .deep_wake_on_motion = board_motion_deep_wake_capable(),
    };
    app_task_set_config(&axes_cfg, &fsm_cfg);
    const char *source = c->tracking_source == IVTS_TRACKING_DEFAULT    ? "default"
                         : c->tracking_source == IVTS_TRACKING_MIGRATED ? "migrated"
                                                                        : "config";
    IVTS_LOGI(APP_TAG, "tracking interval=%lums source=%s", (unsigned long)fsm_cfg.tracking_ms, source);
}
