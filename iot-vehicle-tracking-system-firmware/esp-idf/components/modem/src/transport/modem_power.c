/**
 * @file src/transport/modem_power.c
 * @brief SIM7600 PWRKEY sequencing and modem light-sleep lock.
 *
 * Startup prepares the configured GPIO and optional PM lock. The link service calls the modem-task
 * operations to pulse PWRKEY and guard against restarting during module shutdown.
 * The transport tracks timing and lock requests. The link service determines when to change power.
 */
#include "transport/transport.h"
#include "platform/platform.h"
#include "modem_internal.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_pm.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "sdkconfig.h"

/* Startup initializes the GPIO and lock. The modem task alone changes lock and restart state. */
static int s_pwrkey_gpio; /**< App-supplied modem power-key GPIO stored during transport setup. */
static bool s_pwrkey_inverted; /**< App-supplied active-level inversion for the power-key output. */
static esp_pm_lock_handle_t s_pm; /**< Power-management lock created during modem transport setup. */
static bool s_pm_held; /**< The modem transport currently holds its light-sleep prevention lock. */
static uint64_t s_restart_at_ms; /**< Earliest restart time on the owning task's monotonic clock; zero when unarmed. */

#define POWER_STATE_TAG 0x4d500100u /**< Versioned RTC signature; the low byte encodes modem_power_state_t. */
#define SHUTDOWN_GUARD_MS 30000u /**< Minimum wait after shutdown, also restarted after an ESP-only reset. */

/* A single aligned word avoids a torn multi-field update if the ESP resets while recording state. */
static RTC_NOINIT_ATTR volatile uint32_t
    s_retained_power; /**< Volatile stores must reach RTC before a reset can interrupt a power transition. */

modem_power_state_t modem_power_state(void)
{
    uint32_t state = s_retained_power ^ POWER_STATE_TAG;
    return state <= MODEM_POWER_STARTUP_PENDING ? (modem_power_state_t)state : MODEM_POWER_UNKNOWN;
}

void modem_power_set_state(modem_power_state_t state) { s_retained_power = POWER_STATE_TAG | (uint32_t)state; }

void modem_power_init(void)
{
    /* RTC no-init survives software/watchdog resets. Never trust it after a supply-related reset. */
    switch (esp_reset_reason())
    {
    case ESP_RST_SW:
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_DEEPSLEEP:
    case ESP_RST_USB:
    case ESP_RST_JTAG:
    case ESP_RST_EXT:
    case ESP_RST_CPU_LOCKUP:
        break;
    default:
        modem_power_set_state(MODEM_POWER_UNKNOWN);
        break;
    }
    /* Uptime restarts at zero; the old monotonic deadline must not be reused. */
    modem_power_state_t power = modem_power_state();
    bool transition =
        power == MODEM_POWER_SHUTDOWN || power == MODEM_POWER_SHUTDOWN_PENDING || power == MODEM_POWER_STARTUP_PENDING;
    s_restart_at_ms = transition ? modem_now() + SHUTDOWN_GUARD_MS : 0;
}

bool modem_power_restart_is_blocked(void) { return modem_now() < s_restart_at_ms; }

esp_err_t modem_power_gpio_init(const modem_cfg_t *c)
{
    s_pwrkey_gpio = c->pin_pwrkey;
    s_pwrkey_inverted = c->pwrkey_inverted;
    gpio_config_t io = {.pin_bit_mask = (1ULL << c->pin_pwrkey) | (1ULL << c->pin_reset), .mode = GPIO_MODE_OUTPUT};
    const int reset_inactive = c->reset_inverted ? 0 : 1;
    gpio_set_level(c->pin_reset, reset_inactive); /* Preload the inactive latch before enabling the RESET driver. */
    ESP_RETURN_ON_ERROR(gpio_config(&io), MODEM_TAG, "pwrkey");
    gpio_set_level(c->pin_pwrkey, c->pwrkey_inverted ? 0 : 1); /* Release PWRKEY at its configured inactive level. */
    gpio_set_level(c->pin_reset, reset_inactive); /* Never asserted; link recovery uses guarded PWRKEY cycling. */
    return ESP_OK;
}

esp_err_t modem_pm_lock_create(void)
{
#if CONFIG_PM_ENABLE
    ESP_RETURN_ON_ERROR(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "modem", &s_pm), MODEM_TAG, "pm lock");
#endif
    return ESP_OK;
}

void modem_pm_hold(bool hold)
{
    /* Hold the PM lock during modem communication because light sleep gates UART. */
    if (s_pm == NULL || hold == s_pm_held)
    {
        return;
    }
    if (hold)
    {
        (void)esp_pm_lock_acquire(s_pm);
    }
    else
    {
        (void)esp_pm_lock_release(s_pm);
    }
    s_pm_held = hold;
}

void modem_power_pulse(uint32_t ms)
{
    int on = s_pwrkey_inverted ? 1 : 0;
    gpio_set_level(s_pwrkey_gpio, on);
    platform_delay_ms(ms);
    gpio_set_level(s_pwrkey_gpio, !on);
}

bool modem_power_down(void)
{
    if (modem_power_restart_is_blocked())
    {
        return false;
    }
    modem_power_set_state(MODEM_POWER_SHUTDOWN_PENDING);
    modem_power_pulse(3000);
    /*
     * The SIM7600 UART can remain active during shutdown. Hardware Design
     * Table 9 shows STATUS typically falling after 26 seconds. This PCB does
     * not wire STATUS.
     */
    s_restart_at_ms = modem_now() + SHUTDOWN_GUARD_MS;
    return true;
}
