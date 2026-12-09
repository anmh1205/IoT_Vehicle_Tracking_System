/**
 * @file app_flow_fixture.c
 * @brief Drive the real app task through deterministic event, persistence and radio substitutes.
 *
 * The host thread owns mock queues, time and retained records and invokes the captured app task.
 * Queue waits advance scenarios and longjmp ends them; accepted payloads retain their captured identity.
 * No FreeRTOS task or hardware peripheral runs concurrently.
 */
#include <assert.h>
#include <stdarg.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/app.h"
#include "app_internal.h"
#include "command/command.h"
#include "fw/fw_update.h"
#include "board/board.h"
#include "device/device.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "ivts_core/model/record.h"
#include "ivts_core/model/command.h"
#include "ivts_core/model/session.h"
#include "ivts_core/ota/confirm.h"
#include "ivts_core/payload/payload.h"
#include "modem/modem.h"
#include "obd/obd.h"
#include "ota/ota.h"
#include "persist/persist.h"
#include "power/power.h"
#include "publish/publish.h"
#include "runtime/runtime.h"
#include "session/session_tracker.h"
#include "session/telemetry.h"
#include "storage/storage.h"

enum
{
    BOOT_ID = 0x20,
    OFFLINE_TOKEN = 7,
    CAPACITY = 32
};

typedef struct
{
    modem_topic_t topic;
    uint32_t tx_id;
    char payload[MODEM_REPLAY_PAYLOAD_MAX + 1];
} fixture_message_t;

static jmp_buf s_task_exit; /**< Saved jump target used to leave the captured app task. */
static void (*s_task)(void *); /**< Captured worker entry point; invoked on the host thread. */
static void (*s_before_tick)(unsigned); /**< Scenario callback invoked before each app tick. */
static ivts_sink_t s_sink;
static ivts_event_t s_events[CAPACITY];
static size_t s_event_count;
static uint64_t s_now_ms; /**< Scenario-owned monotonic time in milliseconds. */
static uint64_t s_expected_restart_at_ms; /**< Required restart uptime in milliseconds; zero forbids a restart. */
static unsigned s_tick;
static const char *s_case_name;
static ivts_link_t s_link = IVTS_LINK_BROKER_UP;
static const char *s_command; /**< Borrowed inbound command JSON, consumed once by the modem substitute. */
static bool s_ack_automatically;
static bool s_publish_busy; /**< The mock modem retains one accepted publication awaiting a result. */
static bool s_reject_publish; /**< Inject rejection before a publication enters the mock modem slot. */
static bool s_modem_stopped;
static bool s_delay_modem_stop; /**< Keep modem shutdown pending until the scenario explicitly completes it. */
static uint64_t s_modem_stop_requested_at_ms;
static unsigned s_modem_link_enables;
static unsigned s_led_updates;
static uint32_t s_imu_delta_peak_mmps2;
static unsigned s_led_updates_at_stop;
static fixture_message_t s_messages[CAPACITY];
static size_t s_message_count;
static ivts_session_state_t
    s_session; /**< Fixture persistent session state, separate from the real tracker RAM copy. */
static ivts_motion_alarm_t s_alarm; /**< Fixture persistent motion alarm identity. */
static ivts_ota_confirm_ctx_t s_ota_context; /**< Fixture persistent update preparation and confirmation context. */
static ivts_ota_intent_t s_ota_intent; /**< Fixture persistent accepted update or terminal report. */
static ivts_cmd_receipts_t s_receipts; /**< Fixture NVS copy of successful command IDs. */
static ivts_restart_intent_t s_restart_intent; /**< Fixture NVS copy of restart identity and rollback origin. */
static bool s_image_pending_verify; /**< Mock bootloader reports that the running image needs confirmation. */
static bool s_legacy_ota_context; /**< Expose the previous confirmation layout during record recovery. */
static bool s_fail_receipts_save;
static bool s_fail_intent_save;
static bool s_corrupt_intent;
static bool s_fail_ota_start;
static uint8_t s_tracking_enabled = 1u;
static unsigned s_receipts_saves;
static unsigned s_tracking_saves;
static unsigned s_mark_valid_calls;
static unsigned s_rollback_calls;
static unsigned s_sleep_calls;
static uint32_t s_expected_motion_seq; /**< Required app-dispatched motion sequence passed to board sleep. */
static unsigned s_ota_starts;
static unsigned s_ota_context_clears;
static bool s_progress_ready; /**< A mock OTA progress event remains available for consumption. */
static bool s_progress_reboot;
static bool s_restart_called;
static bool s_gnss_enabled;
static unsigned s_reject_gnss_requests; /**< Upcoming GNSS requests rejected before changing modem demand. */
static unsigned s_gnss_rejections, s_gnss_on_requests;
static uint32_t s_gnss_period_ms;
static bool s_retain_modem; /**< Last requested modem-retention choice observed at sleep entry. */
static bool s_usb_connected; /**< Mock host-presence sample supplied to the real app sleep policy. */
static char s_sleep_log[120]; /**< Latest sleep-selection INFO text captured for mode and reason assertions. */

void fixture_log_info(const char *tag, const char *format, ...)
{
    (void)tag;
    if (strncmp(format, "sleep mode=", 11u) != 0)
    {
        return;
    }
    va_list args;
    va_start(args, format);
    (void)vsnprintf(s_sleep_log, sizeof s_sleep_log, format, args);
    va_end(args);
}

static unsigned s_obd_starts, s_obd_stops;
static ivts_record_t s_last_queued; /**< Last RAW record decoded from a request accepted by mock storage. */
static unsigned s_queue_pushes;
static unsigned s_queue_pops;
static unsigned s_peek_requests;
static uint32_t s_offline_count;
static bool s_peek_ready; /**< Mock prefix cache is currently available for copying. */
static ivts_record_t s_offline_head; /**< Mock oldest queued RAW capture for ordering assertions. */
static bool s_use_offline_fifo; /**< Use the complete mock FIFO rather than the single-head scenario model. */
static ivts_record_t s_offline_fifo[CAPACITY]; /**< Ordered encoded-capture models used to exercise prefix replay. */
static uint32_t s_last_boot_id = BOOT_ID - 1u; /**< Mock persisted boot counter read and allocated during startup. */
static unsigned s_fail_boot_id_attempts; /**< Number of upcoming counter allocations that return an injected error. */
static unsigned s_boot_id_attempts;
static unsigned s_boot_id_saves;
static bool s_boot_id_read_fails;
static bool s_boot_id_save_fails;
static bool s_cutoff_latched;
static unsigned s_deep_sleep_calls; /**< Deep sleep requests, used only by low-voltage cutoff. */

/** @brief Leave the captured app task through the scenario's saved jump target. */
static _Noreturn void finish(void) { longjmp(s_task_exit, 1); }

int64_t esp_timer_get_time(void) { return (int64_t)(s_now_ms * 1000u); }
esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_POWERON; }
uint32_t esp_random(void)
{
    assert(false && "boot ID must not be random");
    return 0;
}
void esp_restart(void)
{
    assert(s_expected_restart_at_ms != 0u && s_now_ms == s_expected_restart_at_ms);
    s_restart_called = true;
    finish();
}

QueueHandle_t xQueueCreate(unsigned length, unsigned item_size)
{
    assert(length == CAPACITY && item_size == sizeof(ivts_event_t));
    return s_events;
}

int xQueueSend(QueueHandle_t queue, const void *item, unsigned ticks)
{
    assert(queue == s_events && ticks == 0u && s_event_count < CAPACITY);
    memcpy(&s_events[s_event_count++], item, sizeof(ivts_event_t));
    return pdTRUE;
}

/** @brief Stamp and enqueue a by-value app event, asserting that the fixture sink accepts it. */
static void post(ivts_event_t event)
{
    event.ts_ms = s_now_ms;
    assert(s_sink.fn(s_sink.ctx, &event) == IVTS_OK);
}

/** @brief Deliver a result for the latest simulated publication through the real app event queue. */
static void ack(bool ok)
{
    assert(s_publish_busy && s_message_count > 0u);
    s_publish_busy = false;
    ivts_event_t event = {.type = IVTS_EV_MQTT_ACK};
    event.u.mqtt_ack.tx_id = s_messages[s_message_count - 1u].tx_id;
    event.u.mqtt_ack.ok = ok ? 1u : 0u;
    post(event);
}

int xQueueReceive(QueueHandle_t queue, void *item, unsigned ticks)
{
    assert(queue == s_events);
    if (ticks > 0u)
    {
        s_now_ms += ticks;
        assert(s_tick < 25u);
        if (s_publish_busy && s_ack_automatically)
        {
            ack(true);
        }
        s_before_tick(++s_tick);
    }
    if (s_event_count == 0u)
    {
        return 0;
    }
    memcpy(item, &s_events[0], sizeof(ivts_event_t));
    s_event_count--;
    memmove(s_events, s_events + 1, s_event_count * sizeof(ivts_event_t));
    return pdTRUE;
}

int xTaskCreate(void (*task)(void *), const char *name, unsigned stack, void *arg, unsigned prio, void *handle)
{
    assert(strcmp(name, "app") == 0 && stack == 6144u && prio == 5u);
    assert(arg == NULL && handle == NULL);
    s_task = task;
    return 1;
}

void vTaskDelay(unsigned ticks) { s_now_ms += ticks; }

ivts_err_t board_init(const board_cfg_t *cfg)
{
    assert(cfg->task_prio == 2u && cfg->task_stack == 3072u);
    s_sink = cfg->sink;
    return IVTS_OK;
}

ivts_err_t board_time_get(uint64_t *unix_ms, bool *trusted)
{
    bool coarse = strcmp(s_case_name, "subsecond_capture") == 0;
    *unix_ms = UINT64_C(1710000000000) + (coarse ? s_now_ms / 1000u * 1000u : s_now_ms);
    *trusted = true;
    return IVTS_OK;
}

ivts_err_t board_time_set(uint64_t unix_ms)
{
    (void)unix_ms;
    return IVTS_OK;
}
bool board_usb_is_connected(void) { return s_usb_connected; }
ivts_err_t board_power_read(uint16_t *vehicle_mv, uint16_t *device_mv)
{
    *vehicle_mv = 14000u;
    *device_mv = 3900u;
    return IVTS_OK;
}
bool board_imu_ok(void) { return true; }
uint32_t board_imu_delta_take(void)
{
    uint32_t peak = s_imu_delta_peak_mmps2;
    s_imu_delta_peak_mmps2 = 0u;
    return peak;
}
bool board_motion_deep_wake_capable(void) { return false; }
ivts_err_t board_set_auto_light_sleep(bool enabled)
{
    assert(!enabled);
    return IVTS_OK;
}
void board_led_set(bool on)
{
    (void)on;
    s_led_updates++;
}
board_wake_t board_wake_cause(void) { return BOARD_WAKE_OTHER; }
const char *board_wake_name(board_wake_t reason)
{
    return reason == BOARD_WAKE_IMU ? "imu" : reason == BOARD_WAKE_TIMER ? "timer" : "other";
}
board_wake_t board_sleep(const board_sleep_req_t *req)
{
    if (req->deep)
    {
        assert(!req->arm_imu && req->seconds <= 60u);
        assert(s_cutoff_latched); /* The latch must be durable before the board loses RAM state. */
        s_deep_sleep_calls++;
    }
    else
    {
        assert(req->arm_imu);
    }
    assert(req->motion_seq == s_expected_motion_seq);
    s_sleep_calls++;
    return BOARD_WAKE_TIMER;
}

