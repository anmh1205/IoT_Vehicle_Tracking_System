/** @file src/portal_security.c
 * @brief Pure validation at the local maintenance HTTP trust boundary.
 */
#include "portal_security.h"
#include <stdint.h>
#include <string.h>

static bool bounded_printable(const char *value, size_t minimum, size_t maximum)
{
    if (value == NULL)
    {
        return false;
    }
    size_t length = 0;
    while (length <= maximum && value[length] != '\0')
    {
        unsigned char byte = (unsigned char)value[length];
        if (byte < 0x20u || byte > 0x7eu)
        {
            return false;
        }
        length++;
    }
    return length >= minimum && length <= maximum;
}

bool portal_security_credentials(const char *ssid, const char *password, const char *secret)
{
    return bounded_printable(ssid, 1u, 32u) && bounded_printable(password, 12u, 63u) &&
           bounded_printable(secret, 16u, 64u) && strcmp(password, secret) != 0;
}

bool portal_security_equal(const char *actual, const char *expected, size_t capacity)
{
    if (actual == NULL || expected == NULL || capacity == 0u)
    {
        return false;
    }
    size_t actual_length = 0u;
    size_t expected_length = 0u;
    while (actual_length < capacity && actual[actual_length] != '\0')
    {
        actual_length++;
    }
    while (expected_length < capacity && expected[expected_length] != '\0')
    {
        expected_length++;
    }
    uint32_t difference = (uint32_t)(actual_length ^ expected_length);
    for (size_t index = 0u; index < capacity; index++)
    {
        unsigned char left = index < actual_length ? (unsigned char)actual[index] : 0u;
        unsigned char right = index < expected_length ? (unsigned char)expected[index] : 0u;
        difference |= (uint32_t)(left ^ right);
    }
    return difference == 0u && actual_length < capacity && expected_length < capacity;
}

bool portal_security_origin(const char *host, const char *origin, bool mutation)
{
    if (host == NULL || (strcmp(host, "192.168.4.1") != 0 && strcmp(host, "192.168.4.1:80") != 0))
    {
        return false;
    }
    if (origin == NULL || origin[0] == '\0')
    {
        return !mutation;
    }
    return strcmp(origin, "http://192.168.4.1") == 0 || strcmp(origin, "http://192.168.4.1:80") == 0;
}

bool portal_security_transaction(const char *path, char *id, size_t capacity, const char **action)
{
    static const char prefix[] = "/api/config/transactions/";
    if (path == NULL || id == NULL || action == NULL || capacity < 33u ||
        strncmp(path, prefix, sizeof prefix - 1u) != 0)
    {
        return false;
    }
    const char *cursor = path + sizeof prefix - 1u;
    for (size_t index = 0u; index < 32u; index++)
    {
        char byte = cursor[index];
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f')))
        {
            return false;
        }
    }
    const char *suffix = cursor + 32u;
    if (suffix[0] != '\0' && strcmp(suffix, "/confirm") != 0 && strcmp(suffix, "/cancel") != 0)
    {
        return false;
    }
    memcpy(id, cursor, 32u);
    id[32] = '\0';
    *action = suffix;
    return true;
}
