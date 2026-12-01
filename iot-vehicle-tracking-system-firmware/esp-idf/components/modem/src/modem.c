/**
 * @file src/modem.c
 * @brief Public modem initialization, configuration snapshots and control requests.
 *
 * App startup copies configuration and prepares static topic strings before starting the modem task.
 * The app posts link and GNSS demand. The modem task owns protocol work and publishes link changes.
 * Atomic snapshots track link state, logical stop state and queued link starts independently of events.
 */
#include "modem_internal.h"
#include "at/at.h"
#include "ivts_core/base/civil.h"
#include "platform/platform.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

/* Startup writes configuration and topics before the modem task starts reading them. */
static modem_cfg_t s_modem_cfg; /**< Immutable modem setup copied before task creation. */
static char s_topic_names[MODEM_TOPIC_COUNT]
                         [48]; /**< Precomputed outbound MQTT topic strings, fixed after initialization. */
static char s_command_topic[48]; /**< Precomputed inbound command topic, fixed after initialization. */
/* The modem task owns link progress. Start requests reserve a count before queueing. */
static atomic_bool s_stopped = true; /**< Atomic radio-shutdown status observed by the app task. */
static atomic_uint s_link_starts_pending; /**< Atomic count of queued link-enable requests not yet consumed. */
static atomic_uchar s_link = IVTS_LINK_DOWN; /**< Atomic adapter link snapshot read by app and modem tasks. */

const modem_cfg_t *modem_config(void) { return &s_modem_cfg; }
const char *modem_topic_name(modem_topic_t topic) { return s_topic_names[topic]; }
const char *modem_command_topic(void) { return s_command_topic; }

uint64_t modem_now(void) { return platform_uptime_ms(); }

ivts_err_t modem_clock_sync(void)
{
    uint64_t unix_ms;
    if (s_modem_cfg.time_get == NULL || !s_modem_cfg.time_get(&unix_ms))
    {
        return IVTS_ERR_NOT_FOUND;
    }
    ivts_civil_t time;
    ivts_unix_ms_to_civil(unix_ms, &time);
    char command[40];
    (void)snprintf(command, sizeof command, "AT+CCLK=\"%02u/%02u/%02u,%02u:%02u:%02u+00\"", (unsigned)time.year % 100u,
                   time.month, time.day, time.hour, time.min, time.sec);
    return modem_at_simple(command, 2000u) == AT_RES_OK ? IVTS_OK : IVTS_ERR_IO;
}

void modem_emit(const ivts_event_t *ev) { (void)ivts_sink_emit(&s_modem_cfg.sink, ev); }

void modem_emit_link(uint8_t link, int32_t err)
{
    if (atomic_exchange(&s_link, link) == link)
    {
        return;
    }
    ivts_event_t ev = {.type = IVTS_EV_LINK_STATE, .ts_ms = modem_now()};
    ev.u.link_state.link = link;
    ev.u.link_state.err = err;
    modem_emit(&ev);
}

ivts_err_t modem_init(const modem_cfg_t *cfg)
{
    if (cfg == NULL || cfg->sink.fn == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    size_t cid = strnlen(cfg->client_id, sizeof cfg->client_id);
    if (cid == 0u || cid > MODEM_CLIENT_ID_MAX)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    s_modem_cfg = *cfg;
    static const char *const names[MODEM_TOPIC_COUNT] = {
        [MODEM_TOPIC_RAWDATA] = "rawdata",   [MODEM_TOPIC_RAWDATA_BATCH] = "rawdata/batch",
        [MODEM_TOPIC_STATUS] = "status",     [MODEM_TOPIC_EVENTS] = "events",
        [MODEM_TOPIC_FIRMWARE] = "firmware", [MODEM_TOPIC_CMD_ACK] = "commands/ack",
    };
    for (int i = 0; i < MODEM_TOPIC_COUNT; i++)
    {
        int n = snprintf(s_topic_names[i], sizeof s_topic_names[i], "v1/%s/%s", cfg->device_id, names[i]);
        if (n < 0 || (size_t)n >= sizeof s_topic_names[i])
        {
            return IVTS_ERR_FULL;
        }
    }
    int n = snprintf(s_command_topic, sizeof s_command_topic, "v1/%s/commands", cfg->device_id);
    if (n < 0 || (size_t)n >= sizeof s_command_topic)
    {
        return IVTS_ERR_FULL;
    }
    if (!modem_slots_init())
    {
        return IVTS_ERR_FULL;
    }
    return (modem_task_start(cfg) == ESP_OK) ? IVTS_OK : IVTS_ERR_FULL;
}

ivts_err_t modem_set_link(bool on)
{
    if (!on)
    {
        return modem_request_sleep(false);
    }
    modem_req_t r = {.op = REQ_LINK, .on = on};
    /* Reserve before the send because the modem task may consume the request before it returns. */
    atomic_fetch_add(&s_link_starts_pending, 1u);
    ivts_err_t result = modem_task_post(&r, 0);
    if (result != IVTS_OK)
    {
        modem_link_start_handled();
    }
    return result;
}

ivts_err_t modem_request_sleep(bool retain_power)
{
    modem_req_t request = {.op = REQ_LINK, .retain_power = retain_power};
    return modem_task_post(&request, 0);
}

bool modem_is_stopped(void) { return atomic_load(&s_link_starts_pending) == 0u && atomic_load(&s_stopped); }

ivts_link_t modem_link_state(void) { return (ivts_link_t)atomic_load(&s_link); }
void modem_set_stopped(bool stopped) { atomic_store(&s_stopped, stopped); }
void modem_link_start_handled(void) { atomic_fetch_sub(&s_link_starts_pending, 1u); }
ivts_err_t modem_set_gnss(bool on)
{
    modem_req_t r = {.op = REQ_GNSS, .on = on};
    return modem_task_post(&r, 0);
}

ivts_err_t modem_set_gnss_period(uint32_t driving_period_ms)
{
    modem_req_t request = {.op = REQ_GNSS_PERIOD, .period_ms = driving_period_ms};
    return modem_task_post(&request, 0);
}
