/**
 * @file src/device/app_device.c
 * @brief Application-owned device identity, provisioning and runtime configuration.
 *
 * Startup initializes policy and identity. The app task owns subsequent reads and changes.
 * Configuration replacement copies by value and invokes the bound runtime callback synchronously.
 * Boot and command handlers own validation and NVS access.
 */
#include "device/device.h"
#include <stddef.h>
static bool s_maintenance_active;
static bool s_local_service_active;
bool app_device_maintenance_active(void) { return s_maintenance_active; }
void app_device_set_maintenance_active(bool active) { s_maintenance_active = active; }
bool app_device_local_service_active(void) { return s_local_service_active; }
void app_device_set_local_service_active(bool active) { s_local_service_active = active; }

/* Startup initializes this state before the app task becomes its sole reader and writer. */
static ivts_config_t s_config; /**< Device policy copied at startup and updated by the app task. */
static uint32_t s_boot_id; /**< Current boot identity selected during startup. */
static bool s_is_provisioned; /**< Startup validation permits cloud operation. */
static bool s_is_tracking_enabled; /**< Runtime tracking choice restored from NVS. */
static void (*s_config_handler)(
    const ivts_config_t *); /**< Startup-bound callback applied synchronously on config replacement. */

const ivts_config_t *app_device_config(void) { return &s_config; }

void app_device_set_config(const ivts_config_t *config)
{
    s_config = *config;
    if (s_config_handler != NULL)
    {
        s_config_handler(&s_config);
    }
}

void app_device_bind_config_handler(void (*handler)(const ivts_config_t *config)) { s_config_handler = handler; }

uint32_t app_device_boot_id(void) { return s_boot_id; }
void app_device_set_boot_id(uint32_t boot_id) { s_boot_id = boot_id; }
bool app_device_is_provisioned(void) { return s_is_provisioned; }
void app_device_set_provisioned(bool provisioned) { s_is_provisioned = provisioned; }
bool app_device_tracking_enabled(void) { return s_is_tracking_enabled; }
void app_device_set_tracking_enabled(bool enabled) { s_is_tracking_enabled = enabled; }
