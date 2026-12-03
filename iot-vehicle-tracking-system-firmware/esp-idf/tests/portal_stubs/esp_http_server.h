#pragma once
#include <stddef.h>
#include <sys/types.h>
#include "esp_err.h"
typedef struct
{
    const char *uri;
} httpd_req_t;
#define HTTPD_RESP_USE_STRLEN (-1)
esp_err_t httpd_resp_set_type(httpd_req_t *request, const char *type);
esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status);
esp_err_t httpd_resp_set_hdr(httpd_req_t *request, const char *name, const char *value);
esp_err_t httpd_resp_send(httpd_req_t *request, const char *body, ssize_t length);
