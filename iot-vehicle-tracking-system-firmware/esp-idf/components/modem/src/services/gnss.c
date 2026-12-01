/**
 * @file src/services/gnss.c
 * @brief Periodic SIM7600 GNSS reads and parsing into integer fix fields.
 *
 * The modem task applies queued GNSS demand and polls when due. Link recovery can clear its cached
 * power state. Parsed fixes and no-fix reports cross into the app as by-value events.
 * The app selects the position source. The parser helpers use caller buffers and also run on the host.
 */
#include "modem_internal.h"
#include "services/services.h"
#include "at/at.h"
#include "platform/log.h"
#include "platform/platform.h"
#include <stdio.h>
#include <string.h>
#include "ivts_core/base/civil.h"

#define GNSS_HOT_MAX_AGE_MS (2u * 60u * 60u * 1000u) /**< SIM7600 ephemeris reuse window. */
#define GNSS_WARM_MAX_AGE_MS (4u * 60u * 60u * 1000u) /**< Attempt automatic warm acquisition within four hours. */
#define GNSS_RESTART_WAIT_MS 2000u /**< Earliest retry or restart after stopping the engine, in milliseconds. */
#define GNSS_SLOW_MIN_MS 1000u /**< Fallback minimum poll interval. */
#define GNSS_FAST_AT_BUDGET_MS 125u /**< Maximum healthy fast fix query round trip, in milliseconds. */
#define GNSS_XTRA_START_GRACE_MS 5000u /**< Maximum first-start wait for broker-side startup to finish. */
#define GNSS_MODE_PREFIX "+CGNSSMODE:" /**< Prefix shared by constellation query and capability replies. */
#define GNSS_MODE_MAX_ATTEMPTS 3u /**< Maximum constellation writes per modem power cycle. */
#define GNSS_MODE_AT_TIMEOUT_MS 500u /**< Bound optional configuration while GNSS is confirmed off before a start. */
#define GNSS_LOSS_READS 2u /**< Consecutive no-fix reports needed to invalidate a recent fix. */
#define GNSS_LOSS_AGE_MS 3000u /**< A single no-fix report invalidates an older fix. */
#define GNSS_MODE_MAX 15u /**< Highest four-bit constellation mask in the SIM7600 AT manual. */
#define GNSS_STOP_ATTEMPTS 2u /**< Bound stop retries before retaining an unconfirmed engine. */
#define GNSS_STOP_QUERY_TIMEOUT_MS 500u /**< Reserve confirmation time after every stop command. */
#define GNSS_STOP_RETRY_WAIT_MS 100u /**< Allow an asynchronous stop to settle before retrying. */

/** @brief Acquisition mode reported for the session, including automatic warm/XTRA starts. */
typedef enum
{
    GNSS_HOT, /**< Recent fix history permits a hot start. */
    GNSS_WARM, /**< Automatic warm acquisition without a forced hot or cold reset. */
    GNSS_COLD, /**< No reusable recent acquisition state. */
    GNSS_XTRA /**< Automatic acquisition using validated assistance data. */
} gnss_mode_t;
/** @brief AT configuration stages owned by the modem task for one power cycle. */
typedef enum
{
    XTRA_UNTRIED, /**< Assistance capability has not been queried this power cycle. */
    XTRA_ENABLE_AUTO, /**< Enable automatic assistance after the capability probe. */
    XTRA_READY, /**< Assistance setup succeeded; validity still requires checking. */
    XTRA_UNAVAILABLE /**< Assistance could not be configured or queried. */
} gnss_xtra_t;
static const char *const k_mode_names[] = {"hot", "warm", "cold", "xtra"};

/* The modem task owns session, power-cycle and deadline state after initialization. */
static struct
{
    bool requested, on,
        state_known; /**< Requested power, last confirmed power and validity of that power observation. */
    bool mode_checked, clock_attempted, fast_enabled, fast_unsupported, fast_limited,
        fallback_only; /**< Constellation setup, clock attempt, fast mode, unsupported/limited fast queries and GPS-only fallback flags. */
    bool fixed_this_session, saw_duplicate,
        fix_reported; /**< Session fix history, repeated UTC detection and whether a valid fix remains reported. */
    uint8_t no_fix_reads; /**< Consecutive no-fix observations used by loss debounce. */
    gnss_xtra_t xtra; /**< Assistance setup stage for this power cycle. */
    gnss_mode_t mode; /**< Acquisition mode selected for the current start. */
    uint32_t driving_period_ms; /**< Requested driving poll period; zero selects the configured slow period. */
    uint64_t next_poll_at_ms, try_power_at_ms, started_at_ms, stopped_at_ms, last_fix_at_ms,
        last_fix_unix_ms; /**< Poll, power retry, start, stop and fix uptimes, followed by the last fix UTC for duplicate detection. */
    uint64_t xtra_wait_until_ms; /**< First-start assistance grace deadline while broker startup has priority. */
} s_gnss; /**< Modem-task-owned GNSS power, acquisition and poll state. */

