/**
 * @file src/publish/messages.c
 * @brief Encoding and submission of application messages to the modem.
 *
 * The app task owns the encoding buffer and live RAW fallback record. New messages take IDs
 * from current app context. Durable boundaries, alarms and replay retain their original IDs.
 * Core payload builders own encoding. The publisher correlates ACKs and storage owns SD writes.
 */
#include "publish/publish.h"
#include "app_internal.h"
#include "device/device.h"
#include "session/telemetry.h"
#include "platform/log.h"
#include "fw/fw_update.h"
#include "ivts_core/payload/json_writer.h"
#include "ivts_core/payload/payload.h"
#include "session/session_tracker.h"
#include "storage/storage.h"

_Static_assert(IVTS_PAYLOAD_MAX - 1u <= MODEM_PAYLOAD_MAX, "payload phải vừa trong ô publish");

#define RAW_RATE_WINDOW_MS 60000u /**< Trailing sample count window in milliseconds. */
/* The FSM requests at most one regular RAW capture per app tick. Allow one edge tick for jitter. */
#define RAW_RATE_CAPACITY (RAW_RATE_WINDOW_MS / APP_TICK_MS + 1u) /**< One capture per tick plus an edge slot. */

/* The app task owns the encode buffer and live fallback record. The modem copies accepted payloads. */
static char
    s_buf[IVTS_PAYLOAD_MAX]; /**< App-owned scratch buffer borrowed only while encoding and submitting a message. */
static ivts_record_t s_live_record; /**< Latest live capture retained to reconcile its ACK with a staged queue copy. */
static enum {
    LIVE_NONE, /**< No live record needs reconciliation. */
    LIVE_IN_FLIGHT, /**< Live send awaits its result without a queue copy. */
    LIVE_STAGED, /**< The in-flight record also has an accepted storage request. */
    LIVE_STAGED_ACKED /**< PUBACK permits skipping the matching staged record. */
} s_live_state; /**< App-task reconciliation phase for the retained live capture. */
/* Raw uptime low words are sufficient within the window. The full timestamp detects long gaps. */
static uint32_t s_raw_capture_at_ms[RAW_RATE_CAPACITY]; /**< Ring of scheduled capture uptimes truncated to 32 bits. */
static uint64_t
    s_last_raw_capture_at_ms; /**< Latest capture uptime used to discard obsolete rate history after long gaps. */
static size_t s_raw_head, s_raw_count; /**< Oldest rate-ring index, followed by the number of occupied entries. */

uint32_t app_messages_get_raw_rate(uint64_t now_ms)
{
    if (now_ms - s_last_raw_capture_at_ms >= RAW_RATE_WINDOW_MS)
    {
        s_raw_count = 0;
    }
    while (s_raw_count != 0u && (uint32_t)now_ms - s_raw_capture_at_ms[s_raw_head] >= RAW_RATE_WINDOW_MS)
    {
        s_raw_head = (s_raw_head + 1u) % RAW_RATE_CAPACITY;
        s_raw_count--;
    }
    return (uint32_t)s_raw_count;
}

/** @brief Count a new sample before routing it to the modem or SD. App task, non-blocking. */
static void app_messages_count_raw_capture(uint64_t now_ms)
{
    (void)app_messages_get_raw_rate(now_ms);
    size_t tail = (s_raw_head + s_raw_count) % RAW_RATE_CAPACITY;
    s_raw_capture_at_ms[tail] = (uint32_t)now_ms;
    s_last_raw_capture_at_ms = now_ms;
    if (s_raw_count < RAW_RATE_CAPACITY)
    {
        s_raw_count++;
    }
    else
    {
        s_raw_head = (s_raw_head + 1u) % RAW_RATE_CAPACITY;
    }
}

/** @brief Build fresh metadata with app uptime and trusted UTC when available. */
static ivts_msg_meta_t meta_now(uint32_t seq)
{
    ivts_msg_meta_t m = {
        .device_id = app_device_config()->device_id,
        .auth_token = app_device_config()->auth_token[0] != '\0' ? app_device_config()->auth_token : NULL,
        .boot_id = app_device_boot_id(),
        .seq = seq,
        .uptime_ms = app_now(),
    };
    m.sent_unix_ms = app_clock_unix_ms_or_zero(&m.time_trusted);
    return m;
}

/** @brief Copy a borrowed RAW record to the storage worker without waiting for SD. */
static ivts_err_t app_messages_queue_record(const ivts_record_t *r)
{
    uint8_t b[IVTS_RECORD_MAX_SIZE];
    size_t n = 0;
    ivts_err_t e = ivts_record_encode(r, b, sizeof b, &n);
    return e == IVTS_OK ? storage_queue_push(b, n) : e;
}

