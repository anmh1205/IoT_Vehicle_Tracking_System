/**
 * @file src/mqtt/mqtt_session.c
 * @brief SIM7600 MQTT connection, subscription and shared TLS configuration.
 *
 * The link service calls MQTT setup and the task calls disconnect on shutdown.
 * The modem task serializes all commands, including HTTPS use of the TLS configurator.
 * The module holds session and certificate state. The link service owns retry scheduling.
 */
#include "mqtt/mqtt.h"
#include "modem_internal.h"
#include "services/services.h"
#include "at/at.h"
#include "platform/log.h"
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"

#define KEEPALIVE_S 60 /**< MQTT keepalive in seconds. The modem supports 60 through 64800 seconds. */

/** @brief Accept formatting only when a nonempty result fits with its terminator. */
static bool fmt_ok(int n, size_t cap) { return n > 0 && (size_t)n < cap; }

/** @brief Subscribe to the command topic at QoS 1 and require modem confirmation. */
static bool sub_commands(void)
{
    char cmd[40];
    size_t tl = strlen(modem_command_topic());
    snprintf(cmd, sizeof cmd, "AT+CMQTTSUB=0,%u,1", (unsigned)tl);
    at_cmd_t c = {.text = cmd,
                  .data = (const uint8_t *)modem_command_topic(),
                  .data_len = tl,
                  .final_prefix = "+CMQTTSUB:",
                  .final_err_field = 2,
                  .timeout_ms = 15000,
                  .require_ok = true};
    return modem_at(&c) == AT_RES_OK;
}

/** @brief Await the stale client's asynchronous disconnect and service stop results. Modem task. */
static void modem_mqtt_cleanup_stale_service(uint32_t generation)
{
    at_cmd_t disconnect = {.text = "AT+CMQTTDISC=0,60",
                           .final_prefix = "+CMQTTDISC:",
                           .final_err_field = 2,
                           .require_ok = true,
                           .timeout_ms = 5000u};
    (void)modem_at(&disconnect);
    if (generation != modem_link_get_generation())
    {
        return;
    }
    (void)modem_at_simple("AT+CMQTTREL=0", 3000u);
    if (generation != modem_link_get_generation())
    {
        return;
    }
    at_cmd_t stop = {.text = "AT+CMQTTSTOP",
                     .final_prefix = "+CMQTTSTOP:",
                     .final_err_field = 1,
                     .require_ok = true,
                     .timeout_ms = 5000u};
    (void)modem_at(&stop);
}

/** @brief Start MQTT and optionally clean up one stale service before retrying. */
static bool modem_mqtt_start_service(bool retry_stale)
{
    /* The SIM7600 can send the START result before or after terminal OK or ERROR. */
    at_cmd_t c = {.text = "AT+CMQTTSTART",
                  .final_prefix = "+CMQTTSTART:",
                  .final_err_field = 1,
                  .timeout_ms = 12000,
                  .error_final_wait_ms = 250u,
                  .require_ok = true};
    uint32_t generation = modem_link_get_generation();
    at_result_t r = modem_at(&c);
    if (r == AT_RES_OK)
    {
        return true;
    }
    if (generation != modem_link_get_generation())
    {
        return false;
    }
    int32_t code;
    bool already_started =
        at_has_prefix(modem_at_response(), "+CMQTTSTART:") && at_field_int(modem_at_response(), 0, &code) && code == 23;
    modem_mqtt_cleanup_stale_service(generation);
    if (!retry_stale || !already_started || generation != modem_link_get_generation())
    {
        return false;
    }
    IVTS_LOGI(MODEM_TAG, "mqtt start recovery=stale_service");
    return modem_at(&c) == AT_RES_OK;
}

/** @brief Release the acquired client if binding its TLS context fails. */
static bool mqtt_acquire_client(bool tls)
{
    const modem_cfg_t *cfg = modem_config();
    char cmd[256];
    if (tls && !modem_tls_configure(0))
    {
        return false;
    }
    if (!fmt_ok(snprintf(cmd, sizeof cmd, "AT+CMQTTACCQ=0,\"%s\",%u,4", cfg->client_id, tls ? 1u : 0u), sizeof cmd) ||
        modem_at_simple(cmd, 5000) != AT_RES_OK)
    {
        return false;
    }
    if (tls && modem_at_simple("AT+CMQTTSSLCFG=0,0", 3000) != AT_RES_OK)
    {
        (void)modem_at_simple("AT+CMQTTREL=0", 3000);
        return false;
    }
    return true;
}