ivts_err_t modem_init(const modem_cfg_t *cfg)
{
    assert(cfg->sink.fn == s_sink.fn);
    assert(cfg->task_prio == 6u && cfg->task_stack == 6144u);
    return IVTS_OK;
}
ivts_err_t modem_set_link(bool on)
{
    if (on)
    {
        s_modem_link_enables++;
    }
    else
    {
        s_modem_stop_requested_at_ms = s_now_ms;
    }
    s_modem_stopped = !on && !s_delay_modem_stop;
    return IVTS_OK;
}
ivts_err_t modem_request_sleep(bool retain_power)
{
    s_retain_modem = retain_power;
    return modem_set_link(false);
}
bool modem_is_stopped(void) { return s_modem_stopped; }
ivts_link_t modem_link_state(void) { return s_link; }
ivts_err_t modem_set_gnss(bool on)
{
    if (s_reject_gnss_requests != 0u)
    {
        s_reject_gnss_requests--;
        s_gnss_rejections++;
        return IVTS_ERR_FULL;
    }
    if (on)
    {
        s_gnss_on_requests++;
    }
    s_gnss_enabled = on;
    return IVTS_OK;
}
ivts_err_t modem_set_gnss_period(uint32_t period_ms)
{
    s_gnss_period_ms = period_ms;
    return IVTS_OK;
}
uint32_t modem_cmd_dropped(void) { return 0; }

ivts_err_t modem_publish(modem_topic_t topic, const char *payload, size_t len, uint32_t tx_id)
{
    if (s_reject_publish && topic == MODEM_TOPIC_STATUS)
    {
        return IVTS_ERR_FULL;
    }
    size_t max_len = topic == MODEM_TOPIC_RAWDATA_BATCH ? MODEM_REPLAY_PAYLOAD_MAX : MODEM_PAYLOAD_MAX;
    assert(!s_publish_busy && s_message_count < CAPACITY && len <= max_len);
    fixture_message_t *message = &s_messages[s_message_count++];
    *message = (fixture_message_t){.topic = topic, .tx_id = tx_id};
    memcpy(message->payload, payload, len);
    s_publish_busy = true;
    return IVTS_OK;
}

bool modem_publish_result(uint32_t tx_id, bool *ok, int16_t *err)
{
    (void)tx_id;
    (void)ok;
    (void)err;
    return false;
}

ivts_err_t modem_cmd_take(char *out, size_t cap, size_t *len)
{
    if (s_command == NULL)
    {
        return IVTS_ERR_NOT_FOUND;
    }
    *len = strlen(s_command);
    assert(*len < cap);
    memcpy(out, s_command, *len + 1u);
    s_command = NULL;
    return IVTS_OK;
}

ivts_err_t modem_http_open(const char *url, uint32_t *size, int *status)
{
    (void)url;
    (void)size;
    (void)status;
    return IVTS_ERR_IO;
}

ivts_err_t modem_http_read(uint32_t offset, uint8_t *buf, size_t len, size_t *got)
{
    (void)offset;
    (void)buf;
    (void)len;
    (void)got;
    return IVTS_ERR_IO;
}

void modem_http_close(void) {}

ivts_err_t storage_init(const storage_cfg_t *cfg)
{
    assert(cfg->sink.fn == s_sink.fn);
    assert(cfg->task_prio == 3u && cfg->task_stack == 5120u);
    return IVTS_OK;
}
bool storage_sd_ok(void) { return true; }
ivts_err_t storage_boot_id_next(uint32_t *out)
{
    s_boot_id_attempts++;
    if (s_boot_id_attempts <= s_fail_boot_id_attempts)
    {
        return IVTS_ERR_IO;
    }
    *out = ++s_last_boot_id;
    return IVTS_OK;
}
ivts_err_t storage_boot_id_load(uint32_t *out)
{
    if (s_boot_id_read_fails)
    {
        return IVTS_ERR_IO;
    }
    *out = s_last_boot_id;
    return IVTS_OK;
}
ivts_err_t storage_boot_id_save(uint32_t boot_id)
{
    s_boot_id_saves++;
    if (s_boot_id_save_fails)
    {
        return IVTS_ERR_IO;
    }
    s_last_boot_id = boot_id;
    return IVTS_OK;
}
ivts_err_t storage_cutoff_load(bool *active)
{
    *active = s_cutoff_latched;
    return IVTS_OK;
}
ivts_err_t storage_cutoff_save(bool active)
{
    s_cutoff_latched = active;
    return IVTS_OK;
}
bool storage_queue_boot_watermark(uint32_t *out)
{
    if (s_offline_count == 0u)
    {
        return false;
    }
    *out = s_offline_head.boot_id;
    return true;
}
ivts_err_t storage_config_load(ivts_config_t *out, const char *confirmed_v2_device_id)
{
    assert(confirmed_v2_device_id[0] == '\0');
    ivts_config_defaults(out);
    out->tracking_interval_ms = strncmp(s_case_name, "subsecond_", 10u) == 0 ? 500u : 1000u;
    if (strncmp(s_case_name, "fake_sleep_", 11u) == 0)
    {
        out->sleep_enabled = false;
    }
    return IVTS_OK;
}

ivts_err_t storage_config_save(const ivts_config_t *cfg)
{
    (void)cfg;
    return IVTS_OK;
}
typedef struct
{
    const char *key;
    uint16_t version;
    void *data;
    size_t size;
} fixture_record_t;

static const fixture_record_t k_records[] = {
    {"tracking", 1, &s_tracking_enabled, sizeof s_tracking_enabled},
    {"session", 1, &s_session, sizeof s_session},
    {"motion_alarm", 1, &s_alarm, sizeof s_alarm},
    {"ota", 3, &s_ota_context, sizeof s_ota_context},
    {"ota_intent", 1, &s_ota_intent, sizeof s_ota_intent},
    {"cmd_receipts", 1, &s_receipts, sizeof s_receipts},
    {"reboot_id", 2, &s_restart_intent, sizeof s_restart_intent},
};

/** @brief Find the fixture's typed persistent record descriptor by key. */
static const fixture_record_t *record_for(const char *key, uint16_t version, size_t len)
{
    for (size_t i = 0; i < sizeof k_records / sizeof k_records[0]; i++)
    {
        if (strcmp(key, k_records[i].key) == 0)
        {
            assert(version == k_records[i].version && len == k_records[i].size);
            return &k_records[i];
        }
    }
    assert(false);
    return NULL;
}

ivts_err_t storage_record_load(const char *key, uint16_t version, void *buffer, size_t len)
{
    if (s_legacy_ota_context && strcmp(key, "ota") == 0)
    {
        if (version == 3u)
        {
            return IVTS_ERR_VERSION;
        }
        assert(version == 2u && len == offsetof(ivts_ota_confirm_ctx_t, target_partition));
        memcpy(buffer, &s_ota_context, len);
        return IVTS_OK;
    }
    const fixture_record_t *record = record_for(key, version, len);
    if (record->data == &s_ota_intent && s_corrupt_intent)
    {
        return IVTS_ERR_CRC;
    }
    if (record->data == &s_restart_intent && s_restart_intent.id[0] == '\0')
    {
        return IVTS_ERR_NOT_FOUND;
    }
    memcpy(buffer, record->data, len);
    return IVTS_OK;
}

ivts_err_t storage_record_save(const char *key, uint16_t version, const void *buffer, size_t len)
{
    const fixture_record_t *record = record_for(key, version, len);
    if (record->data == &s_ota_intent && s_fail_intent_save)
    {
        return IVTS_ERR_IO;
    }
    if (record->data == &s_receipts && s_fail_receipts_save)
    {
        return IVTS_ERR_IO;
    }
    if (record->data == &s_receipts && strcmp(((const ivts_cmd_receipts_t *)buffer)->id[0], "28") == 0)
    {
        assert(strcmp(s_ota_intent.command_id, "28") == 0);
    }
    memcpy(record->data, buffer, len);
    if (record->data == &s_receipts)
    {
        s_receipts_saves++;
    }
    if (record->data == &s_tracking_enabled)
    {
        s_tracking_saves++;
    }
    if (record->data == &s_ota_context && !s_ota_context.pending)
    {
        s_ota_context_clears++;
    }
    return IVTS_OK;
}

ivts_err_t storage_queue_push(const uint8_t *record, size_t len)
{
    assert(ivts_record_decode(record, len, &s_last_queued) == IVTS_OK);
    s_queue_pushes++;
    if (s_use_offline_fifo)
    {
        assert(s_offline_count < CAPACITY);
        s_offline_fifo[s_offline_count++] = s_last_queued;
    }
    return IVTS_OK;
}

bool storage_queue_has_unflushed_push(void) { return false; }
uint32_t storage_queue_count(void) { return s_offline_count; }
ivts_err_t storage_queue_request_peek(void)
{
    s_peek_requests++;
    s_peek_ready = true;
    post((ivts_event_t){.type = IVTS_EV_QUEUE_READY});
    return IVTS_OK;
}

ivts_err_t storage_queue_peek_copy(size_t index, uint8_t *out, size_t cap, size_t *len, uint32_t *token)
{
    if (!s_peek_ready || index >= (s_use_offline_fifo ? s_offline_count : 1u))
    {
        return IVTS_ERR_NOT_FOUND;
    }
    *token = OFFLINE_TOKEN + (s_use_offline_fifo ? s_queue_pops : 0u);
    return ivts_record_encode(s_use_offline_fifo ? &s_offline_fifo[index] : &s_offline_head, out, cap, len);
}

static bool s_reject_pop;

ivts_err_t storage_queue_pop(uint32_t token, size_t count)
{
    assert(s_peek_ready && token == OFFLINE_TOKEN + (s_use_offline_fifo ? s_queue_pops : 0u));
    if (s_reject_pop)
    {
        return IVTS_ERR_FULL;
    }
    s_queue_pops += (unsigned)count;
    if (s_use_offline_fifo)
    {
        assert(count > 0u && count <= s_offline_count);
        s_offline_count -= (uint32_t)count;
        memmove(s_offline_fifo, s_offline_fifo + count, s_offline_count * sizeof s_offline_fifo[0]);
        s_peek_ready = false;
    }
    return IVTS_OK;
}

