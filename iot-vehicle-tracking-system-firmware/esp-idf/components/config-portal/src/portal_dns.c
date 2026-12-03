/** @file src/portal_dns.c
 * @brief Captive DNS responder accepting one uncompressed question and optional EDNS0 data.
 */
#include "portal_dns.h"
#include <stdbool.h>
#include <string.h>

size_t portal_dns_reply(const uint8_t *packet, size_t length, uint8_t *reply, size_t capacity)
{
    if (packet == NULL || reply == NULL || length < 17u || length > 512u || (packet[2] & 0xf8u) != 0u ||
        packet[4] != 0u || packet[5] != 1u || packet[6] != 0u || packet[7] != 0u || packet[8] != 0u ||
        packet[9] != 0u || packet[10] != 0u || packet[11] > 1u)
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
    if (position >= length || position + 5u > length)
    {
        return 0u;
    }
    position++;
    size_t question_end = position + 4u;
    if (packet[11] == 0u)
    {
        if (question_end != length)
        {
            return 0u;
        }
    }
    else
    {
        /* An OPT pseudo-record is not part of the answer. Validate its envelope, then omit it. */
        if (question_end + 11u > length || packet[question_end] != 0u || packet[question_end + 1u] != 0u ||
            packet[question_end + 2u] != 41u)
        {
            return 0u;
        }
        size_t option_length = (size_t)packet[question_end + 9u] * 256u + packet[question_end + 10u];
        if (question_end + 11u + option_length != length)
        {
            return 0u;
        }
    }
    bool answer = packet[position] == 0u && packet[position + 1u] == 1u && packet[position + 2u] == 0u &&
                  packet[position + 3u] == 1u;
    size_t total = question_end + (answer ? 16u : 0u);
    if (total > capacity)
    {
        return 0u;
    }
    memcpy(reply, packet, question_end);
    reply[2] = (uint8_t)(0x80u | (packet[2] & 1u));
    reply[3] = 0x80u;
    reply[6] = 0u;
    reply[7] = answer ? 1u : 0u;
    memset(reply + 8u, 0, 4u);
    if (answer)
    {
        static const uint8_t local_answer[] = {0xc0u, 0x0cu, 0u, 1u, 0u,   1u,   0u, 0u,
                                               0u,    0u,    0u, 4u, 192u, 168u, 4u, 1u};
        memcpy(reply + question_end, local_answer, sizeof local_answer);
    }
    return total;
}
