/**
 * @file src/portal_task.c
 * @brief SoftAP lifecycle, local HTTP authentication and copied app mailbox.
 *
 * The app owns lifecycle and consumes requests. The single HTTP worker owns
 * auth state and waits at most two seconds for a copied reply. DNS owns its
 * socket until it acknowledges shutdown. No app configuration is read here.
 */
#include "config_portal/config_portal.h"
#include "portal_dns.h"
#include "portal_security.h"
#include <stdatomic.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "ivts_core/payload/json_fields.h"
#include "platform/platform.h"

#define PORTAL_SESSION_IDLE_MS 300000u
#define PORTAL_SESSION_MAX_MS 900000u
#define PORTAL_LOGIN_DELAY_MS 1000u
#define PORTAL_LOGIN_LOCK_MS 30000u
#define PORTAL_REPLY_WAIT_MS 2000u
#define PORTAL_BODY_WAIT_MS 2000u
#define PORTAL_CLIENT_MAX 3u

extern const char portal_html_start[] asm("_binary_index_html_start");
extern const char portal_html_end[] asm("_binary_index_html_end");

static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_reply_signal;
static SemaphoreHandle_t s_dns_done;
static esp_netif_t *s_netif;
static httpd_handle_t s_server;
static bool s_wifi_owned;
static bool s_dns_started;
static bool s_initialized;
static atomic_bool s_running;
static atomic_bool s_stopping;
static atomic_bool s_dns_stop;
static char s_ssid[33];
static char s_password[64];
static char s_secret[65];
static char s_session[65];
static uint64_t s_session_created_ms;
static uint64_t s_activity_ms;
static uint64_t s_next_login_ms;
static unsigned s_login_failures;
static uint32_t s_next_ticket;
static bool s_pending;
static bool s_taken;
static bool s_replied;
static config_portal_request_t s_request;
static config_portal_request_t s_http_request;
static char s_response[CONFIG_PORTAL_RESPONSE_MAX + 1u];
static int s_response_status;
static int s_clients[PORTAL_CLIENT_MAX] = {-1, -1, -1};

/** @brief Track live descriptors so app shutdown can interrupt a slow HTTP header/body read. */
static esp_err_t client_open(httpd_handle_t server, int socket_fd)
{
    (void)server;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t result = ESP_ERR_NO_MEM;
    if (atomic_load(&s_running) && !atomic_load(&s_stopping))
    {
        for (size_t index = 0u; index < PORTAL_CLIENT_MAX; index++)
        {
            if (s_clients[index] == -1)
            {
                s_clients[index] = socket_fd;
                result = ESP_OK;
                break;
            }
        }
    }
    xSemaphoreGive(s_mutex);
    return result;
}

/** @brief Remove a tracked descriptor before closing it; shutdown cannot race descriptor reuse. */
static void client_close(httpd_handle_t server, int socket_fd)
{
    (void)server;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (size_t index = 0u; index < PORTAL_CLIENT_MAX; index++)
    {
        if (s_clients[index] == socket_fd)
        {
            s_clients[index] = -1;
            break;
        }
    }
    close(socket_fd);
    xSemaphoreGive(s_mutex);
}

/** @brief Add response headers shared by HTML, authentication and app API replies. */
static void response_headers(httpd_req_t *request)
{
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(request, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(request, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(
        request, "Content-Security-Policy",
        "default-src 'none'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; "
        "connect-src 'self'; img-src 'self' data:; base-uri 'none'; frame-ancestors 'none'; form-action 'self'");
}

static const char *status_text(int status)
{
    switch (status)
    {
    case 200:
        return "200 OK";
    case 202:
        return "202 Accepted";
    case 400:
        return "400 Bad Request";
    case 401:
        return "401 Unauthorized";
    case 403:
        return "403 Forbidden";
    case 404:
        return "404 Not Found";
    case 409:
        return "409 Conflict";
    case 413:
        return "413 Content Too Large";
    case 422:
        return "422 Unprocessable Content";
    case 423:
        return "423 Locked";
    case 429:
        return "429 Too Many Requests";
    case 503:
        return "503 Service Unavailable";
    case 504:
        return "504 Gateway Timeout";
    default:
        return "500 Internal Server Error";
    }
}

static esp_err_t send_json(httpd_req_t *request, int status, const char *json)
{
    response_headers(request);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_status(request, status_text(status));
    return httpd_resp_send(request, json, HTTPD_RESP_USE_STRLEN);
}

static bool trusted_origin(httpd_req_t *request, bool mutation)
{
    char host[64] = {0};
    char origin[80] = {0};
    if (httpd_req_get_hdr_value_str(request, "Host", host, sizeof host) != ESP_OK)
    {
        return false;
    }
    size_t origin_length = httpd_req_get_hdr_value_len(request, "Origin");
    if (origin_length >= sizeof origin ||
        (origin_length > 0u && httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof origin) != ESP_OK))
    {
        return false;
    }
    return portal_security_origin(host, origin, mutation);
}

static void set_activity(uint64_t now_ms)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_activity_ms = now_ms;
    xSemaphoreGive(s_mutex);
}

