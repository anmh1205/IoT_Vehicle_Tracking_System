/**
 * @file driver/usb_serial_jtag.h
 * @brief Declare the host-controlled USB SOF monitor used by the board fixture.
 *
 * Single-threaded fixtures supply the result; no driver, interrupt or SDK state is allocated.
 * This stub must expose the same connection-query signature as ESP-IDF.
 */
#pragma once
#include <stdbool.h>
/** @brief Return the fixture's current SOF presence. @return Mock host connection state. */
bool usb_serial_jtag_is_connected(void);