void modem_gnss_init(void) { memset(&s_gnss, 0, sizeof s_gnss); }

void modem_gnss_request(bool enabled)
{
    s_gnss.requested = enabled;
    if (!enabled)
    {
        s_gnss.xtra_wait_until_ms = 0u;
    }
}

/** @brief Post a by-value GNSS observation with its monotonic sample timestamp. */
static void modem_gnss_emit_fix(ivts_gnss_t fix, uint64_t at_ms)
{
    ivts_event_t event = {.type = IVTS_EV_GNSS_FIX, .ts_ms = at_ms};
    event.u.gnss = fix;
    modem_emit(&event);
}

void modem_gnss_reset_power(void)
{
    bool requested = s_gnss.requested;
    uint32_t driving_period_ms = s_gnss.driving_period_ms;
    if (s_gnss.on)
    {
        modem_gnss_emit_fix((ivts_gnss_t){0}, modem_now());
    }
    modem_gnss_init();
    s_gnss.requested = requested;
    s_gnss.driving_period_ms = driving_period_ms;
}

void modem_gnss_set_period(uint32_t driving_period_ms)
{
    if (driving_period_ms == s_gnss.driving_period_ms)
    {
        return;
    }
    s_gnss.driving_period_ms = driving_period_ms;
    s_gnss.next_poll_at_ms = modem_now();
}

/** @brief Render synchronous GNSS command outcomes for stop diagnostics. */
static const char *modem_gnss_result_name(at_result_t result)
{
    return result == AT_RES_OK ? "ok" : result == AT_RES_TIMEOUT ? "timeout" : "error";
}

/** @brief Query GNSS power and accept only a parsed zero or one response. */
static bool modem_gnss_query_power(bool *on, uint32_t timeout_ms)
{
    at_cmd_t query = {.text = "AT+CGPS?", .capture = "+CGPS:", .timeout_ms = timeout_ms};
    int32_t state;
    at_result_t result = modem_at(&query);
    if (result != AT_RES_OK)
    {
        IVTS_LOGW(MODEM_TAG, "gnss power query result=%s", modem_gnss_result_name(result));
        return false;
    }
    if (!at_field_int(modem_at_response(), 0, &state) || (state != 0 && state != 1))
    {
        IVTS_LOGW(MODEM_TAG, "gnss power query result=invalid resp=\"%s\"", modem_at_response());
        return false;
    }
    *on = state == 1;
    return true;
}

/** @brief Retry and confirm GNSS shutdown within a nominal budget, independent of constellation setup. */
static bool modem_gnss_stop(uint32_t timeout_ms)
{
    if (s_gnss.state_known && !s_gnss.on)
    {
        return true;
    }
    /* Share the budget between both commands, their confirmations and the settling delay. */
    uint32_t command_timeout_ms =
        (timeout_ms - GNSS_STOP_RETRY_WAIT_MS) / GNSS_STOP_ATTEMPTS - GNSS_STOP_QUERY_TIMEOUT_MS;
    bool stopped = false;
    for (unsigned attempt = 1u; attempt <= GNSS_STOP_ATTEMPTS; attempt++)
    {
        at_result_t result = modem_at_simple("AT+CGPS=0", command_timeout_ms);
        bool on = true;
        bool queried = modem_gnss_query_power(&on, GNSS_STOP_QUERY_TIMEOUT_MS);
        if (queried && !on)
        {
            stopped = true; /* An ERROR or timeout can still accompany a completed stop. */
            break;
        }
        IVTS_LOGW(MODEM_TAG, "gnss stop attempt=%u result=%s power=%s", attempt, modem_gnss_result_name(result),
                  queried ? "on" : "unknown");
        if (attempt < GNSS_STOP_ATTEMPTS)
        {
            platform_delay_ms(GNSS_STOP_RETRY_WAIT_MS);
        }
    }
    if (!stopped)
    {
        /* Preserve the engine conservatively. The next demand must query and adopt it if still running. */
        s_gnss.on = true;
        s_gnss.state_known = false;
        s_gnss.try_power_at_ms = modem_now() + GNSS_RESTART_WAIT_MS;
        return false;
    }
    s_gnss.on = false;
    s_gnss.state_known = true;
    s_gnss.stopped_at_ms = modem_now();
    s_gnss.try_power_at_ms = s_gnss.stopped_at_ms + GNSS_RESTART_WAIT_MS;
    IVTS_LOGI(MODEM_TAG, "gnss power=off requested=%s", IVTS_LOG_YES(s_gnss.requested));
    s_gnss.fix_reported = false;
    s_gnss.no_fix_reads = 0;
    modem_gnss_emit_fix((ivts_gnss_t){0}, s_gnss.stopped_at_ms);
    return true;
}

bool modem_gnss_suspend(void)
{
    modem_gnss_request(false);
    return modem_gnss_stop(2500u);
}

