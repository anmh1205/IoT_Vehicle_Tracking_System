/**
 * @file usb_sleep_fixture.c
 * @brief Exercise USB connection filtering and portable sleep selection with deterministic time.
 *
 * The host process owns all fixture state and calls the real board USB sampler and FSM synchronously.
 * Mock host traffic and time must not depend on a driver or scheduler; assertions cover re-entry,
 * disconnect, and unchanged motion/timer wakes in simulated sleep.
 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "board/board_power.h"
#include "ivts_core/fsm/fsm.h"
#include "ivts_core/fsm/cutoff.h"
#include "ivts_core/fsm/axes.h"
#include "sdkconfig.h"

static bool s_connected; /**< Single-threaded mock SOF connection result. */
static uint64_t s_now_ms; /**< Single-threaded monotonic test clock. */

bool usb_serial_jtag_is_connected(void) { return s_connected; }
uint64_t platform_uptime_ms(void) { return s_now_ms; }

/** @brief Check positive samples hold through short gaps and expire at the disconnect boundary. */
static void check_detection(bool available)
{
    assert(!board_usb_is_connected());
    s_connected = true;
    assert(board_usb_is_connected() == available);
    s_connected = false;
    s_now_ms = 249u;
    assert(board_usb_is_connected() == available);
    s_now_ms = 250u;
    assert(!board_usb_is_connected());
    s_connected = true;
    s_now_ms = 1000u;
    assert(board_usb_is_connected() == available);
    s_connected = false;
    s_now_ms = 1100u;
    assert(board_usb_is_connected() == available);
    s_connected = true;
    s_now_ms = 1200u;
    assert(board_usb_is_connected() == available);
    s_connected = false;
    s_now_ms = 1449u;
    assert(board_usb_is_connected() == available);
    s_now_ms = 1450u;
    assert(!board_usb_is_connected());
}

/** @brief Check both sleep entry paths and later steps against the selected policy. */
static void check_selection(bool enabled, bool usb, bool deep, bool heartbeat)
{
    ivts_fsm_t fsm = {.state = heartbeat ? IVTS_ST_HEARTBEAT : IVTS_ST_PARKED};
    ivts_fsm_cfg_t cfg = {
        .sleep_enabled = enabled,
        .imu_wakeup_enabled = true,
        .deep_wake_on_motion = deep,
        .heartbeat_s = 60u,
    };
    ivts_fsm_in_t in = {.now = 1u, .ignition = IVTS_IGN_OFF, .publish_idle = true, .usb_connected = usb};
    ivts_fsm_out_t out;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    ivts_sleep_mode_t expected = !enabled || usb ? IVTS_SLEEP_FAKE : deep ? IVTS_SLEEP_DEEP : IVTS_SLEEP_LIGHT;
    assert(out.sleep_mode == expected && fsm.sleep_mode == expected);
    assert((out.actions & IVTS_ACT_SLEEP) != 0u && out.sleep_arm_motion && out.sleep_s == 60u);
    in.now = 2u;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_SLEEP && out.actions == 0u);
    if (expected != IVTS_SLEEP_FAKE)
    {
        return;
    }
    in.usb_connected = false;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    if (enabled)
    {
        assert(fsm.state == IVTS_ST_CHECK_IGN && (out.actions & IVTS_ACT_WAKE) != 0u);
        in.now++;
        ivts_fsm_step(&fsm, &cfg, &in, &out);
        in.now++;
        ivts_fsm_step(&fsm, &cfg, &in, &out);
        assert(out.sleep_mode == (deep ? IVTS_SLEEP_DEEP : IVTS_SLEEP_LIGHT));
    }
    else
    {
        assert(fsm.state == IVTS_ST_SLEEP && out.actions == 0u);
    }
    fsm = (ivts_fsm_t){.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_FAKE};
    in.usb_connected = usb;
    in.motion = IVTS_MOTION_MOVING;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.wake == IVTS_WAKE_MOTION && (out.actions & IVTS_ACT_WAKE) != 0u);
    fsm = (ivts_fsm_t){.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_FAKE};
    in.motion = IVTS_MOTION_STATIONARY;
    in.now = 60000u;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.wake == IVTS_WAKE_TIMER && (out.actions & IVTS_ACT_WAKE) != 0u);
}

