/** @file src/portal_network.h
 * @brief Fixed local AP addressing and DHCP DNS advertisement.
 */
#pragma once
#include "esp_netif.h"

esp_err_t portal_network_configure(esp_netif_t *netif);
