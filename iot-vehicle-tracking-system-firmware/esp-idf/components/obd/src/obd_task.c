/**
 * @file src/obd_task.c
 * @brief OBD task startup, BLE lifecycle and poll scheduling.
 *
 * App controls publish an atomic enable request. NimBLE callbacks send copied events to the worker queue.
 * The OBD task owns the session and services queued events during reply waits and reconnect delays.
 * Session setup and ECU decoding live in their respective modules. The app consumes their reports.
 */
#include "obd_internal.h"
#include "platform/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "ivts_core/base/backoff.h"
#include "platform/platform.h"
#include <stdatomic.h>

#define OBD_BLE_QUEUE_LEN 24u /**< Capacity in copied BLE and control events. */
#define OBD_LINK_RETRY_MS 100u /**< Maximum BLE queue wait while a link report needs retry. */

/* App startup publishes the queue. App and host producers post to the sole worker consumer. */
static QueueHandle_t s_event_queue; /**< Queue handle published during startup and consumed by the owning worker. */
/* The app writes the desired state and the OBD task reads it atomically. */
static atomic_bool s_enabled; /**< Atomic app request to enable the OBD worker's session loop. */
/* The OBD task publishes BLE activity atomically for app sleep checks. */
static atomic_bool s_ble_active; /**< Atomic indication that the BLE host lifecycle is active. */
/* Only the OBD task mutates session state. */
static obd_session_t s_session; /**< Active BLE and ELM session owned exclusively by the OBD worker. */
/* Reconnect timing in milliseconds. Jitter is added after the exponential cap. */
static const ivts_backoff_t k_reconnect_backoff = {.base_ms = 2000, .max_ms = 120000, .jitter_ms = 1000};

bool obd_task_is_enabled(void) { return atomic_load(&s_enabled); }

/**
 * @brief Match a notification to the active connection and discovered RX value handle.
 */
static bool is_current_notification(obd_session_t *session, const obd_ble_event_t *event)
{
    return session->is_connected && event->conn == session->connection &&
           event->notification.handle == session->rx_handle;
}

/**
 * @brief Recognize lifecycle changes and current-link errors that abort a wait.
 */
static bool is_interrupting_event(obd_session_t *session, const obd_ble_event_t *event)
{
    if (event->type == OBD_BLE_EV_CTRL_CHANGED)
    {
        return !atomic_load(&s_ble_active) || !atomic_load(&s_enabled);
    }
    if (event->type == OBD_BLE_EV_DISCONNECTED)
    {
        return session->is_connected && event->conn == session->connection;
    }
    return event->type == OBD_BLE_EV_NOTIFY && is_current_notification(session, event) && event->status != 0;
}

/**
 * @brief Update sync or reply state and discard events that cannot reach the requested match.
 */
static bool track_link_events(obd_session_t *session, const obd_ble_event_t *event)
{
    switch (event->type)
    {
    case OBD_BLE_EV_SYNCED:
        session->is_synced = true;
        break;
    case OBD_BLE_EV_CTRL_CHANGED:
    case OBD_BLE_EV_DISCONNECTED:
        return false;
    case OBD_BLE_EV_NOTIFY:
        if (!is_current_notification(session, event))
        {
            return false;
        }
        (void)elm_rx_feed(&session->reply, event->notification.data, event->notification.len);
        break;
    default:
        break;
    }
    return true;
}

bool obd_task_wait_event(obd_session_t *session, uint8_t want, uint32_t timeout_ms, obd_ble_event_t *out)
{
    uint64_t deadline_at_ms = platform_uptime_ms() + timeout_ms;
    for (;;)
    {
        if (atomic_load(&s_ble_active) && !atomic_load(&s_enabled))
        {
            return false;
        }
        uint64_t now_ms = platform_uptime_ms();
        if (now_ms >= deadline_at_ms)
        {
            return false;
        }
        uint32_t wait_ms = (uint32_t)(deadline_at_ms - now_ms);
        bool retry_link = !obd_session_retry_link() && wait_ms > OBD_LINK_RETRY_MS;
        if (retry_link)
        {
            wait_ms = OBD_LINK_RETRY_MS;
        }
        obd_ble_event_t event;
        if (xQueueReceive(s_event_queue, &event, pdMS_TO_TICKS(wait_ms)) != pdTRUE)
        {
            if (retry_link)
            {
                continue;
            }
            return false;
        }
        if (is_interrupting_event(session, &event))
        {
            if (event.type == OBD_BLE_EV_DISCONNECTED)
            {
                session->is_connected = false;
            }
            if (event.type == OBD_BLE_EV_NOTIFY)
            {
                session->reply.overflow = true;
            }
            return false;
        }
        if (!track_link_events(session, &event))
        {
            continue;
        }
        if (want == OBD_BLE_EV_NOTIFY)
        {
            if (session->reply.complete)
            {
                return true;
            }
            continue;
        }
        if (want == OBD_BLE_WAIT_ANY || event.type == want)
        {
            if (out != NULL)
            {
                *out = event;
            }
            return true;
        }
    }
}

bool obd_task_post(const obd_ble_event_t *e)
{
    return s_event_queue != NULL && xQueueSend(s_event_queue, e, 0) == pdTRUE;
}

