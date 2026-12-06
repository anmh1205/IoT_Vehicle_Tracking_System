/**
 * @file modem_link_fixture.c
 * @brief Exercise modem recovery and GNSS scheduling through deterministic UART and task substitutes.
 *
 * The host thread owns mock requests, replies, radio state and time, and steps the captured modem task.
 * Replies may inject disconnects during AT exchanges; stale generations must not advance link setup.
 * Mock waits and callbacks do not emulate target scheduling or electrical timing.
 */
#include "modem_link_test.h"
#include "at/at.h"
#include "freertos/task.h"
#include "ivts_core/base/backoff.h"
#include "modem_internal.h"
#include "mqtt/mqtt.h"
#include "platform/platform.h"
#include "services/services.h"
#include "transport/transport.h"
#include "esp_system.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>

static modem_req_t s_queue[8];
static unsigned s_queue_count;
static void (*s_task)(void *); /**< Captured worker entry point; invoked on the host thread. */
static jmp_buf s_wait; /**< Saved jump target used to stop the simulated worker at a wait boundary. */
static uint64_t s_now_ms; /**< Scenario-owned monotonic time in milliseconds. */
static bool s_pm_held;
static unsigned s_pwrkey_pulses;
static unsigned s_shutdown_pulses;
static unsigned s_power_probes;
static unsigned s_sync_probes;
static unsigned s_reg_queries;
static bool s_power_probe_fails;
static bool s_sync_fails;
static const char *s_at_case; /**< Selected AT exchange scenario used by mock response generation. */
static const char *s_drop_on_command; /**< AT command whose exchange injects a broker disconnect. */
static unsigned s_signal_queries, s_broker_up_events;
static modem_link_step_t s_step_at_signal; /**< Link stage observed during the post-connect signal query. */
static char s_start_log[48], s_ttff_log[64], s_modem_start_log[32];
static unsigned s_ttff_logs, s_mqtt_starts, s_cleanup_steps;
static bool s_mqtt_advanced_without_failure; /**< Detect an invalid setup advance after a failure was injected. */
#ifndef IVTS_TEST_REAL_DISPATCH
static const char *s_response; /**< Borrowed mock AT response returned by the transport substitute. */
#endif
static const char *s_fix_response =
    "+CGNSSINFO: ,,,,,,,,,,,,,,,"; /**< Borrowed GNSS reply returned by the selected query scenario. */
static const char *s_last_gnss_start;
static bool s_gnss_on, s_optional_gnss_fails;
static unsigned s_gnss_stops, s_gnss_power_queries, s_gnss_stop_failures;
static at_result_t s_gnss_stop_result = AT_RES_OK, s_gnss_query_result = AT_RES_OK;
static bool s_gnss_stop_stuck, s_gnss_stop_error_off, s_gnss_query_malformed, s_rf_disable_fails;
static unsigned s_gnss_stop_logs, s_retention_logs, s_link_failures;
static char s_gnss_stop_log[128];
static bool s_xtra_valid, s_rf_off;
static bool s_rtc_trusted;
static unsigned s_clock_sets;
static unsigned s_gnss_starts, s_fix_queries, s_fixes, s_constellation_queries, s_constellation_sets;
static unsigned s_constellation_tests, s_constellation_logs, s_constellation_rejections;
static unsigned s_no_fixes;
static uint64_t s_last_gnss_event_at_ms;
static const char *s_constellation_supported = "+CGNSSMODE: (1,3,5,7,15),(0,1)";
static const char *s_constellation_current = "+CGNSSMODE: 1,1";
static char s_constellation_command[32], s_constellation_log[192];
static unsigned s_xtra_enables, s_xtra_auto_enables, s_fast_changes, s_slow_changes;
static uint32_t s_fix_round_trip_ms;
static esp_reset_reason_t s_reset_reason = ESP_RST_POWERON;
static jmp_buf s_power_reset; /**< Simulated ESP reset at a PWRKEY boundary, preserving the RTC word. */
static enum {
    PULSE_UNINTERRUPTED,
    SHUTDOWN_BEFORE_PULSE,
    SHUTDOWN_DURING_PULSE,
    STARTUP_AFTER_PULSE
} s_interrupt_pulse;

esp_reset_reason_t esp_reset_reason(void) { return s_reset_reason; }

void fixture_log_warning(const char *tag, const char *format, ...)
{
    (void)tag;
    char line[256];
    va_list args;
    va_start(args, format);
    (void)vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (at_has_prefix(line, "gnss stop "))
    {
        assert(strlen(line) < sizeof s_gnss_stop_log);
        strcpy(s_gnss_stop_log, line);
        s_gnss_stop_logs++;
    }
    else if (at_has_prefix(line, "modem sleep gnss=unconfirmed"))
    {
        s_retention_logs++;
    }
    else if (at_has_prefix(line, "lte retry ") || at_has_prefix(line, "lte power_cycle "))
    {
        s_link_failures++;
    }
}

/** @brief Model accepted-but-delayed stops, transient errors and a permanently running engine. */
static at_result_t fixture_gnss_stop(void)
{
    s_gnss_stops++;
    if (s_gnss_stops <= s_gnss_stop_failures)
    {
        if (s_gnss_stop_error_off)
        {
            s_gnss_on = false;
        }
        return s_gnss_stop_result;
    }
    if (!s_gnss_stop_stuck)
    {
        s_gnss_on = false;
    }
    return AT_RES_OK;
}

void fixture_log_info(const char *tag, const char *format, ...)
{
    (void)tag;
    char line[192];
    va_list args;
    va_start(args, format);
    (void)vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (at_has_prefix(line, "gnss start mode="))
    {
        assert(strlen(line) < sizeof s_start_log);
        strcpy(s_start_log, line);
    }
    else if (at_has_prefix(line, "gnss ttff="))
    {
        assert(strlen(line) < sizeof s_ttff_log);
        strcpy(s_ttff_log, line);
        s_ttff_logs++;
    }
    else if (at_has_prefix(line, "modem start="))
    {
        assert(s_modem_start_log[0] == '\0' && strlen(line) < sizeof s_modem_start_log);
        strcpy(s_modem_start_log, line);
    }
    else if (at_has_prefix(line, "lte MQTT_START -> MQTT_ACQ"))
    {
        s_mqtt_advanced_without_failure = strstr(line, "fails=0") != NULL;
    }
    else if (at_has_prefix(line, "gnss constellations "))
    {
        strcpy(s_constellation_log, line);
        s_constellation_logs++;
    }
}

QueueHandle_t xQueueCreate(unsigned length, unsigned item_size)
{
    assert(length == sizeof s_queue / sizeof s_queue[0]);
    assert(item_size == sizeof s_queue[0]);
    return s_queue;
}

int xQueueSend(QueueHandle_t queue, const void *item, unsigned ticks)
{
    assert(queue == s_queue && ticks == 0u);
    if (s_queue_count == sizeof s_queue / sizeof s_queue[0])
    {
        return 0;
    }
    s_queue[s_queue_count++] = *(const modem_req_t *)item;
    return pdTRUE;
}

int xQueueReceive(QueueHandle_t queue, void *item, unsigned ticks)
{
    assert(queue == s_queue && ticks == 0u);
    if (s_queue_count == 0u)
    {
        return 0;
    }
    *(modem_req_t *)item = s_queue[0];
    s_queue_count--;
    memmove(&s_queue[0], &s_queue[1], s_queue_count * sizeof s_queue[0]);
    return pdTRUE;
}

int xQueuePeek(QueueHandle_t queue, void *item, unsigned ticks)
{
    assert(queue == s_queue && item != NULL && ticks > 0u);
    longjmp(s_wait, 1);
}

int xTaskCreate(void (*task)(void *), const char *name, unsigned stack, void *arg, unsigned prio, void *handle)
{
    (void)name;
    (void)stack;
    (void)arg;
    (void)prio;
    (void)handle;
    s_task = task;
    return 1;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    assert(false);
    return NULL;
}

void vSemaphoreDelete(SemaphoreHandle_t semaphore) { (void)semaphore; }

/* Run the real modem task until it reaches its next scheduler wait. */
/** @brief Step the captured modem task until its next mock wait boundary. */
static void run_task_iteration(void)
{
    if (setjmp(s_wait) == 0)
    {
        s_task(NULL);
    }
}

uint64_t platform_uptime_ms(void) { return s_now_ms; }

void platform_delay_ms(uint32_t ms)
{
    if (ms == 3000u)
    {
        assert(!modem_is_stopped() && s_pm_held);
        s_shutdown_pulses++;
        assert(modem_power_state() == MODEM_POWER_SHUTDOWN_PENDING);
        if (s_interrupt_pulse == SHUTDOWN_DURING_PULSE)
        {
            s_now_ms += ms / 2u;
            longjmp(s_power_reset, 1);
        }
    }
    else if (ms == 500u)
    {
        assert(modem_power_state() == MODEM_POWER_STARTUP_PENDING);
    }
    s_now_ms += ms;
}

esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(config->mode == GPIO_MODE_OUTPUT);
    assert(config->pin_bit_mask == ((UINT64_C(1) << 34) | (UINT64_C(1) << 35)));
    return ESP_OK;
}

esp_err_t gpio_set_level(int pin, int level)
{
    if (pin == 35)
    {
        assert(level == 0); /* Inverted RESET stays inactive; existing recovery uses PWRKEY power cycling. */
        return ESP_OK;
    }
    assert(pin == 34 && (level == 0 || level == 1));
    if (level == 0)
    {
        if (s_interrupt_pulse == SHUTDOWN_BEFORE_PULSE)
        {
            assert(modem_power_state() == MODEM_POWER_SHUTDOWN_PENDING);
            longjmp(s_power_reset, 1);
        }
        s_pwrkey_pulses++;
    } /* The fixture uses active-low PWRKEY. */
    else if (s_interrupt_pulse == STARTUP_AFTER_PULSE && modem_power_state() == MODEM_POWER_STARTUP_PENDING)
    {
        longjmp(s_power_reset, 1);
    }
    return ESP_OK;
}

esp_err_t esp_pm_lock_create(int type, int arg, const char *name, esp_pm_lock_handle_t *lock)
{
    (void)arg;
    (void)name;
    assert(type == ESP_PM_NO_LIGHT_SLEEP);
    *lock = &s_pm_held;
    return ESP_OK;
}

esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t lock)
{
    assert(!*lock);
    *lock = true;
    return ESP_OK;
}

esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t lock)
{
    assert(*lock);
    *lock = false;
    return ESP_OK;
}