ivts_err_t obd_init(const obd_cfg_t *cfg)
{
    assert(cfg->sink.fn == s_sink.fn);
    assert(cfg->task_prio == 4u && cfg->task_stack == 4096u);
    return IVTS_OK;
}
static bool s_obd_running;
ivts_err_t obd_start(void)
{
    s_obd_starts++;
    s_obd_running = true;
    return IVTS_OK;
}
ivts_err_t obd_stop(void)
{
    s_obd_stops++;
    s_obd_running = false;
    return IVTS_OK;
}
bool obd_is_stopped(void) { return !s_obd_running; }
ivts_err_t obd_diag_copy(ivts_obd_readiness_t *readiness, ivts_dtc_list_t *stored, ivts_dtc_list_t *pending,
                         ivts_dtc_list_t *permanent)
{
    (void)readiness;
    (void)stored;
    (void)pending;
    (void)permanent;
    return IVTS_ERR_NOT_FOUND;
}

ivts_err_t ota_init(const ota_cfg_t *cfg)
{
    assert(cfg->sink.fn == s_sink.fn);
    assert(cfg->task_prio == 3u && cfg->task_stack == 6144u);
    return IVTS_OK;
}
ivts_err_t ota_start(const ivts_ota_cmd_t *cmd, uint16_t battery_mv, uint16_t min_battery_mv)
{
    assert(strcmp(cmd->job_id, "job-1") == 0 && battery_mv >= min_battery_mv);
    assert(strcmp(s_ota_intent.command_id, "28") == 0 && s_ota_intent.report.status == IVTS_OTA_ST_ASSIGNED);
    s_ota_starts++;
    return s_fail_ota_start ? IVTS_ERR_FULL : IVTS_OK;
}

bool ota_running(void) { return false; }
const char *ota_running_version(void) { return "2.0.0"; }
const char *ota_running_partition(void) { return "ota_1"; }
bool ota_image_pending_verify(void) { return s_image_pending_verify; }
ivts_err_t ota_mark_valid(void)
{
    s_mark_valid_calls++;
    return IVTS_OK;
}
ivts_err_t ota_rollback_and_reboot(void)
{
    s_rollback_calls++;
    return IVTS_OK;
}
bool ota_can_rollback(void) { return true; }
ivts_err_t ota_schedule_rollback(void) { return IVTS_OK; }
bool ota_progress_take(ivts_event_t *ev)
{
    if (!s_progress_ready)
    {
        return false;
    }
    *ev = (ivts_event_t){.type = IVTS_EV_OTA_PROGRESS};
    ev->u.ota_progress.phase = s_progress_reboot ? IVTS_OTA_ST_REBOOTING : IVTS_OTA_ST_FAILED;
    ev->u.ota_progress.err = IVTS_OTA_E_SOURCE_READ;
    s_progress_ready = false;
    return true;
}

/** @brief Post the OBD link state that decides ignition, then the power tick that evaluates it. */
static void power_sample(bool ignition_on)
{
    ivts_event_t link = {.type = IVTS_EV_OBD_LINK};
    link.u.obd_link.connected = ignition_on ? 1u : 0u;
    link.u.obd_link.elm_ready = ignition_on ? 1u : 0u;
    link.u.obd_link.ecu = ignition_on ? IVTS_ECU_LIVE : IVTS_ECU_DISCONNECTED;
    post(link);
    ivts_event_t event = {.type = IVTS_EV_POWER_SAMPLE};
    event.u.power.vehicle_mv = ignition_on ? 14000u : 0u;
    event.u.power.device_mv = 4200u;
    post(event);
}

/** @brief Check the latest captured publication's topic and required payload text. */
static void expect_message(size_t index, modem_topic_t topic, const char *fragment)
{
    assert(index < s_message_count);
    const fixture_message_t *message = &s_messages[index];
    if (message->topic != topic || strstr(message->payload, fragment) == NULL)
    {
        fprintf(stderr, "%s: message %zu should contain %s on topic %d, got %d %s\n", s_case_name, index, fragment,
                topic, message->topic, message->payload);
        assert(false);
    }
}

/** @brief Drive live, busy and disconnected RAW scenarios through their expected storage routes. */
static void raw_flow(unsigned tick)
{
    if (tick == 2u)
    {
        power_sample(true);
    }
    if (tick == 4u)
    {
        if (strcmp(s_case_name, "raw_live_ack_error") == 0)
        {
            assert(s_queue_pushes == 0u);
            expect_message(0, MODEM_TOPIC_RAWDATA, "\"metadata\"");
            ack(false);
            return;
        }
        if (strcmp(s_case_name, "raw_publisher_busy") == 0)
        {
            /* The capture waits in RAM for the slot held by status instead of going to storage. */
            expect_message(2, MODEM_TOPIC_STATUS, "\"status\"");
            assert(s_queue_pushes == 0u && app_messages_has_pending_live());
            return;
        }
        if (strcmp(s_case_name, "raw_live_before_queue") == 0)
        {
            /* An offline backlog does not divert the live capture into storage. */
            assert(s_queue_pushes == 0u);
            return;
        }
        assert(s_queue_pushes == 1u);
        assert(s_last_queued.boot_id == BOOT_ID && s_last_queued.vehicle_mv == 14000u);
        if (strcmp(s_case_name, "raw_broker_down") == 0)
        {
            assert(s_message_count == 0u);
        }
        finish();
    }
    if (tick == 5u && strcmp(s_case_name, "raw_publisher_busy") == 0)
    {
        /* Once status completes, the waiting capture goes out live and never touches storage. */
        expect_message(3, MODEM_TOPIC_RAWDATA, "\"metadata\"");
        assert(s_queue_pushes == 0u && !app_messages_has_pending_live());
        finish();
    }
    if (tick == 5u && strcmp(s_case_name, "raw_live_before_queue") == 0)
    {
        /* The live capture went out on the live topic while the backlog record still waits for replay. */
        bool live_sent = false;
        for (size_t i = 0; i < s_message_count; i++)
        {
            live_sent = live_sent || (s_messages[i].topic == MODEM_TOPIC_RAWDATA &&
                                      strstr(s_messages[i].payload, "\"metadata\"") != NULL);
        }
        assert(live_sent && s_queue_pushes == 0u && !app_messages_has_pending_live());
        finish();
    }
    if (tick == 5u)
    {
        assert(s_queue_pushes == 1u);
        assert(s_last_queued.boot_id == BOOT_ID && s_last_queued.vehicle_mv == 14000u);
        finish();
    }
}

/** @brief Complete the current publication and drain the resulting app events. */
static void ack_and_dispatch(bool ok)
{
    ack(ok);
    while (app_dispatch_next(0))
    {
    }
}

/** @brief Check the latest captured RAW publication for its expected topic and sequence field. */
static void expect_next_raw(modem_topic_t topic, uint32_t seq)
{
    char field[32];
    snprintf(field, sizeof field, "\"seq_no\":%lu", (unsigned long)seq);
    expect_message(s_message_count - 1u, topic, field);
}

/** @brief Run replay until the fixture modem owns one publication. */
static void publish_until_busy(void)
{
    size_t before = s_message_count;
    for (unsigned tick = 0; !s_publish_busy && tick < 9u; tick++)
    {
        while (app_dispatch_next(0))
        {
        }
        app_outbox_tick(false);
        app_replay_tick();
        if (!s_publish_busy)
        {
            s_now_ms += APP_TICK_MS;
        }
    }
    assert(s_publish_busy && s_message_count == before + 1u);
}

/** @brief Check FIFO staging and late ACK handling when a live capture overlaps the next sample. */
static void raw_live_overlap(bool live_ack_ok)
{
    s_use_offline_fifo = true;
    s_session.active = (ivts_session_id_t){.boot_id = BOOT_ID - 1u, .local_key = 10u};
    app_start();
    assert(app_link_update(IVTS_LINK_BROKER_UP));
    app_outbox_tick(false);
    expect_message(0, MODEM_TOPIC_FIRMWARE, "\"status\":\"success\"");
    ack_and_dispatch(true);
    s_message_count = 0;
    app_telemetry_set_axes(&(ivts_axes_t){.ign = IVTS_IGN_ON});

    app_messages_publish_live_record();
    uint32_t seq_a = app_msg_seq_current();
    assert(s_message_count == 1u && s_offline_count == 0u);
    expect_next_raw(MODEM_TOPIC_RAWDATA, seq_a);
    app_messages_publish_live_record();
    uint32_t seq_b = app_msg_seq_current();
    app_session_tick(IVTS_IGN_OFF, true, BOOT_ID);
    app_session_tick(IVTS_IGN_ON, true, BOOT_ID);
    app_messages_publish_live_record();
    uint32_t seq_c = app_msg_seq_current();

    assert(s_offline_count == 3u && s_queue_pushes == 3u);
    assert(s_offline_fifo[0].seq == seq_a && s_offline_fifo[1].seq == seq_b && s_offline_fifo[2].seq == seq_c);
    assert(s_offline_fifo[0].session.local_key == 10u && s_offline_fifo[1].session.local_key == 10u);
    assert(s_offline_fifo[2].session.boot_id == BOOT_ID &&
           s_offline_fifo[2].session.local_key == s_session.active.local_key);
    const ivts_session_boundary_t *end = app_session_oldest_boundary();
    assert(end != NULL && end->kind == IVTS_BOUNDARY_ENDED);
    assert(app_replay_until(end) == REPLAY_BUSY);
    app_outbox_tick(false);
    assert(s_message_count == 1u && s_queue_pops == 0u);
    ack_and_dispatch(live_ack_ok);

    publish_until_busy();
    if (!live_ack_ok)
    {
        expect_next_raw(MODEM_TOPIC_RAWDATA_BATCH, seq_a);
    }
    expect_next_raw(MODEM_TOPIC_RAWDATA_BATCH, seq_b);
    assert(s_queue_pops == (live_ack_ok ? 1u : 0u));
    ack_and_dispatch(true);
    publish_until_busy();
    expect_message(s_message_count - 1u, MODEM_TOPIC_STATUS, "\"boundary_event\":\"ended\"");
    ack_and_dispatch(true);
    publish_until_busy();
    expect_message(s_message_count - 1u, MODEM_TOPIC_STATUS, "\"boundary_event\":\"started\"");
    ack_and_dispatch(true);
    publish_until_busy();
    expect_next_raw(MODEM_TOPIC_RAWDATA_BATCH, seq_c);
    ack_and_dispatch(true);
    app_replay_tick();
    assert(s_queue_pushes == 3u && s_queue_pops == 3u && s_offline_count == 0u);
    assert(!s_publish_busy && !app_session_has_unsent_boundary());
    assert(s_message_count == 5u);
}

