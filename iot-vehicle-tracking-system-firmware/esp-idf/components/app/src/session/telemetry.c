/**
 * @file src/session/telemetry.c
 * @brief App-owned sensor snapshots and RAW record capture.
 *
 * The app task applies source-specific validity and age checks to adapter data. Publishers
 * borrow snapshots or capture caller-owned records with boot identity and a sequence for replay.
 * Adapters own acquisition. Payload encoding and offline storage happen after capture.
 */
#include "session/telemetry.h"
#include "app_internal.h"
#include <string.h>
#include "board/board.h"
#include "platform/log.h"
#include "obd/obd.h"
#include "sdkconfig.h"
#include "device/device.h"
#include "session/session_tracker.h"

/* The app task owns the snapshot and source timestamps. Publishers borrow the snapshot on that task. */
static ivts_telemetry_t s_snapshot; /**< App-owned telemetry view borrowed by app publishers. */
static uint64_t s_obd_sample_ms; /**< Monotonic source time of the latest OBD sample; zero when absent. */
static uint64_t s_gnss_sample_ms; /**< Monotonic source time of the latest GNSS report. */
static uint64_t s_capture_rtc_ms; /**< Latest trusted RTC value used as the subsecond capture anchor. */
static uint64_t s_capture_rtc_observed_at_ms; /**< Monotonic uptime when the current RTC anchor was first observed. */

void app_telemetry_set_axes(const ivts_axes_t *axes)
{
    s_snapshot.ignition = axes->ign;
    s_snapshot.motion = axes->motion;
    s_snapshot.vehicle = ivts_axes_vehicle(axes);
}

void app_telemetry_refresh(uint64_t now_ms)
{
    uint64_t age_ms = s_obd_sample_ms != 0u ? now_ms - s_obd_sample_ms : UINT32_MAX;
    s_snapshot.obd_sample_age_ms = age_ms < UINT32_MAX ? (uint32_t)age_ms : UINT32_MAX;
    if (now_ms - s_gnss_sample_ms > 3000u * CONFIG_IVTS_GNSS_PERIOD_S)
    {
        s_snapshot.gnss.fix_valid = false;
    }
}

const ivts_telemetry_t *app_telemetry_view(void) { return &s_snapshot; }

void app_telemetry_consume_imu_peak(void) { s_snapshot.imu_accel_delta_mmps2 = 0; }

void app_telemetry_set_device(ivts_device_state_t d, ivts_sleep_mode_t m)
{
    s_snapshot.device_state = d;
    s_snapshot.sleep_mode = m;
}

/** @brief Seed a readable but untrusted RTC from a valid GNSS UTC fix. */
static void sync_rtc_from_gnss(const ivts_event_t *ev)
{
    if (ev->u.gnss.fix_valid && ev->u.gnss.ts_unix_ms != 0u)
    {
        uint64_t rtc_ms = 0;
        bool trusted = false;
        /*
         * Set the untrusted RTC from a valid GNSS UTC fix. This time source
         * works without a cellular network connection.
         */
        if (board_time_get(&rtc_ms, &trusted) == IVTS_OK && !trusted &&
            board_time_set(ev->u.gnss.ts_unix_ms) == IVTS_OK)
        {
            IVTS_LOGI(APP_TAG, "rtc sync source=gnss unix_ms=%llu", (unsigned long long)ev->u.gnss.ts_unix_ms);
        }
    }
}

/** @brief Update the app fix and sample time, log validity changes and attempt RTC seeding. */
static void on_gnss_fix(const ivts_event_t *ev)
{
    if (ev->u.gnss.fix_valid != s_snapshot.gnss.fix_valid)
    {
        IVTS_LOGI(APP_TAG, "gnss fix=%s sats=%u", IVTS_LOG_YES(ev->u.gnss.fix_valid), (unsigned)ev->u.gnss.sats);
    }
    s_snapshot.gnss = ev->u.gnss;
    s_gnss_sample_ms = ev->ts_ms;
    sync_rtc_from_gnss(ev);
}

/** @brief Copy supply voltages; power ticks do not measure IMU acceleration. */
static void on_power_sample(const ivts_event_t *ev)
{
    s_snapshot.vehicle_mv = ev->u.power.vehicle_mv;
    s_snapshot.device_mv = ev->u.power.device_mv;
}

/** @brief Keep only the last serviced motion interrupt's observed delta, including zero. */
static void on_motion(const ivts_event_t *ev) { s_snapshot.imu_accel_delta_mmps2 = ev->u.motion_irq.imu_delta_mmps2; }

/** @brief Copy the OBD measurement and its source timestamp into the app snapshot. */
static void on_obd_sample(const ivts_event_t *ev)
{
    s_snapshot.obd = ev->u.obd_sample;
    s_obd_sample_ms = ev->ts_ms;
}

