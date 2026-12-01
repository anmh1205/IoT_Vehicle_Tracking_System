/**
 * @file src/services/link.c
 * @brief LTE and MQTT link sequencing, retry backoff and power recovery.
 *
 * The modem task owns the step and retry deadlines. Its loop applies due steps and reports link changes.
 * MQTT receive and publish handlers can request reconnect on the same task.
 * The MQTT service owns broker commands and the transport owns PWRKEY and its restart guard.
 */
#include "modem_internal.h"
#include "services/services.h"
#include "platform/log.h"
#include "ivts_core/base/backoff.h"
#include "transport/transport.h"
#include "at/at.h"
#include "mqtt/mqtt.h"
#include <stdio.h>
#include <string.h>

/* Startup clears the link state. Only the modem task reads or mutates it once started. */
static modem_link_t s_link; /**< Modem-task-owned link stage, retry and registration state. */
static uint32_t s_link_generation; /**< Each entry, including re-entry, invalidates a step pumping UART. */
static bool s_boot_probe_done; /**< Initial boot probe has already run for this modem lifecycle. */
static bool s_check_rf_on_sync; /**< Query RF state during synchronization after retaining the modem. */
static bool s_rf_disabled; /**< The modem has confirmed RF-off during retained sleep. */
static bool s_powered; /**< Successful communication or link progress proves power until an explicit shutdown. */
static bool s_sync_rx_pending; /**< Drain sleep/recovery traffic before the first synchronization command. */
static uint64_t s_power_ready_at_ms; /**< Modem uptime deadline for boot or SIM readiness probing. */
static bool s_subscription_lost; /**< Defer SUB loss accounting until outside the dispatcher's AT exchange. */

#define POWER_READY_WAIT_MS 12000u /**< Previous cold-start settling delay, now the readiness polling window. */
#define POWER_PROBE_PERIOD_MS 500u /**< Delay between readiness checks on a cold boot. */
#define POWER_PROBE_ATTEMPTS 3u /**< Silent AT exchanges required before a cold-start PWRKEY pulse. */
#define POWER_PROBE_GAP_MS 100u /**< Bounded RX drain before probes and synchronization. */
#define POWER_RX_RECENT_MS 5000u /**< Any received byte within this interval proves the UART is alive. */

#define FAILS_POWER_CYCLE 8u /**< Accumulated failures that trigger a modem power cycle. */

/* Retry delays grow from 1 to 60 seconds plus up to 2 seconds of jitter. */
static const ivts_backoff_t k_step_backoff = {.base_ms = 1000, .max_ms = 60000, .jitter_ms = 2000};

/** @brief Map a link step to its stable log name. */
static const char *st_name(modem_link_step_t s)
{
    static const char *const n[] = {"OFF",        "POWER",    "SYNC",      "SIM",      "REG", "PDP",
                                    "MQTT_START", "MQTT_ACQ", "MQTT_CONN", "MQTT_SUB", "UP"};
    return (s <= MODEM_LINK_STEP_UP) ? n[s] : "?";
}

/** @brief Enter a stage, retaining connection attempts through subscription until broker readiness. */
static void modem_link_set_step(modem_link_step_t to)
{
    bool establishing = (s_link.step == MODEM_LINK_STEP_MQTT_CONN || s_link.step == MODEM_LINK_STEP_MQTT_SUB) &&
                        (to == MODEM_LINK_STEP_MQTT_CONN || to == MODEM_LINK_STEP_MQTT_SUB);
    s_link_generation++;
    s_link.step = to;
    if (!establishing)
    {
        s_link.attempt = 0;
        s_link.retry_at_ms = 0;
    }
    s_link.entered_at_ms = modem_now();
    if (to == MODEM_LINK_STEP_SYNC)
    {
        s_sync_rx_pending = true;
    }
    if (to >= MODEM_LINK_STEP_SIM)
    {
        s_powered = true;
        modem_power_set_state(MODEM_POWER_ON);
    }
}

void modem_link_reset(modem_link_step_t to)
{
    s_subscription_lost = false;
    modem_link_set_step(to);
    s_link.attempt = 0;
    s_link.retry_at_ms = 0;
    if (to <= MODEM_LINK_STEP_POWER)
    {
        s_link.fails_total = 0;
    }
}

/**
 * @brief Log signal quality for the current step. RSSI 99 means unknown.
 * @param generation Generation of the step requesting the query.
 * @note Context: Modem task after step entry. The AT query can pump URCs for up to 1000 ms.
 */