/** @brief Check ordered multi-record replay and prefix removal after acknowledgment. */
static void replay_batch_drains(void)
{
    s_use_offline_fifo = true;
    s_session.active = (ivts_session_id_t){.boot_id = BOOT_ID, .local_key = 10u};
    app_start();
    assert(app_link_update(IVTS_LINK_BROKER_UP));
    app_outbox_tick(false);
    ack_and_dispatch(true);
    s_message_count = 0;

    app_telemetry_set_axes(&(ivts_axes_t){.ign = IVTS_IGN_ON});
    assert(app_link_update(IVTS_LINK_DOWN));
    for (unsigned i = 0; i < 24u; i++)
    {
        s_now_ms += 500u;
        app_messages_publish_live_record();
    }
    assert(s_offline_count == 24u && app_link_update(IVTS_LINK_BROKER_UP));

    publish_until_busy();
    expect_message(0, MODEM_TOPIC_RAWDATA_BATCH, "{\"v\":1,\"records\":[");
    const char *next = s_messages[0].payload + strlen("{\"v\":1,\"records\":[");
    size_t count = 0, bytes = 0;
    char object[IVTS_PAYLOAD_MAX];
    for (; count < s_offline_count && *next != ']'; count++)
    {
        assert(app_messages_encode_replay_record(&s_offline_fifo[count], object, sizeof object, &bytes) == IVTS_OK);
        assert(strncmp(next, object, bytes) == 0);
        next += bytes;
        if (*next == ',')
        {
            next++;
        }
    }
    assert(strcmp(next, "]}") == 0 && count > 2u && count < 24u);
    assert(app_messages_encode_replay_record(&s_offline_fifo[count], object, sizeof object, &bytes) == IVTS_OK);
    assert(strlen(s_messages[0].payload) + 1u + bytes > MODEM_REPLAY_PAYLOAD_MAX);

    /* A capture during a replay batch waits in RAM for the slot instead of joining the backlog. */
    s_now_ms += 500u;
    app_messages_publish_live_record();
    uint32_t live_seq = app_msg_seq_current();
    assert(s_offline_count == 24u && s_queue_pushes == 24u && s_message_count == 1u);
    assert(app_messages_has_pending_live());
    ack_and_dispatch(false);
    /* Replay had the last slot, so live goes next even though the failed batch is still pending. */
    app_messages_service_raw(true);
    expect_next_raw(MODEM_TOPIC_RAWDATA, live_seq);
    assert(!app_messages_has_pending_live() && s_queue_pops == 0u);
    ack_and_dispatch(true);
    publish_until_busy();
    assert(strcmp(s_messages[2].payload, s_messages[0].payload) == 0 && s_queue_pops == 0u);

    s_reject_pop = true;
    ack_and_dispatch(true);
    app_replay_tick();
    assert(s_message_count == 3u && s_queue_pops == 0u);
    s_reject_pop = false;
    app_replay_tick();
    assert(s_queue_pops == count && s_offline_count == 24u - count);
    publish_until_busy();
    expect_next_raw(MODEM_TOPIC_RAWDATA_BATCH, s_offline_fifo[0].seq);
    ack_and_dispatch(true);
    assert(s_offline_count == 0u && s_queue_pushes == 24u);

    /* A newer capture supersedes the pending one while live is in flight; only the older becomes history. */
    s_now_ms += 500u;
    app_messages_publish_live_record();
    uint32_t seq_a = app_msg_seq_current();
    expect_next_raw(MODEM_TOPIC_RAWDATA, seq_a);
    s_now_ms += 500u;
    app_messages_publish_live_record();
    uint32_t seq_b = app_msg_seq_current();
    s_now_ms += 500u;
    app_messages_publish_live_record();
    uint32_t seq_c = app_msg_seq_current();
    assert(s_offline_count == 1u && s_offline_fifo[0].seq == seq_b && app_messages_has_pending_live());
    ack_and_dispatch(true);
    /* Replay of a single record holds for its coalescing window, which must not delay live. */
    size_t published = s_message_count;
    app_messages_service_raw(true);
    assert(s_message_count == published + 1u);
    expect_next_raw(MODEM_TOPIC_RAWDATA, seq_c);
    ack_and_dispatch(true);
    publish_until_busy();
    expect_next_raw(MODEM_TOPIC_RAWDATA_BATCH, seq_b);
    ack_and_dispatch(true);
    assert(s_offline_count == 0u && !app_messages_has_pending_live());
}

/** @brief Count RAW records carried by one publication, recording each sequence once. */
static void tally_raw(const fixture_message_t *message, bool *seen, uint32_t first_seq, size_t span, size_t *live,
                      size_t *batches)
{
    if (message->topic == MODEM_TOPIC_RAWDATA)
    {
        (*live)++;
    }
    else if (message->topic == MODEM_TOPIC_RAWDATA_BATCH)
    {
        (*batches)++;
    }
    else
    {
        return;
    }
    size_t records = 0;
    for (const char *at = strstr(message->payload, "\"seq_no\":"); at != NULL; at = strstr(at + 1, "\"seq_no\":"))
    {
        unsigned long seq = strtoul(at + strlen("\"seq_no\":"), NULL, 10);
        assert(seq >= first_seq && seq - first_seq < span);
        assert(!seen[seq - first_seq]);
        seen[seq - first_seq] = true;
        records++;
    }
    assert(message->topic == MODEM_TOPIC_RAWDATA ? records == 1u : records >= 1u);
}

/** @brief Keep live RAW current while a reconnect backlog drains in multi-record batches without loss. */
static void live_first_during_backlog(void)
{
    enum
    {
        OFFLINE = 24u,
        DRIVING = 40u
    };
    s_use_offline_fifo = true;
    s_session.active = (ivts_session_id_t){.boot_id = BOOT_ID, .local_key = 10u};
    app_start();
    assert(app_link_update(IVTS_LINK_BROKER_UP));
    app_outbox_tick(false);
    ack_and_dispatch(true);
    s_message_count = 0;
    app_telemetry_set_axes(&(ivts_axes_t){.ign = IVTS_IGN_ON});

    assert(app_link_update(IVTS_LINK_DOWN));
    for (unsigned i = 0; i < OFFLINE; i++)
    {
        s_now_ms += 500u;
        app_messages_publish_live_record();
    }
    uint32_t first_seq = app_msg_seq_current() - (OFFLINE - 1u);
    assert(s_offline_count == OFFLINE && app_link_update(IVTS_LINK_BROKER_UP));

    bool seen[OFFLINE + DRIVING] = {false};
    size_t live = 0, batches = 0, waiting_ticks = 0, worst_wait_ticks = 0;
    for (unsigned i = 0; i < DRIVING * 5u; i++)
    {
        /* App ticks every 100 ms and captures at 2 Hz while the modem completes one publish per tick. */
        if (i % 5u == 0u)
        {
            app_messages_publish_live_record();
        }
        app_messages_service_raw(s_offline_count != 0u);
        waiting_ticks = app_messages_has_pending_live() ? waiting_ticks + 1u : 0u;
        worst_wait_ticks = waiting_ticks > worst_wait_ticks ? waiting_ticks : worst_wait_ticks;
        if (s_publish_busy)
        {
            tally_raw(&s_messages[s_message_count - 1u], seen, first_seq, OFFLINE + DRIVING, &live, &batches);
            ack_and_dispatch(true);
            s_message_count = 0;
        }
        s_now_ms += APP_TICK_MS;
    }
    for (unsigned i = 0; (s_offline_count != 0u || app_messages_has_pending_live()) && i < 64u; i++)
    {
        app_messages_service_raw(s_offline_count != 0u);
        if (s_publish_busy)
        {
            tally_raw(&s_messages[s_message_count - 1u], seen, first_seq, OFFLINE + DRIVING, &live, &batches);
            ack_and_dispatch(true);
            s_message_count = 0;
        }
        s_now_ms += APP_TICK_MS;
    }

    assert(s_offline_count == 0u && !app_messages_has_pending_live());
    for (size_t i = 0; i < OFFLINE + DRIVING; i++)
    {
        assert(seen[i]);
    }
    /* The backlog needs a few multi-record batches, not one publish per record. */
    assert(batches > 0u && batches <= OFFLINE / 2u);
    /* Every capture was sent live, waiting at most one replay batch for the slot. */
    assert(live == DRIVING && worst_wait_ticks <= 1u);
}

/** @brief Check the trailing capture count across expiry, long gaps and uptime low-word wrap. */
static void raw_rate_window(void)
{
    app_start();
    assert(app_link_update(IVTS_LINK_BROKER_UP));
    const uint64_t first_at_ms = UINT32_MAX - 250u;
    s_now_ms = first_at_ms;
    assert(app_messages_get_raw_rate(s_now_ms) == 0u);
    app_messages_publish_live_record();
    assert(s_message_count == 1u && s_queue_pushes == 0u);
    ack_and_dispatch(true);

    s_now_ms += 500u;
    assert(app_link_update(IVTS_LINK_DOWN));
    app_messages_publish_live_record();
    assert(s_queue_pushes == 1u && app_messages_get_raw_rate(s_now_ms) == 2u);
    assert(app_link_update(IVTS_LINK_BROKER_UP));
    char encoded[IVTS_PAYLOAD_MAX];
    size_t bytes;
    assert(app_messages_encode_replay_record(&s_last_queued, encoded, sizeof encoded, &bytes) == IVTS_OK);
    assert(app_messages_get_raw_rate(s_now_ms) == 2u);

    s_now_ms = first_at_ms + 59999u;
    assert(app_messages_get_raw_rate(s_now_ms) == 2u);
    s_now_ms++;
    assert(app_messages_get_raw_rate(s_now_ms) == 1u);
    s_now_ms += 500u;
    assert(app_messages_get_raw_rate(s_now_ms) == 0u);
    app_messages_publish_live_record();
    assert(app_messages_get_raw_rate(s_now_ms) == 1u);
    s_now_ms += UINT64_C(1) << 32;
    assert(app_messages_get_raw_rate(s_now_ms) == 0u);
}

/** @brief Verify that board sleep receives the last motion sequence consumed by app dispatch. */
static void sleep_dispatch_sequence(void)
{
    app_start();
    ivts_event_t motion = {.type = IVTS_EV_MOTION_IRQ, .u.motion_irq.seq = 12u};
    post(motion);
    assert(app_dispatch_next(0));

    s_modem_stopped = true;
    s_expected_motion_seq = 12u;
    ivts_fsm_t fsm = {.state = IVTS_ST_SLEEP};
    ivts_axes_t axes = {.ign = IVTS_IGN_OFF};
    ivts_axes_cfg_t axes_cfg = {0};
    const ivts_fsm_out_t out = {.sleep_mode = IVTS_SLEEP_LIGHT, .sleep_s = 60u, .sleep_arm_motion = true};
    app_sleep_enter(&out, &fsm, &axes, &axes_cfg);
    assert(s_sleep_calls == 1u && fsm.wake == IVTS_WAKE_TIMER);
}

/** @brief Reject a real sleep request when a USB host arrives during radio shutdown. */
static void usb_sleep_late_connection(void)
{
    s_usb_connected = true;
    s_modem_stopped = true;
    ivts_fsm_t fsm = {.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_LIGHT};
    ivts_axes_t axes = {.ign = IVTS_IGN_OFF};
    ivts_axes_cfg_t axes_cfg = {0};
    const ivts_fsm_out_t out = {.sleep_mode = IVTS_SLEEP_LIGHT, .sleep_s = 60u};
    app_sleep_enter(&out, &fsm, &axes, &axes_cfg);
    assert(s_sleep_calls == 0u && fsm.state == IVTS_ST_CHECK_IGN);
}

