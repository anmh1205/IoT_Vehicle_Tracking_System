/** @file src/portal_http.c
 * @brief Redirect OS connectivity probes to the device's canonical configuration origin.
 */
#include "portal_http.h"
#include <string.h>

esp_err_t portal_http_landing(httpd_req_t *request, bool trusted, const char *html, size_t length)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    if (!trusted || strcmp(request->uri, "/") != 0)
    {
        httpd_resp_set_status(request, "303 See Other");
        httpd_resp_set_hdr(request, "Location", "http://192.168.4.1/");
        /* A nonempty HTML body also supports captive-network detection on Apple clients. */
        return httpd_resp_send(request,
                               "<!doctype html><html><body><a href=\"http://192.168.4.1/\">"
                               "Open IVTS device configuration</a></body></html>",
                               HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send(request, html, (ssize_t)length);
}