bool modem_slots_init(void) { return true; }
esp_err_t modem_uart_open(const modem_cfg_t *cfg)
{
    (void)cfg;
    return ESP_OK;
}
#ifndef IVTS_TEST_REAL_DISPATCH
void modem_at_dispatch_init(void) {}
void modem_at_dispatch_pump(uint32_t wait_ms)
{
    assert(wait_ms > 0u);
    longjmp(s_wait, 1);
}
void modem_expect_raw(size_t len)
{
    (void)len;
    assert(false);
}
void modem_at_drain(uint32_t duration_ms) { (void)duration_ms; }
void modem_at_discard_rx(void) {}
bool modem_at_rx_recent(uint32_t max_age_ms)
{
    (void)max_age_ms;
    return false;
}
#endif
void modem_cmd_store(const char *payload, size_t len)
{
    (void)payload;
    (void)len;
    assert(false);
}
void modem_mqtt_publish_pending(void) {}
void modem_tx_done(bool ok, int16_t error)
{
    (void)ok;
    (void)error;
    assert(false);
}

bool modem_tx_take(modem_topic_t *topic, const char **payload, size_t *len, uint32_t *tx_id)
{
    (void)topic;
    (void)payload;
    (void)len;
    (void)tx_id;
    return false;
}

ivts_err_t modem_http_handle(const modem_req_t *request)
{
    (void)request;
    assert(false);
    return IVTS_ERR_FAIL;
}

/** @brief Capture modem events and count the scenario's link and fix observations. */
static ivts_err_t sink(void *ctx, const ivts_event_t *event)
{
    (void)ctx;
    if (event->type == IVTS_EV_LINK_STATE && event->u.link_state.link == IVTS_LINK_BROKER_UP)
    {
        s_broker_up_events++;
    }
    if (event->type == IVTS_EV_GNSS_FIX)
    {
        if (event->u.gnss.fix_valid)
        {
            s_fixes++;
        }
        else
        {
            s_no_fixes++;
        }
        s_last_gnss_event_at_ms = event->ts_ms;
    }
    return IVTS_OK;
}

/** @brief Return the scenario's trusted UTC reading for modem clock synchronization. */
static bool fixture_time_get(uint64_t *unix_ms)
{
    if (!s_rtc_trusted)
    {
        return false;
    }
    *unix_ms = UINT64_C(1672531200000);
    return true;
}

/** @brief Initialize modem and AT state with the scenario's mock transport settings. */
static void init_modem(void)
{
    const modem_cfg_t cfg = {.sink = {.fn = sink},
                             .pin_pwrkey = 34,
                             .pin_reset = 35,
                             .reset_inverted = true,
                             .client_id = "fixture",
                             .command_subscribe_enabled = true,
                             .gnss_period_s = 2u,
                             .time_get = fixture_time_get};
    assert(modem_init(&cfg) == IVTS_OK);
    assert(modem_is_stopped());
}

/** @brief Request a link and run the captured modem task through its initial wait. */
static void start_modem(void)
{
    assert(modem_set_link(true) == IVTS_OK);
    assert(!modem_is_stopped());
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC);
}

/** @brief Check that an expected broker connection remains visible when event delivery fails. */
static void link_up_queue_full(void)
{
    assert(modem_set_link(true) == IVTS_ERR_INVALID_STATE);
    assert(modem_is_stopped());
    init_modem();
    for (size_t i = 0; i < sizeof s_queue / sizeof s_queue[0]; i++)
    {
        assert(modem_set_gnss(true) == IVTS_OK);
    }
    assert(modem_set_link(true) == IVTS_ERR_FULL);
    assert(modem_is_stopped());
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_OFF);

    assert(modem_set_link(true) == IVTS_OK);
    for (size_t i = 1; i < sizeof s_queue / sizeof s_queue[0]; i++)
    {
        assert(modem_set_gnss(true) == IVTS_OK);
    }
    assert(modem_set_link(true) == IVTS_ERR_FULL);
    assert(!modem_is_stopped());
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC && !modem_is_stopped());
}

/** @brief Check that the restart guard postpones the next modem power-key pulse. */
static void restart_defers_power_pulse(void)
{
    init_modem();
    start_modem();
    assert(s_pwrkey_pulses == 0u);
    assert(modem_set_link(false) == IVTS_OK);
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_OFF);
    assert(s_pwrkey_pulses == 1u && s_shutdown_pulses == 1u);
    assert(modem_is_stopped() && !s_pm_held && modem_power_restart_is_blocked());

    /* Model an unresponsive modem so the first allowed startup attempt pulses PWRKEY. */
    s_power_probe_fails = true;
    assert(modem_set_link(true) == IVTS_OK);
    assert(!modem_is_stopped());
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_POWER);
    assert(s_pwrkey_pulses == 1u && s_power_probes == 1u);
    s_now_ms += 29999u;
    run_task_iteration();
    assert(s_pwrkey_pulses == 1u && s_power_probes == 1u);
    s_now_ms++;
    run_task_iteration();
    assert(s_pwrkey_pulses == 2u && s_power_probes == 4u); /* Guarded silence confirms shutdown before startup. */
    assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC && s_pm_held);
}

/** @brief Check registration recovery backoff across repeated modem restarts. */
static void registration_restart_backoff(void)
{
    init_modem();
    start_modem();
    const ivts_backoff_t backoff = {.base_ms = 1000u, .max_ms = 60000u, .jitter_ms = 2000u};
    for (unsigned restart = 0; restart < 2u; restart++)
    {
        run_task_iteration();
        assert(modem_link_current_step() == MODEM_LINK_STEP_SIM);
        run_task_iteration();
        assert(modem_link_current_step() == MODEM_LINK_STEP_REG);
        uint64_t timeout_ms = s_now_ms + 180001u;
        run_task_iteration();
        assert(s_reg_queries == 2u * restart + 1u && modem_link_current_step() == MODEM_LINK_STEP_REG);
        s_now_ms = timeout_ms;
        run_task_iteration();
        assert(modem_link_current_step() == MODEM_LINK_STEP_POWER);
        uint32_t delay_ms = ivts_backoff_ms(&backoff, 0u, (uint32_t)timeout_ms);
        s_now_ms += delay_ms - 1u;
        run_task_iteration();
        assert(s_power_probes == 1u);
        s_now_ms++;
        run_task_iteration();
        assert(s_power_probes == 1u && s_shutdown_pulses == 0u);
        assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC);
    }
}

/** @brief Check that repeated AT synchronization failures trigger a guarded power cycle. */
static void sync_failure_power_cycle(void)
{
    init_modem();
    start_modem();
    s_sync_fails = true;
    for (unsigned attempt = 1u; attempt <= 8u; attempt++)
    {
        s_now_ms += 63000u;
        run_task_iteration();
        assert(s_sync_probes == attempt);
        assert(s_shutdown_pulses == (attempt == 8u ? 1u : 0u));
    }
    assert(modem_link_current_step() == MODEM_LINK_STEP_POWER && modem_power_restart_is_blocked());
    assert(!modem_is_stopped() && s_pm_held);
}

/** @brief Inject a disconnect during a link operation and reject stale stage completion. */
static void check_connection_lost(modem_link_step_t step, const char *command, unsigned signal_queries)
{
    init_modem();
    modem_link_reset(step);
    s_drop_on_command = command;

    modem_link_tick();
    assert(s_drop_on_command == NULL);
    assert(s_signal_queries == signal_queries);
    if (signal_queries != 0u)
    {
        assert(s_step_at_signal == MODEM_LINK_STEP_MQTT_SUB);
    }
    assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_CONN);
    assert(modem_link_state() == IVTS_LINK_NET_UP && s_broker_up_events == 0u);

    /* A fresh connect and subscription can announce readiness. */
    modem_link_tick();
    assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_CONN); /* Interrupted attempts back off. */
    s_now_ms += 63000u;
    modem_link_tick();
    assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_SUB);
    modem_link_tick();
    assert(modem_link_current_step() == MODEM_LINK_STEP_UP);
    assert(s_signal_queries == signal_queries + 1u && s_step_at_signal == MODEM_LINK_STEP_MQTT_SUB);
    assert(modem_link_state() == IVTS_LINK_BROKER_UP && s_broker_up_events == 1u);
}

/** @brief Check a disconnect received during the post-connect signal query. */
static void connlost_during_signal(void) { check_connection_lost(MODEM_LINK_STEP_MQTT_SUB, "AT+CSQ", 1); }
/** @brief Check a disconnect received while command subscription is in progress. */
static void connlost_during_subscribe(void) { check_connection_lost(MODEM_LINK_STEP_MQTT_SUB, "AT+CMQTTSUB=", 0); }
/** @brief Check a disconnect received during broker connection setup. */
static void connlost_during_connect(void) { check_connection_lost(MODEM_LINK_STEP_MQTT_CONN, "AT+CMQTTCONNECT=", 0); }

/** @brief Feed command-specific mock replies back into the real AT engine. */
static void at_write(void *ctx, const void *data, size_t len)
{
    (void)ctx;
    assert(data != NULL && len > 0u);
}

/** @brief Deliver a mock UART line to the real AT parser and engine. */
static void feed_line(at_engine_t *engine, at_parser_t *parser, const char *text)
{
    for (const char *byte = text; *byte != '\0'; byte++)
    {
        at_unit_t unit = at_parser_feed(parser, (uint8_t)*byte);
        if (unit == AT_UNIT_LINE)
        {
            assert(at_engine_on_line(engine, parser->buf));
        }
    }
}