/** @brief Setup maintenance aborts both immediate sleep and an asynchronous radio shutdown. */
static void setup_interrupts_sleep(void)
{
    bool stopping = strcmp(s_case_name, "setup_during_radio_stop") == 0;
    app_start();
    s_modem_stopped = !stopping;
    s_delay_modem_stop = stopping;
    ivts_fsm_t fsm = {.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_LIGHT};
    ivts_axes_t axes = {.ign = IVTS_IGN_OFF};
    ivts_axes_cfg_t axes_cfg = {0};
    const ivts_fsm_out_t out = {.sleep_mode = IVTS_SLEEP_LIGHT, .sleep_s = 60u};
    if (!stopping)
    {
        app_device_set_maintenance_active(true);
    }
    app_sleep_enter(&out, &fsm, &axes, &axes_cfg);
    if (stopping)
    {
        assert(fsm.state == IVTS_ST_SLEEP && s_sleep_calls == 0u);
        app_device_set_maintenance_active(true);
        s_now_ms += 100u;
        assert(app_sleep_poll(&fsm, &axes, &axes_cfg, s_now_ms));
        assert(!app_sleep_poll(&fsm, &axes, &axes_cfg, s_now_ms));
    }
    assert(s_sleep_calls == 0u && fsm.state == IVTS_ST_CHECK_IGN);
    assert(app_device_maintenance_active());
}

/** @brief Hold accepted command/OTA reboot until local maintenance releases ownership. */
static void maintenance_defers_restart(void)
{
    bool firmware = strcmp(s_case_name, "maintenance_ota_reboot") == 0;
    bool acknowledged = strcmp(s_case_name, "maintenance_command_ack") == 0;
    app_start();
    s_now_ms = 1000u;
    if (firmware)
    {
        s_progress_reboot = s_progress_ready = true;
        app_fw_update_poll(s_now_ms);
        assert(app_fw_update_in_progress());
    }
    else
    {
        const cmd_envelope_t command = {.id = "30"};
        assert(cmd_reboot_handle(&command) == NULL);
        cmd_restart_on_checkpoint(s_now_ms);
        assert(cmd_restart_is_scheduled());
    }
    app_device_set_maintenance_active(true);
    s_now_ms = 2000u;
    app_device_set_local_service_active(true);
    if (acknowledged)
    {
        cmd_restart_on_ack();
    }
    s_now_ms = 31000u;
    app_fw_update_poll(s_now_ms);
    cmd_restart_tick(s_now_ms);
    assert(!s_restart_called);
    app_device_set_local_service_active(false);
    assert(app_device_maintenance_active()); /* A closed trial must not indefinitely block an accepted OTA reboot. */
    s_expected_restart_at_ms = s_now_ms;
    if (setjmp(s_task_exit) == 0)
    {
        if (firmware)
        {
            app_fw_update_poll(s_now_ms);
        }
        else
        {
            cmd_restart_tick(s_now_ms);
        }
        assert(false);
    }
    assert(s_restart_called);
}

/** @brief Verify that ignition observed during shutdown aborts simulated sleep. */
static void fake_sleep_abort_on_ignition(void)
{
    app_start();
    s_delay_modem_stop = true;
    ivts_fsm_t fsm = {.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_FAKE};
    ivts_axes_t axes = {.ign = IVTS_IGN_OFF};
    ivts_axes_cfg_t axes_cfg = {0};
    const ivts_fsm_out_t out = {.sleep_mode = IVTS_SLEEP_FAKE, .sleep_s = 120u};
    app_sleep_enter(&out, &fsm, &axes, &axes_cfg);
    axes.ign = IVTS_IGN_ON;
    assert(app_sleep_poll(&fsm, &axes, &axes_cfg, s_now_ms));
    axes.ign = IVTS_IGN_OFF; /* The observation must survive until the asynchronous stop completes. */
    s_modem_stopped = true;
    assert(app_sleep_poll(&fsm, &axes, &axes_cfg, s_now_ms));
    assert(s_sleep_calls == 0u && fsm.wake == IVTS_WAKE_IGNITION && fsm.state == IVTS_ST_CHECK_IGN);
    assert(s_modem_link_enables == 2u && app_telemetry_view()->device_state == IVTS_DEV_WAKING);
}

/** @brief Reconcile GNSS after a rejected off request, accepted shutdown and immediate wake. */
static void sleep_rejected_gnss_off(void)
{
    app_start();
    bool motion = strcmp(s_case_name, "sleep_rejected_gnss_off_motion") == 0;
    app_gnss_arbiter_apply(IVTS_ACT_GNSS_ON, false);
    assert(s_gnss_enabled && s_gnss_on_requests == 1u);

    s_now_ms = 1000u;
    s_reject_gnss_requests = 1u;
    s_delay_modem_stop = true;
    ivts_fsm_t fsm = {.state = IVTS_ST_SLEEP, .sleep_mode = IVTS_SLEEP_FAKE};
    ivts_axes_t axes = {.ign = IVTS_IGN_OFF};
    const ivts_axes_cfg_t axes_cfg = {0};
    const ivts_fsm_out_t sleep = {.actions = IVTS_ACT_GNSS_OFF | IVTS_ACT_SLEEP,
                                  .sleep_mode = IVTS_SLEEP_FAKE,
                                  .sleep_s = 120u,
                                  .sleep_arm_motion = true};
    app_fsm_actions_execute(&sleep, &fsm, &axes, &axes_cfg);
    assert(s_gnss_rejections == 1u && s_reject_gnss_requests == 0u && s_gnss_enabled);
    assert(s_modem_stop_requested_at_ms == s_now_ms && !s_modem_stopped && s_retain_modem);

    if (motion)
    {
        post((ivts_event_t){.type = IVTS_EV_MOTION_IRQ, .u.motion_irq.seq = 1u});
        assert(app_dispatch_next(0));
    }
    else
    {
        axes.ign = IVTS_IGN_ON;
    }
    assert(app_sleep_poll(&fsm, &axes, &axes_cfg, s_now_ms));
    assert(fsm.state == IVTS_ST_SLEEP && s_modem_link_enables == 1u);

    /* Processing the accepted shutdown drops modem GNSS demand even though GNSS-off was rejected. */
    s_gnss_enabled = false;
    s_modem_stopped = true;
    s_link = IVTS_LINK_DOWN;
    assert(app_sleep_poll(&fsm, &axes, &axes_cfg, s_now_ms));
    assert(s_sleep_calls == 0u && fsm.state == IVTS_ST_CHECK_IGN);
    assert(fsm.wake == (motion ? IVTS_WAKE_MOTION : IVTS_WAKE_IGNITION));
    assert(s_modem_link_enables == 2u && !s_gnss_enabled);

    const ivts_fsm_in_t in = {.now = s_now_ms, .ignition = axes.ign};
    const ivts_fsm_cfg_t fsm_cfg = {.check_ign_max_ms = CHECK_IGN_MAX_MS};
    ivts_fsm_out_t wake;
    ivts_fsm_step(&fsm, &fsm_cfg, &in, &wake);
    assert(fsm.state == (motion ? IVTS_ST_ALARM : IVTS_ST_DRIVING));
    assert((wake.actions & IVTS_ACT_GNSS_ON) != 0u);
    app_fsm_actions_execute(&wake, &fsm, &axes, &axes_cfg);
    assert(s_gnss_enabled && s_gnss_on_requests == 2u);
    app_gnss_arbiter_apply(0u, false);
    assert(s_gnss_on_requests == 2u);
}

/** @brief Drive ordered replay and session-boundary delivery around live capture. */
static void replay_and_control_order(unsigned tick)
{
    switch (tick)
    {
    case 1:
        post((ivts_event_t){.type = IVTS_EV_CONFIG_CORRUPT});
        break;
    case 2:
        expect_message(0, MODEM_TOPIC_EVENTS, "motion_detected");
        assert(s_alarm.seq != 0u);
        ack(true);
        break;
    case 3:
        assert(s_alarm.seq == 0u && s_peek_requests == 1u && s_message_count == 1u);
        break;
    case 4:
        expect_message(1, MODEM_TOPIC_RAWDATA_BATCH, "\"seq_no\":11");
        assert(s_queue_pops == 0u);
        ack(false);
        break;
    case 5:
        expect_message(2, MODEM_TOPIC_RAWDATA_BATCH, "\"seq_no\":11");
        assert(s_queue_pops == 0u);
        ack(true);
        break;
    case 6:
        assert(s_queue_pops == 1u && s_message_count == 3u);
        break; /* The old peek token is still visible until storage handles pop. */
    case 7:
        assert(s_message_count == 3u);
        s_offline_count = 0;
        s_peek_ready = false;
        break;
    case 8:
        expect_message(3, MODEM_TOPIC_STATUS, "\"boundary_event\":\"ended\"");
        ack(true);
        break;
    case 9:
        expect_message(4, MODEM_TOPIC_STATUS, "\"status\"");
        assert(s_session.count == 0u);
        ack(true);
        break;
    case 10:
        expect_message(5, MODEM_TOPIC_FIRMWARE, "\"status\":\"success\"");
        ack(true);
        break;
    case 11:
        expect_message(6, MODEM_TOPIC_EVENTS, "config_corrupt");
        finish();
    default:
        assert(false);
    }
}

/** @brief Check restored firmware reports for normal, installed and rolled-back boot scenarios. */
static void ota_boot(unsigned tick)
{
    if (tick == 2u)
    {
        expect_message(0, MODEM_TOPIC_STATUS, "\"status\"");
        ack(true);
    }
    if (tick == 3u)
    {
        const char *status =
            strcmp(s_case_name, "ota_boot_rolled_back") == 0 ? "\"status\":\"rolled_back\"" : "\"status\":\"success\"";
        expect_message(1, MODEM_TOPIC_FIRMWARE, status);
        assert(s_ota_context_clears == 0u);
        ack(true);
    }
    if (tick == 4u)
    {
        bool had_context = strcmp(s_case_name, "ota_boot_normal") != 0;
        assert(s_ota_context_clears == (had_context ? 1u : 0u));
        finish();
    }
}

/** @brief Drive health acknowledgment and deadlines through image acceptance or rollback. */
static void ota_confirmation(unsigned tick)
{
    bool deadline = strncmp(s_case_name, "ota_deadline", 12u) == 0;
    if (tick == 2u)
    {
        expect_message(0, MODEM_TOPIC_FIRMWARE, "\"status\":\"confirming\"");
        assert(s_mark_valid_calls == 0u && s_alarm.seq != 0u);
        if (deadline)
        {
            if (strcmp(s_case_name, "ota_deadline_maintenance") == 0)
            {
                app_device_set_maintenance_active(true);
                app_device_set_local_service_active(true);
            }
            s_now_ms = (uint64_t)s_ota_context.timeout_s * 1000u;
        }
        else
        {
            ack(true);
        }
    }
    if (tick == 3u && deadline)
    {
        assert(s_mark_valid_calls == 0u && s_rollback_calls == 1u);
        finish();
    }
    if (tick == 3u)
    {
        assert(s_mark_valid_calls == 1u && s_rollback_calls == 0u && s_ota_context_clears == 0u);
        expect_message(1, MODEM_TOPIC_EVENTS, "motion_detected");
        ack(true);
        s_ack_automatically = true;
    }
    if (tick == 6u)
    {
        expect_message(3, MODEM_TOPIC_FIRMWARE, "\"status\":\"success\"");
        assert(s_ota_context_clears == 1u);
        if (strcmp(s_case_name, "ota_confirm_with_intent") == 0)
        {
            expect_message(3, MODEM_TOPIC_FIRMWARE, "\"jobId\":\"job-1\"");
            assert(s_ota_intent.command_id[0] == '\0' && strcmp(s_receipts.id[0], "28") == 0);
        }
        finish();
    }
}