/** @brief Read a bounded unsigned AT field and leave the delimiter for the caller. */
static bool modem_gnss_parse_mode_value(const char **field, unsigned max, unsigned *value)
{
    const char *p = *field + strspn(*field, " \t");
    if (*p < '0' || *p > '9')
    {
        return false;
    }
    unsigned n = 0;
    do
    {
        n = n * 10u + (unsigned)(*p++ - '0');
        if (n > max)
        {
            return false;
        }
    } while (*p >= '0' && *p <= '9');
    *field = p + strspn(p, " \t");
    *value = n;
    return true;
}

/** @brief Decode a parenthesized AT list, including inclusive ranges such as (1,3-5,15). */
static bool modem_gnss_parse_mode_set(const char **field, unsigned max, uint16_t *values)
{
    const char *p = *field + strspn(*field, " \t");
    if (*p != '(')
    {
        return false;
    }
    uint16_t set = 0;
    do
    {
        unsigned low, high;
        p++;
        if (!modem_gnss_parse_mode_value(&p, max, &low))
        {
            return false;
        }
        high = low;
        if (*p == '-')
        {
            p++;
            if (!modem_gnss_parse_mode_value(&p, max, &high) || high < low)
            {
                return false;
            }
        }
        for (unsigned n = low; n <= high; n++)
        {
            set |= (uint16_t)(1u << n);
        }
    } while (*p == ',');
    if (*p++ != ')')
    {
        return false;
    }
    *field = p + strspn(p, " \t");
    *values = set;
    return true;
}

bool modem_gnss_parse_constellations(const char *line, uint16_t *mode_values, uint16_t *dpo_values)
{
    if (line == NULL || mode_values == NULL || dpo_values == NULL || !at_has_prefix(line, GNSS_MODE_PREFIX))
    {
        return false;
    }
    const char *p = line + sizeof(GNSS_MODE_PREFIX) - 1u;
    uint16_t modes, dpo = 0;
    if (!modem_gnss_parse_mode_set(&p, GNSS_MODE_MAX, &modes))
    {
        return false;
    }
    if (*p == ',')
    {
        p++;
        if (!modem_gnss_parse_mode_set(&p, 1u, &dpo))
        {
            return false;
        }
    }
    if (*p != '\0')
    {
        return false;
    }
    *mode_values = modes;
    *dpo_values = dpo;
    return true;
}

/** @brief Read the current mask and optional DPO setting. Use -1 for an omitted DPO field. */
static bool modem_gnss_parse_current_mode(const char *line, unsigned *mode, int *dpo)
{
    if (!at_has_prefix(line, GNSS_MODE_PREFIX))
    {
        return false;
    }
    const char *p = line + sizeof(GNSS_MODE_PREFIX) - 1u;
    if (!modem_gnss_parse_mode_value(&p, GNSS_MODE_MAX, mode))
    {
        return false;
    }
    *dpo = -1;
    if (*p == ',')
    {
        unsigned value;
        p++;
        if (!modem_gnss_parse_mode_value(&p, 1u, &value))
        {
            return false;
        }
        *dpo = (int)value;
    }
    return *p == '\0';
}

/** @brief Prefer the advertised SIM7600 mask with most bits set and keep the current mask on a tie. */
static unsigned modem_gnss_select_constellations(uint16_t values, unsigned current)
{
    unsigned best = current;
    int score = -1;
    for (unsigned mode = 0; mode <= GNSS_MODE_MAX; mode++)
    {
        if ((values & (1u << mode)) == 0u)
        {
            continue;
        }
        int count = __builtin_popcount(mode);
        if (count > score || (count == score && mode == current))
        {
            best = mode;
            score = count;
        }
    }
    return best;
}