#ifndef IVTS_TEST_REAL_DISPATCH
at_result_t modem_at_simple(const char *text, uint32_t timeout_ms)
{
    if (strcmp(text, "AT") == 0 && timeout_ms == 500u)
    {
        s_power_probes++;
        if (s_power_probe_fails)
        {
            return AT_RES_TIMEOUT;
        }
    }
    if (strcmp(text, "AT") == 0 && timeout_ms == 1000u)
    {
        s_sync_probes++;
        if (s_sync_fails)
        {
            return AT_RES_TIMEOUT;
        }
    }
    if (strcmp(text, "AT+CFUN=4") == 0)
    {
        if (s_rf_disable_fails)
        {
            s_now_ms += timeout_ms;
            return AT_RES_TIMEOUT;
        }
        s_rf_off = true;
    }
    if (strcmp(text, "AT+CFUN=1") == 0)
    {
        assert(s_rf_off);
        s_rf_off = false;
    }
    if (at_has_prefix(text, "AT+CMQTTDISC=") || at_has_prefix(text, "AT+CMQTTREL=") ||
        strcmp(text, "AT+CMQTTSTOP") == 0)
    {
        s_cleanup_steps++;
    }
    if (strcmp(text, "AT+CGPS=0") == 0)
    {
        at_result_t result = fixture_gnss_stop();
        if (result == AT_RES_TIMEOUT)
        {
            s_now_ms += timeout_ms;
        }
        return result;
    }
    if (strcmp(text, "AT+CGPS=1,1") == 0 || strcmp(text, "AT+CGPSHOT") == 0 || strcmp(text, "AT+CGPSCOLD") == 0)
    {
        assert(!s_gnss_on);
        s_gnss_on = true;
        s_gnss_starts++;
        s_last_gnss_start = text;
    }
    if (at_has_prefix(text, "AT+CGNSSMODE="))
    {
        assert(!s_gnss_on);
        s_constellation_sets++;
        assert(strlen(text) < sizeof s_constellation_command);
        strcpy(s_constellation_command, text);
        if (s_optional_gnss_fails || s_constellation_sets <= s_constellation_rejections)
        {
            return AT_RES_ERROR;
        }
    }
    if (at_has_prefix(text, "AT+CCLK="))
    {
        assert(s_rtc_trusted && strcmp(text, "AT+CCLK=\"23/01/01,00:00:00+00\"") == 0);
        s_clock_sets++;
    }
    if (strcmp(text, "AT+CGPSXE=1") == 0)
    {
        if (s_rtc_trusted)
        {
            assert(s_clock_sets == 1u);
        }
        s_xtra_enables++;
    }
    if (strcmp(text, "AT+CGPSXDAUTO=1") == 0)
    {
        s_xtra_auto_enables++;
        if (s_optional_gnss_fails)
        {
            return AT_RES_ERROR;
        }
    }
    if (strcmp(text, "AT+CGPSNMEARATE=1") == 0)
    {
        s_fast_changes++;
    }
    if (strcmp(text, "AT+CGPSNMEARATE=0") == 0)
    {
        s_slow_changes++;
    }
    return AT_RES_OK;
}

at_result_t modem_at(const at_cmd_t *command)
{
    s_response = "";
    if (strcmp(command->text, "AT+CFUN?") == 0)
    {
        s_response = s_rf_off ? "+CFUN: 4" : "+CFUN: 1";
        return AT_RES_OK;
    }
    if (strcmp(command->text, "AT+CGPS?") == 0)
    {
        s_gnss_power_queries++;
        s_response = s_gnss_query_malformed ? "+CGPS: invalid" : s_gnss_on ? "+CGPS: 1" : "+CGPS: 0";
        if (s_gnss_query_result == AT_RES_TIMEOUT)
        {
            s_now_ms += command->timeout_ms;
        }
        return s_gnss_query_result;
    }
    if (strcmp(command->text, "AT+CGNSSMODE=?") == 0)
    {
        assert(!s_gnss_on);
        s_constellation_tests++;
        s_response = s_constellation_supported;
        return AT_RES_OK;
    }
    if (strcmp(command->text, "AT+CGNSSMODE?") == 0)
    {
        assert(!s_gnss_on);
        s_constellation_queries++;
        s_response = s_constellation_current;
        return AT_RES_OK;
    }
    if (strcmp(command->text, "AT+CGPSXTRADATA?") == 0)
    {
        s_response = s_xtra_valid ? "+CGPSXTRADATA: 168,\"2019/09/25,05:00:00\"" : "+CGPSXTRADATA: 0";
        return AT_RES_OK;
    }
    if (strcmp(command->text, "AT+CGNSSINFO") == 0)
    {
        s_fix_queries++;
        s_now_ms += s_fix_round_trip_ms;
        s_response = s_fix_response;
        return AT_RES_OK;
    }
    if (strcmp(command->text, "AT+CMQTTDISC=0,60") == 0 || strcmp(command->text, "AT+CMQTTSTOP") == 0)
    {
        assert(command->require_ok && command->final_prefix != NULL);
        s_cleanup_steps++;
        return AT_RES_OK;
    }
    if (strcmp(command->text, "AT+CPIN?") == 0)
    {
        s_response = "+CPIN: READY";
        return AT_RES_OK;
    }
    if (strcmp(command->text, "AT+CEREG?") == 0)
    {
        s_reg_queries++;
        return AT_RES_TIMEOUT;
    }
    bool is_signal_query = strcmp(command->text, "AT+CSQ") == 0;
    if (is_signal_query || at_has_prefix(command->text, "AT+CMQTTCONNECT=") ||
        at_has_prefix(command->text, "AT+CMQTTSUB="))
    {
        if (is_signal_query)
        {
            s_response = "+CSQ: 18,0";
            s_signal_queries++;
            s_step_at_signal = modem_link_current_step();
        }
        if (s_drop_on_command != NULL && at_has_prefix(command->text, s_drop_on_command))
        {
            /* The synchronous AT wait dispatches this unsolicited line before returning success. */
            s_drop_on_command = NULL;
            modem_mqtt_rx_on_urc("+CMQTTCONNLOST: 0,1");
        }
        return AT_RES_OK;
    }

    /* Use the production MQTT START descriptor and separate parser reads for the reply. */
    assert(strcmp(command->text, "AT+CMQTTSTART") == 0 && s_at_case != NULL);
    s_mqtt_starts++;
    at_engine_t engine;
    at_parser_t parser;
    at_engine_init(&engine, (at_tx_t){.write = at_write});
    at_parser_init(&parser);
    assert(at_engine_start(&engine, command, 0) == IVTS_OK);
    if (strcmp(s_at_case, "mqtt_stale_recovers") == 0 && s_mqtt_starts == 1u)
    {
        feed_line(&engine, &parser, "ERROR\r\n");
        assert(at_engine_poll(&engine, 1u) == AT_RES_PENDING);
        feed_line(&engine, &parser, "+CMQTTSTART: 23\r\n");
        assert(at_engine_poll(&engine, 2u) == AT_RES_ERROR);
        assert(strcmp(engine.resp, "+CMQTTSTART: 23") == 0);
        s_response = "+CMQTTSTART: 23";
        return AT_RES_ERROR;
    }
    if (strcmp(s_at_case, "mqtt_final_error_before_error") == 0 ||
        (at_has_prefix(s_at_case, "mqtt_stale_") && s_mqtt_starts == 1u))
    {
        feed_line(&engine, &parser, "+CMQTTSTART: 23\r\n");
        assert(at_engine_poll(&engine, 1u) == AT_RES_PENDING);
        feed_line(&engine, &parser, "ERROR\r\n");
        assert(at_engine_poll(&engine, 2u) == AT_RES_ERROR);
        assert(strcmp(engine.resp, "+CMQTTSTART: 23") == 0);
        s_response = "+CMQTTSTART: 23";
        return AT_RES_ERROR;
    }
    if (strcmp(s_at_case, "mqtt_stale_retry_fails") == 0)
    {
        feed_line(&engine, &parser, "ERROR\r\n");
        assert(at_engine_poll(&engine, 1u) == AT_RES_PENDING);
        assert(at_engine_poll(&engine, command->error_final_wait_ms) == AT_RES_PENDING);
        return at_engine_poll(&engine, 1u + command->error_final_wait_ms);
    }
    if (strcmp(s_at_case, "mqtt_missing_ok_times_out") == 0)
    {
        feed_line(&engine, &parser, "+CMQTTSTART: 0\r\n");
        assert(at_engine_poll(&engine, command->timeout_ms - 1u) == AT_RES_PENDING);
        return at_engine_poll(&engine, command->timeout_ms);
    }

    bool ok_first = strcmp(s_at_case, "mqtt_ok_before_final") == 0;
    feed_line(&engine, &parser, ok_first ? "OK\r\n" : "+CMQTTSTART: 0\r\n");
    assert(at_engine_poll(&engine, 1u) == AT_RES_PENDING);
    feed_line(&engine, &parser, ok_first ? "+CMQTTSTART: 0\r\n" : "OK\r\n");
    assert(at_engine_poll(&engine, 2u) == AT_RES_OK);
    assert(strcmp(engine.resp, "+CMQTTSTART: 0") == 0);

    at_cmd_t next = {.text = "AT+CMQTTACCQ=0,\"fixture\",0,4", .timeout_ms = 100u};
    assert(at_engine_start(&engine, &next, 3u) == IVTS_OK);
    assert(at_engine_poll(&engine, 4u) == AT_RES_PENDING);
    feed_line(&engine, &parser, "OK\r\n");
    assert(at_engine_poll(&engine, 5u) == AT_RES_OK);
    return AT_RES_OK;
}

const char *modem_at_response(void) { return s_response; }
#endif

/** @brief Check that HTTP raw reception requires the exact terminal result rather than a numeric prefix. */
static void httpread_final_only(void)
{
    at_engine_t engine;
    at_parser_t parser;
    at_engine_init(&engine, (at_tx_t){.write = at_write});
    at_parser_init(&parser);
    at_cmd_t read = {
        .text = "AT+HTTPREAD=0,8", .final_prefix = "+HTTPREAD: 0", .final_exact = true, .timeout_ms = 100u};
    assert(at_engine_start(&engine, &read, 0) == IVTS_OK);
    feed_line(&engine, &parser, "+HTTPREAD: 0\r\n");
    assert(at_engine_poll(&engine, 1u) == AT_RES_OK);
}

/** @brief Check immediate boot-readiness probing without a fixed initial delay. */
static void cold_readiness_poll(void)
{
    init_modem();
    s_power_probe_fails = true;
    s_sync_fails = true;
    start_modem();
    assert(strcmp(s_modem_start_log, "modem start=cold") == 0 && s_pwrkey_pulses == 1u);
    run_task_iteration();
    assert(s_sync_probes == 1u && modem_link_current_step() == MODEM_LINK_STEP_SYNC);
    s_now_ms += 499u;
    run_task_iteration();
    assert(s_sync_probes == 1u);
    s_now_ms++;
    s_sync_fails = false;
    run_task_iteration();
    assert(s_sync_probes == 2u && modem_link_current_step() == MODEM_LINK_STEP_SIM && s_now_ms < 12000u);
}

/** @brief Check bounded cleanup and retry for an already-started MQTT service. */
static void mqtt_stale_recovery(void)
{
    init_modem();
    modem_link_reset(MODEM_LINK_STEP_MQTT_START);
    modem_link_tick();
    assert(s_mqtt_starts == 2u && s_cleanup_steps == 3u);
    if (strcmp(s_at_case, "mqtt_stale_recovers") == 0)
    {
        assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_ACQ && s_mqtt_advanced_without_failure);
    }
    else
    {
        assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_START);
        modem_link_tick();
        assert(s_mqtt_starts == 2u); /* A genuine retry failure applies normal backoff. */
    }
}

