/**
 * @file stubs/esp_system.h
 * @brief Declare reset classification and restart hooks used by host scenarios.
 *
 * Fixtures record restart requests or exit their captured task through a jump target. No host
 * restart is performed; scenario-owned state supplies the reset reason on the same thread.
 */
#pragma once

/**
 * @brief Record a restart request or leave the captured task as the scenario defines.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void esp_restart(void);

typedef enum
{
    ESP_RST_POWERON,
    ESP_RST_DEEPSLEEP,
    ESP_RST_SW,
    ESP_RST_PANIC,
    ESP_RST_INT_WDT,
    ESP_RST_TASK_WDT,
    ESP_RST_WDT,
    ESP_RST_USB,
    ESP_RST_JTAG,
    ESP_RST_EXT,
    ESP_RST_CPU_LOCKUP
} esp_reset_reason_t;
/**
 * @brief Read the scenario-supplied boot reset classification.
 * @return Scenario reset classification.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
esp_reset_reason_t esp_reset_reason(void);
