/**
 * @file config_patch_fixture.c
 * @brief Check strict local patches and their application effects against real JSON codecs.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ivts_core/model/config_patch.h"

static ivts_config_t s_base;
static ivts_config_t s_candidate;
static bool s_reboot;
static bool s_obd;

static const char *apply(const char *json, bool locked)
{
    ivts_jtok_t tokens[96];
    int count = ivts_json_parse(json, strlen(json), tokens, 96u, 4u);
    assert(count > 0);
    ivts_json_obj_t patch = {json, tokens, count, 0};
    ivts_config_t original = s_base;
    const char *result = ivts_config_patch(&s_base, &patch, locked, &s_candidate, &s_reboot, &s_obd);
    /* Rejected partial edits never change the source consumed by modem, runtime or storage. */
    assert(memcmp(&s_base, &original, sizeof s_base) == 0);
    return result;
}

static void rejected(const char *json, const char *reason)
{
    const char *result = apply(json, true);
    assert(result != NULL);
    if (reason != NULL)
    {
        assert(strcmp(result, reason) == 0);
    }
}

static void setup(void)
{
    ivts_config_defaults(&s_base);
    strcpy(s_base.device_id, "fixture-1");
    strcpy(s_base.auth_token, "fixture-auth");
    strcpy(s_base.mqtt_host, "broker.example");
    strcpy(s_base.mqtt_username, "fixture-user");
    strcpy(s_base.mqtt_password, "fixture-password");
    strcpy(s_base.apn, "internet");
    s_base.mqtt_port = 8883u;
    assert(ivts_config_validate(&s_base, NULL, 0) == 0u);
    memset(&s_candidate, 0xa5, sizeof s_candidate);
    s_reboot = true;
    s_obd = true;
}

static void unknown_and_duplicate(void)
{
    rejected("{\"unknown\":1}", "unknown_field");
    rejected("{\"heartbeat_interval_s\":300,\"unknown\":1}", "unknown_field");
    rejected("{\"heartbeat_interval_s\":300,\"heartbeat_interval_s\":400}", "duplicate_field");
    rejected("{\"heartbeat_interval_s\":300,\"heartbeat_interval_s\":300}", "duplicate_field");
    rejected("{\"clear_mqtt_password\":true,\"clear_mqtt_password\":false}", "duplicate_field");
    rejected("{\"tracking_interval_s\":1}", "unknown_field");
    rejected("{\"command_subscribe_enabled\":false}", "unknown_field");
}

static void escaped_keys(void)
{
    rejected("{\"mqtt\\u005fhost\":\"new.example\"}", "field_name");
    rejected("{\"mqtt_host\":\"new.example\",\"mqtt\\u005fhost\":\"other.example\"}", "field_name");
    rejected("{\"mqtt_host\\u0000suffix\":\"new.example\"}", "field_name");
    rejected("{\"mqtt_host\\n\":\"new.example\"}", "field_name");
}

static void strict_types(void)
{
    rejected("{\"heartbeat_interval_s\":\"300\"}", "heartbeat_interval_s");
    rejected("{\"heartbeat_interval_s\":300.0}", "heartbeat_interval_s");
    rejected("{\"heartbeat_interval_s\":3e2}", "heartbeat_interval_s");
    rejected("{\"heartbeat_interval_s\":-1}", "heartbeat_interval_s");
    rejected("{\"heartbeat_interval_s\":null}", "heartbeat_interval_s");
    rejected("{\"heartbeat_interval_s\":true}", "heartbeat_interval_s");
    rejected("{\"heartbeat_interval_s\":{\"nested\":300}}", "heartbeat_interval_s");
    rejected("{\"heartbeat_interval_s\":[300]}", "heartbeat_interval_s");
    rejected("{\"sleep_enabled\":1}", "sleep_enabled");
    rejected("{\"sleep_enabled\":\"true\"}", "sleep_enabled");
    rejected("{\"sleep_enabled\":null}", "sleep_enabled");
    rejected("{\"clear_mqtt_password\":\"true\"}", "clear_mqtt_password");
    rejected("{\"mqtt_host\":123}", "mqtt_host");
    rejected("{\"mqtt_password\":false}", "mqtt_password");
    rejected("{\"auth_token\":null}", "auth_token");
}

