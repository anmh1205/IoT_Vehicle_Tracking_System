/**
 * @file stubs/sdkconfig.h
 * @brief Supply deterministic application defaults for host fixture builds.
 *
 * The host compiler reads these constants instead of a device sdkconfig. Values are test-only,
 * and selected options allow command-line overrides; the header has no runtime state or tasks.
 */
#pragma once
#define CONFIG_IVTS_MODEM_CA_CERT "host-fixture-ca.pem" /**< Test-only application setting used by host fixtures. */

#define CONFIG_IVTS_DEFAULT_DEVICE_ID "fixture" /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_DEFAULT_AUTH_TOKEN "fixture-token" /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_MQTT_HOST "mqtt.example.test" /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_MQTT_PORT 1883 /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_MQTT_USER "" /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_MQTT_PASS "" /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_APN "test" /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_IGNITION_ON_HOLD_MS 1500 /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_IGNITION_HYST_MV 500 /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_POWER_SAMPLE_MS 500 /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_CUTOFF_THRESHOLD_MV 12000 /**< Test-only low-voltage cutoff setting. */
#define CONFIG_IVTS_CUTOFF_HYST_MV 500 /**< Test-only cutoff hysteresis setting. */
#define CONFIG_IVTS_CUTOFF_DEBOUNCE_S 30 /**< Test-only cutoff debounce setting. */
#define CONFIG_IVTS_CUTOFF_WAKE_S 45 /**< Test-only cutoff timer period. */
#define CONFIG_IVTS_IMU_THRESHOLD 8 /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_GNSS_PERIOD_S 1 /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_MODEM_RETAIN_MAX_SLEEP_S 300 /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_CONFIRMED_V2_TRACKING_DEVICE_ID "" /**< Test-only application setting used by host fixtures. */
#define CONFIG_IVTS_OBD_POLL_MS 1000 /**< Test-only application setting used by host fixtures. */
#ifndef CONFIG_IVTS_REPLAY_BATCH_MIN
#define CONFIG_IVTS_REPLAY_BATCH_MIN 1 /**< Test-only application setting used by host fixtures. */
#endif
#ifndef CONFIG_IVTS_REPLAY_BATCH_MAX_WAIT_MS
#define CONFIG_IVTS_REPLAY_BATCH_MAX_WAIT_MS 0 /**< Test-only application setting used by host fixtures. */
#endif

#ifndef CONFIG_IVTS_FAKE_SLEEP_ON_USB
#define CONFIG_IVTS_FAKE_SLEEP_ON_USB 1 /**< Test-only application setting used by host fixtures. */
#endif
