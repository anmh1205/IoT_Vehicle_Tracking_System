/**
 * @file stubs/esp_attr.h
 * @brief Erase target memory-placement attributes for host fixture compilation.
 *
 * Host translation units include these empty macros in place of SDK placement attributes.
 * They allocate no state and impose no threading behavior; target section placement is not modeled.
 */
#pragma once
#define IRAM_ATTR /**< No section placement on the host. */
#define RTC_DATA_ATTR /**< No retained RTC section on the host. */
#define RTC_NOINIT_ATTR /**< Host scenarios explicitly simulate resets of ordinary state. */