/** @brief An adopted engine must survive transient stop failures and retain power if stop stays unconfirmed. */
static void adopted_stop_retention(void)
{
    init_modem();
    s_now_ms = 1000u;
    s_gnss_on = true;
    start_modem();
    assert(modem_set_gnss(true) == IVTS_OK);
    run_task_iteration();
    assert(s_gnss_starts == 0u && strcmp(s_start_log, "gnss start mode=hot") == 0);
    assert(s_constellation_tests == 0u);
    modem_link_reset(MODEM_LINK_STEP_UP);

    s_rf_disable_fails = strcmp(s_at_case, "adopted_stop_rf_failure") == 0;
    bool query_timeout = strcmp(s_at_case, "adopted_stop_query_timeout") == 0 || s_rf_disable_fails;
    bool query_malformed = strcmp(s_at_case, "adopted_stop_query_malformed") == 0;
    s_gnss_stop_stuck = strcmp(s_at_case, "adopted_stop_stuck") == 0 || s_rf_disable_fails;
    s_gnss_stop_error_off = strcmp(s_at_case, "adopted_stop_error_off") == 0;
    bool unconfirmed = query_timeout || query_malformed || s_gnss_stop_stuck;
    s_gnss_stop_failures = s_rf_disable_fails ? 2u : unconfirmed ? 0u : 1u;
    s_gnss_stop_result = strcmp(s_at_case, "adopted_stop_timeout") == 0 || s_rf_disable_fails    ? AT_RES_TIMEOUT
                         : strcmp(s_at_case, "adopted_stop_error") == 0 || s_gnss_stop_error_off ? AT_RES_ERROR
                                                                                                 : AT_RES_OK;
    s_gnss_query_result = query_timeout ? AT_RES_TIMEOUT : AT_RES_OK;
    s_gnss_query_malformed = query_malformed;

    unsigned queries = s_gnss_power_queries;
    uint64_t sleep_at_ms = s_now_ms;
    assert(modem_request_sleep(true) == IVTS_OK);
    run_task_iteration();
    assert(s_gnss_stops == (s_gnss_stop_error_off ? 1u : 2u));
    assert(s_gnss_power_queries == queries + s_gnss_stops);
    assert(s_gnss_stop_logs == (s_gnss_stop_error_off ? 0u : unconfirmed ? 2u : 1u));
    if (s_gnss_stop_logs != 0u)
    {
        const char *result = s_gnss_stop_result == AT_RES_TIMEOUT ? "result=timeout"
                             : s_gnss_stop_result == AT_RES_ERROR ? "result=error"
                                                                  : "result=ok";
        assert(strstr(s_gnss_stop_log, result) != NULL);
        assert(strstr(s_gnss_stop_log, query_timeout || query_malformed ? "power=unknown" : "power=on") != NULL);
    }
    assert(s_retention_logs == (unconfirmed ? 1u : 0u));
    assert(s_constellation_tests == 0u && s_constellation_sets == 0u);
    assert(modem_is_stopped() && !s_pm_held && modem_link_state() == IVTS_LINK_DOWN);
    if (s_rf_disable_fails)
    {
        assert(!s_rf_off && s_shutdown_pulses == 1u && modem_power_restart_is_blocked());
        assert(s_now_ms - sleep_at_ms >= 7500u && s_now_ms - sleep_at_ms < 8000u);
        return;
    }
    assert(s_rf_off && s_shutdown_pulses == 0u && modem_power_state() == MODEM_POWER_RF_OFF);
    assert(s_now_ms - sleep_at_ms < 3000u); /* Includes AT read granularity and the RF acknowledgement. */

    s_gnss_query_result = AT_RES_OK;
    s_gnss_query_malformed = false;
    queries = s_gnss_power_queries;
    s_now_ms += 120000u;
    assert(modem_set_link(true) == IVTS_OK);
    assert(modem_set_gnss(true) == IVTS_OK);
    run_task_iteration();
    assert(!s_rf_off && s_pm_held && modem_link_current_step() == MODEM_LINK_STEP_SIM);
    assert(s_gnss_power_queries > queries); /* Unknown stop state must be reconciled, including a still-on engine. */
    if (!s_gnss_on)
    {
        assert(query_timeout || query_malformed);
        s_now_ms += 5000u; /* An engine found off may use the existing first-start assistance grace. */
        modem_gnss_step();
    }
    assert(s_gnss_on && s_gnss_starts == (s_gnss_stop_stuck ? 0u : 1u));
    if (s_gnss_stop_stuck)
    {
        assert(strcmp(s_start_log, "gnss start mode=hot") == 0 && s_constellation_tests == 0u);
    }
    assert(s_shutdown_pulses == 0u);
}

/** @brief Check adoption of boot-time GNSS state and retained short-sleep behavior. */
static void gnss_adoption_and_retention(void)
{
    init_modem();
    s_gnss_on = true;
    s_optional_gnss_fails = true;
    start_modem();
    assert(strcmp(s_modem_start_log, "modem start=hot") == 0);
    assert(modem_set_gnss(true) == IVTS_OK);
    run_task_iteration();
    assert(s_gnss_starts == 0u && strcmp(s_start_log, "gnss start mode=hot") == 0);
    run_task_iteration();

    modem_link_reset(MODEM_LINK_STEP_UP);
    modem_emit_link(IVTS_LINK_BROKER_UP, 0);
    s_now_ms = 2400u;
    s_fix_response = "+CGNSSINFO: 3,6,2,1,1059.000,N,10640.000,E,281126,110000.00,20,0,0";
    run_task_iteration();
    assert(s_ttff_logs == 1u && s_fixes == 1u);
    assert(strcmp(s_ttff_log, "gnss ttff=2.4s mode=hot sats=9") == 0);
    s_now_ms += 2000u;
    run_task_iteration();
    run_task_iteration();
    assert(s_ttff_logs == 1u && s_fixes == 1u);
    assert(s_constellation_queries == 0u && s_constellation_sets == 0u);
    assert(s_constellation_tests == 0u && s_constellation_logs == 0u);
    assert(s_xtra_enables == 1u && s_xtra_auto_enables == 1u);

    assert(modem_request_sleep(true) == IVTS_OK);
    run_task_iteration();
    assert(s_constellation_queries == 0u && s_constellation_sets == 0u);
    assert(s_constellation_tests == 0u && s_constellation_logs == 0u);
    assert(!s_gnss_on && s_rf_off && s_shutdown_pulses == 0u && !s_pm_held);
    assert(modem_is_stopped() && modem_link_state() == IVTS_LINK_DOWN);
    assert(modem_set_link(true) == IVTS_OK);
    run_task_iteration();
    assert(!s_rf_off && s_pm_held && s_gnss_starts == 0u && modem_link_current_step() == MODEM_LINK_STEP_SIM);
    assert(modem_set_gnss(true) == IVTS_OK);
    s_now_ms += 2000u;
    run_task_iteration();
    assert(s_gnss_starts == 1u && strcmp(s_last_gnss_start, "AT+CGPSHOT") == 0);
    assert(s_constellation_queries == 1u && s_constellation_sets == 3u);
    assert(s_constellation_tests == 1u && s_constellation_logs == 1u);
    assert(strcmp(s_constellation_command, "AT+CGNSSMODE=3,0") == 0);
    assert(strstr(s_constellation_log, "result=rejected") != NULL);
    assert(modem_request_sleep(false) == IVTS_OK);
    run_task_iteration();
    assert(!s_gnss_on && !s_rf_off && s_shutdown_pulses == 1u && modem_is_stopped());
}

/** @brief Check hot, warm and cold acquisition selection from stop time and fix history. */
static void gnss_start_modes(void)
{
    init_modem();
    s_now_ms = 1000u;
    modem_gnss_request(true);
    modem_gnss_step();
    assert(strcmp(s_last_gnss_start, "AT+CGPSCOLD") == 0 && strcmp(s_start_log, "gnss start mode=cold") == 0);
    s_fix_response = "+CGNSSINFO: 3,6,2,1,1059.000,N,10640.000,E,281126,110000,20,0,0";
    modem_gnss_step();
    assert(s_ttff_logs == 1u);
    assert(modem_gnss_suspend());
    s_now_ms += 3u * 3600000u;
    modem_gnss_request(true);
    modem_gnss_step();
    assert(strcmp(s_last_gnss_start, "AT+CGPS=1,1") == 0 && strcmp(s_start_log, "gnss start mode=warm") == 0);
    assert(modem_gnss_suspend());
    modem_gnss_setup_xtra();
    modem_gnss_setup_xtra();
    s_xtra_valid = true;
    s_now_ms += 3600000u;
    modem_gnss_request(true);
    modem_gnss_step();
    assert(strcmp(s_last_gnss_start, "AT+CGPS=1,1") == 0 && strcmp(s_start_log, "gnss start mode=xtra") == 0);
}

/** @brief Check that initial XTRA setup yields to broker startup within its grace window. */
static void gnss_first_start_assistance(void)
{
    init_modem();
    modem_link_reset(MODEM_LINK_STEP_SIM);
    modem_gnss_request(true);
    modem_gnss_step();
    assert(s_gnss_starts == 0u);
    s_now_ms = 4900u;
    modem_gnss_step();
    assert(s_gnss_starts == 0u);
    if (strcmp(s_at_case, "gnss_first_start_xtra") == 0)
    {
        modem_link_reset(MODEM_LINK_STEP_UP);
        s_rtc_trusted = true;
        modem_gnss_setup_xtra();
        modem_gnss_setup_xtra();
        s_xtra_valid = true;
        modem_gnss_step();
        assert(s_gnss_starts == 1u && strcmp(s_start_log, "gnss start mode=xtra") == 0);
        assert(s_clock_sets == 1u);
    }
    else
    {
        s_now_ms = 5000u;
        modem_gnss_step();
        assert(s_gnss_starts == 1u && strcmp(s_start_log, "gnss start mode=cold") == 0);
    }
}

/** @brief Check subsecond GNSS demand and fallback when fast queries are unavailable. */
static void gnss_driving_rate(void)
{
    init_modem();
    modem_gnss_request(true);
    modem_gnss_step();
    modem_gnss_step();
    assert(s_fix_queries == 1u && s_fast_changes == 0u);
    s_now_ms = 500u;
    modem_gnss_step();
    assert(s_fix_queries == 1u);
    modem_gnss_set_period(500u);
    modem_gnss_step();
    assert(s_fix_queries == 2u && s_fast_changes == 1u);
    s_now_ms = 999u;
    modem_gnss_step();
    assert(s_fix_queries == 2u);
    s_now_ms = 1000u;
    modem_gnss_step();
    assert(s_fix_queries == 3u);
    modem_gnss_set_period(0u);
    modem_gnss_step();
    assert(s_fix_queries == 4u && s_slow_changes == 1u);
    s_now_ms = 2999u;
    modem_gnss_step();
    assert(s_fix_queries == 4u);
    s_now_ms++;
    modem_gnss_step();
    assert(s_fix_queries == 5u);

    modem_gnss_set_period(500u);
    s_fix_round_trip_ms = 126u;
    modem_gnss_step();
    assert(s_fix_queries == 6u && s_fast_changes == 2u);
    s_now_ms += 500u;
    modem_gnss_step();
    assert(s_fix_queries == 6u && s_slow_changes == 2u);
    s_now_ms += 500u;
    modem_gnss_step();
    assert(s_fix_queries == 7u);
}

