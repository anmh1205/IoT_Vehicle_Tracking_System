/**
 * @file src/power/usb.c
 * @brief Sample USB Serial/JTAG host presence while tolerating short SOF detection gaps.
 *
 * The app task polls this adapter before FSM steps. It owns the last observed connection time
 * without a lock; callers must remain on that task. Detection uses IDF's startup tick monitor,
 * independently of driver installation, and returns false if the USB module is unavailable.
 */
#include "board/board_power.h"
#include "sdkconfig.h"

#if CONFIG_SOC_USB_SERIAL_JTAG_SUPPORTED && CONFIG_USJ_ENABLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "platform/platform.h"

#define BOARD_USB_DISCONNECT_HOLD_MS 250u /**< Minimum sampled silence before reporting disconnect. */

static bool s_usb_seen; /**< App-task-owned marker; no host has been observed at startup. */
static uint64_t s_usb_seen_at_ms; /**< App-task-owned monotonic time of the latest positive sample. */
#endif

bool board_usb_is_connected(void)
{
#if CONFIG_SOC_USB_SERIAL_JTAG_SUPPORTED && CONFIG_USJ_ENABLE_USB_SERIAL_JTAG
    uint64_t now_ms = platform_uptime_ms();
    if (usb_serial_jtag_is_connected())
    {
        s_usb_seen = true;
        s_usb_seen_at_ms = now_ms;
    }
    return s_usb_seen && now_ms - s_usb_seen_at_ms < BOARD_USB_DISCONNECT_HOLD_MS;
#else
    return false;
#endif
}