static void numeric_ranges(void)
{
    rejected("{\"mqtt_port\":65536}", "mqtt_port");
    rejected("{\"mqtt_port\":4294967296}", "mqtt_port");
    rejected("{\"tracking_interval_ms\":184467440737095516160000000000000000000}", "tracking_interval_ms");
    rejected("{\"tracking_interval_ms\":4294967296}", "tracking_interval_ms");
    rejected("{\"tracking_interval_ms\":199}", "invalid_config");
    rejected("{\"tracking_interval_ms\":3600001}", "invalid_config");
    rejected("{\"mqtt_port\":0}", "invalid_config");
    rejected("{\"heartbeat_interval_s\":59}", "invalid_config");
    rejected("{\"heartbeat_interval_s\":65536}", "heartbeat_interval_s");
    rejected("{\"ignition_off_hold_ms\":999}", "invalid_config");
    rejected("{\"ignition_adc_threshold_mv\":15001}", "invalid_config");
    assert(apply("{\"tracking_interval_ms\":200,\"heartbeat_interval_s\":60}", true) == NULL);
    assert(s_candidate.tracking_interval_ms == 200u && s_candidate.tracking_source == IVTS_TRACKING_CONFIG);
    assert(!s_reboot && !s_obd);
    assert(apply("{\"tracking_interval_ms\":3600000,\"heartbeat_interval_s\":65535}", true) == NULL);
    assert(s_candidate.tracking_interval_ms == 3600000u && s_candidate.heartbeat_interval_s == 65535u);
}

static void secret_preservation(void)
{
    assert(apply("{\"auth_token\":\"\",\"mqtt_password\":\"\"}", true) == NULL);
    assert(strcmp(s_candidate.auth_token, s_base.auth_token) == 0);
    assert(strcmp(s_candidate.mqtt_password, s_base.mqtt_password) == 0);
    assert(!s_reboot && !s_obd);
    assert(apply("{\"clear_mqtt_password\":false}", true) == NULL);
    assert(strcmp(s_candidate.mqtt_password, s_base.mqtt_password) == 0 && !s_reboot);
    assert(apply("{\"clear_mqtt_password\":true}", true) == NULL);
    assert(s_candidate.mqtt_password[0] == '\0' && s_reboot && !s_obd);
    assert(apply("{\"mqtt_password\":\"\",\"clear_mqtt_password\":true}", true) == NULL);
    assert(s_candidate.mqtt_password[0] == '\0' && s_reboot);
    rejected("{\"mqtt_password\":\"new\",\"clear_mqtt_password\":true}", "clear_mqtt_password");
    rejected("{\"clear_mqtt_password\":true,\"mqtt_password\":\"new\"}", "clear_mqtt_password");
    assert(apply("{\"auth_token\":\"replacement-token\"}", true) == NULL);
    assert(strcmp(s_candidate.auth_token, "replacement-token") == 0 && s_reboot);
    s_base.auth_token[0] = '\0';
    rejected("{\"auth_token\":\"\"}", "invalid_config");
}

static void locked_identity(void)
{
    rejected("{\"device_id\":\"different-device\"}", "identity_locked");
    assert(apply("{\"device_id\":\"fixture-1\"}", true) == NULL && !s_reboot);
    /* Existing valid short IDs remain operable; new provisioning uses the cloud-compatible profile. */
    strcpy(s_base.device_id, "a");
    assert(apply("{\"heartbeat_interval_s\":300}", true) == NULL);
    assert(strcmp(s_candidate.device_id, "a") == 0);
}

static void initial_identity(void)
{
    static const char *const invalid[] = {
        "{\"device_id\":\"ab\"}",       "{\"device_id\":\"\"}",         "{\"device_id\":\"123456789012345678901234\"}",
        "{\"device_id\":\"bad.name\"}", "{\"device_id\":\"bad name\"}", "{\"device_id\":\"bad/name\"}",
        "{\"device_id\":\"bad+name\"}",
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++)
    {
        const char *error = apply(invalid[i], false);
        assert(error != NULL && strcmp(error, "device_id") == 0);
    }
    assert(apply("{\"device_id\":\"Ab_\"}", false) == NULL && s_reboot);
    assert(apply("{\"device_id\":\"12345678901234567890123\"}", false) == NULL && s_reboot);
    ivts_config_defaults(&s_base);
    assert(apply("{\"device_id\":\"new-unit\",\"auth_token\":\"new-token\",\"mqtt_host\":\"broker.example\","
                 "\"mqtt_port\":8883,\"apn\":\"internet\"}",
                 false) == NULL);
    assert(strcmp(s_candidate.device_id, "new-unit") == 0 && s_reboot && !s_obd);
}