/** @brief Log a RAW capture that the app task could neither send nor hand off to storage. */
static void app_messages_report_queue_failure(const ivts_record_t *r, ivts_err_t e)
{
    if (e != IVTS_OK)
    {
        IVTS_LOGE(APP_TAG, "record lost boot=%lu seq=%lu err=%s", (unsigned long)r->boot_id, (unsigned long)r->seq,
                  ivts_err_name(e));
    }
}

void app_messages_publish_live_record(void)
{
    size_t len = 0;
    ivts_record_t r;
    app_messages_count_raw_capture(app_now());
    app_record_capture(&r);
    app_telemetry_consume_imu_peak();
    ivts_msg_meta_t m = {.device_id = app_device_config()->device_id, .auth_token = app_device_config()->auth_token};
    ivts_err_t error = ivts_payload_rawdata(&m, &r, app_telemetry_view(), s_buf, sizeof s_buf, &len);
    if (!app_session_has_unsent_boundary() && !storage_queue_has_unflushed_push() && storage_queue_count() == 0u &&
        error == IVTS_OK && app_publisher_send(APP_MSG_RAW_LIVE, MODEM_TOPIC_RAWDATA, s_buf, len))
    {
        s_live_record = r;
        s_live_state = LIVE_IN_FLIGHT;
        IVTS_LOGD(APP_TAG, "record live boot=%lu seq=%lu route=publish", (unsigned long)r.boot_id,
                  (unsigned long)r.seq);
    }
    else
    {
        IVTS_LOGD(APP_TAG, "record live boot=%lu seq=%lu route=queue queue=%lu", (unsigned long)r.boot_id,
                  (unsigned long)r.seq, (unsigned long)storage_queue_count());
        /* Stage the outstanding live record before giving storage any younger capture. */
        if (s_live_state == LIVE_IN_FLIGHT)
        {
            error = app_messages_queue_record(&s_live_record);
            if (error != IVTS_OK)
            {
                app_messages_report_queue_failure(&r, error);
                return;
            }
            s_live_state = LIVE_STAGED;
        }
        app_messages_report_queue_failure(&r, app_messages_queue_record(&r));
    }
}

bool app_messages_publish_status(bool heartbeat)
{
    size_t len = 0;
    ivts_msg_meta_t m = meta_now(app_msg_seq_next());
    ivts_err_t error = ivts_payload_status(&m, app_telemetry_view(), app_session_active_id(), IVTS_BOUNDARY_NONE,
                                           heartbeat, s_buf, sizeof s_buf, &len);
    return error == IVTS_OK && app_publisher_send(APP_MSG_STATUS, MODEM_TOPIC_STATUS, s_buf, len);
}

/** @brief Build metadata with the persisted boundary identity and captured time. */
static ivts_msg_meta_t meta_from_boundary(const ivts_session_boundary_t *boundary)
{
    return (ivts_msg_meta_t){
        .device_id = app_device_config()->device_id,
        .auth_token = app_device_config()->auth_token,
        .boot_id = boundary->boot_id,
        .seq = boundary->seq,
        .sent_unix_ms = boundary->unix_ms,
        .time_trusted = boundary->unix_ms != 0u,
        .uptime_ms = boundary->uptime_ms,
    };
}

uint64_t app_messages_publish_session_boundary(const ivts_session_boundary_t *boundary)
{
    size_t len = 0;
    ivts_msg_meta_t m = meta_from_boundary(boundary);
    bool started = boundary->kind == IVTS_BOUNDARY_STARTED;
    ivts_telemetry_t t = {
        .ignition = started ? IVTS_IGN_ON : IVTS_IGN_OFF,
        .vehicle = started ? IVTS_VEH_UNKNOWN : IVTS_VEH_PARKED_OFF,
        .device_state = IVTS_DEV_ACTIVE,
    };
    ivts_err_t error = ivts_payload_status(&m, &t, &boundary->session, (ivts_boundary_kind_t)boundary->kind, false,
                                           s_buf, sizeof s_buf, &len);
    uint64_t attempted_at_ms = app_now();
    if (error == IVTS_OK)
    {
        (void)app_publisher_send(APP_MSG_BOUNDARY, MODEM_TOPIC_STATUS, s_buf, len);
    }
    return attempted_at_ms;
}

bool app_messages_publish_event(const char *event_code)
{
    size_t len = 0;
    ivts_msg_meta_t m = meta_now(app_msg_seq_next());
    ivts_err_t error = ivts_payload_event(&m, 0, "warning", event_code, s_buf, sizeof s_buf, &len);
    return error == IVTS_OK && app_publisher_send(APP_MSG_EVENT, MODEM_TOPIC_EVENTS, s_buf, len);
}