static void check_cutoff(void)
{
    ivts_cutoff_t cutoff = {0};
    ivts_fsm_t fsm = {.state = IVTS_ST_PARKED};
    ivts_fsm_cfg_t cfg = {.cutoff_wake_s = CONFIG_IVTS_CUTOFF_WAKE_S, .heartbeat_s = 120u};
    ivts_fsm_in_t in = {
        .now = 1u, .ignition = IVTS_IGN_OFF, .publish_idle = true, .cutoff_requested = true, .usb_connected = true};
    ivts_fsm_out_t out;

    ivts_axes_t axes;
    ivts_axes_cfg_t axes_cfg = {.on_threshold_mv = 13000u, .hysteresis_mv = 500u};
    ivts_axes_init(&axes);
    (void)ivts_axes_on_power(&axes, &axes_cfg, 12200u, 1u);
    assert(axes.ign == IVTS_IGN_OFF); /* IGN OFF remains meaningful with the 12 V feed present. */

    /* A short 9.5 V cranking dip cannot request cutoff. */
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 9500u, 0u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 9500u, 1000u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 9500u, 2000u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 9500u, 3000u, 12000u, 500u, 30000u));

    cutoff = (ivts_cutoff_t){0};
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 0u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 29999u, 12000u, 500u, 30000u));
    assert(ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 30000u, 12000u, 500u, 30000u));
    assert(ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 12000u, 31000u, 12000u, 500u, 30000u));
    assert(ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 12499u, 32000u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 12500u, 33000u, 12000u, 500u, 30000u));

    cutoff = (ivts_cutoff_t){0};
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 0u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 12000u, 29000u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 29500u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 59499u, 12000u, 500u, 30000u));
    assert(ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 59500u, 12000u, 500u, 30000u));

    cutoff = (ivts_cutoff_t){0};
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 0u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_UNKNOWN, 11999u, 10000u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 10001u, 12000u, 500u, 30000u));
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 40000u, 12000u, 500u, 30000u));
    assert(ivts_cutoff_on_sample(&cutoff, IVTS_IGN_OFF, 11999u, 40001u, 12000u, 500u, 30000u));
    assert(ivts_cutoff_remains_active(true, true, 12000u, 13000u));
    assert(ivts_cutoff_remains_active(true, true, 12999u, 13000u));
    assert(ivts_cutoff_remains_active(true, true, 13000u, 13000u));
    assert(!ivts_cutoff_remains_active(true, true, 13001u, 13000u));
    assert(ivts_cutoff_remains_active(true, false, 14000u, 13000u));
    assert(!ivts_cutoff_remains_active(false, true, 9500u, 13000u)); /* Unlatched boot uses runtime debounce. */
    assert(!ivts_cutoff_remains_active(false, false, 0u, 13000u)); /* A latch read error is treated as unset. */
    assert(!ivts_cutoff_on_sample(&cutoff, IVTS_IGN_ON, 13000u, 41000u, 12000u, 500u, 30000u));

    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_SLEEP && out.sleep_mode == IVTS_SLEEP_DEEP);
    assert(out.sleep_s == CONFIG_IVTS_CUTOFF_WAKE_S && out.sleep_s <= 45u && !out.sleep_arm_motion);
    assert((out.actions & (IVTS_ACT_CUTOFF | IVTS_ACT_SLEEP)) == (IVTS_ACT_CUTOFF | IVTS_ACT_SLEEP));

    fsm = (ivts_fsm_t){.state = IVTS_ST_HEARTBEAT};
    in.now = 2u;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_PARKED && (out.actions & IVTS_ACT_SLEEP) == 0u);
    in.now = 3u;
    ivts_fsm_step(&fsm, &cfg, &in, &out);
    assert(fsm.state == IVTS_ST_SLEEP && out.sleep_s <= 60u && !out.sleep_arm_motion);
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 5);
    if (argc == 2)
    {
        if (strcmp(argv[1], "cutoff") == 0)
        {
            check_cutoff();
        }
        else
        {
            check_detection(atoi(argv[1]) != 0);
        }
    }
    else
    {
        check_selection(atoi(argv[1]) != 0, atoi(argv[2]) != 0, atoi(argv[3]) != 0, atoi(argv[4]) != 0);
    }
    return 0;
}
