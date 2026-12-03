/** @file src/portal_network.c
 * @brief Advertise the captive DNS responder to clients before the AP starts.
 */
#include "portal_network.h"
#include "dhcpserver/dhcpserver.h"

esp_err_t portal_network_configure(esp_netif_t *netif)
{
    esp_err_t error = esp_netif_dhcps_stop(netif);
    if (error != ESP_OK && error != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)
    {
        return error;
    }
    const esp_netif_ip_info_t address = {
        .ip.addr = ESP_IP4TOADDR(192, 168, 4, 1),
        .gw.addr = ESP_IP4TOADDR(192, 168, 4, 1),
        .netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0),
    };
    error = esp_netif_set_ip_info(netif, &address);
    if (error == ESP_OK)
    {
        esp_netif_dns_info_t dns = {
            .ip.type = ESP_IPADDR_TYPE_V4,
            .ip.u_addr.ip4.addr = address.ip.addr,
        };
        error = esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
    }
    if (error == ESP_OK)
    {
        dhcps_offer_t offer = OFFER_DNS;
        error = esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof offer);
    }
    return error == ESP_OK ? esp_netif_dhcps_start(netif) : error;
}
