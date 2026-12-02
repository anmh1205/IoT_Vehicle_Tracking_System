/** @file src/portal_security.h
 * @brief SDK-free validation for portal credentials, origins and resource IDs.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>

bool portal_security_credentials(const char *ssid, const char *password, const char *secret);
bool portal_security_equal(const char *actual, const char *expected, size_t capacity);
bool portal_security_origin(const char *host, const char *origin, bool mutation);
bool portal_security_transaction(const char *path, char *id, size_t capacity, const char **action);
