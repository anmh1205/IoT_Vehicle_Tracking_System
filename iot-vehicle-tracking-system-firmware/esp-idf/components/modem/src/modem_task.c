/**
 * @file src/modem_task.c
 * @brief FreeRTOS request handling, UART scheduling and HTTP completion.
 *
 * The modem task drains copied app and OTA requests before stepping link, GNSS and MQTT services.
 * Those services own protocol state. The task is the only consumer and runs their UART work serially.
 * Stopped means the logical link is off and RF-off was acknowledged or a shutdown pulse was issued. The SIM7600 may
 * still be completing shutdown for about 26 s (Hardware Design Table 9).
 * modem_power_restart_is_blocked() defers restart during that window.
 * A synchronous OTA caller retains the URL and output buffers through the completion signal.
 */
#include "modem_internal.h"
#include "at/at.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt/mqtt.h"
#include "services/services.h"
#include "transport/transport.h"
#include "platform/log.h"

#define REQ_QUEUE_LEN 8u /**< Maximum number of queued modem requests. */
#define LOOP_WAIT_MS 50u /**< UART receive wait in milliseconds between active loop iterations. */

/* Startup creates the queue. Producers post copies and the modem task alone removes them. */
static QueueHandle_t s_request_queue; /**< Startup-published request queue consumed by the adapter worker. */

ivts_err_t modem_task_post(const modem_req_t *request, uint32_t timeout_ms)
{
    if (s_request_queue == NULL)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    return xQueueSend(s_request_queue, request, pdMS_TO_TICKS(timeout_ms)) == pdTRUE ? IVTS_OK : IVTS_ERR_FULL;
}

/** @brief OTA caller-owned reply. The modem task publishes the result before signalling completion. */
struct modem_rpc
{
    SemaphoreHandle_t done; /**< Binary semaphore given by the modem task and deleted by the waiting caller. */
    ivts_err_t result; /**< Operation result read by the caller after taking the semaphore. */
};

ivts_err_t modem_task_call(modem_req_t *request)
{
    struct modem_rpc reply = {
        .done = xSemaphoreCreateBinary(),
        .result = IVTS_ERR_FAIL,
    };
    if (reply.done == NULL)
    {
        return IVTS_ERR_FULL;
    }
    request->reply = &reply;
    if (modem_task_post(request, 1000u) != IVTS_OK)
    {
        vSemaphoreDelete(reply.done);
        return IVTS_ERR_FULL;
    }
    /* Completion also releases the borrowed URL and output buffers. */
    (void)xSemaphoreTake(reply.done, portMAX_DELAY);
    vSemaphoreDelete(reply.done);
    return reply.result;
}

/** @brief Tear down the logical link before marking the modem task stopped. */
static void link_down(bool retain_power)
{
    modem_link_step_t step = modem_link_current_step();
    if (step != MODEM_LINK_STEP_OFF)
    {
        bool gnss_stopped = step >= MODEM_LINK_STEP_SIM && modem_gnss_suspend();
        if (retain_power && !gnss_stopped)
        {
            /* Higher sleep current is preferable to a full modem restart; GNSS reconciles on next demand. */
            IVTS_LOGW(MODEM_TAG, "modem sleep gnss=unconfirmed policy=retain");
        }
        bool retained = retain_power && modem_link_disable_rf();
        if (!retained)
        {
            /* Leave time for the shutdown pulse inside the app's 8 s radio stop window. */
            if (!retain_power)
            {
                modem_mqtt_disconnect(2000u);
            }
            modem_link_power_down();
        }
    }
    modem_link_reset(MODEM_LINK_STEP_OFF);
    modem_emit_link(IVTS_LINK_DOWN, 0);
    modem_pm_hold(false);
    modem_set_stopped(true);
}

/** @brief Arm startup only when the link is logically off. */
static void link_up(void)
{
    if (modem_link_current_step() != MODEM_LINK_STEP_OFF)
    {
        return;
    }
    modem_set_stopped(false);
    modem_link_start();
}

/** @brief Apply one copied request and signal HTTP completion after the last borrowed-buffer access. */
static void handle_req(const modem_req_t *r)
{
    switch (r->op)
    {
    case REQ_LINK:
        if (r->on)
        {
            link_up();
            modem_link_start_handled();
        }
        else
        {
            link_down(r->retain_power);
        }
        break;
    case REQ_GNSS:
        modem_gnss_request(r->on);
        break;
    case REQ_GNSS_PERIOD:
        modem_gnss_set_period(r->period_ms);
        break;
    case REQ_PUB_KICK:
        break; /* A publish kick only wakes the modem loop. */
    default:
    {
        ivts_err_t result = modem_http_handle(r);
        if (r->reply != NULL)
        {
            r->reply->result = result;
            /* This signal is the last access to caller-owned request storage. */
            xSemaphoreGive(r->reply->done);
        }
        break;
    }
    }
}

/** @brief Serialize requests and protocol work in the sole modem task loop. */
static void modem_task(void *arg)
{
    (void)arg;
    modem_req_t r;
    for (;;)
    {
        while (xQueueReceive(s_request_queue, &r, 0) == pdTRUE)
        {
            handle_req(&r);
        }
        modem_link_tick();
        if (modem_link_current_step() == MODEM_LINK_STEP_UP)
        {
            uint64_t publish_started_at_ms = modem_now();
            modem_mqtt_publish_pending();
            modem_gnss_limit_for_publish(modem_now() - publish_started_at_ms + LOOP_WAIT_MS);
            if (modem_link_current_step() == MODEM_LINK_STEP_UP)
            {
                modem_gnss_setup_xtra();
            }
        }
        else
        {
            modem_topic_t t;
            const char *p;
            size_t n;
            uint32_t id;
            if (modem_tx_take(&t, &p, &n, &id))
            {
                modem_tx_done(false, -1);
            } /* Fail a queued publish when there is no broker session. */
        }
        if (modem_link_current_step() >= MODEM_LINK_STEP_SIM)
        {
            modem_gnss_step();
        }
        if (modem_link_current_step() == MODEM_LINK_STEP_OFF)
        {
            /* Wait for a new request while the link is logically off. */
            (void)xQueuePeek(s_request_queue, &r, pdMS_TO_TICKS(1000));
        }
        else
        {
            modem_at_dispatch_pump(LOOP_WAIT_MS);
        }
    }
}

/** @brief Publish the request queue before creating its sole consumer. */
static esp_err_t start_task(const modem_cfg_t *c)
{
    s_request_queue = xQueueCreate(REQ_QUEUE_LEN, sizeof(modem_req_t));
    ESP_RETURN_ON_FALSE(s_request_queue != NULL, ESP_ERR_NO_MEM, MODEM_TAG, "queue");
    BaseType_t ok = xTaskCreate(modem_task, "modem", c->task_stack, NULL, c->task_prio, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, MODEM_TAG, "task");
    return ESP_OK;
}

esp_err_t modem_task_start(const modem_cfg_t *cfg)
{
    esp_err_t error = modem_uart_open(cfg);
    if (error == ESP_OK)
    {
        error = modem_power_gpio_init(cfg);
    }
    if (error == ESP_OK)
    {
        error = modem_pm_lock_create();
    }
    if (error != ESP_OK)
    {
        return error;
    }
    modem_at_dispatch_init();
    modem_power_init();
    modem_link_init();
    modem_mqtt_rx_init();
    modem_gnss_init();
    return start_task(cfg);
}