bool modem_mqtt_format_connect_cmd(char *cmd, size_t cap, const modem_cfg_t *cfg, bool tls)
{
    int k;
    unsigned port = tls ? 8883u : cfg->mqtt_port;
    if (cfg->mqtt_user[0] != '\0')
    {
        k = snprintf(cmd, cap, "AT+CMQTTCONNECT=0,\"tcp://%s:%u\",%d,0,\"%s\",\"%s\"", cfg->mqtt_host, port,
                     KEEPALIVE_S, cfg->mqtt_user, cfg->mqtt_pass);
    }
    else
    {
        k = snprintf(cmd, cap, "AT+CMQTTCONNECT=0,\"tcp://%s:%u\",%d,0", cfg->mqtt_host, port, KEEPALIVE_S);
    }
    return fmt_ok(k, cap);
}

/** @brief Request the configured persistent broker session and await modem confirmation. */
static bool mqtt_connect(bool tls)
{
    char cmd[256];
    /*
     * Request a persistent session so the broker can retain subscriptions and
     * queued QoS 1 commands while the device is offline.
     */
    if (!modem_mqtt_format_connect_cmd(cmd, sizeof cmd, modem_config(), tls))
    {
        return false;
    }
    at_cmd_t c = {.text = cmd,
                  .final_prefix = "+CMQTTCONNECT:",
                  .final_err_field = 2,
                  .timeout_ms = 35000,
                  .redact = modem_config()->mqtt_user[0] != '\0',
                  .require_ok = true};
    return modem_at(&c) == AT_RES_OK;
}

/** @brief Subscribe to commands when enabled, otherwise accept setup without a subscription. */
static bool mqtt_subscribe(void) { return !modem_config()->command_subscribe_enabled || sub_commands(); }

bool modem_mqtt_step(modem_link_step_t step, bool retry_stale)
{
    bool tls = modem_config()->use_tls;
    switch (step)
    {
    case MODEM_LINK_STEP_MQTT_START:
        return modem_mqtt_start_service(retry_stale);
    case MODEM_LINK_STEP_MQTT_ACQ:
        return mqtt_acquire_client(tls);
    case MODEM_LINK_STEP_MQTT_CONN:
        return mqtt_connect(tls);
    case MODEM_LINK_STEP_MQTT_SUB:
        return mqtt_subscribe();
    default:
        return false;
    }
}

void modem_mqtt_disconnect(uint32_t timeout_ms)
{
    if (modem_link_current_step() >= MODEM_LINK_STEP_MQTT_CONN)
    {
        (void)modem_at_simple("AT+CMQTTDISC=0,60", timeout_ms);
    }
}

/** @brief Apply the fixed TLS version, authentication, clock, SNI and timeout settings. */
static bool apply_ssl_settings(unsigned index)
{
    char cmd[180];
    /** @brief Immutable SIM7600 TLS parameter table. */
    static const struct
    {
        const char *key; /**< SSL parameter name.
     */
        unsigned value; /**< Modem setting. */
    } settings[] = {
        {"sslversion", 3}, {"authmode", 1}, {"ignorelocaltime", 0}, {"enableSNI", 1}, {"negotiatetime", 30},
    };
    for (size_t i = 0; i < sizeof settings / sizeof settings[0]; i++)
    {
        int n = snprintf(cmd, sizeof cmd, "AT+CSSLCFG=\"%s\",%u,%u", settings[i].key, index, settings[i].value);
        if (n <= 0 || (size_t)n >= sizeof cmd || modem_at_simple(cmd, 3000) != AT_RES_OK)
        {
            return false;
        }
    }
    return true;
}

/** @brief Validate and bind the configured modem CA certificate filename. */
static bool set_ca_cert(unsigned index)
{
    char cmd[180];
    static const char ca[] = CONFIG_IVTS_MODEM_CA_CERT;
    if (ca[0] == '\0' || strpbrk(ca, "\"\\\r\n") != NULL)
    {
        return false;
    }
    int n = snprintf(cmd, sizeof cmd, "AT+CSSLCFG=\"cacert\",%u,\"%s\"", index, ca);
    return n > 0 && (size_t)n < sizeof cmd && modem_at_simple(cmd, 3000) == AT_RES_OK;
}

bool modem_tls_configure(unsigned index)
{
    (void)modem_clock_sync();
    return apply_ssl_settings(index) && set_ca_cert(index);
}