/** @brief Check that MQTT work constrains the fast GNSS query budget. */
static void gnss_mqtt_budget(void)
{
    init_modem();
    modem_gnss_request(true);
    modem_gnss_set_period(500u);
    modem_gnss_step();
    modem_gnss_step();
    assert(s_fix_queries == 1u && s_fast_changes == 1u);
    modem_gnss_limit_for_publish(375u);
    s_now_ms = 500u;
    modem_gnss_step();
    assert(s_fix_queries == 2u && s_slow_changes == 0u);
    modem_gnss_limit_for_publish(376u);
    s_now_ms = 1000u;
    modem_gnss_step();
    assert(s_fix_queries == 2u && s_slow_changes == 1u);
    s_now_ms = 1500u;
    modem_gnss_step();
    assert(s_fix_queries == 3u);
}

/** @brief Check constellation capability parsing and mask validation. */
static void gnss_constellation_parser(void)
{
    uint16_t modes, dpo;
    assert(modem_gnss_parse_constellations("+CGNSSMODE: (1,3,5,7,15),(0,1)", &modes, &dpo));
    assert(modes == 0x80aau && dpo == 3u);
    assert(modem_gnss_parse_constellations("+CGNSSMODE: (0-15), (0 - 1)", &modes, &dpo));
    assert(modes == UINT16_MAX && dpo == 3u);
    assert(modem_gnss_parse_constellations("+CGNSSMODE: (1,3-5,7)", &modes, &dpo));
    assert(modes == 0xbau && dpo == 0u);
    assert(!modem_gnss_parse_constellations("+CGNSSMODE: (15-0),(0-1)", &modes, &dpo));
    assert(!modem_gnss_parse_constellations("+CGNSSMODE: (0-16),(0-1)", &modes, &dpo));
    assert(!modem_gnss_parse_constellations("+CGNSSMODE: (1,),(0,1)", &modes, &dpo));
    assert(!modem_gnss_parse_constellations("+CGNSSMODE: (1),(0-2)", &modes, &dpo));
    assert(!modem_gnss_parse_constellations("+CGNSSMODE: (1),(0-1)junk", &modes, &dpo));
    assert(modes == 0xbau && dpo == 0u);
}

/** @brief Check preferred constellation configuration while the GNSS engine is stopped. */
static void gnss_constellation_selection(void)
{
    init_modem();
    if (strcmp(s_at_case, "gnss_constellation_unparseable") == 0)
    {
        s_constellation_supported = "+CGNSSMODE: (3,8),(invalid)";
    }
    else
    {
        /* Mask 3 enables more systems than numerically higher mask 8. The module only advertises DPO=1. */
        s_constellation_supported = "+CGNSSMODE: (3,8),(1)";
    }
    modem_gnss_request(true);
    modem_gnss_step();
    modem_gnss_step();
    modem_gnss_step();
    assert(s_constellation_tests == 1u && s_constellation_queries == 1u && s_constellation_logs == 1u);
    if (strcmp(s_at_case, "gnss_constellation_unparseable") == 0)
    {
        assert(s_constellation_sets == 0u && strstr(s_constellation_log, "current=1,1 result=unavailable") != NULL);
        return;
    }
    assert(s_constellation_sets == 1u && strcmp(s_constellation_command, "AT+CGNSSMODE=3,1") == 0);
    assert(strstr(s_constellation_log, "supported=(3,8),(1) current=1,1 result=configured") != NULL);

    modem_gnss_reset_power();
    s_constellation_supported = "+CGNSSMODE: (0-15),(0-1)";
    s_constellation_current = "+CGNSSMODE: 15,0";
    s_gnss_on = false;
    modem_gnss_step(); /* Check the current flash setting before starting after the power cycle. */
    assert(s_constellation_tests == 2u && s_constellation_queries == 2u && s_constellation_logs == 2u);
    assert(s_constellation_sets == 1u && strstr(s_constellation_log, "current=15,0 result=unchanged") != NULL);
}

/** @brief Check bounded retries and fallback for unsupported constellation configuration. */
static void gnss_constellation_fallback(void)
{
    init_modem();
    s_constellation_supported = "+CGNSSMODE: (0-15),(0-1)";
    s_constellation_current = "+CGNSSMODE: 13,1";
    s_constellation_rejections = 1u;
    modem_gnss_request(true);
    modem_gnss_step();
    assert(s_gnss_on && s_constellation_sets == 2u);
    assert(strcmp(s_constellation_command, "AT+CGNSSMODE=13,0") == 0);
    assert(strstr(s_constellation_log, "result=configured activation=reboot mask=13 attempts=2") != NULL);
}

/** @brief Check consecutive no-fix and age thresholds before invalidating a recent fix. */
static void gnss_fix_loss_debounce(void)
{
    init_modem();
    modem_gnss_set_period(1000u);
    s_now_ms = 1000u;
    modem_gnss_request(true);
    modem_gnss_step();
    const char *empty = "+CGNSSINFO: ,,,,,,,,,,,,,,,";
    s_fix_response = "+CGNSSINFO: 3,8,4,1,1059.000,N,10640.000,E,281126,110000,20,0,0";
    modem_gnss_step();
    assert(s_fixes == 1u && s_no_fixes == 0u && s_last_gnss_event_at_ms == 1000u);

    s_now_ms = 2000u;
    s_fix_response = empty;
    modem_gnss_step();
    assert(s_fixes == 1u && s_no_fixes == 0u && s_last_gnss_event_at_ms == 1000u);

    s_now_ms = 3000u;
    s_fix_response = "+CGNSSINFO: 3,8,4,1,1059.000,N,10640.000,E,281126,110002,20,0,0";
    modem_gnss_step();
    assert(s_fixes == 2u && s_no_fixes == 0u && s_last_gnss_event_at_ms == 3000u);
    s_fix_response = empty;
    s_now_ms = 4000u;
    modem_gnss_step();
    assert(s_no_fixes == 0u && s_last_gnss_event_at_ms == 3000u);
    s_now_ms = 5000u;
    modem_gnss_step();
    assert(s_no_fixes == 1u && s_last_gnss_event_at_ms == 5000u);
    s_now_ms = 6000u;
    modem_gnss_step();
    assert(s_no_fixes == 1u);

    s_now_ms = 7000u;
    s_fix_response = "+CGNSSINFO: 3,8,4,1,1059.000,N,10640.000,E,281126,110006,20,0,0";
    modem_gnss_step();
    s_now_ms = 9000u;
    modem_gnss_step(); /* The repeated UTC does not refresh the last valid fix. */
    assert(s_fixes == 3u && s_last_gnss_event_at_ms == 7000u);
    s_now_ms = 10000u;
    s_fix_response = empty;
    modem_gnss_step();
    assert(s_no_fixes == 2u && s_last_gnss_event_at_ms == 10000u);
}

#ifdef IVTS_TEST_REAL_DISPATCH
/* These scenarios link the production dispatcher as well as the link, engine and parser. */
/* RX exists independently of TX. Only reads and explicit flushes remove queued bytes. */
static struct
{
    uint8_t byte;
    uint64_t ready_at_ms;
} s_uart_rx[8192];
static size_t s_uart_rx_head, s_uart_rx_count;
static size_t s_uart_read_bytes, s_uart_flushed_bytes, s_uart_backlog_appends;
static bool s_uart_dead, s_drop_first_at;
static bool s_subscribe_prompt;
static const char *s_probe_traffic;
static unsigned s_rf_restores, s_echo_disables;
static unsigned s_cfun_queries, s_cfun_failures, s_connect_commands;
static const char *s_cfun_failure;
static bool s_repeated_connection_loss;
static bool s_repeated_subscription_loss;
static bool s_repeated_signal_loss, s_connect_error;
static unsigned s_subscribe_commands;
static size_t s_raw_bytes;

/** @brief Append incoming bytes without overwriting earlier, possibly delayed RX. */
static void uart_rx_append(const char *text, uint64_t ready_at_ms)
{
    if (text == NULL)
    {
        return;
    }
    size_t len = strlen(text);
    assert(len <= sizeof s_uart_rx / sizeof s_uart_rx[0] - s_uart_rx_count);
    if (s_uart_rx_count != 0u)
    {
        s_uart_backlog_appends++;
    }
    for (size_t i = 0; i < len; i++)
    {
        size_t tail = (s_uart_rx_head + s_uart_rx_count) % (sizeof s_uart_rx / sizeof s_uart_rx[0]);
        s_uart_rx[tail].byte = (uint8_t)text[i];
        s_uart_rx[tail].ready_at_ms = ready_at_ms;
        s_uart_rx_count++;
    }
}

