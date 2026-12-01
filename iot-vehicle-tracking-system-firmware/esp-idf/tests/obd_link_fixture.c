/**
 * @file obd_link_fixture.c
 * @brief Check OBD link-notification retry when the app event queue is full.
 *
 * The host thread owns event delivery, mock time and queue waits and calls the real OBD worker helpers.
 * A failed notification must retain its original timestamp and retry during later waits.
 */
#include <assert.h>
#include <stdlib.h>
#include "freertos/queue.h"
#include "freertos/task.h"
#include "obd_internal.h"
#include "platform/platform.h"

static uint64_t s_now_at_ms; /**< Scenario-owned monotonic time in milliseconds. */
static bool s_app_queue_full; /**< Reject app event delivery until the scenario clears this flag. */
static unsigned s_attempts, s_delivered, s_waits;
static ivts_event_t s_last_event;

/** @brief Capture a by-value event and apply the scenario's delivery assertions or injected queue failure. */
static ivts_err_t on_event(void *ctx, const ivts_event_t *event)
{
    (void)ctx;
    assert(event->type == IVTS_EV_OBD_LINK);
    s_attempts++;
    if (s_app_queue_full)
    {
        return IVTS_ERR_FULL;
    }
    s_last_event = *event;
    s_delivered++;
    return IVTS_OK;
}

uint64_t platform_uptime_ms(void) { return s_now_at_ms; }

QueueHandle_t xQueueCreate(unsigned length, unsigned item_size)
{
    assert(length == 24u && item_size == sizeof(obd_ble_event_t));
    return &s_waits;
}

int xQueueReceive(QueueHandle_t queue, void *item, unsigned ticks)
{
    (void)item;
    assert(queue == &s_waits);
    if (s_waits++ == 0u)
    {
        assert(ticks == 100u && s_app_queue_full && s_delivered == 1u);
        s_app_queue_full = false;
    }
    else
    {
        assert(ticks == 900u && s_delivered == 2u);
    }
    s_now_at_ms += ticks;
    return pdFALSE; /* No BLE traffic arrives to trigger another report. */
}

int xTaskCreate(void (*task)(void *), const char *name, unsigned stack, void *arg, unsigned prio, void *handle)
{
    (void)name;
    assert(task != NULL && stack > 0u && arg == NULL && prio > 0u && handle == NULL);
    return pdPASS;
}

/* These SDK endpoints and BLE operations are outside the task wait being exercised. */
int xQueueSend(QueueHandle_t queue, const void *item, unsigned ticks)
{
    (void)queue;
    (void)item;
    (void)ticks;
    abort();
}
BaseType_t xQueueReset(QueueHandle_t queue)
{
    (void)queue;
    abort();
}
void vTaskSuspend(TaskHandle_t task)
{
    (void)task;
    abort();
}
int obd_ble_init(void) { abort(); }
int obd_ble_deinit(void) { abort(); }
int obd_ble_scan(void) { abort(); }
void obd_ble_scan_stop(void) { abort(); }
int obd_ble_connect(const uint8_t addr[7])
{
    (void)addr;
    abort();
}
void obd_ble_disconnect(uint16_t conn)
{
    (void)conn;
    abort();
}
int obd_ble_disc_svc(uint16_t conn)
{
    (void)conn;
    abort();
}
int obd_ble_disc_chrs(uint16_t conn, uint16_t start, uint16_t end)
{
    (void)conn;
    (void)start;
    (void)end;
    abort();
}
int obd_ble_disc_dscs(uint16_t conn, uint16_t value, uint16_t end)
{
    (void)conn;
    (void)value;
    (void)end;
    abort();
}
int obd_ble_enable_notify(uint16_t conn, uint16_t cccd)
{
    (void)conn;
    (void)cccd;
    abort();
}
int obd_ble_write(uint16_t conn, uint16_t handle, const char *data)
{
    (void)conn;
    (void)handle;
    (void)data;
    abort();
}
bool obd_poll_sample(obd_session_t *session)
{
    (void)session;
    abort();
}
bool obd_diag_poll(obd_session_t *session)
{
    (void)session;
    abort();
}
bool obd_diag_init(void) { return true; }

int main(void)
{
    const obd_cfg_t cfg = {.sink = {.fn = on_event}, .task_stack = 4096u, .task_prio = 4u};
    assert(obd_init(&cfg) == IVTS_OK);
    obd_session_emit_link(true, true, IVTS_ECU_LIVE);
    assert(s_delivered == 1u && s_last_event.u.obd_link.connected);

    s_now_at_ms = 1000u;
    s_app_queue_full = true;
    obd_session_emit_link(false, false, IVTS_ECU_DISCONNECTED);
    assert(s_attempts == 2u && s_delivered == 1u);

    obd_session_t session = {0};
    assert(!obd_task_wait_event(&session, OBD_BLE_WAIT_ANY, 1000u, NULL));
    assert(s_waits == 2u && s_now_at_ms == 2000u && s_delivered == 2u);
    assert(!s_last_event.u.obd_link.connected && !s_last_event.u.obd_link.elm_ready);
    assert(s_last_event.ts_ms == 1000u && s_last_event.u.obd_link.ecu == IVTS_ECU_DISCONNECTED);
    obd_session_emit_link(false, false, IVTS_ECU_DISCONNECTED);
    assert(s_attempts == 4u && s_delivered == 2u);
    return 0;
}