ivts_err_t obd_task_set_enabled(bool enabled)
{
    if (s_event_queue == NULL)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    atomic_store(&s_enabled, enabled);
    obd_ble_event_t event = {.type = OBD_BLE_EV_CTRL_CHANGED};
    (void)obd_task_post(&event); /* A full queue already has an event that can wake the worker to read s_enabled. */
    return IVTS_OK;
}

bool obd_is_stopped(void) { return !atomic_load(&s_ble_active); }

/**
 * @brief Shut down the BLE host, then discard stale callback events before waiting for enable.
 */
static void handle_disabled(uint32_t *attempt)
{
    if (atomic_load(&s_ble_active))
    {
        /* Keep active if the hardware state is unknown. */
        if (obd_ble_deinit() != 0)
        {
            vTaskSuspend(NULL);
        }
        s_session.is_synced = false;
        (void)xQueueReset(s_event_queue);
        atomic_store(&s_ble_active, false);
    }
    *attempt = 0;
    if (!atomic_load(&s_enabled))
    {
        (void)obd_task_wait_event(&s_session, OBD_BLE_WAIT_ANY, 1000, NULL);
    }
}

/**
 * @brief Start NimBLE if needed and wait for the host synchronization event.
 */
static bool ensure_ble_up(void)
{
    if (!atomic_load(&s_ble_active))
    {
        atomic_store(&s_ble_active, true);
        if (!atomic_load(&s_enabled) || obd_ble_init() != 0)
        {
            atomic_store(&s_ble_active, false);
            (void)obd_task_wait_event(&s_session, OBD_BLE_WAIT_ANY, 2000, NULL);
            return false;
        }
    }
    if (!s_session.is_synced)
    {
        (void)obd_task_wait_event(&s_session, OBD_BLE_EV_SYNCED, 1000, NULL);
        return false;
    }
    return true;
}

/**
 * @brief Poll live data and diagnostics with the remaining period spent servicing link events.
 */
static void run_session_loop(uint32_t *attempt)
{
    uint64_t next_diag_at_ms = platform_uptime_ms();
    while (s_session.is_connected && atomic_load(&s_enabled))
    {
        uint64_t started_at_ms = platform_uptime_ms();
        if (!obd_poll_sample(&s_session))
        {
            break;
        }
        *attempt = 0;
        if (s_session.is_ecu_ready && platform_uptime_ms() >= next_diag_at_ms)
        {
            if (!obd_diag_poll(&s_session))
            {
                break;
            }
            next_diag_at_ms = platform_uptime_ms() + (uint64_t)obd_config()->diag_period_s * 1000u;
        }
        uint64_t elapsed_ms = platform_uptime_ms() - started_at_ms;
        if (elapsed_ms < obd_config()->poll_ms)
        {
            (void)obd_task_wait_event(&s_session, OBD_BLE_WAIT_NONE, (uint32_t)(obd_config()->poll_ms - elapsed_ms),
                                      NULL);
        }
    }
}

/**
 * @brief Delay consecutive failed sessions while continuing to service BLE and control events.
 */
static void reconnect_backoff(uint32_t *attempt)
{
    if (atomic_load(&s_enabled))
    {
        uint32_t delay_ms = ivts_backoff_ms(&k_reconnect_backoff, (*attempt)++, (uint32_t)platform_uptime_ms());
        (void)obd_task_wait_event(&s_session, OBD_BLE_WAIT_NONE, delay_ms, NULL);
    }
}

/** @brief Own BLE session setup, polling, teardown and reconnect backoff while servicing app enable requests. */
static void obd_task(void *arg)
{
    (void)arg;
    uint32_t attempt = 0;
    for (;;)
    {
        if (!atomic_load(&s_enabled))
        {
            handle_disabled(&attempt);
            continue;
        }
        if (!ensure_ble_up())
        {
            continue;
        }
        if (obd_session_setup(&s_session))
        {
            run_session_loop(&attempt);
        }
        if (s_session.is_connected)
        {
            obd_ble_disconnect(s_session.connection);
            s_session.is_connected = false;
        }
        obd_session_emit_link(false, false, IVTS_ECU_DISCONNECTED);
        reconnect_backoff(&attempt);
    }
}

int obd_task_start(void)
{
    s_event_queue = xQueueCreate(OBD_BLE_QUEUE_LEN, sizeof(obd_ble_event_t));
    bool diag_ready = obd_diag_init();
    if (s_event_queue == NULL || !diag_ready)
    {
        return -1;
    }
    return xTaskCreate(obd_task, "obd", obd_config()->task_stack, NULL, obd_config()->task_prio, NULL) == pdPASS ? 0
                                                                                                                 : -1;
}

/* App startup copies the configuration. The OBD task and host callbacks read it for this boot. */

static obd_cfg_t s_obd_cfg; /**< OBD startup settings copied before worker creation. */

const obd_cfg_t *obd_config(void) { return &s_obd_cfg; }

ivts_err_t obd_task_emit(const ivts_event_t *event) { return ivts_sink_emit(&s_obd_cfg.sink, event); }

ivts_err_t obd_init(const obd_cfg_t *cfg)
{
    if (cfg == NULL || cfg->sink.fn == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    s_obd_cfg = *cfg;
    return (obd_task_start() == 0) ? IVTS_OK : IVTS_ERR_FULL;
}

ivts_err_t obd_start(void) { return obd_task_set_enabled(true); }

ivts_err_t obd_stop(void) { return obd_task_set_enabled(false); }
