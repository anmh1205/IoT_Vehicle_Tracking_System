/** @file portal_network_fixture.c
 * @brief Exercise DHCP DNS advertisement, failure boundaries and real captive HTTP response code.
 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "portal_network.h"
#include "portal_http.h"
#include "dhcpserver/dhcpserver.h"

static esp_netif_t s_netif;
static int s_step, s_fail_at = -1;
static bool s_already_stopped;
static const char *s_status = "200 OK", *s_location, *s_type, *s_body;
static ssize_t s_length;
static esp_err_t next(esp_netif_t *netif, int step)
{
    assert(netif == &s_netif && s_step++ == step);
    return s_fail_at == step ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_netif_dhcps_stop(esp_netif_t *netif)
{
    esp_err_t result = next(netif, 0);
    return s_already_stopped ? ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED : result;
}
esp_err_t esp_netif_set_ip_info(esp_netif_t *netif, const esp_netif_ip_info_t *info)
{
    assert(info->ip.addr == ESP_IP4TOADDR(192, 168, 4, 1));
    assert(info->gw.addr == info->ip.addr && info->netmask.addr == ESP_IP4TOADDR(255, 255, 255, 0));
    return next(netif, 1);
}
esp_err_t esp_netif_set_dns_info(esp_netif_t *netif, int type, esp_netif_dns_info_t *info)
{
    assert(type == ESP_NETIF_DNS_MAIN && info->ip.type == ESP_IPADDR_TYPE_V4);
    assert(info->ip.u_addr.ip4.addr == ESP_IP4TOADDR(192, 168, 4, 1));
    return next(netif, 2);
}
esp_err_t esp_netif_dhcps_option(esp_netif_t *netif, int op, int id, void *value, uint32_t length)
{
    assert(op == ESP_NETIF_OP_SET && id == ESP_NETIF_DOMAIN_NAME_SERVER);
    assert(length == sizeof(dhcps_offer_t) && *(dhcps_offer_t *)value == OFFER_DNS);
    return next(netif, 3);
}
esp_err_t esp_netif_dhcps_start(esp_netif_t *netif) { return next(netif, 4); }
esp_err_t httpd_resp_set_type(httpd_req_t *request, const char *type)
{
    (void)request;
    s_type = type;
    return ESP_OK;
}
esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status)
{
    (void)request;
    s_status = status;
    return ESP_OK;
}
esp_err_t httpd_resp_set_hdr(httpd_req_t *request, const char *name, const char *value)
{
    (void)request;
    assert(strcmp(name, "Location") == 0);
    s_location = value;
    return ESP_OK;
}
esp_err_t httpd_resp_send(httpd_req_t *request, const char *body, ssize_t length)
{
    (void)request;
    s_body = body;
    s_length = length;
    return ESP_OK;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    if (strcmp(argv[1], "dhcp") == 0)
    {
        s_already_stopped = strcmp(argv[2], "stopped") == 0;
        s_fail_at = s_already_stopped ? -1 : atoi(argv[2]);
        esp_err_t result = portal_network_configure(&s_netif);
        assert(result == (s_fail_at < 0 ? ESP_OK : ESP_FAIL));
        assert(s_step == (s_fail_at < 0 ? 5 : s_fail_at + 1));
    }
    else
    {
        bool trusted = strcmp(argv[1], "trusted") == 0;
        httpd_req_t request = {.uri = argv[2]};
        static const char html[] = "<html>device setup fixture</html>";
        assert(portal_http_landing(&request, trusted, html, sizeof html - 1u) == ESP_OK);
        assert(strcmp(s_type, "text/html; charset=utf-8") == 0);
        if (trusted && strcmp(request.uri, "/") == 0)
        {
            assert(strcmp(s_status, "200 OK") == 0 && s_location == NULL);
            assert(s_body == html && s_length == (ssize_t)(sizeof html - 1u));
        }
        else
        {
            assert(strcmp(s_status, "303 See Other") == 0 && strcmp(s_location, "http://192.168.4.1/") == 0);
            assert(s_length == HTTPD_RESP_USE_STRLEN && strlen(s_body) > 0u);
            assert(strstr(s_body, "href=\"http://192.168.4.1/\"") != NULL);
        }
    }
    return 0;
}