static const char k_tracking_cmd[] =
    "{\"command_id\":\"17\",\"command\":\"enable_tracking\",\"params\":{\"enabled\":false}}";
static const char k_restart_cmd[] = "{\"command_id\":\"30\",\"command\":\"reboot\"}";

/** @brief Check command checkpoint failures and retry without executing the handler twice. */
static void command_receipts(unsigned tick)
{
    if (tick == 1u)
    {
        s_command = k_tracking_cmd;
    }
    if (tick == 2u)
    {
        assert(s_tracking_saves == 1u && !s_tracking_enabled && s_receipts_saves == 0u);
        expect_message(0, MODEM_TOPIC_STATUS, "\"status\"");
        s_fail_receipts_save = false;
        s_now_ms = 1100u;
    }
    if (tick == 3u)
    {
        assert(s_receipts_saves == 1u && strcmp(s_receipts.id[0], "17") == 0);
        expect_message(1, MODEM_TOPIC_CMD_ACK, "\"status\":\"acknowledged\"");
        s_command = "{\"command_id\":\"17\",\"command\":\"enable_tracking\",\"params\":{\"enabled\":true}}";
    }
    if (tick == 4u)
    {
        expect_message(2, MODEM_TOPIC_CMD_ACK, "\"status\":\"acknowledged\"");
        assert(s_tracking_saves == 1u && s_receipts_saves == 1u);
        finish();
    }
}

/** @brief Drive receipt, ACK and deadline ordering for a remote restart. */
static void restart_flow(unsigned tick)
{
    if (tick == 1u)
    {
        s_command = k_restart_cmd;
    }
    if (tick == 2u)
    {
        expect_message(0, MODEM_TOPIC_CMD_ACK, "\"command_id\":\"30\"");
        assert(s_receipts_saves == 1u && strcmp(s_restart_intent.id, "30") == 0);
        s_now_ms = strcmp(s_case_name, "restart_ack") == 0 ? 19000u : 20000u;
    }
    if (tick == 3u)
    {
        assert(!s_restart_called);
        if (strcmp(s_case_name, "restart_ack") == 0)
        {
            ack(true);
        }
        s_expected_restart_at_ms = s_now_ms;
    }
}

static const char k_ota_cmd[] =
    "{\"command_id\":\"28\",\"command\":\"ota_update\",\"params\":{"
    "\"url\":\"https://example.test/fw.bin\",\"version\":\"3.0.0\",\"jobId\":\"job-1\",\"size\":100,"
    "\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}}";

/** @brief Persist an accepted update job before simulating a reset at the selected acceptance stage. */
static void ota_intent_accept(unsigned tick)
{
    if (tick == 1u)
    {
        power_sample(false);
        s_command = k_ota_cmd;
    }
    if (tick == 2u)
    {
        assert(!s_ota_context.pending);
        if (s_fail_intent_save)
        {
            expect_message(0, MODEM_TOPIC_CMD_ACK, "\"status\":\"failed\"");
            expect_message(0, MODEM_TOPIC_CMD_ACK, "\"response\":\"persist_failed\"");
            assert(s_ota_starts == 0u && s_receipts_saves == 0u && s_ota_intent.command_id[0] == '\0');
            finish();
        }
        assert(s_ota_starts == 1u && strcmp(s_ota_intent.command_id, "28") == 0);
        if (s_fail_receipts_save)
        {
            assert(s_receipts_saves == 0u);
            for (size_t i = 0; i < s_message_count; i++)
            {
                assert(s_messages[i].topic != MODEM_TOPIC_CMD_ACK);
            }
            finish();
        }
        expect_message(0, MODEM_TOPIC_CMD_ACK, "\"status\":\"acknowledged\"");
        assert(strcmp(s_receipts.id[0], "28") == 0);
        ack(true);
        if (!s_fail_ota_start)
        {
            return;
        }
    }
    if (tick == 3u && !s_fail_ota_start)
    {
        finish();
    }
    if (tick > 2u && s_fail_ota_start && s_publish_busy)
    {
        const fixture_message_t *msg = &s_messages[s_message_count - 1u];
        if (msg->topic == MODEM_TOPIC_FIRMWARE)
        {
            expect_message(s_message_count - 1u, MODEM_TOPIC_FIRMWARE, "\"error\":\"ota_start_failed\"");
            finish();
        }
        ack(true);
    }
}

/** @brief Recover durable update intent and verify terminal report identity through reset and PUBACK. */
static void ota_intent_recover(unsigned tick)
{
    bool cleaned = strcmp(s_case_name, "ota_intent_cleaned") == 0;
    bool ack_report = strcmp(s_case_name, "ota_intent_ack") == 0;
    if (tick == 1u && cleaned)
    {
        s_command = k_ota_cmd;
    }
    if (s_publish_busy)
    {
        size_t index = s_message_count - 1u;
        if (s_messages[index].topic == MODEM_TOPIC_FIRMWARE)
        {
            if (cleaned || s_corrupt_intent)
            {
                expect_message(index, MODEM_TOPIC_FIRMWARE, "\"jobId\":\"\"");
                expect_message(index, MODEM_TOPIC_FIRMWARE, "\"status\":\"success\"");
                assert(s_ota_starts == 0u);
                finish();
            }
            expect_message(index, MODEM_TOPIC_FIRMWARE, "\"jobId\":\"job-1\"");
            expect_message(index, MODEM_TOPIC_FIRMWARE, "\"status\":\"failed\"");
            expect_message(index, MODEM_TOPIC_FIRMWARE, "\"error\":\"interrupted\"");
            assert(strcmp(s_ota_intent.command_id, "28") == 0);
            assert(s_ota_intent.report.status == IVTS_OTA_ST_FAILED && s_ota_starts == 0u);
            puts(s_messages[index].payload);
            if (!ack_report)
            {
                finish();
            }
        }
        else if (s_messages[index].topic == MODEM_TOPIC_CMD_ACK)
        {
            expect_message(index, MODEM_TOPIC_CMD_ACK, "\"status\":\"acknowledged\"");
            expect_message(index, MODEM_TOPIC_CMD_ACK, "\"command_id\":\"28\"");
        }
        ack(true);
    }
    if (ack_report && s_ota_intent.command_id[0] == '\0')
    {
        assert(strcmp(s_receipts.id[0], "28") == 0);
        finish();
    }
}

/** @brief Save or load the fixture's durable update records across process invocations. */
static void ota_intent_fixture_file(const char *path, bool write)
{
    FILE *file = fopen(path, write ? "wb" : "rb");
    assert(file != NULL);
    if (write)
    {
        assert(fwrite(&s_ota_intent, sizeof s_ota_intent, 1, file) == 1u);
        assert(fwrite(&s_receipts, sizeof s_receipts, 1, file) == 1u);
        assert(fwrite(&s_last_boot_id, sizeof s_last_boot_id, 1, file) == 1u);
    }
    else
    {
        assert(fread(&s_ota_intent, sizeof s_ota_intent, 1, file) == 1u);
        assert(fread(&s_receipts, sizeof s_receipts, 1, file) == 1u);
        assert(fread(&s_last_boot_id, sizeof s_last_boot_id, 1, file) == 1u);
    }
    assert(fclose(file) == 0);
}

/** @brief Check interrupt-only IMU capture, replacement by the last latch and truthful live/replay encoding. */
static void imu_interrupt_capture(void)
{
    app_start();
    ivts_event_t power = {
        .type = IVTS_EV_POWER_SAMPLE,
        .u.power = {.vehicle_mv = 12000u, .device_mv = 4200u},
    };
    ivts_event_t motion = {.type = IVTS_EV_MOTION_IRQ};
    ivts_record_t record;
    app_telemetry_on_event(&power);
    app_record_capture(&record);
    assert(record.imu_delta_mmps2 == 0u && record.vehicle_mv == 12000u && record.device_mv == 4200u);
    app_telemetry_on_event(&motion);
    app_telemetry_on_event(&power);
    s_imu_delta_peak_mmps2 = 3250u;
    app_record_capture(&record);
    assert(record.imu_delta_mmps2 == 3250u);
    app_telemetry_on_event(&motion);
    s_imu_delta_peak_mmps2 = 3250u; /* The board keeps the interval maximum; capture copies it unchanged. */
    app_record_capture(&record);
    assert(record.imu_delta_mmps2 == 3250u);
    app_telemetry_on_event(&power);
    assert(app_telemetry_view()->imu_accel_delta_mmps2 == 3250u);

    const ivts_msg_meta_t meta = {.device_id = "fleet-tracker"};
    char json[IVTS_PAYLOAD_MAX];
    assert(ivts_payload_rawdata(&meta, &record, app_telemetry_view(), json, sizeof json, NULL) == IVTS_OK);
    assert(strstr(json, "\"imu_accel_delta_mps2\":3.250") != NULL);
    assert(ivts_payload_rawdata(&meta, &record, NULL, json, sizeof json, NULL) == IVTS_OK);
    assert(strstr(json, "\"imu_accel_delta_mps2\":3.250") != NULL);

    app_record_capture(&record);
    assert(record.imu_delta_mmps2 == 0u);
    assert(ivts_payload_rawdata(&meta, &record, app_telemetry_view(), json, sizeof json, NULL) == IVTS_OK);
    assert(strstr(json, "\"imu_accel_delta_mps2\":0.000") != NULL);
}

/** @brief Populate a queued RAW record with the scenario's expected capture identity. */
static void seed_offline_head(void);
/** @brief Populate the pending session boundary used to check replay ordering. */
static void seed_boundary(void);

/** @brief Drive counter failures, stale values and wrap against recovered boot identity references. */
static void boot_id_scenario(const char *name)
{
    bool retry = strcmp(name, "boot_id_retry") == 0;
    bool stale = strcmp(name, "boot_id_stale") == 0;
    bool absent = strcmp(name, "boot_id_absent") == 0;
    bool wrap = strcmp(name, "boot_id_wrap") == 0;
    s_fail_boot_id_attempts = retry ? 1u : stale ? 0u : 3u;
    s_boot_id_read_fails = absent;
    s_boot_id_save_fails = !retry && !stale;
    uint32_t expected = BOOT_ID;
    if (wrap)
    {
        s_last_boot_id = UINT32_MAX - 1u;
        seed_offline_head();
        s_offline_head.boot_id = UINT32_MAX;
        expected = 0;
    }
    else if (!retry && !absent)
    {
        seed_offline_head();
        s_offline_head.boot_id = 40u;
        seed_boundary();
        s_session.outbox[0].boot_id = 43u;
        s_last_boot_id = stale ? 25u : 42u;
        expected = 44u;
    }
    else if (absent)
    {
        expected = 1u;
    }
    app_start();
    assert(s_task != NULL && app_device_boot_id() == expected);
    assert(s_boot_id_attempts == (retry ? 2u : stale ? 1u : 3u));
    assert(s_now_ms == (retry ? 20u : stale ? 0u : 40u));
    assert(s_boot_id_saves == (retry ? 0u : 1u));
    if (stale)
    {
        assert(s_last_boot_id == expected);
    }
}

