#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef struct
{
    int marker;
} esp_netif_t;
typedef struct
{
    uint32_t addr;
} esp_ip4_addr_t;
typedef struct
{
    esp_ip4_addr_t ip, gw, netmask;
} esp_netif_ip_info_t;
typedef struct
{
    struct
    {
        int type;
        union
        {
            esp_ip4_addr_t ip4;
        } u_addr;
    } ip;
} esp_netif_dns_info_t;
enum
{
    ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED = 40,
    ESP_IPADDR_TYPE_V4,
    ESP_NETIF_DNS_MAIN,
    ESP_NETIF_OP_SET,
    ESP_NETIF_DOMAIN_NAME_SERVER
};
#define ESP_IP4TOADDR(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
esp_err_t esp_netif_dhcps_stop(esp_netif_t *netif);
esp_err_t esp_netif_set_ip_info(esp_netif_t *netif, const esp_netif_ip_info_t *info);
esp_err_t esp_netif_set_dns_info(esp_netif_t *netif, int type, esp_netif_dns_info_t *info);
esp_err_t esp_netif_dhcps_option(esp_netif_t *netif, int op, int id, void *value, uint32_t length);
esp_err_t esp_netif_dhcps_start(esp_netif_t *netif);