static void modem_link_log_signal(uint32_t generation)
{
    at_cmd_t q = {.text = "AT+CSQ", .capture = "+CSQ:", .timeout_ms = 1000};
    int32_t rssi = 99, ber = 99;
    if (modem_at(&q) != AT_RES_OK || generation != s_link_generation || !at_field_int(modem_at_response(), 0, &rssi))
    {
        return;
    }
    (void)at_field_int(modem_at_response(), 1, &ber);
    if (rssi == 99)
    {
        IVTS_LOGI(MODEM_TAG, "lte signal rssi=unknown ber=%ld", (long)ber);
    }
    else
    {
        IVTS_LOGI(MODEM_TAG, "lte signal rssi=%lddBm csq=%ld ber=%ld", (long)(-113 + 2 * rssi), (long)rssi, (long)ber);
    }
}

/** @brief Log and enter a step on the modem task without pumping UART. */
static void modem_link_enter(modem_link_step_t to)
{
    uint64_t took_ms = modem_now() - s_link.entered_at_ms;
    IVTS_LOGI(MODEM_TAG, "lte %s -> %s took=%lu.%lus fails=%lu", st_name(s_link.step), st_name(to),
              (unsigned long)(took_ms / 1000u), (unsigned long)(took_ms % 1000u / 100u),
              (unsigned long)s_link.fails_total);
    modem_link_set_step(to);
}

/** @brief Back off the current step or request guarded shutdown when failures reach the threshold. */
static void fail(void)
{
    modem_link_t *l = &s_link;
    l->fails_total++;
    if (l->fails_total >= FAILS_POWER_CYCLE)
    {
        IVTS_LOGW(MODEM_TAG, "lte power_cycle step=%s fails=%lu", st_name(l->step), (unsigned long)l->fails_total);
        modem_link_power_down();
        modem_emit_link(IVTS_LINK_DOWN, (int32_t)IVTS_ERR_TIMEOUT);
        modem_link_reset(MODEM_LINK_STEP_POWER);
        return;
    }
    uint32_t d = ivts_backoff_ms(&k_step_backoff, l->attempt, (uint32_t)modem_now());
    l->attempt++;
    l->retry_at_ms = modem_now() + d;
    IVTS_LOGW(MODEM_TAG, "lte retry step=%s attempt=%lu fails=%lu wait=%lums", st_name(l->step),
              (unsigned long)l->attempt, (unsigned long)l->fails_total, (unsigned long)d);
}

void modem_link_on_connection_lost(void)
{
    if (s_link.step == MODEM_LINK_STEP_MQTT_CONN)
    {
        /* Invalidate an in-flight success without erasing its attempts or backoff deadline. */
        s_link_generation++;
    }
    else if (s_link.step > MODEM_LINK_STEP_MQTT_CONN)
    {
        s_subscription_lost = s_link.step == MODEM_LINK_STEP_MQTT_SUB;
        modem_link_enter(MODEM_LINK_STEP_MQTT_CONN);
    }
    if (s_link.step >= MODEM_LINK_STEP_MQTT_CONN)
    {
        modem_emit_link(IVTS_LINK_NET_UP, 0);
    }
}
/** @brief Apply the step outcome, including any deadline or readiness event. */
static void modem_link_apply_step_result(modem_link_t *link, step_result_t result)
{
    switch (result.action)
    {
    case MODEM_LINK_ADVANCE:
    {
        bool is_pdp_ready = link->step == MODEM_LINK_STEP_PDP;
        modem_link_enter(result.target);
        if (result.delay_ms != 0u)
        {
            link->retry_at_ms = modem_now() + result.delay_ms;
        }
        if (is_pdp_ready)
        {
            modem_emit_link(IVTS_LINK_NET_UP, 0);
        }
        break;
    }
    case MODEM_LINK_FAIL:
    {
        bool reinitialize = link->step == MODEM_LINK_STEP_MQTT_CONN && link->attempt >= 3u;
        fail();
        if (reinitialize && link->step != MODEM_LINK_STEP_POWER)
        {
            /* Count the CONNECT error first. Failure eight owns recovery; otherwise keep its backoff. */
            uint64_t retry_at_ms = link->retry_at_ms;
            modem_link_enter(MODEM_LINK_STEP_MQTT_START);
            link->retry_at_ms = retry_at_ms;
        }
        break;
    }
    case MODEM_LINK_RETRY_LATER:
        link->retry_at_ms = modem_now() + result.delay_ms;
        break;
    case MODEM_LINK_RESTART:
    {
        fail();
        if (link->step == MODEM_LINK_STEP_POWER)
        {
            break;
        } /* The threshold already started guarded recovery. */
        uint64_t retry_at_ms = link->retry_at_ms;
        modem_link_enter(MODEM_LINK_STEP_POWER);
        link->retry_at_ms = retry_at_ms;
        break;
    }
    case MODEM_LINK_BROKER_UP:
        modem_link_enter(MODEM_LINK_STEP_UP);
        break;
    case MODEM_LINK_IDLE:
        break;
    }
}