void modem_uart_write(void *ctx, const void *data, size_t len)
{
    (void)ctx;
    assert(s_pm_held && data != NULL && len > 0u);
    if (len == 1u && *(const char *)data == '\r')
    {
        return;
    }
    if (s_subscribe_prompt)
    {
        s_subscribe_prompt = false;
        assert(len == strlen(modem_command_topic()) && memcmp(data, modem_command_topic(), len) == 0);
        uart_rx_append(s_repeated_subscription_loss
                           ? "+CMQTTCONNLOST: 0,3\r\n+CMQTTCONNLOST: 0,3\r\nOK\r\n+CMQTTSUB: 0,0\r\n"
                           : "OK\r\n+CMQTTSUB: 0,0\r\n",
                       s_now_ms);
        return;
    }
    char command[192];
    assert(len < sizeof command);
    memcpy(command, data, len);
    command[len] = '\0';

    if (strcmp(command, "AT") == 0)
    {
        if (modem_link_current_step() == MODEM_LINK_STEP_POWER)
        {
            s_power_probes++;
        }
        else
        {
            s_sync_probes++;
        }
        if (s_drop_first_at)
        {
            s_drop_first_at = false;
            uart_rx_append(s_probe_traffic, s_now_ms + 80u);
            return;
        }
    }
    if (s_uart_dead)
    {
        return;
    }
    const char *reply = "\r\nOK\r\n";
    if (strcmp(command, "ATE0") == 0)
    {
        s_echo_disables++;
    }
    else if (strcmp(command, "AT+CFUN=4") == 0)
    {
        if (s_rf_disable_fails)
        {
            return; /* Spend the complete RF timeout before guarded shutdown. */
        }
        s_rf_off = true;
    }
    else if (strcmp(command, "AT+CFUN=1") == 0)
    {
        assert(s_rf_off && s_echo_disables > 0u);
        s_rf_off = false;
        s_rf_restores++;
    }
    else if (strcmp(command, "AT+CFUN?") == 0)
    {
        s_cfun_queries++;
        reply = s_rf_off ? "+CFUN: 4\r\nOK\r\n" : "+CFUN: 1\r\nOK\r\n";
        if (s_cfun_failures != 0u)
        {
            s_cfun_failures--;
            reply = s_cfun_failure;
        }
    }
    else if (strcmp(command, "AT+CGPS?") == 0)
    {
        s_gnss_power_queries++;
        if (s_gnss_query_result == AT_RES_TIMEOUT)
        {
            return;
        }
        reply = s_gnss_query_malformed ? "+CGPS: invalid\r\nOK\r\n"
                : s_gnss_on            ? "+CGPS: 1\r\nOK\r\n"
                                       : "+CGPS: 0\r\nOK\r\n";
    }
    else if (strcmp(command, "AT+CGPS=0") == 0)
    {
        at_result_t result = fixture_gnss_stop();
        if (result == AT_RES_TIMEOUT)
        {
            return;
        }
        reply = result == AT_RES_ERROR ? "ERROR\r\n" : "OK\r\n";
    }
    else if (strcmp(command, "AT+CGPS=1,1") == 0 || strcmp(command, "AT+CGPSHOT") == 0 ||
             strcmp(command, "AT+CGPSCOLD") == 0)
    {
        assert(!s_gnss_on);
        s_gnss_on = true;
        s_gnss_starts++;
    }
    else if (strcmp(command, "AT+CPIN?") == 0)
    {
        reply = "+CPIN: READY\r\nOK\r\n";
    }
    else if (strcmp(command, "AT+CEREG?") == 0)
    {
        assert(!s_rf_off);
        s_reg_queries++;
        reply = "+CEREG: 0,1\r\nOK\r\n";
    }
    else if (strcmp(command, "AT+CSQ") == 0)
    {
        s_signal_queries++;
        s_step_at_signal = modem_link_current_step();
        reply = "+CSQ: 18,0\r\nOK\r\n";
        if (s_repeated_signal_loss && s_step_at_signal >= MODEM_LINK_STEP_MQTT_SUB)
        {
            reply = "+CMQTTCONNLOST: 0,3\r\n+CMQTTCONNLOST: 0,3\r\n+CSQ: 18,0\r\nOK\r\n";
        }
    }
    else if (strcmp(command, "AT+CMQTTSTART") == 0)
    {
        s_mqtt_starts++;
        reply = "OK\r\n+CMQTTSTART: 0\r\n";
    }
    else if (at_has_prefix(command, "AT+CMQTTCONNECT="))
    {
        s_connect_commands++;
        reply = "OK\r\n+CMQTTCONNECT: 0,0\r\n";
        if (s_repeated_connection_loss)
        {
            reply = "+CMQTTCONNLOST: 0,3\r\n+CMQTTCONNLOST: 0,3\r\nOK\r\n+CMQTTCONNECT: 0,0\r\n";
        }
        else if (s_connect_error)
        {
            reply = "+CMQTTCONNECT: 0,3\r\nERROR\r\n";
        }
    }
    else if (at_has_prefix(command, "AT+CMQTTSUB="))
    {
        s_subscribe_commands++;
        s_subscribe_prompt = true;
        reply = "> ";
    }
    uart_rx_append(reply, s_now_ms);
}

int modem_uart_read(uint8_t *data, size_t cap, uint32_t wait_ms)
{
    assert(s_pm_held && cap > 0u);
    if (wait_ms == 50u)
    {
        longjmp(s_wait, 1); /* Yield at the real task's idle UART wait, outside AT commands. */
    }
    assert(wait_ms > 0u && wait_ms <= 20u);
    s_now_ms += wait_ms;
    size_t len = 0;
    while (len < cap && s_uart_rx_count != 0u && s_now_ms >= s_uart_rx[s_uart_rx_head].ready_at_ms)
    {
        data[len++] = s_uart_rx[s_uart_rx_head].byte;
        s_uart_rx_head = (s_uart_rx_head + 1u) % (sizeof s_uart_rx / sizeof s_uart_rx[0]);
        s_uart_rx_count--;
    }
    s_uart_read_bytes += len;
    return (int)len;
}

void modem_uart_flush(void)
{
    s_uart_flushed_bytes += s_uart_rx_count;
    s_uart_rx_head = 0;
    s_uart_rx_count = 0;
}

bool modem_http_on_line(const char *line)
{
    (void)line;
    return false;
}
bool modem_http_route_raw(const uint8_t *data, size_t len, bool is_last)
{
    (void)data;
    (void)is_last;
    s_raw_bytes += len;
    return false;
}
void modem_http_discard_raw(void) {}

/** @brief Reset ordinary link/dispatch/transport state while the external modem keeps its power. */
static void reset_esp(void)
{
    s_reset_reason = ESP_RST_SW;
    s_now_ms = 0;
    s_modem_start_log[0] = '\0';
    modem_at_dispatch_init();
    modem_power_init();
    modem_link_init();
}

/** @brief A reset in retained sleep must tolerate silence beyond all three cold probe deadlines. */
static void retained_reset_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_UP);
    assert(modem_request_sleep(true) == IVTS_OK);
    run_task_iteration();
    assert(s_rf_off && modem_is_stopped());
    reset_esp();
    s_uart_dead = true;
    assert(modem_set_link(true) == IVTS_OK);
    for (unsigned attempt = 0; attempt < 4u; attempt++)
    {
        run_task_iteration();
        assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC);
        assert(s_power_probes == 0u && s_pwrkey_pulses == 0u);
        s_now_ms += 500u;
    }
    s_uart_dead = false;
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SIM && !s_rf_off && s_rf_restores == 1u);
}

/** @brief Failed RF queries after a warm reset must remain eligible until a valid reply arrives. */
static void reset_cfun_failure_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_UP);
    s_rf_off = true; /* Reset before the CFUN=4 acknowledgement: persisted power, unknown RF state. */
    reset_esp();
    s_cfun_failures = 1u;
    s_cfun_failure = strcmp(s_at_case, "reset_cfun_error") == 0       ? "ERROR\r\n"
                     : strcmp(s_at_case, "reset_cfun_malformed") == 0 ? "+CFUN: invalid\r\nOK\r\n"
                                                                      : NULL;
    assert(modem_set_link(true) == IVTS_OK);
    run_task_iteration();
    if (modem_link_current_step() == MODEM_LINK_STEP_SYNC && s_cfun_queries == 0u)
    {
        run_task_iteration(); /* The pre-fix boot path goes through POWER before querying. */
    }
    assert(s_cfun_queries == 1u && modem_link_current_step() == MODEM_LINK_STEP_SYNC && s_rf_off);
    modem_link_tick();
    assert(s_cfun_queries == 1u); /* Backoff also applies to failed RF discovery. */
    s_now_ms += 63000u;
    run_task_iteration();
    assert(s_cfun_queries == 2u && s_rf_restores == 1u && !s_rf_off);
    assert(modem_link_current_step() == MODEM_LINK_STEP_SIM && s_pwrkey_pulses == 0u);
}

/** @brief Shutdown overrides both fresh RX evidence and old UART bytes queued during OFF. */
static void shutdown_rx_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_UP);
    assert(modem_at_simple("AT", 1000u) == AT_RES_OK && modem_at_rx_recent(5000u));
    modem_set_stopped(false);
    modem_link_power_down();
    modem_link_reset(MODEM_LINK_STEP_OFF);
    modem_set_stopped(true);
    s_uart_dead = true;
    if (strcmp(s_at_case, "shutdown_rx_delayed") == 0)
    {
        s_now_ms += 40000u;
        uart_rx_append("NORMAL POWER DOWN\r\n+CMQTTCONNLOST: 0,3\r\n", s_now_ms);
    }
    else if (strcmp(s_at_case, "shutdown_reset_guard") == 0)
    {
        reset_esp();
        assert(modem_power_restart_is_blocked());
    }
    assert(modem_set_link(true) == IVTS_OK);
    run_task_iteration();
    if (strcmp(s_at_case, "shutdown_rx_delayed") != 0)
    {
        assert(modem_link_current_step() == MODEM_LINK_STEP_POWER && s_pwrkey_pulses == 1u);
        s_now_ms += 29999u;
        run_task_iteration();
        assert(s_pwrkey_pulses == 1u);
        s_now_ms++;
        run_task_iteration();
    }
    assert(s_pwrkey_pulses == 2u && s_power_probes == 3u);
    assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC && !modem_at_rx_recent(5000u));
    assert(modem_power_state() == MODEM_POWER_STARTUP_PENDING);
}

/** @brief Reset at actual pulse boundaries; guarded probes must adopt a modem that remains powered. */
static void interrupted_power_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_set_stopped(false);
    bool startup = at_has_prefix(s_at_case, "startup_reset_");
    bool silent = strstr(s_at_case, "silent") != NULL;
    if (startup)
    {
        modem_link_reset(MODEM_LINK_STEP_POWER);
        s_uart_dead = true;
        s_interrupt_pulse = STARTUP_AFTER_PULSE;
    }
    else
    {
        modem_link_reset(MODEM_LINK_STEP_UP);
        s_interrupt_pulse = strstr(s_at_case, "before") != NULL ? SHUTDOWN_BEFORE_PULSE : SHUTDOWN_DURING_PULSE;
    }
    if (setjmp(s_power_reset) == 0)
    {
        if (startup)
        {
            modem_link_tick();
        }
        else
        {
            modem_link_power_down();
        }
        assert(false); /* The simulated reset must occur before a completed transition can be recorded. */
    }
    s_interrupt_pulse = PULSE_UNINTERRUPTED;
    modem_power_state_t pending = startup ? MODEM_POWER_STARTUP_PENDING : MODEM_POWER_SHUTDOWN_PENDING;
    assert(modem_power_state() == pending);
    unsigned pulses = s_pwrkey_pulses;
    unsigned probes = s_power_probes;
    reset_esp();
    assert(modem_power_state() == pending && modem_power_restart_is_blocked());
    s_uart_dead = silent;
    /* Exercise a missing first reply and RX-only liveness as well as a successful AT exchange. */
    s_drop_first_at = strstr(s_at_case, "retry") != NULL || strstr(s_at_case, "rx") != NULL;
    s_probe_traffic = strstr(s_at_case, "rx") != NULL ? "x" : NULL;
    assert(modem_set_link(true) == IVTS_OK);
    run_task_iteration();
    s_now_ms = 29999u;
    run_task_iteration();
    assert(s_pwrkey_pulses == pulses && s_power_probes == probes);
    assert(modem_power_state() == pending && modem_link_current_step() == MODEM_LINK_STEP_POWER);
    s_now_ms++;
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC);
    unsigned expected_probes = silent ? 3u : strstr(s_at_case, "retry") != NULL ? 2u : 1u;
    assert(s_power_probes == probes + expected_probes);
    assert(s_pwrkey_pulses == pulses + (silent ? 1u : 0u));
    assert(modem_power_state() == (silent ? MODEM_POWER_STARTUP_PENDING : MODEM_POWER_ON));
    s_uart_dead = false;
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SIM && modem_power_state() == MODEM_POWER_ON);
    assert(s_pwrkey_pulses == pulses + (silent ? 1u : 0u));
}