/** @brief While GNSS is confirmed off, try advertised settings once per power cycle. */
static void modem_gnss_configure_constellations(void)
{
    s_gnss.mode_checked = true;
    at_cmd_t query = {.text = "AT+CGNSSMODE=?", .capture = GNSS_MODE_PREFIX, .timeout_ms = GNSS_MODE_AT_TIMEOUT_MS};
    uint16_t modes, dpo_values;
    char supported[AT_RESP_MAX] = "unknown";
    bool parsed =
        modem_at(&query) == AT_RES_OK && modem_gnss_parse_constellations(modem_at_response(), &modes, &dpo_values);
    if (parsed)
    {
        const char *test = modem_at_response() + sizeof(GNSS_MODE_PREFIX) - 1u;
        (void)snprintf(supported, sizeof supported, "%s", test + strspn(test, " \t"));
    }

    query.text = "AT+CGNSSMODE?";
    unsigned current_mode;
    int current_dpo;
    char current[24] = "unknown";
    bool read = modem_at(&query) == AT_RES_OK &&
                modem_gnss_parse_current_mode(modem_at_response(), &current_mode, &current_dpo);
    if (read)
    {
        if (current_dpo < 0)
        {
            (void)snprintf(current, sizeof current, "%u", current_mode);
        }
        else
        {
            (void)snprintf(current, sizeof current, "%u,%d", current_mode, current_dpo);
        }
    }
    if (!parsed || !read)
    {
        IVTS_LOGI(MODEM_TAG, "gnss constellations supported=%s current=%s result=unavailable", supported, current);
        return;
    }

    /* Disabling DPO favors continuous tracking. An accepted setting takes effect after modem reboot. */
    int dpo = dpo_values == 0u ? -1 : (dpo_values & 1u) != 0u ? 0 : 1;
    const char *result = "unchanged";
    unsigned attempts = 0;
    unsigned mode = current_mode;
    while (modes != 0u && attempts < GNSS_MODE_MAX_ATTEMPTS)
    {
        mode = modem_gnss_select_constellations(modes, current_mode);
        if (mode == current_mode && (dpo < 0 || dpo == current_dpo))
        {
            break;
        }
        char command[40];
        if (dpo < 0)
        {
            (void)snprintf(command, sizeof command, "AT+CGNSSMODE=%u", mode);
        }
        else
        {
            (void)snprintf(command, sizeof command, "AT+CGNSSMODE=%u,%d", mode, dpo);
        }
        attempts++;
        at_result_t reply = modem_at_simple(command, GNSS_MODE_AT_TIMEOUT_MS);
        if (reply == AT_RES_OK)
        {
            result = "configured activation=reboot";
            break;
        }
        if (reply != AT_RES_ERROR)
        {
            result = "unconfirmed";
            break;
        }
        result = "rejected";
        modes &= (uint16_t)~(1u << mode);
    }
    IVTS_LOGI(MODEM_TAG, "gnss constellations supported=%s current=%s result=%s mask=%u attempts=%u", supported,
              current, result, mode, attempts);
}

/** @brief Give the modem clock trusted UTC when available for XTRA file validation. */
static void modem_gnss_seed_clock(void)
{
    if (!s_gnss.clock_attempted)
    {
        s_gnss.clock_attempted = modem_clock_sync() != IVTS_ERR_NOT_FOUND;
    }
}

void modem_gnss_setup_xtra(void)
{
    if (s_gnss.xtra == XTRA_UNTRIED)
    {
        modem_gnss_seed_clock();
        s_gnss.xtra = modem_at_simple("AT+CGPSXE=1", 1000u) == AT_RES_OK ? XTRA_ENABLE_AUTO : XTRA_UNAVAILABLE;
        if (s_gnss.xtra == XTRA_ENABLE_AUTO)
        {
            return;
        }
    }
    else if (s_gnss.xtra == XTRA_ENABLE_AUTO)
    {
        s_gnss.xtra = modem_at_simple("AT+CGPSXDAUTO=1", 1000u) == AT_RES_OK ? XTRA_READY : XTRA_UNAVAILABLE;
    }
    else
    {
        return;
    }
    IVTS_LOGI(MODEM_TAG, "gnss xtra result=%s", s_gnss.xtra == XTRA_READY ? "auto" : "unavailable");
}

/** @brief Query cached XTRA validity and reject missing, expired or implausible data. */
static bool modem_gnss_has_valid_xtra(void)
{
    if (s_gnss.xtra != XTRA_READY)
    {
        return false;
    }
    at_cmd_t query = {.text = "AT+CGPSXTRADATA?", .capture = "+CGPSXTRADATA:", .timeout_ms = 1000u};
    int32_t minutes;
    if (modem_at(&query) != AT_RES_OK || !at_field_int(modem_at_response(), 0, &minutes))
    {
        s_gnss.xtra = XTRA_UNAVAILABLE;
        IVTS_LOGI(MODEM_TAG, "gnss xtra validity=unavailable");
        return false;
    }
    return minutes > 0 && minutes <= 10080;
}

/** @brief Select a start using the age of a real fix and a confirmed stop on this powered module. */
static gnss_mode_t modem_gnss_select_mode(uint64_t now_ms)
{
    bool retained = s_gnss.stopped_at_ms != 0u && s_gnss.last_fix_at_ms != 0u;
    uint64_t age_ms = now_ms - s_gnss.last_fix_at_ms;
    if (retained && age_ms <= GNSS_HOT_MAX_AGE_MS)
    {
        return GNSS_HOT;
    }
    modem_gnss_seed_clock();
    if (modem_gnss_has_valid_xtra())
    {
        return GNSS_XTRA;
    }
    return retained && age_ms <= GNSS_WARM_MAX_AGE_MS ? GNSS_WARM : GNSS_COLD;
}