/** @brief Check that OTA, location or restart work defers sleep until its completion condition. */
static void sleep_blocked(unsigned tick)
{
    bool is_ota = strcmp(s_case_name, "sleep_blocked_by_ota") == 0;
    bool is_restart = strcmp(s_case_name, "sleep_blocked_by_restart") == 0;
    if (tick == 1u)
    {
        power_sample(false);
    }
    if (tick == 5u)
    {
        s_now_ms = 19000u;
        if (is_restart)
        {
            s_ack_automatically = false;
        }
        s_command = is_ota       ? k_ota_cmd
                    : is_restart ? k_restart_cmd
                                 : "{\"command_id\":\"25\",\"command\":\"request_location\"}";
    }
    if (tick == 6u)
    {
        assert(s_sleep_calls == 0u);
        if (is_ota)
        {
            assert(s_ota_starts == 1u);
        }
        if (!is_ota && !is_restart)
        {
            assert(s_gnss_enabled);
        }
        s_now_ms = 21000u;
    }
    if (tick == 7u)
    {
        assert(s_sleep_calls == 0u);
        if (is_restart)
        {
            ack(true);
            s_expected_restart_at_ms = s_now_ms;
        }
        else if (is_ota)
        {
            s_progress_ready = true;
        }
        else
        {
            s_now_ms = 110000u;
        }
    }
    if (tick == 11u)
    {
        assert(s_sleep_calls > 0u);
        finish();
    }
}

/** @brief Post an engine-off vehicle supply sample in millivolts with the OBD link reporting no adapter. */
static void vehicle_sample(uint16_t vehicle_mv)
{
    post((ivts_event_t){.type = IVTS_EV_OBD_LINK, .u.obd_link = {.ecu = IVTS_ECU_DISCONNECTED}});
    ivts_event_t event = {.type = IVTS_EV_POWER_SAMPLE};
    event.u.power.vehicle_mv = vehicle_mv;
    event.u.power.device_mv = 4200u;
    post(event);
}

/** @brief Sustained low voltage enters cutoff; a cranking dip does not; ignition ON leaves cutoff. */
static void low_voltage(unsigned tick)
{
    bool dip = strcmp(s_case_name, "low_voltage_cranking_dip") == 0;
    switch (tick)
    {
    case 1:
        s_now_ms = 1000u;
        vehicle_sample(11500u);
        break;
    case 2:
        s_now_ms = 4000u;
        vehicle_sample(dip ? 9500u : 11500u); /* A three-second cranking dip, or continued low supply. */
        break;
    case 3:
        s_now_ms = dip ? 5000u : 30999u;
        vehicle_sample(dip ? 12600u : 11500u); /* Recovery restarts the debounce; 1 ms short of 30 s does not. */
        break;
    case 4:
        assert(s_deep_sleep_calls == 0u && !s_cutoff_latched);
        s_now_ms = dip ? 34000u : 31000u;
        vehicle_sample(11500u); /* Dip case: low supply resumes and its debounce restarts here. */
        break;
    case 7:
        if (dip)
        {
            assert(s_deep_sleep_calls == 0u && !s_cutoff_latched);
            finish();
        }
        break;
    case 8:
        /* The latch is saved before deep sleep. A rejected or returning cutoff sleep keeps the modem
         * offline: only the earlier ordinary parked wake re-enabled the link. */
        assert(s_deep_sleep_calls >= 1u && s_cutoff_latched && s_modem_link_enables == 2u);
        s_now_ms += 1000u;
        power_sample(true);
        break;
    case 10:
        s_now_ms += 1600u;
        power_sample(true); /* Held above the ignition threshold. */
        break;
    case 14:
        assert(!s_cutoff_latched && s_modem_link_enables == 3u);
        finish();
    default:
        break;
    }
}

/** @brief Inject timeout or motion while the app waits for the modem to stop. */
static void sleep_radio_shutdown(unsigned tick)
{
    bool timeout = strcmp(s_case_name, "sleep_radio_timeout") == 0;
    switch (tick)
    {
    case 1:
        power_sample(false);
        break;
    case 5:
        s_now_ms = 21000u;
        break;
    case 6:
        assert(s_sleep_calls == 0u && s_modem_stop_requested_at_ms == 21000u);
        s_led_updates_at_stop = s_led_updates;
        if (timeout)
        {
            s_now_ms = s_modem_stop_requested_at_ms + 7900u;
        }
        else
        {
            post((ivts_event_t){.type = IVTS_EV_MOTION_IRQ});
        }
        break;
    case 7:
        assert(s_led_updates > s_led_updates_at_stop);
        assert(s_sleep_calls == 0u && s_modem_link_enables == 1u);
        if (!timeout)
        {
            s_modem_stopped = true;
        }
        break;
    case 8:
        assert(s_sleep_calls == 0u && s_modem_link_enables == 2u);
        finish();
    default:
        break;
    }
}

/** @brief Drive real FAKE sleep orchestration, including a board recovery delivered after a quiet wait.
 * @note The board fixture checks capped I2C recovery timing; this fixture supplies its recovered event.
 */
static void fake_sleep(unsigned tick)
{
    bool abort = strcmp(s_case_name, "fake_sleep_abort") == 0;
    bool motion = strcmp(s_case_name, "fake_sleep_motion") == 0;
    bool timer = strcmp(s_case_name, "fake_sleep_timer") == 0;
    bool recovery = strcmp(s_case_name, "fake_sleep_recovery") == 0;
    switch (tick)
    {
    case 1:
        power_sample(false);
        break;
    case 5:
        s_now_ms = 21000u;
        break;
    case 6:
        assert(s_sleep_calls == 0u && s_modem_stop_requested_at_ms == 21000u);
        assert(s_obd_stops != 0u && !s_gnss_enabled && s_retain_modem);
        assert(app_telemetry_view()->device_state == IVTS_DEV_SLEEP_PREPARE);
        if (abort)
        {
            post((ivts_event_t){.type = IVTS_EV_MOTION_IRQ, .u.motion_irq.seq = 1u});
            break;
        }
        s_modem_stopped = true;
        s_link = IVTS_LINK_DOWN;
        break;
    case 7:
        assert(s_sleep_calls == 0u && s_modem_link_enables == 1u);
        if (abort)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_SLEEP_PREPARE);
            s_modem_stopped = true;
            s_link = IVTS_LINK_DOWN;
            break;
        }
        assert(app_telemetry_view()->device_state == IVTS_DEV_SLEEPING);
        assert(app_telemetry_view()->sleep_mode == IVTS_SLEEP_FAKE);
        assert(!app_link_is_broker_up() && !s_gnss_enabled);
        if (recovery)
        {
            break; /* Remain in FAKE sleep until the board delivers recovered motion. */
        }
        if (motion)
        {
            post((ivts_event_t){.type = IVTS_EV_MOTION_IRQ, .u.motion_irq.seq = 1u});
        }
        else if (timer)
        {
            s_now_ms = 21100u + 119900u;
        }
        else
        {
            power_sample(true);
        }
        break;
    case 8:
        if (recovery)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_SLEEPING);
            assert(app_telemetry_view()->sleep_mode == IVTS_SLEEP_FAKE && s_modem_link_enables == 1u);
            s_now_ms += 5000u;
            post((ivts_event_t){.type = IVTS_EV_MOTION_IRQ, .u.motion_irq = {.seq = 1u, .pin_level = 0u}});
            break;
        }
        if (!motion && !abort)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_SLEEPING);
            if (!timer)
            {
                s_now_ms += 1500u;
                power_sample(true);
            }
            break;
        }
        assert(app_telemetry_view()->device_state == IVTS_DEV_WAKING && s_modem_link_enables == 2u);
        break;
    case 9:
        if (recovery)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_WAKING && s_modem_link_enables == 2u);
            assert(s_sleep_calls == 0u);
            break;
        }
        if (motion || abort)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_ALARM && s_gnss_enabled);
            finish();
        }
        assert(app_telemetry_view()->device_state == IVTS_DEV_WAKING && s_modem_link_enables == 2u);
        break;
    case 10:
        if (recovery)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_ALARM && s_gnss_enabled);
            assert(s_sleep_calls == 0u);
            finish();
        }
        if (timer)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_ACTIVE);
            /* OBD is sought again after a timer wake so ignition can be inferred, but GNSS stays off. */
            assert(s_obd_running && !s_gnss_enabled);
        }
        else
        {
            assert(app_telemetry_view()->ignition == IVTS_IGN_ON && s_obd_running);
            assert(s_gnss_enabled && s_gnss_period_ms == 1000u);
        }
        assert(s_sleep_calls == 0u);
        finish();
    default:
        break;
    }
}

/** @brief Plug USB after boot, retain simulated sleep, then verify disconnect restores real sleep. */
static void usb_sleep(unsigned tick)
{
    bool disabled = strcmp(s_case_name, "usb_sleep_disabled") == 0;
    bool forced = strcmp(s_case_name, "usb_sleep_forced") == 0;
    switch (tick)
    {
    case 1:
        power_sample(false);
        break;
    case 5:
        s_now_ms = 21000u;
        s_usb_connected = !forced;
        break;
    case 7:
        if (disabled)
        {
            assert(s_sleep_calls != 0u && strstr(s_sleep_log, "mode=LIGHT reason=policy") != NULL);
            finish();
        }
        assert(s_sleep_calls == 0u && app_telemetry_view()->sleep_mode == IVTS_SLEEP_FAKE);
        assert(strstr(s_sleep_log, forced ? "mode=FAKE reason=forced" : "mode=FAKE reason=usb") != NULL);
        break;
    case 8:
        assert(app_telemetry_view()->device_state == IVTS_DEV_SLEEPING);
        assert(s_modem_link_enables == 1u);
        s_usb_connected = false;
        break;
    case 9:
        if (forced)
        {
            assert(app_telemetry_view()->device_state == IVTS_DEV_SLEEPING && s_sleep_calls == 0u);
            finish();
        }
        assert(app_telemetry_view()->device_state == IVTS_DEV_WAKING);
        s_now_ms += 21000u;
        break;
    case 10:
        s_now_ms += 21000u;
        break;
    case 12:
        assert(s_sleep_calls != 0u && strstr(s_sleep_log, "mode=LIGHT reason=policy") != NULL);
        finish();
    default:
        break;
    }
}