/** @brief Bursts of loss URCs invalidate stale success once per attempt and retain its failure budget. */
static void repeated_loss_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_MQTT_CONN);
    modem_set_stopped(false);
    s_repeated_connection_loss = true;
    for (unsigned attempt = 1u; attempt <= 8u; attempt++)
    {
        modem_link_tick();
        assert(s_connect_commands == attempt && s_broker_up_events == 0u);
        if (attempt == 8u)
        {
            break;
        }
        assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_CONN && s_shutdown_pulses == 0u);
        uint32_t generation = modem_link_get_generation();
        modem_link_on_connection_lost(); /* Another queued loss during backoff must not reset the deadline. */
        assert(modem_link_get_generation() != generation);
        modem_link_tick();
        assert(s_connect_commands == attempt);
        s_now_ms += 63000u;
    }
    assert(s_shutdown_pulses == 1u && modem_power_restart_is_blocked());
    assert(modem_link_current_step() == MODEM_LINK_STEP_POWER);
}

/** @brief CONNECT/SUB success cannot erase backoff before the final signal query commits readiness. */
static void repeated_subscription_loss_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_MQTT_CONN);
    modem_set_stopped(false);
    bool idle_loss = strcmp(s_at_case, "repeated_subscription_loss_idle") == 0;
    s_repeated_signal_loss = strcmp(s_at_case, "repeated_signal_loss") == 0;
    s_repeated_subscription_loss = !idle_loss && !s_repeated_signal_loss;
    const ivts_backoff_t backoff = {.base_ms = 1000u, .max_ms = 60000u, .jitter_ms = 2000u};
    for (unsigned attempt = 1u; attempt <= 8u; attempt++)
    {
        modem_link_tick();
        assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_SUB && s_connect_commands == attempt);
        if (idle_loss)
        {
            uart_rx_append("+CMQTTCONNLOST: 0,3\r\n+CMQTTCONNLOST: 0,3\r\n", s_now_ms);
            modem_at_dispatch_pump(20u);
        }
        modem_link_tick();
        assert(s_broker_up_events == 0u && s_subscribe_commands == (idle_loss ? 0u : attempt));
        assert(s_link_failures == attempt); /* Duplicate URCs must count exactly once. */
        if (s_repeated_signal_loss)
        {
            assert(s_signal_queries == attempt && s_step_at_signal == MODEM_LINK_STEP_MQTT_SUB);
        }
        if (attempt == 8u)
        {
            break;
        }
        assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_CONN && s_shutdown_pulses == 0u);
        uint64_t failed_at_ms = s_now_ms;
        uint32_t delay_ms = ivts_backoff_ms(&backoff, attempt - 1u, (uint32_t)failed_at_ms);
        modem_link_on_connection_lost(); /* Duplicate losses during backoff must not add failures or shorten it. */
        s_now_ms += delay_ms - 1u;
        modem_link_tick();
        assert(s_connect_commands == attempt && s_shutdown_pulses == 0u);
        s_now_ms++;
    }
    assert(s_connect_commands == 8u && s_shutdown_pulses == 1u && modem_power_restart_is_blocked());
    assert(modem_link_current_step() == MODEM_LINK_STEP_POWER);
}

/** @brief Count CONNECT errors after SUB losses before reinitializing, with failure eight taking precedence. */
static void mixed_sub_connect_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_MQTT_CONN);
    modem_set_stopped(false);
    s_repeated_subscription_loss = true;
    unsigned losses = strcmp(s_at_case, "mixed_sub_connect_eighth") == 0 ? 7u : 3u;
    const ivts_backoff_t backoff = {.base_ms = 1000u, .max_ms = 60000u, .jitter_ms = 2000u};
    for (unsigned attempt = 0u; attempt < losses; attempt++)
    {
        modem_link_tick();
        assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_SUB);
        modem_link_tick();
        assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_CONN && s_link_failures == attempt + 1u);
        s_now_ms += ivts_backoff_ms(&backoff, attempt, (uint32_t)s_now_ms);
    }
    s_repeated_subscription_loss = false;
    s_connect_error = true;
    modem_link_tick();
    assert(s_connect_commands == losses + 1u && s_link_failures == losses + 1u);
    assert(s_broker_up_events == 0u && s_mqtt_starts == 0u);
    if (losses == 7u)
    {
        assert(modem_link_current_step() == MODEM_LINK_STEP_POWER);
        assert(s_shutdown_pulses == 1u && modem_power_restart_is_blocked());
        return;
    }
    assert(modem_link_current_step() == MODEM_LINK_STEP_MQTT_START && s_shutdown_pulses == 0u);
    uint32_t delay_ms = ivts_backoff_ms(&backoff, losses, (uint32_t)s_now_ms);
    modem_link_tick();
    assert(s_mqtt_starts == 0u);
    s_now_ms += delay_ms - 1u;
    modem_link_tick();
    assert(s_mqtt_starts == 0u && s_link_failures == 4u);
    s_now_ms++;
    modem_link_tick();
    assert(s_mqtt_starts == 1u && modem_link_current_step() == MODEM_LINK_STEP_MQTT_ACQ);
    s_connect_error = false;
    modem_link_tick();
    modem_link_tick();
    modem_link_tick();
    assert(modem_link_current_step() == MODEM_LINK_STEP_UP && s_broker_up_events == 1u);
}

/** @brief Exercise repeated retention with chunk boundaries, oversized text and unfinished raw input. */
static void retained_rx_stress_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_UP);
    for (unsigned cycle = 0; cycle < 100u; cycle++)
    {
        assert(modem_request_sleep(true) == IVTS_OK);
        run_task_iteration();
        assert(modem_is_stopped() && s_rf_off && !s_pm_held);
        s_now_ms += 120000u;
        static char traffic[2048];
        memset(traffic, 'x', sizeof traffic - 1u);
        traffic[sizeof traffic - 1u] = '\0';
        /* Rejected oversized MQTT blocks still exercise the parser's full 256-byte raw chunks. */
        const char *header = "+CMQTTRXSTART: 0,1,1024\r\n+CMQTTRXTOPIC: 0,1024\r\n";
        memcpy(traffic, header, strlen(header));
        uart_rx_append(traffic, s_now_ms);
        size_t raw_before = s_raw_bytes;
        size_t read_before = s_uart_read_bytes;
        size_t appends_before = s_uart_backlog_appends;
        assert(modem_set_link(true) == IVTS_OK);
        run_task_iteration(); /* The bounded drain ends partway through the raw block. */
        assert(modem_link_current_step() == MODEM_LINK_STEP_SIM && !s_rf_off);
        assert(s_raw_bytes > raw_before && s_pwrkey_pulses == 0u);
        assert(s_uart_backlog_appends > appends_before); /* AT replies were appended behind the undrained raw tail. */
        assert(s_uart_read_bytes >= read_before + strlen(traffic) && s_uart_rx_count == 0u);
        assert(s_uart_flushed_bytes == 0u); /* Every backlog byte was read; TX did not erase or flush it. */
        /* A reset boundary must also discard overlong text and a raw frame abandoned just after its header. */
        uart_rx_append(traffic + strlen(header), s_now_ms);
        modem_at_drain(400u);
        assert(s_uart_rx_count == 0u);
        modem_expect_raw(AT_LINE_MAX * 3u);
        uart_rx_append("unfinished", s_now_ms);
        modem_at_drain(20u);
        assert(modem_at_simple("AT", 1000u) == AT_RES_OK);
        assert(s_uart_rx_count == 0u && s_uart_flushed_bytes == 0u);
        modem_link_reset(MODEM_LINK_STEP_UP);
    }
    assert(s_rf_restores == 100u && s_shutdown_pulses == 0u);
}

/** @brief Generated replies queue behind delayed, fragmented RX; only explicit flushing discards bytes. */
static void uart_fifo_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    uart_rx_append("old RX\r\n", s_now_ms + 80u);
    modem_uart_write(NULL, "AT", 2u);
    assert(s_uart_backlog_appends == 1u && s_uart_rx_count == 14u);
    uint8_t bytes[32];
    assert(modem_uart_read(bytes, sizeof bytes, 20u) == 0);
    assert(modem_uart_read(bytes, sizeof bytes, 20u) == 0);
    assert(modem_uart_read(bytes, sizeof bytes, 20u) == 0);
    assert(modem_uart_read(bytes, 3u, 20u) == 3);
    assert(memcmp(bytes, "old", 3u) == 0 && s_uart_rx_count == 11u);
    assert(modem_uart_read(bytes, sizeof bytes, 20u) == 11);
    assert(memcmp(bytes, " RX\r\n\r\nOK\r\n", 11u) == 0);
    assert(s_uart_read_bytes == 14u && s_uart_rx_count == 0u && s_uart_flushed_bytes == 0u);
    uart_rx_append("discard", s_now_ms);
    modem_at_discard_rx();
    assert(s_uart_flushed_bytes == 7u && modem_uart_read(bytes, sizeof bytes, 20u) == 0);
}