/** @brief Adopt an active engine, otherwise start once with the best available acquisition mode. */
static void modem_gnss_start(void)
{
    uint64_t started_at_ms = modem_now();
    bool xtra_pending = s_gnss.xtra < XTRA_READY;
    if (xtra_pending && started_at_ms < s_gnss.xtra_wait_until_ms)
    {
        return;
    }

    bool already_on = false;
    bool known = modem_gnss_query_power(&already_on, 1000u);
    if (known && !already_on && xtra_pending && s_gnss.xtra_wait_until_ms == 0u && s_gnss.stopped_at_ms == 0u &&
        modem_link_current_step() >= MODEM_LINK_STEP_SIM)
    {
        /* Budget the delay on the GNSS side. Broker bring-up never waits for assistance. */
        s_gnss.xtra_wait_until_ms = modem_now() + GNSS_XTRA_START_GRACE_MS;
        return;
    }
    if (known && !already_on && !s_gnss.mode_checked)
    {
        /* Keep optional setup out of the radio-stop deadline, including after adopting a running engine. */
        modem_gnss_configure_constellations();
    }
    started_at_ms = modem_now();
    gnss_mode_t mode = already_on ? GNSS_HOT : modem_gnss_select_mode(started_at_ms);
    if (!already_on)
    {
        bool automatic = mode == GNSS_WARM || mode == GNSS_XTRA || (mode == GNSS_COLD && s_gnss.xtra == XTRA_READY);
        const char *command = automatic ? "AT+CGPS=1,1" : mode == GNSS_HOT ? "AT+CGPSHOT" : "AT+CGPSCOLD";
        if (modem_at_simple(command, 5000u) != AT_RES_OK)
        {
            if (!modem_gnss_query_power(&already_on, 500u) || !already_on)
            {
                if (automatic || modem_at_simple("AT+CGPS=1,1", 5000u) != AT_RES_OK)
                {
                    s_gnss.try_power_at_ms = modem_now() + GNSS_RESTART_WAIT_MS;
                    return;
                }
                mode = mode == GNSS_HOT ? GNSS_WARM : GNSS_COLD;
            }
        }
    }
    s_gnss.state_known = true;
    s_gnss.on = true;
    s_gnss.mode = mode;
    s_gnss.started_at_ms = started_at_ms;
    s_gnss.fixed_this_session = false;
    s_gnss.fix_reported = false;
    s_gnss.no_fix_reads = 0;
    s_gnss.saw_duplicate = false;
    s_gnss.next_poll_at_ms = modem_now();
    IVTS_LOGI(MODEM_TAG, "gnss power=on requested=yes");
    IVTS_LOGI(MODEM_TAG, "gnss start mode=%s", k_mode_names[mode]);
}

/** @brief Combine slow and driving demand with known fast-query limitations. */
static uint32_t modem_gnss_get_poll_period(void)
{
    uint32_t slow_ms = (uint32_t)modem_config()->gnss_period_s * 1000u;
    if (slow_ms == 0u)
    {
        slow_ms = GNSS_SLOW_MIN_MS;
    }
    uint32_t driving_ms = s_gnss.driving_period_ms;
    if (driving_ms == 0u || driving_ms >= slow_ms)
    {
        return slow_ms;
    }
    if (driving_ms < GNSS_SLOW_MIN_MS && (s_gnss.fast_unsupported || s_gnss.fast_limited || s_gnss.fallback_only))
    {
        return GNSS_SLOW_MIN_MS;
    }
    return driving_ms;
}

/** @brief Limit the fast AT query budget to a quarter-period or its fixed ceiling. */
static uint32_t modem_gnss_get_fast_budget(uint32_t period_ms)
{
    uint32_t quarter_ms = period_ms / 4u;
    return quarter_ms < GNSS_FAST_AT_BUDGET_MS ? quarter_ms : GNSS_FAST_AT_BUDGET_MS;
}

void modem_gnss_limit_for_publish(uint64_t occupied_ms)
{
    uint32_t period_ms = modem_gnss_get_poll_period();
    if (!s_gnss.on || period_ms >= GNSS_SLOW_MIN_MS || occupied_ms <= period_ms - modem_gnss_get_fast_budget(period_ms))
    {
        return;
    }
    s_gnss.fast_limited = true;
    s_gnss.next_poll_at_ms = modem_now() + GNSS_SLOW_MIN_MS;
    IVTS_LOGI(MODEM_TAG, "gnss rate fallback=1hz mqtt_and_wait=%lums", (unsigned long)occupied_ms);
}

/** @brief Apply the documented 1/10 Hz NMEA rates. Fix-query cadence is checked independently. */
static void modem_gnss_apply_rate(void)
{
    bool fast = modem_gnss_get_poll_period() < GNSS_SLOW_MIN_MS;
    if (fast == s_gnss.fast_enabled || s_gnss.fast_unsupported)
    {
        return;
    }
    if (modem_at_simple(fast ? "AT+CGPSNMEARATE=1" : "AT+CGPSNMEARATE=0", 1000u) == AT_RES_OK)
    {
        s_gnss.fast_enabled = fast;
    }
    else
    {
        s_gnss.fast_unsupported = true;
        IVTS_LOGI(MODEM_TAG, "gnss rate result=unavailable");
    }
}