static bool authenticated(httpd_req_t *request)
{
    if (atomic_load(&s_stopping))
    {
        return false;
    }
    char authorization[80] = {0};
    uint64_t now_ms = platform_uptime_ms();
    uint64_t activity_ms = config_portal_last_activity_ms();
    if (s_session[0] == '\0' || now_ms - s_session_created_ms >= PORTAL_SESSION_MAX_MS ||
        now_ms - activity_ms >= PORTAL_SESSION_IDLE_MS)
    {
        memset(s_session, 0, sizeof s_session);
        return false;
    }
    if (httpd_req_get_hdr_value_str(request, "Authorization", authorization, sizeof authorization) != ESP_OK ||
        strncmp(authorization, "Bearer ", 7u) != 0 ||
        !portal_security_equal(authorization + 7u, s_session, sizeof s_session))
    {
        return false;
    }
    set_activity(now_ms);
    return true;
}

/** @brief Read one bounded JSON body. Invalid length/transport closes the connection. */
static bool read_body(httpd_req_t *request, char *body)
{
    size_t length = request->content_len;
    if (length > CONFIG_PORTAL_BODY_MAX)
    {
        httpd_resp_set_hdr(request, "Connection", "close");
        (void)send_json(request, 413, "{\"error\":\"body_too_large\"}");
        return false;
    }
    if (length > 0u)
    {
        char content_type[64] = {0};
        if (httpd_req_get_hdr_value_str(request, "Content-Type", content_type, sizeof content_type) != ESP_OK ||
            strncmp(content_type, "application/json", 16u) != 0 ||
            (content_type[16] != '\0' && content_type[16] != ';'))
        {
            httpd_resp_set_hdr(request, "Connection", "close");
            (void)send_json(request, 400, "{\"error\":\"json_required\"}");
            return false;
        }
    }
    size_t offset = 0u;
    uint64_t started_ms = platform_uptime_ms();
    while (offset < length)
    {
        if (platform_uptime_ms() - started_ms >= PORTAL_BODY_WAIT_MS)
        {
            httpd_resp_set_hdr(request, "Connection", "close");
            (void)send_json(request, 400, "{\"error\":\"body_timeout\"}");
            return false;
        }
        int received = httpd_req_recv(request, body + offset, length - offset);
        if (received <= 0)
        {
            httpd_resp_set_hdr(request, "Connection", "close");
            (void)send_json(request, 400, "{\"error\":\"incomplete_body\"}");
            return false;
        }
        offset += (size_t)received;
    }
    body[length] = '\0';
    if (memchr(body, '\0', length) != NULL)
    {
        (void)send_json(request, 400, "{\"error\":\"invalid_json\"}");
        return false;
    }
    return true;
}