void modem_link_tick(void)
{
    const modem_link_t step = s_link;
    if (step.step == MODEM_LINK_STEP_OFF || step.step == MODEM_LINK_STEP_UP || modem_now() < step.retry_at_ms)
    {
        return;
    }
    if (s_subscription_lost)
    {
        s_subscription_lost = false;
        fail(); /* A loss between CONNECT and the SUB tick is also a failed establishment. */
        return;
    }
    uint32_t generation = s_link_generation;
    step_result_t result = modem_link_run_step(&step);
    if (generation == s_link_generation && result.action == MODEM_LINK_BROKER_UP)
    {
        /* Keep SUB and its shared attempt budget until the last UART-pumping query has completed. */
        modem_link_log_signal(generation);
    }
    if (generation != s_link_generation)
    {
        if ((step.step == MODEM_LINK_STEP_MQTT_CONN || step.step == MODEM_LINK_STEP_MQTT_SUB) &&
            s_link.step == MODEM_LINK_STEP_MQTT_CONN)
        {
            /* Count once per interrupted attempt, after dispatch returns. Recovery may issue AT commands. */
            s_subscription_lost = false;
            fail();
        }
        return;
    }
    modem_link_apply_step_result(&s_link, result);

    generation = s_link_generation;
    if (result.action == MODEM_LINK_ADVANCE && result.target == MODEM_LINK_STEP_PDP)
    {
        modem_link_log_signal(generation);
    }
    else if (result.action == MODEM_LINK_BROKER_UP)
    {
        modem_emit_link(IVTS_LINK_BROKER_UP, 0);
    }
}

void modem_link_init(void)
{
    s_link = (modem_link_t){0};
    s_link_generation = 0;
    s_boot_probe_done = false;
    modem_power_state_t power = modem_power_state();
    s_check_rf_on_sync = power == MODEM_POWER_ON;
    s_rf_disabled = power == MODEM_POWER_RF_OFF;
    s_powered = power == MODEM_POWER_ON || s_rf_disabled;
    s_sync_rx_pending = false;
    s_power_ready_at_ms = 0;
    s_subscription_lost = false;
}

void modem_link_start(void)
{
    modem_pm_hold(true);
    modem_power_state_t power = modem_power_state();
    bool transition = power == MODEM_POWER_SHUTDOWN || power == MODEM_POWER_SHUTDOWN_PENDING ||
                      power == MODEM_POWER_STARTUP_PENDING || modem_power_restart_is_blocked();
    bool resume = !transition && (s_powered || s_rf_disabled || modem_at_rx_recent(POWER_RX_RECENT_MS));
    modem_link_reset(resume ? MODEM_LINK_STEP_SYNC : MODEM_LINK_STEP_POWER);
    s_link.fails_total = 0; /* A new logical link has the same failure budget as a cold start. */
    if (resume)
    {
        s_powered = true;
        s_check_rf_on_sync = !s_rf_disabled;
        s_power_ready_at_ms = modem_now() + POWER_READY_WAIT_MS;
        IVTS_LOGI(MODEM_TAG, "modem resume=%s step=SYNC", s_rf_disabled ? "rf_off" : "powered");
    }
}

modem_link_step_t modem_link_current_step(void) { return s_link.step; }

uint32_t modem_link_get_generation(void) { return s_link_generation; }

void modem_link_power_down(void)
{
    if (modem_power_down())
    {
        modem_gnss_reset_power();
        s_rf_disabled = false;
        s_powered = false;
        s_check_rf_on_sync = false;
        s_power_ready_at_ms = 0;
        modem_at_discard_rx();
    }
}

bool modem_link_disable_rf(void)
{
    if (modem_at_simple("AT+CFUN=4", 2000u) != AT_RES_OK)
    {
        return false;
    }
    s_rf_disabled = true;
    s_powered = true;
    modem_power_set_state(MODEM_POWER_RF_OFF);
    IVTS_LOGI(MODEM_TAG, "modem sleep=rf_off");
    return true;
}

#define REG_TIMEOUT_MS 180000u /**< Elapsed registration time in milliseconds before returning to power. */

/** @brief Accept the registration status for a home or roaming network. */
static bool reg_ok(const char *resp)
{
    int32_t stat;
    return at_field_int(resp, 1, &stat) && (stat == 1 || stat == 5);
}