/** @brief Read multi-constellation GNSS data, falling back to GPS syntax when unsupported. */
static bool modem_gnss_read_fix(ivts_gnss_t *fix)
{
    if (!s_gnss.fallback_only)
    {
        at_cmd_t query = {.text = "AT+CGNSSINFO", .capture = "+CGNSSINFO:", .timeout_ms = 2000u};
        at_result_t result = modem_at(&query);
        if (result == AT_RES_OK && gnss_parse_cgnssinfo(modem_at_response(), fix) == IVTS_OK)
        {
            return true;
        }
        if (result == AT_RES_TIMEOUT)
        {
            return false;
        }
        if (result == AT_RES_ERROR)
        {
            s_gnss.fallback_only = true;
        }
    }
    at_cmd_t query = {.text = "AT+CGPSINFO", .capture = "+CGPSINFO:", .timeout_ms = 2000u};
    return modem_at(&query) == AT_RES_OK && gnss_parse_cgpsinfo(modem_at_response(), fix) == IVTS_OK;
}

/** @brief Publish a new fix or no-fix observation. Repeated UTC never refreshes position age. */
static void modem_gnss_publish_fix(ivts_gnss_t fix, uint64_t now_ms)
{
    if (fix.fix_valid)
    {
        s_gnss.no_fix_reads = 0;
        if (fix.ts_unix_ms != 0u && fix.ts_unix_ms == s_gnss.last_fix_unix_ms)
        {
            s_gnss.saw_duplicate = true;
            return;
        }
        if (s_gnss.fast_enabled &&
            (fix.ts_unix_ms == 0u || (s_gnss.saw_duplicate && fix.ts_unix_ms > s_gnss.last_fix_unix_ms &&
                                      fix.ts_unix_ms - s_gnss.last_fix_unix_ms >= GNSS_SLOW_MIN_MS)))
        {
            s_gnss.fast_limited = true;
        }
        s_gnss.saw_duplicate = false;
        s_gnss.last_fix_unix_ms = fix.ts_unix_ms;
        s_gnss.last_fix_at_ms = now_ms;
        s_gnss.fix_reported = true;
        if (!s_gnss.fixed_this_session)
        {
            uint64_t ttff_ms = now_ms - s_gnss.started_at_ms;
            s_gnss.fixed_this_session = true;
            IVTS_LOGI(MODEM_TAG, "gnss ttff=%lu.%lus mode=%s sats=%u", (unsigned long)(ttff_ms / 1000u),
                      (unsigned long)(ttff_ms % 1000u / 100u), k_mode_names[s_gnss.mode], (unsigned)fix.sats);
        }
    }
    else
    {
        if (!s_gnss.fix_reported)
        {
            return;
        }
        if (++s_gnss.no_fix_reads < GNSS_LOSS_READS && now_ms - s_gnss.last_fix_at_ms < GNSS_LOSS_AGE_MS)
        {
            return;
        }
        s_gnss.fix_reported = false;
    }
    modem_gnss_emit_fix(fix, now_ms);
}

void modem_gnss_step(void)
{
    if (s_gnss.requested != s_gnss.on || (s_gnss.requested && !s_gnss.state_known))
    {
        if (modem_now() < s_gnss.try_power_at_ms)
        {
            return;
        }
        if (s_gnss.requested)
        {
            modem_gnss_start();
        }
        else if (!modem_gnss_stop(5000u))
        {
            s_gnss.try_power_at_ms = modem_now() + GNSS_RESTART_WAIT_MS;
        }
        return;
    }
    if (!s_gnss.on)
    {
        return;
    }
    modem_gnss_apply_rate();
    uint64_t start_at_ms = modem_now();
    if (start_at_ms < s_gnss.next_poll_at_ms)
    {
        return;
    }

    uint32_t period_ms = modem_gnss_get_poll_period();
    ivts_gnss_t fix;
    bool ok = modem_gnss_read_fix(&fix);
    uint64_t now_ms = modem_now();
    bool was_limited = s_gnss.fast_limited;
    if (period_ms < GNSS_SLOW_MIN_MS && now_ms - start_at_ms > modem_gnss_get_fast_budget(period_ms))
    {
        s_gnss.fast_limited = true;
    }
    if (ok)
    {
        IVTS_LOGD(MODEM_TAG, "gnss read fix=%s sats=%u speed=%u.%ukm/h", IVTS_LOG_YES(fix.fix_valid), fix.sats,
                  (unsigned)(fix.speed_cm_s * 36u / 1000u), (unsigned)(fix.speed_cm_s * 36u / 100u % 10u));
        modem_gnss_publish_fix(fix, now_ms);
    }
    else
    {
        s_gnss.no_fix_reads = 0;
        IVTS_LOGD(MODEM_TAG, "gnss read result=fail");
    }
    if (!was_limited && s_gnss.fast_limited)
    {
        IVTS_LOGI(MODEM_TAG, "gnss rate fallback=1hz query=%lums", (unsigned long)(now_ms - start_at_ms));
    }

    uint32_t next_period_ms = modem_gnss_get_poll_period();
    /* Keep phase when possible, skip missed polls and never queue historical queries. */
    s_gnss.next_poll_at_ms = next_period_ms == period_ms
                                 ? now_ms + period_ms - (now_ms - s_gnss.next_poll_at_ms) % period_ms
                                 : now_ms + next_period_ms;
    if (s_gnss.next_poll_at_ms - now_ms < next_period_ms / 2u)
    {
        s_gnss.next_poll_at_ms += next_period_ms;
    }
}