/** @brief Check phased RAW deadlines, missed-slot skipping and ignition transitions at 500 ms. */
static void subsecond_fsm(void)
{
    ivts_fsm_t fsm = {.state = IVTS_ST_DRIVING};
    ivts_fsm_cfg_t config = {.tracking_ms = 500u};
    ivts_fsm_in_t input = {.ignition = IVTS_IGN_ON};
    ivts_fsm_out_t out;
    const uint64_t ticks_ms[] = {0u, 499u, 510u, 599u, 1000u, 1990u, 2000u, 2500u};
    const bool expected[] = {true, false, true, false, true, true, false, true};
    for (size_t i = 0; i < sizeof ticks_ms / sizeof ticks_ms[0]; i++)
    {
        input.now = ticks_ms[i];
        ivts_fsm_step(&fsm, &config, &input, &out);
        assert(((out.actions & IVTS_ACT_PUBLISH_RAW) != 0u) == expected[i]);
        ivts_fsm_step(&fsm, &config, &input, &out);
        assert((out.actions & IVTS_ACT_PUBLISH_RAW) == 0u);
    }
    config.tracking_ms = 200u;
    input.now = 2700u;
    ivts_fsm_step(&fsm, &config, &input, &out);
    assert(out.actions & IVTS_ACT_PUBLISH_RAW);
    input.ignition = IVTS_IGN_OFF;
    input.now = 2900u;
    ivts_fsm_step(&fsm, &config, &input, &out);
    assert(fsm.state == IVTS_ST_PARKED && (out.actions & IVTS_ACT_PUBLISH_RAW) == 0u);
}

/** @brief Check distinct capture timestamps within a coarse RTC second. */
static void subsecond_capture(void)
{
    app_start();
    s_now_ms = 2100u;
    ivts_event_t fix = {
        .type = IVTS_EV_GNSS_FIX, .ts_ms = s_now_ms, .u.gnss = {.fix_valid = true, .lat_e7 = 110000000, .sats = 9}};
    ivts_event_t link = {.type = IVTS_EV_OBD_LINK, .u.obd_link = {.connected = 1u, .elm_ready = 1u}};
    ivts_event_t obd = {
        .type = IVTS_EV_OBD_SAMPLE, .ts_ms = s_now_ms, .u.obd_sample = {.valid_mask = IVTS_OBD_HAS_RPM, .rpm = 750u}};
    app_telemetry_on_event(&fix);
    app_telemetry_on_event(&link);
    app_telemetry_on_event(&obd);
    app_telemetry_refresh(s_now_ms);
    ivts_record_t first, second;
    app_record_capture(&first);
    s_now_ms += 500u;
    app_telemetry_refresh(s_now_ms);
    app_record_capture(&second);
    assert(second.captured_unix_ms - first.captured_unix_ms == 500u && second.seq == first.seq + 1u);
    assert(second.gnss.fix_valid && second.gnss.lat_e7 == first.gnss.lat_e7 && second.gnss_sample_age_ms == 500u);
    assert(second.obd.valid_mask == IVTS_OBD_HAS_RPM && second.obd_sample_age_ms == 500u);
    s_now_ms += 30000u;
    app_telemetry_refresh(s_now_ms);
    app_record_capture(&second);
    assert(!second.gnss.fix_valid && second.obd.valid_mask == 0u && second.obd_sample_age_ms == 30500u);
}

/** @brief Populate a queued RAW record with the scenario's expected capture identity. */
static void seed_offline_head(void)
{
    s_offline_count = 1;
    s_offline_head = (ivts_record_t){.boot_id = BOOT_ID - 1u, .seq = 11u, .uptime_ms = 700u};
}

/** @brief Populate the pending session boundary used to check replay ordering. */
static void seed_boundary(void)
{
    s_session.count = 1;
    s_session.outbox[0] = (ivts_session_boundary_t){
        .kind = IVTS_BOUNDARY_ENDED,
        .boot_id = BOOT_ID - 1u,
        .seq = 12u,
        .session = {.boot_id = BOOT_ID - 1u, .local_key = 10u},
    };
}

/** @brief Populate the retained update target and confirmation deadline for a boot scenario. */
static void seed_ota_context(const char *target)
{
    s_ota_context =
        (ivts_ota_confirm_ctx_t){.pending = true, .timeout_s = 60u, .job_id = "job-1", .target_partition = "ota_1"};
    assert(strlen(target) < sizeof s_ota_context.target_version);
    strcpy(s_ota_context.target_version, target);
}

/** @brief Select the scenario driver and initialize its required mock state. */
static void seed_scenario(const char *name)
{
    if (strncmp(name, "raw_", 4u) == 0)
    {
        s_before_tick = raw_flow;
        s_session.active = (ivts_session_id_t){.boot_id = BOOT_ID - 1u, .local_key = 10u};
        s_ack_automatically = true;
        if (strcmp(name, "raw_live_ack_error") == 0)
        {
            s_reject_publish = true;
            s_ack_automatically = false;
        }
        if (strcmp(name, "raw_broker_down") == 0)
        {
            s_link = IVTS_LINK_DOWN;
        }
        if (strcmp(name, "raw_live_before_queue") == 0)
        {
            seed_offline_head();
        }
        if (strcmp(name, "raw_boundary_before_live") == 0)
        {
            seed_boundary();
            s_ack_automatically = false;
        }
        return;
    }
    if (strcmp(name, "replay_and_control_order") == 0)
    {
        s_before_tick = replay_and_control_order;
        s_alarm = (ivts_motion_alarm_t){.boot_id = BOOT_ID - 1u, .seq = 9u};
        seed_offline_head();
        seed_boundary();
        return;
    }
    if (strncmp(name, "ota_boot_", 9u) == 0)
    {
        s_before_tick = ota_boot;
        if (strcmp(name, "ota_boot_normal") != 0)
        {
            seed_ota_context(strcmp(name, "ota_boot_rolled_back") == 0 ? "3.0.0" : "2.0.0");
            s_legacy_ota_context = strcmp(name, "ota_boot_landed_legacy") == 0;
        }
        return;
    }
    if (strncmp(name, "ota_confirm", 11u) == 0 || strncmp(name, "ota_deadline", 12u) == 0)
    {
        s_before_tick = ota_confirmation;
        s_alarm = (ivts_motion_alarm_t){.boot_id = BOOT_ID - 1u, .seq = 9u};
        s_image_pending_verify = true;
        seed_ota_context("2.0.0");
        if (strcmp(name, "ota_confirm_with_intent") == 0)
        {
            s_ota_intent = (ivts_ota_intent_t){
                .command_id = "28",
                .report = {.status = IVTS_OTA_ST_ASSIGNED, .job_id = "job-1", .target_version = "2.0.0"},
            };
        }
        return;
    }
    if (strcmp(name, "command_receipts") == 0)
    {
        s_before_tick = command_receipts;
        s_ack_automatically = true;
        s_fail_receipts_save = true;
        return;
    }
    if (strncmp(name, "restart_", 8u) == 0)
    {
        s_before_tick = restart_flow;
        return;
    }
    if (strncmp(name, "usb_sleep", 9u) == 0)
    {
        s_before_tick = usb_sleep;
        s_ack_automatically = true;
        return;
    }
    if (strncmp(name, "sleep_radio_", 12u) == 0)
    {
        s_before_tick = sleep_radio_shutdown;
        s_delay_modem_stop = true;
        s_ack_automatically = true;
        return;
    }
    if (strncmp(name, "fake_sleep_", 11u) == 0)
    {
        s_before_tick = fake_sleep;
        s_delay_modem_stop = true;
        s_ack_automatically = true;
        return;
    }
    if (strncmp(name, "low_voltage_", 12u) == 0)
    {
        s_before_tick = low_voltage;
        s_ack_automatically = true;
        return;
    }
    if (strncmp(name, "sleep_blocked_by_", 17u) == 0)
    {
        s_before_tick = sleep_blocked;
        s_ack_automatically = true;
        return;
    }
    assert(false);
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    s_case_name = argv[1];
    if (strncmp(s_case_name, "maintenance_", 12u) == 0)
    {
        maintenance_defers_restart();
        return 0;
    }
    if (strcmp(s_case_name, "setup_before_sleep") == 0 || strcmp(s_case_name, "setup_during_radio_stop") == 0)
    {
        setup_interrupts_sleep();
        return 0;
    }
    if (strcmp(s_case_name, "imu_interrupt_capture") == 0)
    {
        imu_interrupt_capture();
        return 0;
    }
    if (strcmp(argv[1], "replay_batch_drains") == 0)
    {
        replay_batch_drains();
        return 0;
    }
    if (strcmp(s_case_name, "live_first_during_backlog") == 0)
    {
        live_first_during_backlog();
        return 0;
    }
    if (strcmp(s_case_name, "usb_sleep_late_connection") == 0)
    {
        usb_sleep_late_connection();
        return 0;
    }
    if (strcmp(s_case_name, "subsecond_fsm") == 0)
    {
        subsecond_fsm();
        return 0;
    }
    if (strcmp(s_case_name, "subsecond_capture") == 0)
    {
        subsecond_capture();
        return 0;
    }
    if (strncmp(s_case_name, "raw_live_overlap_", 17u) == 0)
    {
        raw_live_overlap(strcmp(s_case_name, "raw_live_overlap_success") == 0);
        return 0;
    }
    if (strcmp(s_case_name, "raw_rate_window") == 0)
    {
        raw_rate_window();
        return 0;
    }
    if (strcmp(s_case_name, "sleep_dispatch_sequence") == 0)
    {
        sleep_dispatch_sequence();
        return 0;
    }
    if (strcmp(s_case_name, "fake_sleep_abort_on_ignition") == 0)
    {
        fake_sleep_abort_on_ignition();
        return 0;
    }
    if (strncmp(s_case_name, "sleep_rejected_gnss_off_", 24u) == 0)
    {
        sleep_rejected_gnss_off();
        return 0;
    }
    if (strncmp(s_case_name, "boot_id_", 8u) == 0)
    {
        boot_id_scenario(s_case_name);
        return 0;
    }
    bool has_intent_case = strncmp(s_case_name, "ota_intent_", 11u) == 0;
    bool accepting = strncmp(s_case_name, "ota_intent_accept", 17u) == 0;
    if (has_intent_case)
    {
        s_before_tick = accepting ? ota_intent_accept : ota_intent_recover;
        s_fail_intent_save = strcmp(s_case_name, "ota_intent_accept_save_error") == 0;
        s_fail_ota_start = strcmp(s_case_name, "ota_intent_accept_start_error") == 0;
        s_fail_receipts_save = strcmp(s_case_name, "ota_intent_accept_before_receipt") == 0;
        s_corrupt_intent = strcmp(s_case_name, "ota_intent_corrupt") == 0;
        if (argc == 3 && !accepting)
        {
            ota_intent_fixture_file(argv[2], false);
        }
        if (strcmp(s_case_name, "ota_intent_cleaned") == 0)
        {
            assert(s_ota_intent.command_id[0] == '\0');
        }
    }
    else
    {
        seed_scenario(s_case_name);
    }
    if (setjmp(s_task_exit) == 0)
    {
        app_start();
        assert(s_task != NULL);
        s_task(NULL);
        assert(false);
    }
    assert(s_restart_called == (s_expected_restart_at_ms != 0u));
    if (has_intent_case && argc == 3 && !s_corrupt_intent)
    {
        ota_intent_fixture_file(argv[2], true);
    }
    return 0;
}