static void effect_classification(void)
{
    static const char *const reboot[] = {
        "{\"mqtt_host\":\"other.example\"}", "{\"mqtt_port\":1883}",          "{\"apn\":\"other\"}",
        "{\"mqtt_username\":\"other\"}",     "{\"mqtt_password\":\"other\"}", "{\"auth_token\":\"other\"}",
    };
    for (size_t i = 0; i < sizeof reboot / sizeof reboot[0]; i++)
    {
        assert(apply(reboot[i], true) == NULL && s_reboot && !s_obd);
    }
    assert(apply("{\"obd_ble_addr\":\"AA:BB:CC:DD:EE:FF\"}", true) == NULL);
    assert(s_obd && !s_reboot);
    assert(apply("{\"mqtt_host\":\"other.example\",\"obd_ble_addr\":\"AA:BB:CC:DD:EE:FF\"}", true) == NULL);
    assert(s_obd && s_reboot);
    assert(apply("{\"tracking_interval_ms\":250,\"heartbeat_interval_s\":600,\"alarm_interval_s\":2,"
                 "\"ignition_off_hold_ms\":2000,\"alarm_timeout_s\":60,\"ota_min_battery_mv\":3900,"
                 "\"ignition_adc_threshold_mv\":12500,\"sleep_enabled\":false,\"imu_wakeup_enabled\":false}",
                 true) == NULL);
    assert(!s_reboot && !s_obd && s_candidate.tracking_interval_ms == 250u);
    assert(!s_candidate.sleep_enabled && !s_candidate.imu_wakeup_enabled);
    assert(apply("{\"mqtt_host\":\"broker.example\"}", true) == NULL && !s_reboot && !s_obd);
}

static void string_validation(void)
{
    char json[256];
    char long_text[129];
    memset(long_text, 'x', sizeof long_text - 1u);
    long_text[sizeof long_text - 1u] = '\0';
    (void)snprintf(json, sizeof json, "{\"auth_token\":\"%s\"}", long_text);
    rejected(json, "auth_token");
    long_text[64] = '\0';
    (void)snprintf(json, sizeof json, "{\"mqtt_host\":\"%s\"}", long_text);
    rejected(json, "mqtt_host");
    (void)snprintf(json, sizeof json, "{\"mqtt_password\":\"%s\"}", long_text);
    rejected(json, "mqtt_password");
    rejected("{\"mqtt_host\":\"bad\\\"host\"}", "invalid_config");
    rejected("{\"apn\":\"bad\\napn\"}", "invalid_config");
    rejected("{\"mqtt_password\":\"bad\\\\password\"}", "invalid_config");
    rejected("{\"mqtt_host\":\"\"}", "invalid_config");
    rejected("{\"obd_ble_addr\":\"AA:BB:CC:DD:EE\"}", "invalid_config");
    assert(apply("{\"obd_ble_addr\":\"\"}", true) == NULL && !s_obd);
    assert(apply("{\"mqtt_host\":\"new\\u002eexample\"}", true) == NULL);
    assert(strcmp(s_candidate.mqtt_host, "new.example") == 0);
}

static void invalid_views(void)
{
    rejected("{}", "config");
    rejected("[]", "config");
    rejected("null", "config");
    ivts_jtok_t tokens[8];
    static const char text[] = "{\"sleep_enabled\":true}";
    int count = ivts_json_parse(text, sizeof text - 1u, tokens, 8u, 2u);
    assert(count > 0);
    ivts_json_obj_t patch = {text, tokens, count, 0};
    assert(ivts_config_patch(NULL, &patch, true, &s_candidate, &s_reboot, &s_obd) != NULL);
    assert(ivts_config_patch(&s_base, NULL, true, &s_candidate, &s_reboot, &s_obd) != NULL);
    assert(ivts_config_patch(&s_base, &patch, true, NULL, &s_reboot, &s_obd) != NULL);
    patch.index = count;
    assert(ivts_config_patch(&s_base, &patch, true, &s_candidate, &s_reboot, &s_obd) != NULL);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    setup();
    const char *name = argv[1];
    if (strcmp(name, "unknown_duplicate") == 0)
    {
        unknown_and_duplicate();
    }
    else if (strcmp(name, "escaped_keys") == 0)
    {
        escaped_keys();
    }
    else if (strcmp(name, "strict_types") == 0)
    {
        strict_types();
    }
    else if (strcmp(name, "numeric_ranges") == 0)
    {
        numeric_ranges();
    }
    else if (strcmp(name, "secrets") == 0)
    {
        secret_preservation();
    }
    else if (strcmp(name, "locked_identity") == 0)
    {
        locked_identity();
    }
    else if (strcmp(name, "initial_identity") == 0)
    {
        initial_identity();
    }
    else if (strcmp(name, "effects") == 0)
    {
        effect_classification();
    }
    else if (strcmp(name, "strings") == 0)
    {
        string_validation();
    }
    else if (strcmp(name, "invalid_views") == 0)
    {
        invalid_views();
    }
    else
    {
        assert(!"unknown fixture case");
    }
    printf("config patch: %s passed\n", name);
    return 0;
}