#define MAX_FIELDS 20u /**< Maximum number of CSV field pointers stored by the parser. */

/** @brief Split writable CSV in place. Adjacent delimiters produce empty fields. */
static unsigned split(char *s, char *f[], unsigned max)
{
    unsigned n = 0;
    f[n++] = s;
    for (; *s != '\0' && n < max; s++)
    {
        if (*s == ',')
        {
            *s = '\0';
            f[n++] = s + 1;
        }
    }
    return n;
}

/** @brief Convert an unsigned decimal to fixed point, truncating extra fractional digits.
 * The integer-part bound keeps current callers' scaled results within uint64_t. */
static ivts_err_t parse_fixed(const char *s, unsigned scale, uint64_t *out)
{
    uint64_t ip = 0, fp = 0;
    unsigned fd = 0;
    if (*s < '0' || *s > '9')
    {
        return IVTS_ERR_INVALID_ARG;
    }
    while (*s >= '0' && *s <= '9')
    {
        ip = ip * 10u + (uint64_t)(*s++ - '0');
        if (ip > 100000000u)
        {
            return IVTS_ERR_INVALID_ARG;
        }
    }
    if (*s == '.')
    {
        s++;
        while (*s >= '0' && *s <= '9')
        {
            if (fd < scale)
            {
                fp = fp * 10u + (uint64_t)(*s - '0');
                fd++;
            }
            s++;
        }
    }
    if (*s != '\0')
    {
        return IVTS_ERR_INVALID_ARG;
    }
    while (fd < scale)
    {
        fp *= 10u;
        fd++;
    }
    uint64_t mul = 1;
    for (unsigned i = 0; i < scale; i++)
    {
        mul *= 10u;
    }
    *out = ip * mul + fp;
    return IVTS_OK;
}

ivts_err_t gnss_nmea_to_e7(const char *ddmm, char hemi, int32_t *out)
{
    uint64_t v; /* NMEA degrees and minutes scaled by 10^6. */
    if (ddmm == NULL || out == NULL || parse_fixed(ddmm, 6, &v) != IVTS_OK)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    uint64_t deg = v / 100000000u; /* Degree component from the leading two or three digits. */
    uint64_t min_u = v % 100000000u; /* Minute component scaled by 10^6. */
    if (min_u >= 60000000u)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    /* Convert scaled minutes to degrees times 10^7, rounding to the nearest integer. */
    uint64_t e7 = deg * 10000000u + (min_u * 10u + 30u) / 60u;
    bool lat = (hemi == 'N' || hemi == 'S');
    if (!lat && hemi != 'E' && hemi != 'W')
    {
        return IVTS_ERR_INVALID_ARG;
    }
    if (e7 > (lat ? 900000000u : 1800000000u))
    {
        return IVTS_ERR_INVALID_ARG;
    }
    *out = (hemi == 'S' || hemi == 'W') ? -(int32_t)e7 : (int32_t)e7;
    return IVTS_OK;
}

/** @brief Decode two decimal digits validated by the caller. */
static int two(const char *s) { return (s[0] - '0') * 10 + (s[1] - '0'); }

/** @brief Check the first @p n characters for decimal digits after the caller checks the length. */
static bool digits(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        if (s[i] < '0' || s[i] > '9')
        {
            return false;
        }
    }
    return true;
}

ivts_err_t gnss_datetime_to_unix_ms(const char *ddmmyy, const char *hhmmss, uint64_t *out)
{
    if (ddmmyy == NULL || hhmmss == NULL || out == NULL || strlen(ddmmyy) != 6u || strlen(hhmmss) < 6u ||
        !digits(ddmmyy, 6) || !digits(hhmmss, 6))
    {
        return IVTS_ERR_INVALID_ARG;
    }
    ivts_civil_t c = {
        .year = (uint16_t)(2000 + two(ddmmyy + 4)),
        .month = (uint8_t)two(ddmmyy + 2),
        .day = (uint8_t)two(ddmmyy),
        .hour = (uint8_t)two(hhmmss),
        .min = (uint8_t)two(hhmmss + 2),
        .sec = (uint8_t)two(hhmmss + 4),
        .ms = 0,
    };
    if (hhmmss[6] == '.')
    { /* Use up to three fractional digits. */
        unsigned mul = 100, ms = 0;
        for (const char *p = hhmmss + 7; *p >= '0' && *p <= '9' && mul > 0u; p++, mul /= 10u)
        {
            ms += (unsigned)(*p - '0') * mul;
        }
        c.ms = (uint16_t)ms;
    }
    return ivts_civil_to_unix_ms(&c, out);
}

