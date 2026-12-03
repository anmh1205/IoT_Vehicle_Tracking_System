/** @file src/portal_http.h
 * @brief Captive HTTP landing response, without configuration or authentication state.
 */
#pragma once
#include <stdbool.h>
#include "esp_http_server.h"

esp_err_t portal_http_landing(httpd_req_t *request, bool trusted, const char *html, size_t length);