/** @brief Build metadata with the retained alarm identity and captured time. */
static ivts_msg_meta_t meta_from_alarm(const ivts_motion_alarm_t *alarm)
{
    return (ivts_msg_meta_t){
        .device_id = app_device_config()->device_id,
        .auth_token = app_device_config()->auth_token,
        .boot_id = alarm->boot_id,
        .seq = alarm->seq,
        .sent_unix_ms = alarm->unix_ms,
        .time_trusted = alarm->unix_ms != 0u,
        .uptime_ms = alarm->uptime_ms,
    };
}

void app_messages_publish_motion_alarm(const ivts_motion_alarm_t *alarm)
{
    size_t len = 0;
    ivts_msg_meta_t m = meta_from_alarm(alarm);
    ivts_err_t error = ivts_payload_event(&m, 1001, "warning", "motion_detected", s_buf, sizeof s_buf, &len);
    if (error == IVTS_OK)
    {
        (void)app_publisher_send(APP_MSG_ALARM, MODEM_TOPIC_EVENTS, s_buf, len);
    }
}

void app_messages_publish_fw_report(void)
{
    size_t len = 0;
    uint32_t boot_id = app_device_boot_id();
    uint32_t seq;
    if (!app_fw_update_report_identity(&boot_id, &seq))
    {
        seq = app_msg_seq_next();
    }
    ivts_msg_meta_t m = meta_now(seq);
    m.boot_id = boot_id;
    ivts_err_t error = ivts_payload_firmware(&m, app_fw_update_report(), s_buf, sizeof s_buf, &len);
    if (error == IVTS_OK && app_publisher_send(APP_MSG_FW, MODEM_TOPIC_FIRMWARE, s_buf, len))
    {
        app_fw_update_report_sent();
    }
}

bool app_messages_publish_command_ack(const char *command_id, const char *status, const char *response)
{
    char boot[IVTS_BOOT_ID_SIZE];
    ivts_boot_id_format(boot, app_device_boot_id());
    ivts_jw_t w;
    ivts_jw_init(&w, s_buf, sizeof s_buf);
    ivts_jw_obj_begin(&w, NULL);
    ivts_jw_str(&w, "command_id", command_id);
    ivts_jw_str(&w, "status", status);
    ivts_jw_str(&w, "boot_id", boot);
    if (response != NULL)
    {
        ivts_jw_str(&w, "response", response);
    }
    ivts_jw_obj_end(&w);
    size_t len = 0;
    return ivts_jw_finish(&w, &len) == IVTS_OK && app_publisher_send(APP_MSG_CMD_ACK, MODEM_TOPIC_CMD_ACK, s_buf, len);
}

bool app_messages_publish_location(void)
{
    const ivts_telemetry_t *telemetry = app_telemetry_view();
    if (!telemetry->gnss.fix_valid || app_session_has_unsent_boundary() || app_publisher_is_busy() ||
        !app_link_is_broker_up())
    {
        return false;
    }

    ivts_record_t record;
    app_record_capture(&record);
    app_telemetry_consume_imu_peak();
    if (!record.gnss.fix_valid)
    {
        return false;
    }
    ivts_msg_meta_t m = {.device_id = app_device_config()->device_id, .auth_token = app_device_config()->auth_token};
    size_t len;
    return ivts_payload_rawdata(&m, &record, telemetry, s_buf, sizeof s_buf, &len) == IVTS_OK &&
           app_publisher_send(APP_MSG_LOCATION, MODEM_TOPIC_RAWDATA, s_buf, len);
}

ivts_err_t app_messages_encode_replay_record(const ivts_record_t *record, char *buf, size_t cap, size_t *len)
{
    ivts_msg_meta_t meta = {.device_id = app_device_config()->device_id, .auth_token = app_device_config()->auth_token};
    return ivts_payload_rawdata(&meta, record, NULL, buf, cap, len);
}

void app_messages_on_live_ack(bool ok)
{
    if (s_live_state == LIVE_STAGED)
    {
        s_live_state = ok ? LIVE_STAGED_ACKED : LIVE_NONE;
        return;
    }
    if (!ok)
    {
        app_messages_report_queue_failure(&s_live_record, app_messages_queue_record(&s_live_record));
    }
    s_live_state = LIVE_NONE;
}

bool app_messages_is_acked_live_record(const ivts_record_t *record)
{
    return s_live_state == LIVE_STAGED_ACKED && record->boot_id == s_live_record.boot_id &&
           record->seq == s_live_record.seq;
}
