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
#include "board/board_power.h"
#include "ivts_core/fsm/fsm.h"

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

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 5);
    if (argc == 2)
    {
        check_detection(atoi(argv[1]) != 0);
    }
    else
    {
        check_selection(atoi(argv[1]) != 0, atoi(argv[2]) != 0, atoi(argv[3]) != 0, atoi(argv[4]) != 0);
    }
    return 0;
}
