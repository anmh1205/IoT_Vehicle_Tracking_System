/**
 * @file stubs/esp_log.h
 * @brief Type-check suppressed logs and optionally forward logs to fixture recorders.
 *
 * Host scenarios run logging synchronously. The default macros evaluate the tag and compile-check
 * formatting without printing or evaluating log arguments; capture modes delegate arguments and
 * storage ownership to fixture callbacks.
 */
#pragma once
#include <stdio.h>

#ifdef IVTS_TEST_CAPTURE_WARN
/** @brief Record a warning through the synchronous host fixture callback; arguments are borrowed. */
void fixture_log_warning(const char *tag, const char *format, ...);
#define ESP_LOGW(tag, ...) fixture_log_warning(tag, __VA_ARGS__)
#else
#define ESP_LOGW(tag, ...)                \
    do                                    \
    {                                     \
        (void)(tag);                      \
        if (0)                            \
        {                                 \
            fprintf(stderr, __VA_ARGS__); \
        }                                 \
    } while (0)
#endif
#ifdef IVTS_TEST_CAPTURE_INFO
/**
 * @brief Record an INFO line through the active fixture callback.
 * @param tag Borrowed log tag.
 * @param format Borrowed printf-style format string.
 * @param ... Arguments consumed by the format string.
 * @note Context: Single-threaded host fixture; no real SDK wait or task is created.
 */
void fixture_log_info(const char *tag, const char *format, ...);
#define ESP_LOGI(tag, ...) fixture_log_info(tag, __VA_ARGS__)
#else
#define ESP_LOGI(tag, ...) ESP_LOGW(tag, __VA_ARGS__)
#endif
#define ESP_LOGE(tag, ...) ESP_LOGW(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) ESP_LOGW(tag, __VA_ARGS__)