/** @brief Invalidate stored OBD measurements and diagnostics on BLE disconnect. */
static void clear_obd_data(void)
{
    s_obd_sample_ms = 0u;
    memset(&s_snapshot.obd, 0, sizeof s_snapshot.obd);
    s_snapshot.obd_readiness.valid = false;
    s_snapshot.dtc_stored.valid = false;
    s_snapshot.dtc_pending.valid = false;
    s_snapshot.dtc_permanent.valid = false;
}

/** @brief Update BLE and ECU status and invalidate measurements on disconnect. */
static void on_obd_link(const ivts_event_t *ev)
{
    if (s_snapshot.obd_ble_connected && !ev->u.obd_link.connected)
    {
        s_snapshot.obd_connect_fail_5m++;
    }
    s_snapshot.obd_ble_connected = ev->u.obd_link.connected != 0u;
    s_snapshot.obd_elm_ready = ev->u.obd_link.elm_ready != 0u;
    s_snapshot.obd_ecu_state = (ivts_ecu_state_t)ev->u.obd_link.ecu;
    if (!s_snapshot.obd_ble_connected)
    {
        clear_obd_data();
    }
}

/** @brief Copy the adapter's mutex-protected readiness and DTC snapshots. */
static void on_obd_diag_ready(void)
{
    (void)obd_diag_copy(&s_snapshot.obd_readiness, &s_snapshot.dtc_stored, &s_snapshot.dtc_pending,
                        &s_snapshot.dtc_permanent);
}

void app_telemetry_on_event(const ivts_event_t *ev)
{
    switch (ev->type)
    {
    case IVTS_EV_GNSS_FIX:
        on_gnss_fix(ev);
        break;
    case IVTS_EV_POWER_SAMPLE:
        on_power_sample(ev);
        break;
    case IVTS_EV_MOTION_IRQ:
        on_motion(ev);
        break;
    case IVTS_EV_OBD_SAMPLE:
        on_obd_sample(ev);
        break;
    case IVTS_EV_OBD_LINK:
        on_obd_link(ev);
        break;
    case IVTS_EV_OBD_DIAG_READY:
        on_obd_diag_ready();
        break;
    default:
        break;
    }
}

/**
 * @brief Estimate capture UTC within a trusted RTC second using elapsed monotonic time.
 *
 * The DS3231M reports whole seconds. Anchor on the first observation of each RTC
 * value and cap at the end of that second. A failed read retains the existing
 * untrusted timestamp behavior. Context: App task, with the RTC I2C read timeout.
 */
static uint64_t app_telemetry_capture_unix_ms(uint64_t now_ms)
{
    uint64_t rtc_ms = app_clock_unix_ms_or_zero(NULL);
    if (rtc_ms != s_capture_rtc_ms)
    {
        s_capture_rtc_ms = rtc_ms;
        s_capture_rtc_observed_at_ms = now_ms;
    }
    if (rtc_ms == 0u)
    {
        return 0u;
    }
    uint64_t elapsed_ms = now_ms - s_capture_rtc_observed_at_ms;
    uint64_t remaining_ms = 999u - rtc_ms % 1000u;
    return rtc_ms + (elapsed_ms < remaining_ms ? elapsed_ms : remaining_ms);
}

void app_record_capture(ivts_record_t *r)
{
    const ivts_telemetry_t *t = app_telemetry_view();
    memset(r, 0, sizeof *r);
    r->boot_id = app_device_boot_id();
    r->seq = app_msg_seq_next();
    uint64_t now_ms = app_now();
    r->uptime_ms = (uint32_t)now_ms;
    r->captured_unix_ms = app_telemetry_capture_unix_ms(now_ms);
    r->gnss = t->gnss;
    r->sample_ages_known = true;
    r->gnss_sample_age_ms = r->gnss.fix_valid ? (uint32_t)(now_ms - s_gnss_sample_ms) : UINT32_MAX;
    r->obd_sample_age_ms = t->obd_sample_age_ms;
    if (t->obd_ble_connected && t->obd_elm_ready && t->obd_sample_age_ms <= OBD_SAMPLE_MAX_AGE_MS)
    {
        r->obd = t->obd;
    }
    r->vehicle_mv = t->vehicle_mv;
    r->device_mv = t->device_mv;
    r->ignition = (uint8_t)t->ignition;
    r->motion = (uint8_t)t->motion;
    r->vehicle = (uint8_t)t->vehicle;
    r->device = (uint8_t)t->device_state;
    r->sleep = (uint8_t)t->sleep_mode;
    r->imu_delta_mmps2 = t->imu_accel_delta_mmps2;
    if (t->ignition == IVTS_IGN_ON && app_device_tracking_enabled())
    {
        r->session = *app_session_active_id();
    }
}