/** @brief Preserve validated power across supported ESP resets, and discard it on a fresh power-on. */
static void power_reset_reasons_dispatch(void)
{
    init_modem();
    static const esp_reset_reason_t resets[] = {ESP_RST_SW,        ESP_RST_PANIC,     ESP_RST_INT_WDT, ESP_RST_TASK_WDT,
                                                ESP_RST_WDT,       ESP_RST_USB,       ESP_RST_JTAG,    ESP_RST_EXT,
                                                ESP_RST_DEEPSLEEP, ESP_RST_CPU_LOCKUP};
    for (size_t i = 0; i < sizeof resets / sizeof resets[0]; i++)
    {
        modem_power_set_state(MODEM_POWER_RF_OFF);
        s_reset_reason = resets[i];
        modem_power_init();
        assert(modem_power_state() == MODEM_POWER_RF_OFF && !modem_power_restart_is_blocked());
        for (modem_power_state_t power = MODEM_POWER_SHUTDOWN; power <= MODEM_POWER_STARTUP_PENDING; power++)
        {
            modem_power_set_state(power);
            modem_power_init();
            assert(modem_power_state() == power && modem_power_restart_is_blocked());
        }
    }
    s_reset_reason = ESP_RST_POWERON;
    modem_power_init();
    assert(modem_power_state() == MODEM_POWER_UNKNOWN && !modem_power_restart_is_blocked());
    modem_power_set_state((modem_power_state_t)0xff);
    s_reset_reason = ESP_RST_SW;
    modem_power_init();
    assert(modem_power_state() == MODEM_POWER_UNKNOWN);
}

/** @brief Resume the shared FAKE/LIGHT retention path despite one missing AT reply and queued disconnect. */
static void retained_resume_dispatch(void)
{
    init_modem();
    modem_pm_hold(true);
    modem_link_reset(MODEM_LINK_STEP_UP);
    modem_emit_link(IVTS_LINK_BROKER_UP, 0);
    assert(modem_request_sleep(true) == IVTS_OK);
    run_task_iteration();
    assert(modem_is_stopped() && s_rf_off && !s_pm_held && s_pwrkey_pulses == 0u);

    s_now_ms += strcmp(s_at_case, "retained_light_resume") == 0 ? 300000u : 120000u;
    uint64_t wake_at_ms = s_now_ms;
    uart_rx_append("+CMQTTCONNLOST: 0,3\r\n", s_now_ms);
    s_drop_first_at = true;
    assert(modem_set_link(true) == IVTS_OK);
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC);
    assert(s_power_probes == 0u && s_sync_probes == 1u && s_pwrkey_pulses == 0u && s_rf_off);
    s_now_ms += 499u;
    run_task_iteration();
    assert(s_sync_probes == 1u);
    s_now_ms++;
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SIM && s_rf_restores == 1u && !s_rf_off);
    assert(s_sync_probes == 2u && s_power_probes == 0u && s_pwrkey_pulses == 0u);
    for (unsigned step = 0; step < 7u && modem_link_current_step() != MODEM_LINK_STEP_UP; step++)
    {
        run_task_iteration();
    }
    assert(modem_link_current_step() == MODEM_LINK_STEP_UP && modem_link_state() == IVTS_LINK_BROKER_UP);
    assert(s_reg_queries == 1u && s_pwrkey_pulses == 0u);
    assert(s_now_ms - wake_at_ms < 3000u); /* Protocol simulation only; carrier attach latency is not modelled. */
}

/** @brief A missing probe reply cannot override URC or partial-byte evidence of a powered module. */
static void probe_traffic_dispatch(void)
{
    init_modem();
    s_drop_first_at = true;
    s_probe_traffic = strcmp(s_at_case, "probe_any_byte") == 0 ? "x" : "+CMQTTCONNLOST: 0,3\r\n";
    if (strcmp(s_at_case, "probe_urc_with_ok") == 0)
    {
        s_probe_traffic = "+CMQTTCONNLOST: 0,3\r\nOK\r\n";
    }
    start_modem();
    assert(s_power_probes == 1u && s_pwrkey_pulses == 0u && modem_at_rx_recent(5000u));
    assert(strcmp(s_modem_start_log, "modem start=hot") == 0);
    if (strcmp(s_at_case, "probe_urc_with_ok") == 0)
    {
        assert(s_now_ms < 500u); /* The URC did not swallow OK or cancel the AT engine. */
    }
    else
    {
        assert(s_now_ms >= 600u); /* AT really timed out; traffic alone prevented the pulse. */
    }
    run_task_iteration();
    assert(modem_link_current_step() == MODEM_LINK_STEP_SIM && s_pwrkey_pulses == 0u);
}

/** @brief A first silent AT exchange is retried before making a cold/hot decision. */
static void probe_retry_dispatch(void)
{
    init_modem();
    s_drop_first_at = true;
    start_modem();
    assert(s_power_probes == 2u && s_pwrkey_pulses == 0u);
    assert(strcmp(s_modem_start_log, "modem start=hot") == 0);
}

/** @brief Previously established power remains known even when UART activity is older than sleep. */
static void powered_resume_dispatch(void)
{
    init_modem();
    modem_link_reset(MODEM_LINK_STEP_UP);
    modem_link_reset(MODEM_LINK_STEP_OFF);
    s_now_ms += 120000u;
    s_drop_first_at = true;
    assert(modem_set_link(true) == IVTS_OK);
    run_task_iteration();
    assert(s_power_probes == 0u && s_pwrkey_pulses == 0u && s_sync_probes == 1u);
    assert(modem_link_current_step() == MODEM_LINK_STEP_SYNC);
}

/** @brief Silence still triggers cold power-on and eight failed SYNC attempts still trigger guarded recovery. */
static void dead_modem_dispatch(void)
{
    init_modem();
    s_uart_dead = true;
    start_modem();
    assert(s_power_probes == 3u && s_pwrkey_pulses == 1u && !modem_at_rx_recent(5000u));
    assert(strcmp(s_modem_start_log, "modem start=cold") == 0);
    for (unsigned attempt = 1u; attempt <= 8u; attempt++)
    {
        s_now_ms += 63000u;
        run_task_iteration();
        assert(s_sync_probes == attempt);
        assert(s_shutdown_pulses == (attempt == 8u ? 1u : 0u));
    }
    assert(modem_link_current_step() == MODEM_LINK_STEP_POWER && modem_power_restart_is_blocked());
    run_task_iteration();
    assert(s_power_probes == 3u && s_pwrkey_pulses == 2u);
    s_now_ms += 30000u;
    run_task_iteration();
    assert(s_power_probes == 6u && s_pwrkey_pulses == 3u); /* Guarded probes confirm the requested shutdown. */
}
#endif

int main(int argc, const char *argv[])
{
    assert(argc == 2);
    s_at_case = argv[1];
    static const struct
    {
        const char *name;
        void (*run)(void);
    } cases[] = {
#ifdef IVTS_TEST_REAL_DISPATCH
        {"retained_reset", retained_reset_dispatch},
        {"reset_cfun_timeout", reset_cfun_failure_dispatch},
        {"reset_cfun_error", reset_cfun_failure_dispatch},
        {"reset_cfun_malformed", reset_cfun_failure_dispatch},
        {"shutdown_rx_immediate", shutdown_rx_dispatch},
        {"shutdown_rx_delayed", shutdown_rx_dispatch},
        {"shutdown_reset_guard", shutdown_rx_dispatch},
        {"shutdown_reset_before_pulse", interrupted_power_dispatch},
        {"shutdown_reset_during_pulse", interrupted_power_dispatch},
        {"startup_reset_after_pulse", interrupted_power_dispatch},
        {"shutdown_reset_before_silent", interrupted_power_dispatch},
        {"startup_reset_after_silent", interrupted_power_dispatch},
        {"shutdown_reset_before_rx", interrupted_power_dispatch},
        {"startup_reset_after_retry", interrupted_power_dispatch},
        {"repeated_connection_loss", repeated_loss_dispatch},
        {"repeated_subscription_loss", repeated_subscription_loss_dispatch},
        {"repeated_subscription_loss_idle", repeated_subscription_loss_dispatch},
        {"repeated_signal_loss", repeated_subscription_loss_dispatch},
        {"mixed_sub_connect_reinit", mixed_sub_connect_dispatch},
        {"mixed_sub_connect_eighth", mixed_sub_connect_dispatch},
        {"retained_rx_stress", retained_rx_stress_dispatch},
        {"uart_fifo", uart_fifo_dispatch},
        {"power_reset_reasons", power_reset_reasons_dispatch},
        {"retained_fake_resume", retained_resume_dispatch},
        {"retained_light_resume", retained_resume_dispatch},
        {"probe_urc_timeout", probe_traffic_dispatch},
        {"probe_any_byte", probe_traffic_dispatch},
        {"probe_urc_with_ok", probe_traffic_dispatch},
        {"probe_retry", probe_retry_dispatch},
        {"powered_resume", powered_resume_dispatch},
        {"dead_modem", dead_modem_dispatch},
#endif
        {"link_up_queue_full", link_up_queue_full},
        {"restart_defers_power_pulse", restart_defers_power_pulse},
        {"registration_restart_backoff", registration_restart_backoff},
        {"sync_failure_power_cycle", sync_failure_power_cycle},
        {"connlost_during_signal", connlost_during_signal},
        {"connlost_during_subscribe", connlost_during_subscribe},
        {"connlost_during_connect", connlost_during_connect},
        {"httpread_final_only", httpread_final_only},
        {"cold_readiness_poll", cold_readiness_poll},
        {"mqtt_stale_recovers", mqtt_stale_recovery},
        {"mqtt_stale_retry_fails", mqtt_stale_recovery},
        {"gnss_adoption_and_retention", gnss_adoption_and_retention},
        {"adopted_stop_delayed", adopted_stop_retention},
        {"adopted_stop_error", adopted_stop_retention},
        {"adopted_stop_timeout", adopted_stop_retention},
        {"adopted_stop_error_off", adopted_stop_retention},
        {"adopted_stop_stuck", adopted_stop_retention},
        {"adopted_stop_query_timeout", adopted_stop_retention},
        {"adopted_stop_query_malformed", adopted_stop_retention},
        {"adopted_stop_rf_failure", adopted_stop_retention},
        {"gnss_start_modes", gnss_start_modes},
        {"gnss_first_start_xtra", gnss_first_start_assistance},
        {"gnss_first_start_without_link", gnss_first_start_assistance},
        {"gnss_driving_rate", gnss_driving_rate},
        {"gnss_mqtt_budget", gnss_mqtt_budget},
        {"gnss_constellation_parser", gnss_constellation_parser},
        {"gnss_constellation_selection", gnss_constellation_selection},
        {"gnss_constellation_fallback", gnss_constellation_fallback},
        {"gnss_fix_loss_debounce", gnss_fix_loss_debounce},
        {"gnss_constellation_unparseable", gnss_constellation_selection},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
    {
        if (strcmp(argv[1], cases[i].name) == 0)
        {
            cases[i].run();
            return 0;
        }
    }
    init_modem();
    bool ok = modem_mqtt_step(MODEM_LINK_STEP_MQTT_START, false);
    assert(ok == (strcmp(s_at_case, "mqtt_final_before_ok") == 0 || strcmp(s_at_case, "mqtt_ok_before_final") == 0));
    return 0;
}