/** @brief Decode the shared coordinate, UTC, speed and course fields.
 * The record includes an altitude column that this parser skips. Optional values can stay zero. */
static ivts_err_t fill_common(char *f[], unsigned i, unsigned n, ivts_gnss_t *g)
{
    if (i + 9u > n)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    if (gnss_nmea_to_e7(f[i], f[i + 1][0], &g->lat_e7) != IVTS_OK ||
        gnss_nmea_to_e7(f[i + 2], f[i + 3][0], &g->lon_e7) != IVTS_OK)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    if (f[i + 1][0] != 'N' && f[i + 1][0] != 'S')
    {
        return IVTS_ERR_INVALID_ARG;
    }
    if (f[i + 3][0] != 'E' && f[i + 3][0] != 'W')
    {
        return IVTS_ERR_INVALID_ARG;
    }
    uint64_t ts = 0;
    if (gnss_datetime_to_unix_ms(f[i + 4], f[i + 5], &ts) == IVTS_OK)
    {
        g->ts_unix_ms = ts;
    }
    uint64_t v;
    if (f[i + 7][0] != '\0' && parse_fixed(f[i + 7], 3, &v) == IVTS_OK)
    {
        /* Convert milliknots to cm/s using 514444 / 10^7. */
        uint64_t cms = (v * 514444u + 5000000u) / 10000000u;
        g->speed_cm_s = (cms > UINT16_MAX) ? UINT16_MAX : (uint16_t)cms;
    }
    if (f[i + 8][0] != '\0' && parse_fixed(f[i + 8], 1, &v) == IVTS_OK && v < 3600u)
    {
        g->course_deg_x10 = (uint16_t)v;
    }
    g->fix_valid = true;
    return IVTS_OK;
}

/** @brief Validate framing and split a writable copy so the AT response remains intact. */
static ivts_err_t prepare(const char *line, const char *prefix, char *buf, size_t cap, char *f[], unsigned *n,
                          ivts_gnss_t *out)
{
    if (line == NULL || out == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    size_t pl = strlen(prefix);
    if (strncmp(line, prefix, pl) != 0)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    const char *s = line + pl;
    while (*s == ' ')
    {
        s++;
    }
    if (strlen(s) >= cap)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    strcpy(buf, s);
    memset(out, 0, sizeof(*out));
    *n = split(buf, f, MAX_FIELDS);
    return IVTS_OK;
}

ivts_err_t gnss_parse_cgnssinfo(const char *line, ivts_gnss_t *out)
{
    char buf[160];
    char *f[MAX_FIELDS];
    unsigned n;
    ivts_err_t e = prepare(line, "+CGNSSINFO:", buf, sizeof buf, f, &n, out);
    if (e != IVTS_OK)
    {
        return e;
    }
    out->src = IVTS_GNSS_SRC_FULL;
    if (f[0][0] == '\0')
    {
        return IVTS_OK;
    } /* The module reported no fix. */

    /*
     * Locate latitude using the N/S and E/W markers. Some SIM7600 firmware
     * includes additional satellite constellation fields before the
     * coordinates.
     */
    unsigned lat = 0;
    for (unsigned i = 1; i + 3u < n; i++)
    {
        char h1 = f[i + 1][0], h2 = f[i + 3][0];
        if ((h1 == 'N' || h1 == 'S') && f[i + 1][1] == '\0' && (h2 == 'E' || h2 == 'W') && f[i + 3][1] == '\0')
        {
            lat = i;
            break;
        }
    }
    if (lat < 2u)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    unsigned sats = 0;
    /* Satellite counts start after the mode and end before latitude. */
    for (unsigned i = 1; i < lat; i++)
    {
        uint64_t v;
        if (f[i][0] != '\0' && parse_fixed(f[i], 0, &v) == IVTS_OK)
        {
            sats += (unsigned)v;
        }
    }
    out->sats = (uint8_t)(sats > 255u ? 255u : sats);
    return fill_common(f, lat, n, out);
}

ivts_err_t gnss_parse_cgpsinfo(const char *line, ivts_gnss_t *out)
{
    char buf[160];
    char *f[MAX_FIELDS];
    unsigned n;
    ivts_err_t e = prepare(line, "+CGPSINFO:", buf, sizeof buf, f, &n, out);
    if (e != IVTS_OK)
    {
        return e;
    }
    out->src = IVTS_GNSS_SRC_APPROX; /* This fallback format reports no satellite count. */
    if (f[0][0] == '\0')
    {
        return IVTS_OK;
    }
    return fill_common(f, 0, n, out);
}