/** @brief Construct a successful link-step transition with no additional delay. */
static step_result_t advance_to(modem_link_step_t target)
{
    return (step_result_t){.action = MODEM_LINK_ADVANCE, .target = target};
}

/** @brief Require silence across several probes before pulsing an otherwise unknown module. */
static step_result_t step_power(void)
{
    if (modem_power_restart_is_blocked())
    {
        return (step_result_t){.action = MODEM_LINK_IDLE};
    }
    modem_pm_hold(true);
    uint32_t generation = s_link_generation;
    modem_power_state_t power = modem_power_state();
    bool shutdown = power == MODEM_POWER_SHUTDOWN || power == MODEM_POWER_SHUTDOWN_PENDING;
    if (shutdown)
    {
        /* Queued shutdown bytes predate the guard. Only fresh probe traffic can confirm power now. */
        modem_at_discard_rx();
    }
    bool responsive = s_powered || s_rf_disabled;
    for (unsigned attempt = 0; !responsive && attempt < POWER_PROBE_ATTEMPTS; attempt++)
    {
        /* OFF does not pump UART. Dispatch queued sleep URCs before sending a new command. */
        modem_at_drain(POWER_PROBE_GAP_MS);
        if (generation != s_link_generation)
        {
            return (step_result_t){.action = MODEM_LINK_IDLE};
        }
        responsive = modem_at_rx_recent(POWER_RX_RECENT_MS) || modem_at_simple("AT", 500u) == AT_RES_OK;
        responsive = responsive || modem_at_rx_recent(POWER_RX_RECENT_MS);
        if (generation != s_link_generation)
        {
            return (step_result_t){.action = MODEM_LINK_IDLE};
        }
    }
    if (!s_boot_probe_done)
    {
        IVTS_LOGI(MODEM_TAG, "modem start=%s", responsive ? "hot" : "cold");
        s_check_rf_on_sync = responsive;
        s_boot_probe_done = true;
    }
    if (responsive)
    {
        s_powered = true;
        modem_power_set_state(s_rf_disabled ? MODEM_POWER_RF_OFF : MODEM_POWER_ON);
        s_power_ready_at_ms = modem_now() + POWER_READY_WAIT_MS;
        return advance_to(MODEM_LINK_STEP_SYNC);
    }
    if (shutdown)
    {
        modem_power_set_state(MODEM_POWER_SHUTDOWN); /* The pulse, guard and silent probes have completed. */
    }
    modem_gnss_reset_power();
    s_rf_disabled = false;
    s_check_rf_on_sync = false;
    /* OFF can accumulate late shutdown bytes for longer than the guard. They belong to the old cycle. */
    modem_at_discard_rx();
    modem_power_set_state(MODEM_POWER_STARTUP_PENDING);
    modem_power_pulse(500);
    s_powered = true;
    /* Entering SIM records ON only after AT synchronization confirms this startup. */
    s_power_ready_at_ms = modem_now() + POWER_READY_WAIT_MS;
    return advance_to(MODEM_LINK_STEP_SYNC);
}

/** @brief Restore full functionality after RF-off, including an ESP-only reset during retention. */
static bool modem_link_enable_rf(void)
{
    if (s_check_rf_on_sync)
    {
        at_cmd_t query = {.text = "AT+CFUN?", .capture = "+CFUN:", .timeout_ms = 1000u};
        int32_t mode;
        if (modem_at(&query) != AT_RES_OK || !at_has_prefix(modem_at_response(), "+CFUN:") ||
            !at_field_int(modem_at_response(), 0, &mode) || mode < 0 || mode > 7)
        {
            return false; /* Unknown RF state must be retried; it cannot count as enabled. */
        }
        s_rf_disabled = mode != 1;
        s_check_rf_on_sync = false;
    }
    if (!s_rf_disabled)
    {
        return true;
    }
    if (modem_at_simple("AT+CFUN=1", 10000u) != AT_RES_OK)
    {
        return false;
    }
    s_rf_disabled = false;
    return true;
}

/** @brief Retry readiness probing within the current power-on deadline or fail on expiry. */
static step_result_t modem_link_wait_ready(void)
{
    uint64_t now_ms = modem_now();
    if (now_ms >= s_power_ready_at_ms)
    {
        return (step_result_t){.action = MODEM_LINK_FAIL};
    }
    uint32_t remaining_ms = (uint32_t)(s_power_ready_at_ms - now_ms);
    return (step_result_t){.action = MODEM_LINK_RETRY_LATER,
                           .delay_ms = remaining_ms < POWER_PROBE_PERIOD_MS ? remaining_ms : POWER_PROBE_PERIOD_MS};
}