static esp_err_t session_handler(httpd_req_t *request)
{
    if (atomic_load(&s_stopping))
    {
        (void)send_json(request, 503, "{\"error\":\"portal_stopping\"}");
        return ESP_FAIL;
    }
    if (!trusted_origin(request, true))
    {
        httpd_resp_set_hdr(request, "Connection", "close");
        (void)send_json(request, 403, "{\"error\":\"origin_denied\"}");
        return ESP_FAIL;
    }
    if (request->method == HTTP_DELETE)
    {
        if (!authenticated(request))
        {
            return send_json(request, 401, "{\"error\":\"authentication_required\"}");
        }
        if (request->content_len != 0u)
        {
            (void)send_json(request, 400, "{\"error\":\"unexpected_body\"}");
            return ESP_FAIL;
        }
        memset(s_session, 0, sizeof s_session);
        return send_json(request, 200, "{\"ok\":true}");
    }
    if (!read_body(request, s_http_request.body))
    {
        return ESP_FAIL;
    }
    uint64_t now_ms = platform_uptime_ms();
    if (now_ms < s_next_login_ms)
    {
        return send_json(request, 429, "{\"error\":\"login_rate_limited\"}");
    }
    s_next_login_ms = now_ms + PORTAL_LOGIN_DELAY_MS;
    ivts_jtok_t tokens[8];
    char secret[65] = {0};
    int count = ivts_json_parse(s_http_request.body, strlen(s_http_request.body), tokens, 8u, 1u);
    ivts_json_obj_t object = {s_http_request.body, tokens, count, 0};
    bool valid = count > 0 && tokens[0].type == IVTS_JT_OBJ && tokens[0].size == 1u &&
                 ivts_json_obj_get_str(&object, "setup_secret", secret, sizeof secret) &&
                 portal_security_equal(secret, s_secret, sizeof secret);
    memset(secret, 0, sizeof secret);
    memset(s_http_request.body, 0, sizeof s_http_request.body);
    if (!valid)
    {
        s_login_failures++;
        if (s_login_failures >= 5u)
        {
            s_next_login_ms = now_ms + PORTAL_LOGIN_LOCK_MS;
            s_login_failures = 0u;
        }
        return send_json(request, 401, "{\"error\":\"invalid_setup_secret\"}");
    }
    uint8_t random[32];
    static const char hex[] = "0123456789abcdef";
    esp_fill_random(random, sizeof random);
    for (size_t index = 0u; index < sizeof random; index++)
    {
        s_session[index * 2u] = hex[random[index] >> 4u];
        s_session[index * 2u + 1u] = hex[random[index] & 15u];
    }
    s_session[64] = '\0';
    s_session_created_ms = now_ms;
    s_login_failures = 0u;
    set_activity(now_ms);
    char response[112];
    (void)snprintf(response, sizeof response, "{\"token\":\"%s\",\"idle_timeout_s\":300}", s_session);
    return send_json(request, 200, response);
}

static bool route_request(httpd_req_t *request, config_portal_request_t *message)
{
    const char *uri = request->uri;
    if (strchr(uri, '?') != NULL)
    {
        return false;
    }
    if (request->method == HTTP_GET)
    {
        if (strcmp(uri, "/api/status") == 0)
        {
            message->operation = CONFIG_PORTAL_STATUS;
            return true;
        }
        if (strcmp(uri, "/api/config") == 0)
        {
            message->operation = CONFIG_PORTAL_CONFIG;
            return true;
        }
    }
    if (request->method == HTTP_POST)
    {
        if (strcmp(uri, "/api/config/validate") == 0)
        {
            message->operation = CONFIG_PORTAL_VALIDATE;
            return true;
        }
        if (strcmp(uri, "/api/config/transactions") == 0)
        {
            message->operation = CONFIG_PORTAL_STAGE;
            return true;
        }
        if (strcmp(uri, "/api/portal/close") == 0)
        {
            message->operation = CONFIG_PORTAL_CLOSE;
            return true;
        }
    }
    const char *action = NULL;
    if (!portal_security_transaction(uri, message->transaction_id, sizeof message->transaction_id, &action))
    {
        return false;
    }
    if (request->method == HTTP_GET && action[0] == '\0')
    {
        message->operation = CONFIG_PORTAL_TRANSACTION;
        return true;
    }
    if (request->method == HTTP_POST && strcmp(action, "/confirm") == 0)
    {
        message->operation = CONFIG_PORTAL_CONFIRM;
        return true;
    }
    if (request->method == HTTP_POST && strcmp(action, "/cancel") == 0)
    {
        message->operation = CONFIG_PORTAL_CANCEL;
        return true;
    }
    return false;
}

