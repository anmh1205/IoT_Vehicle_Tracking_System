/**
 * @file src/board.c
 * @brief Board startup, peripheral wiring and capability status.
 *
 * App wiring calls this file before starting clock and sensor consumers. Startup owns the capability flags.
 * The board task starts after shared I2C and ADC setup. RTC and IMU drivers own their registers and
 * transfers.
 * The app owns ignition and sleep policy.
 */
#include "board_internal.h"
#include "board/board_hw.h"
#include "drivers/drivers.h"
#include "power/power.h"
#include "driver/gpio.h"
#include "esp_system.h"
#include "platform/log.h"
#include "platform/platform.h"

/* Startup sets the capability flags once and publishes them before consumers run. */
static bool s_imu_ok; /**< Startup result indicating that the IMU driver initialized successfully. */

/** @brief Return the upper-case log name of the last controller reset. */
static const char *reset_reason_name(void)
{
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON:
        return "POWERON";
    case ESP_RST_EXT:
        return "EXTERNAL";
    case ESP_RST_SW:
        return "SOFTWARE";
    case ESP_RST_PANIC:
        return "PANIC";
    case ESP_RST_INT_WDT:
        return "INT_WDT";
    case ESP_RST_TASK_WDT:
        return "TASK_WDT";
    case ESP_RST_WDT:
        return "WDT";
    case ESP_RST_DEEPSLEEP:
        return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:
        return "BROWNOUT";
    case ESP_RST_SDIO:
        return "SDIO";
    case ESP_RST_USB:
        return "USB";
    case ESP_RST_JTAG:
        return "JTAG";
    case ESP_RST_EFUSE:
        return "EFUSE";
    case ESP_RST_PWR_GLITCH:
        return "PWR_GLITCH";
    case ESP_RST_CPU_LOCKUP:
        return "CPU_LOCKUP";
    default:
        return "UNKNOWN";
    }
}
static bool s_rtc_ok; /**< Startup result indicating that the RTC driver initialized successfully. */
static bool s_led_ok; /**< Startup result gating writes to the LED GPIO. */

ivts_err_t board_init(const board_cfg_t *cfg)
{
    if (cfg == NULL || cfg->sink.fn == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    board_power_capture_wake(); /* Capture the boot wake cause before configuring peripherals. */
    esp_err_t button_error = board_setup_button_init(cfg->setup_button_enabled);
    if (button_error != ESP_OK)
    {
        return board_err(button_error);
    }
    /*
     * GPIO33/35/37 have no pulls at reset (ESP32-S3 datasheet, Table 2-1). Explicitly keep outputs
     * and interrupts disabled on these unused R8-conflicting nets. CTS and INT2 are peripheral outputs;
     * RESET is active low with a SIM7600 internal pull-up, so never drive GPIO35 or add a pull-down.
     * gpio_reset_pin() is unsuitable: IDF enables a pull-up. PWRKEY and RTS are left to their owners.
     */
    const gpio_config_t unused = {
        .pin_bit_mask = (1ULL << BOARD_PIN_MODEM_CTS) | (1ULL << BOARD_PIN_MODEM_RESET) | (1ULL << BOARD_PIN_IMU_INT2),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t e = gpio_config(&unused);
    if (e != ESP_OK)
    {
        return board_err(e);
    }
    gpio_config_t led = {.pin_bit_mask = 1ULL << BOARD_PIN_LED, .mode = GPIO_MODE_OUTPUT};
    s_led_ok = gpio_config(&led) == ESP_OK;
    board_led_set(false);

    board_task_configure(cfg);
    e = board_i2c_init();
    if (e != ESP_OK)
    {
        return board_err(e);
    } /* RTC and IMU depend on the same I2C bus. */

    s_rtc_ok = (ds3231_init(BOARD_DEV_RTC, BOARD_RTC_I2C_ADDR, BOARD_RTC_I2C_HZ) == ESP_OK);
    if (cfg->imu_enabled)
    {
        const lis3dsh_cfg_t imu_cfg = {
            .i2c_device = BOARD_DEV_IMU,
            .primary_address = BOARD_IMU_I2C_ADDR_PRIMARY,
            .alternate_address = BOARD_IMU_I2C_ADDR_ALT,
            .i2c_speed_hz = BOARD_IMU_I2C_HZ,
            .int_gpio = BOARD_PIN_IMU_INT1,
            .threshold = cfg->imu_threshold,
        };
        s_imu_ok = (lis3dsh_init(&imu_cfg) == ESP_OK);
    }
    const power_adc_cfg_t adc_cfg = {
        .vehicle_gpio = BOARD_PIN_ADC_VEHICLE,
        .device_gpio = BOARD_PIN_ADC_DEVICE,
        .divider = BOARD_ADC_DIVIDER,
        .vehicle_gain_ppm = BOARD_ADC_GAIN_VEHICLE_PPM,
        .device_gain_ppm = BOARD_ADC_GAIN_DEVICE_PPM,
    };
    e = power_adc_init(&adc_cfg);
    if (e != ESP_OK)
    {
        return board_err(e);
    } /* Ignition inference requires vehicle supply voltage from the ADC. */
    e = board_task_start();
    if (e != ESP_OK)
    {
        return board_err(e);
    }
    IVTS_LOGI(BOARD_TAG, "boot reset=%s wake=%s rtc=%s imu=%s led=%s sample=%ums", reset_reason_name(),
              board_wake_name(board_wake_cause()), IVTS_LOG_OK(s_rtc_ok),
              cfg->imu_enabled ? IVTS_LOG_OK(s_imu_ok) : "off", IVTS_LOG_OK(s_led_ok), (unsigned)cfg->power_sample_ms);
    return IVTS_OK;
}

bool board_imu_ok(void) { return s_imu_ok; }
bool board_rtc_ok(void) { return s_rtc_ok; }
void board_led_set(bool on)
{
    if (s_led_ok)
    {
        gpio_set_level(BOARD_PIN_LED, on ? 1 : 0);
    }
}

uint64_t board_uptime_ms(void) { return platform_uptime_ms(); }