/** @brief Synchronize AT and let the accumulated-failure threshold handle recovery. */
static step_result_t step_sync(void)
{
    if (s_sync_rx_pending)
    {
        uint32_t generation = s_link_generation;
        modem_at_drain(POWER_PROBE_GAP_MS);
        if (generation != s_link_generation)
        {
            return (step_result_t){.action = MODEM_LINK_IDLE};
        }
        s_sync_rx_pending = false;
    }
    if (modem_at_simple("AT", 1000) == AT_RES_OK && modem_at_simple("ATE0", 1000) == AT_RES_OK)
    {
        if (!modem_link_enable_rf())
        {
            return (step_result_t){.action = MODEM_LINK_FAIL};
        }
        (void)modem_at_simple("AT+CMEE=2", 1000);
        (void)modem_at_simple("AT+CTZU=1", 1000);
        return advance_to(MODEM_LINK_STEP_SIM);
    }
    return modem_link_wait_ready();
}

/** @brief Require the SIM status response to contain the exact READY state. */
static bool parse_cpin_ready(const char *response)
{
    if (!at_has_prefix(response, "+CPIN:"))
    {
        return false;
    }
    const char *state = response + sizeof("+CPIN:") - 1u;
    while (*state == ' ')
    {
        state++;
    }
    return strcmp(state, "READY") == 0;
}

/** @brief Query SIM readiness before advancing to registration or waiting within the power deadline. */
static step_result_t step_sim(void)
{
    at_cmd_t command = {.text = "AT+CPIN?", .capture = "+CPIN:", .timeout_ms = 5000};
    if (modem_at(&command) == AT_RES_OK && parse_cpin_ready(modem_at_response()))
    {
        s_power_ready_at_ms = 0;
        return advance_to(MODEM_LINK_STEP_REG);
    }
    return modem_link_wait_ready();
}

/** @brief Poll registration without counting normal registration waits as failures. */
static step_result_t step_register(const modem_link_t *link)
{
    at_cmd_t command = {.text = "AT+CEREG?", .capture = "+CEREG:", .timeout_ms = 3000};
    if (modem_at(&command) == AT_RES_OK && reg_ok(modem_at_response()))
    {
        return advance_to(MODEM_LINK_STEP_PDP);
    }
    if (modem_now() - link->entered_at_ms > REG_TIMEOUT_MS)
    {
        return (step_result_t){.action = MODEM_LINK_RESTART};
    }
    return (step_result_t){.action = MODEM_LINK_RETRY_LATER, .delay_ms = 2000u};
}

/** @brief Build a bounded PDP-context command for the configured APN. */
static bool format_cgdcont(char *command, size_t capacity, const char *apn)
{
    int len = snprintf(command, capacity, "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
    return len > 0 && (size_t)len < capacity;
}

/** @brief Configure and activate the PDP context before entering MQTT setup. */
static step_result_t step_pdp(void)
{
    char command[96];
    if (format_cgdcont(command, sizeof command, modem_config()->apn) && modem_at_simple(command, 5000) == AT_RES_OK &&
        modem_at_simple("AT+CGACT=1,1", 150000) == AT_RES_OK)
    {
        return advance_to(MODEM_LINK_STEP_MQTT_START);
    }
    return (step_result_t){.action = MODEM_LINK_FAIL};
}

/** @brief Escalate repeated broker connection errors to MQTT service setup. */
static step_result_t step_mqtt(const modem_link_t *link)
{
    if (modem_mqtt_step(link->step, link->attempt == 0u))
    {
        if (link->step == MODEM_LINK_STEP_MQTT_SUB)
        {
            return (step_result_t){.action = MODEM_LINK_BROKER_UP};
        }
        return advance_to((modem_link_step_t)(link->step + 1));
    }
    return (step_result_t){.action = MODEM_LINK_FAIL};
}

step_result_t modem_link_run_step(const modem_link_t *link)
{
    switch (link->step)
    {
    case MODEM_LINK_STEP_POWER:
        return step_power();
    case MODEM_LINK_STEP_SYNC:
        return step_sync();
    case MODEM_LINK_STEP_SIM:
        return step_sim();
    case MODEM_LINK_STEP_REG:
        return step_register(link);
    case MODEM_LINK_STEP_PDP:
        return step_pdp();
    case MODEM_LINK_STEP_MQTT_START:
    case MODEM_LINK_STEP_MQTT_ACQ:
    case MODEM_LINK_STEP_MQTT_CONN:
    case MODEM_LINK_STEP_MQTT_SUB:
        return step_mqtt(link);
    default:
        return (step_result_t){.action = MODEM_LINK_IDLE};
    }
}