static esp_err_t api_handler(httpd_req_t *request)
{
    if (!trusted_origin(request, request->method != HTTP_GET))
    {
        httpd_resp_set_hdr(request, "Connection", "close");
        (void)send_json(request, 403, "{\"error\":\"origin_denied\"}");
        return ESP_FAIL;
    }
    if (!authenticated(request))
    {
        httpd_resp_set_hdr(request, "Connection", "close");
        (void)send_json(request, 401, "{\"error\":\"authentication_required\"}");
        return ESP_FAIL;
    }
    memset(&s_http_request, 0, sizeof s_http_request);
    if (!route_request(request, &s_http_request))
    {
        httpd_resp_set_hdr(request, "Connection", "close");
        (void)send_json(request, 404, "{\"error\":\"not_found\"}");
        return ESP_FAIL;
    }
    if (request->method != HTTP_GET && !read_body(request, s_http_request.body))
    {
        return ESP_FAIL;
    }
    if (request->method == HTTP_GET && request->content_len != 0u)
    {
        (void)send_json(request, 400, "{\"error\":\"unexpected_body\"}");
        return ESP_FAIL;
    }
    while (xSemaphoreTake(s_reply_signal, 0) == pdTRUE)
    {
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_pending || !atomic_load(&s_running) || atomic_load(&s_stopping))
    {
        xSemaphoreGive(s_mutex);
        return send_json(request, 503, "{\"error\":\"portal_busy\"}");
    }
    s_next_ticket++;
    if (s_next_ticket == 0u)
    {
        s_next_ticket++;
    }
    s_http_request.ticket = s_next_ticket;
    s_request = s_http_request;
    s_pending = true;
    s_taken = false;
    s_replied = false;
    xSemaphoreGive(s_mutex);
    memset(s_http_request.body, 0, sizeof s_http_request.body);
    (void)xSemaphoreTake(s_reply_signal, pdMS_TO_TICKS(PORTAL_REPLY_WAIT_MS));
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ready = s_replied && s_pending && s_request.ticket == s_next_ticket;
    int status = s_response_status;
    s_pending = false;
    memset(&s_request, 0, sizeof s_request);
    xSemaphoreGive(s_mutex);
    if (!ready)
    {
        return send_json(request, 504, "{\"error\":\"application_timeout\"}");
    }
    esp_err_t result = send_json(request, status, s_response);
    memset(s_response, 0, sizeof s_response);
    return result;
}

static esp_err_t landing_handler(httpd_req_t *request)
{
    if (!trusted_origin(request, false) || strcmp(request->uri, "/") != 0)
    {
        response_headers(request);
        httpd_resp_set_status(request, "303 See Other");
        httpd_resp_set_hdr(request, "Location", "http://192.168.4.1/");
        return httpd_resp_send(request, "Open the device setup page at http://192.168.4.1/", HTTPD_RESP_USE_STRLEN);
    }
    response_headers(request);
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_send(request, portal_html_start, (ssize_t)(portal_html_end - portal_html_start - 1));
}

/** @brief Own the DNS socket until receiving the shutdown flag or a socket error. */
static void dns_task(void *argument)
{
    int socket_fd = (int)(intptr_t)argument;
    uint8_t packet[512];
    uint8_t reply[528];
    while (!atomic_load(&s_dns_stop))
    {
        struct sockaddr_in peer;
        socklen_t peer_length = sizeof peer;
        int length = recvfrom(socket_fd, packet, sizeof packet, 0, (struct sockaddr *)&peer, &peer_length);
        if (length <= 0)
        {
            if (length < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            {
                break;
            }
            continue;
        }
        size_t response_length = portal_dns_reply(packet, (size_t)length, reply, sizeof reply);
        if (response_length > 0u)
        {
            (void)sendto(socket_fd, reply, response_length, 0, (struct sockaddr *)&peer, peer_length);
        }
    }
    close(socket_fd);
    xSemaphoreGive(s_dns_done);
    vTaskDelete(NULL);
}

static esp_err_t start_dns(void)
{
    int socket_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_fd < 0)
    {
        return ESP_FAIL;
    }
    struct timeval timeout = {.tv_sec = 0, .tv_usec = 200000};
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(53)};
    address.sin_addr.s_addr = inet_addr("192.168.4.1");
    if (setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) != 0 ||
        bind(socket_fd, (struct sockaddr *)&address, sizeof address) != 0)
    {
        close(socket_fd);
        return ESP_FAIL;
    }
    while (xSemaphoreTake(s_dns_done, 0) == pdTRUE)
    {
    }
    atomic_store(&s_dns_stop, false);
    if (xTaskCreate(dns_task, "portal_dns", 3072u, (void *)(intptr_t)socket_fd, 2u, NULL) != pdPASS)
    {
        close(socket_fd);
        return ESP_ERR_NO_MEM;
    }
    s_dns_started = true;
    return ESP_OK;
}

