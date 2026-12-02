/** @file src/portal_dns.c
 * @brief Minimal captive DNS responder accepting one uncompressed question.
 */
#include "portal_dns.h"
#include <stdbool.h>
#include <string.h>

size_t portal_dns_reply(const uint8_t *packet, size_t length, uint8_t *reply, size_t capacity)
{
    if (packet == NULL || reply == NULL || length < 17u || length > 512u || capacity < length ||
        (packet[2] & 0xf8u) != 0u || packet[4] != 0u || packet[5] != 1u)
    {
        return 0u;
    }
    size_t position = 12u;
    size_t name_bytes = 0u;
    while (position < length && packet[position] != 0u)
    {
        uint8_t label = packet[position++];
        if (label > 63u || position + label >= length || name_bytes + label + 1u > 254u)
        {
            return 0u;
        }
        name_bytes += (size_t)label + 1u;
        position += label;
    }
    if (position >= length || position + 5u != length)
    {
        return 0u;
    }
    position++;
    bool answer = packet[position] == 0u && packet[position + 1u] == 1u && packet[position + 2u] == 0u &&
                  packet[position + 3u] == 1u;
    size_t total = length + (answer ? 16u : 0u);
    if (total > capacity)
    {
        return 0u;
    }
    memcpy(reply, packet, length);
    reply[2] = (uint8_t)(0x80u | (packet[2] & 1u));
    reply[3] = 0x80u;
    reply[6] = 0u;
    reply[7] = answer ? 1u : 0u;
    memset(reply + 8u, 0, 4u);
    if (answer)
    {
        static const uint8_t local_answer[] = {0xc0u, 0x0cu, 0u, 1u, 0u,   1u,   0u, 0u,
                                               0u,    0u,    0u, 4u, 192u, 168u, 4u, 1u};
        memcpy(reply + length, local_answer, sizeof local_answer);
    }
    return total;
}