ivts_err_t config_portal_init(const config_portal_cfg_t *config)
{
    if (config == NULL || !portal_security_credentials(config->ssid, config->password, config->setup_secret))
    {
        return IVTS_ERR_INVALID_ARG;
    }
    if (s_initialized || s_mutex != NULL)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    s_mutex = xSemaphoreCreateMutex();
    s_reply_signal = xSemaphoreCreateBinary();
    s_dns_done = xSemaphoreCreateBinary();
    if (s_mutex == NULL || s_reply_signal == NULL || s_dns_done == NULL)
    {
        if (s_mutex != NULL)
        {
            vSemaphoreDelete(s_mutex);
        }
        if (s_reply_signal != NULL)
        {
            vSemaphoreDelete(s_reply_signal);
        }
        if (s_dns_done != NULL)
        {
            vSemaphoreDelete(s_dns_done);
        }
        s_mutex = NULL;
        s_reply_signal = NULL;
        s_dns_done = NULL;
        return IVTS_ERR_FULL;
    }
    memcpy(s_ssid, config->ssid, strlen(config->ssid) + 1u);
    memcpy(s_password, config->password, strlen(config->password) + 1u);
    memcpy(s_secret, config->setup_secret, strlen(config->setup_secret) + 1u);
    s_initialized = true;
    return IVTS_OK;
}

ivts_err_t config_portal_start(void)
{
    if (!s_initialized || atomic_load(&s_running) || s_wifi_owned || s_netif != NULL)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    esp_err_t error = esp_netif_init();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE)
    {
        return platform_err_from_esp(error);
    }
    error = esp_event_loop_create_default();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE)
    {
        return platform_err_from_esp(error);
    }
    if (esp_netif_get_handle_from_ifkey("WIFI_AP_DEF") != NULL)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    s_netif = esp_netif_create_default_wifi_ap();
    if (s_netif == NULL)
    {
        return IVTS_ERR_FULL;
    }
    /* Resource ownership stays visible until even a failed-start cleanup has finished. */
    atomic_store(&s_running, true);
    atomic_store(&s_stopping, false);
    wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
    wifi_init.nvs_enable = 0;
    error = esp_wifi_init(&wifi_init);
    if (error == ESP_OK)
    {
        s_wifi_owned = true;
        wifi_config_t wifi = {0};
        memcpy(wifi.ap.ssid, s_ssid, strlen(s_ssid));
        memcpy(wifi.ap.password, s_password, strlen(s_password) + 1u);
        wifi.ap.ssid_len = (uint8_t)strlen(s_ssid);
        wifi.ap.max_connection = 1u;
        wifi.ap.authmode = WIFI_AUTH_WPA2_PSK;
        wifi.ap.pmf_cfg.capable = true;
        wifi.ap.pmf_cfg.required = false;
        error = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (error == ESP_OK)
        {
            error = esp_wifi_set_mode(WIFI_MODE_AP);
        }
        if (error == ESP_OK)
        {
            error = esp_wifi_set_config(WIFI_IF_AP, &wifi);
        }
        if (error == ESP_OK)
        {
            error = esp_wifi_start();
        }
    }
    if (error == ESP_OK)
    {
        error = start_dns();
    }
    if (error == ESP_OK)
    {
        httpd_config_t http = HTTPD_DEFAULT_CONFIG();
        http.stack_size = 6144u;
        http.max_open_sockets = 3u;
        http.recv_wait_timeout = 1u;
        http.send_wait_timeout = 1u;
        http.lru_purge_enable = true;
        http.uri_match_fn = httpd_uri_match_wildcard;
        http.open_fn = client_open;
        http.close_fn = client_close;
        error = httpd_start(&s_server, &http);
    }
    if (error == ESP_OK)
    {
        const httpd_uri_t routes[] = {
            {.uri = "/api/session", .method = HTTP_POST, .handler = session_handler},
            {.uri = "/api/session", .method = HTTP_DELETE, .handler = session_handler},
            {.uri = "/api/*", .method = HTTP_GET, .handler = api_handler},
            {.uri = "/api/*", .method = HTTP_POST, .handler = api_handler},
            {.uri = "/*", .method = HTTP_GET, .handler = landing_handler},
        };
        for (size_t index = 0u; index < sizeof routes / sizeof routes[0] && error == ESP_OK; index++)
        {
            error = httpd_register_uri_handler(s_server, &routes[index]);
        }
    }
    if (error != ESP_OK)
    {
        (void)config_portal_stop();
        return platform_err_from_esp(error);
    }
    memset(s_session, 0, sizeof s_session);
    set_activity(platform_uptime_ms());
    return IVTS_OK;
}

ivts_err_t config_portal_stop(void)
{
    if (!s_initialized)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    atomic_store(&s_stopping, true);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_pending = false;
    xSemaphoreGive(s_reply_signal);
    for (size_t index = 0u; index < PORTAL_CLIENT_MAX; index++)
    {
        if (s_clients[index] >= 0)
        {
            (void)shutdown(s_clients[index], SHUT_RDWR);
        }
    }
    xSemaphoreGive(s_mutex);
    esp_err_t result = ESP_OK;
    if (s_server != NULL)
    {
        result = httpd_stop(s_server);
        if (result != ESP_OK)
        {
            return platform_err_from_esp(result);
        }
        s_server = NULL;
    }
    if (s_dns_started)
    {
        atomic_store(&s_dns_stop, true);
        if (xSemaphoreTake(s_dns_done, pdMS_TO_TICKS(1500u)) != pdTRUE)
        {
            return IVTS_ERR_TIMEOUT;
        }
        s_dns_started = false;
    }
    if (s_wifi_owned)
    {
        (void)esp_wifi_stop();
        result = esp_wifi_deinit();
        if (result != ESP_OK)
        {
            return platform_err_from_esp(result);
        }
        s_wifi_owned = false;
    }
    if (s_netif != NULL)
    {
        esp_netif_destroy_default_wifi(s_netif);
        s_netif = NULL;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_pending = false;
    s_taken = false;
    s_replied = false;
    memset(&s_request, 0, sizeof s_request);
    memset(s_response, 0, sizeof s_response);
    xSemaphoreGive(s_mutex);
    memset(s_session, 0, sizeof s_session);
    atomic_store(&s_running, false);
    atomic_store(&s_stopping, false);
    return IVTS_OK;
}

bool config_portal_is_running(void) { return atomic_load(&s_running); }
bool config_portal_is_stopping(void) { return atomic_load(&s_stopping); }

uint64_t config_portal_last_activity_ms(void)
{
    if (!s_initialized)
    {
        return 0u;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint64_t result = s_activity_ms;
    xSemaphoreGive(s_mutex);
    return result;
}

bool config_portal_take_request(config_portal_request_t *request)
{
    if (!s_initialized || request == NULL)
    {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool available = s_pending && !s_taken;
    if (available)
    {
        *request = s_request;
        s_taken = true;
    }
    xSemaphoreGive(s_mutex);
    return available;
}

void config_portal_respond(uint32_t ticket, int http_status, const char *json)
{
    if (!s_initialized || json == NULL)
    {
        return;
    }
    size_t length = strnlen(json, CONFIG_PORTAL_RESPONSE_MAX + 1u);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_pending && s_taken && !s_replied && s_request.ticket == ticket)
    {
        if (length <= CONFIG_PORTAL_RESPONSE_MAX)
        {
            memcpy(s_response, json, length + 1u);
            s_response_status = http_status;
        }
        else
        {
            memcpy(s_response, "{\"error\":\"response_too_large\"}", sizeof "{\"error\":\"response_too_large\"}");
            s_response_status = 500;
        }
        s_replied = true;
        xSemaphoreGive(s_reply_signal);
    }
    xSemaphoreGive(s_mutex);
}
