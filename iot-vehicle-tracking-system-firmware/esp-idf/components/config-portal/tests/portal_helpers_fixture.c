/** @file tests/portal_helpers_fixture.c
 * @brief Host regression checks for the portal's unauthenticated input boundary.
 */
#include "portal_dns.h"
#include "portal_security.h"
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static void credentials(void)
{
    assert(portal_security_credentials("IVTS-device", "wifi-unique-012345", "setup-unique-0123456789"));
    assert(!portal_security_credentials(NULL, "wifi-unique-012345", "setup-unique-0123456789"));
    assert(!portal_security_credentials("", "wifi-unique-012345", "setup-unique-0123456789"));
    assert(!portal_security_credentials("IVTS-device", "short", "setup-unique-0123456789"));
    assert(!portal_security_credentials("IVTS-device", "wifi-unique-012345", "short"));
    assert(!portal_security_credentials("IVTS-device", "same-0123456789abcdef", "same-0123456789abcdef"));
    assert(!portal_security_credentials("IVTS-device", "wifi-unique-012345", "setup-unique-01234\n"));
    char oversized[66];
    memset(oversized, 'a', sizeof oversized - 1u);
    oversized[sizeof oversized - 1u] = '\0';
    assert(!portal_security_credentials(oversized, "wifi-unique-012345", "setup-unique-0123456789"));
    assert(!portal_security_credentials("IVTS-device", oversized, "setup-unique-0123456789"));
    assert(!portal_security_credentials("IVTS-device", "wifi-unique-012345", oversized));
    assert(portal_security_equal("abcdef", "abcdef", 8u));
    assert(!portal_security_equal("abcdeg", "abcdef", 8u));
    assert(!portal_security_equal("abcde", "abcdef", 8u));
    assert(!portal_security_equal("abcdefg", "abcdef", 8u));
    assert(!portal_security_equal("abcdefgh", "abcdefgh", 8u));
    assert(!portal_security_equal(NULL, "abcdef", 8u));
}

static void origins(void)
{
    assert(portal_security_origin("192.168.4.1", NULL, false));
    assert(portal_security_origin("192.168.4.1:80", "http://192.168.4.1", true));
    assert(portal_security_origin("192.168.4.1", "http://192.168.4.1:80", true));
    assert(!portal_security_origin("192.168.4.1", NULL, true));
    assert(!portal_security_origin("192.168.4.1", "", true));
    assert(!portal_security_origin("192.168.4.1.attacker.invalid", "http://192.168.4.1", true));
    assert(!portal_security_origin("192.168.4.1", "http://attacker.invalid", true));
    assert(!portal_security_origin("192.168.4.1", "null", true));
    assert(!portal_security_origin("192.168.4.1", "http://192.168.4.1.attacker.invalid", true));
    assert(!portal_security_origin("192.168.4.1", "https://192.168.4.1", true));
    assert(!portal_security_origin("192.168.4.1:8080", "http://192.168.4.1", true));
}

static void transactions(void)
{
    char id[33];
    const char *action;
    static const char resource[] = "/api/config/transactions/0123456789abcdef0123456789abcdef";
    assert(portal_security_transaction(resource, id, sizeof id, &action));
    assert(strcmp(id, "0123456789abcdef0123456789abcdef") == 0 && strcmp(action, "") == 0);
    assert(portal_security_transaction("/api/config/transactions/0123456789abcdef0123456789abcdef/confirm", id,
                                       sizeof id, &action));
    assert(strcmp(action, "/confirm") == 0);
    assert(portal_security_transaction("/api/config/transactions/0123456789abcdef0123456789abcdef/cancel", id,
                                       sizeof id, &action));
    assert(strcmp(action, "/cancel") == 0);
    assert(!portal_security_transaction(resource, id, 32u, &action));
    assert(!portal_security_transaction("/api/config/transactions/a", id, sizeof id, &action));
    assert(!portal_security_transaction("/api/config/transactions/0123456789ABCDEF0123456789abcdef", id, sizeof id,
                                        &action));
    assert(!portal_security_transaction("/api/config/transactions/0123456789abcdef0123456789abcdef/confirm/", id,
                                        sizeof id, &action));
    assert(!portal_security_transaction("/api/config/transactions/0123456789abcdef0123456789abcdef?x=1", id, sizeof id,
                                        &action));
    assert(!portal_security_transaction("/api/config/transactions/../config", id, sizeof id, &action));
}

static void dns(void)
{
    uint8_t query[] = {0x12u, 0x34u, 1u,  0u, 0u,  1u,  0u,  0u,  0u, 0u, 0u, 0u, 3u,
                       'w',   'w',   'w', 4u, 't', 'e', 's', 't', 0u, 0u, 1u, 0u, 1u};
    uint8_t reply[sizeof query + 16u];
    memset(reply, 0xa5, sizeof reply);
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply) == sizeof reply);
    assert(reply[0] == 0x12u && reply[1] == 0x34u && reply[2] == 0x81u && reply[7] == 1u);
    assert(reply[sizeof reply - 4u] == 192u && reply[sizeof reply - 1u] == 1u);
    assert(memcmp(query + 12u, reply + 12u, sizeof query - 12u) == 0);
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply - 1u) == 0u);
    for (size_t length = 0u; length < sizeof query; length++)
    {
        assert(portal_dns_reply(query, length, reply, sizeof reply) == 0u);
    }
    query[sizeof query - 3u] = 28u;
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply) == sizeof query);
    assert(reply[7] == 0u);
    query[sizeof query - 3u] = 1u;
    uint8_t edns[sizeof query + 11u];
    memcpy(edns, query, sizeof query);
    edns[11] = 1u;
    static const uint8_t opt[] = {0u, 0u, 41u, 4u, 208u, 0u, 0u, 0u, 0u, 0u, 0u};
    memcpy(edns + sizeof query, opt, sizeof opt);
    assert(portal_dns_reply(edns, sizeof edns, reply, sizeof reply) == sizeof reply);
    assert(reply[7] == 1u && reply[11] == 0u && reply[sizeof reply - 1u] == 1u);
    assert(portal_dns_reply(edns, sizeof edns - 1u, reply, sizeof reply) == 0u);
    edns[sizeof edns - 1u] = 5u;
    assert(portal_dns_reply(edns, sizeof edns, reply, sizeof reply) == 0u);
    edns[sizeof edns - 1u] = 0u;
    edns[sizeof query + 2u] = 1u;
    assert(portal_dns_reply(edns, sizeof edns, reply, sizeof reply) == 0u);
    query[7] = 1u;
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply) == 0u);
    query[7] = 0u;
    query[12] = 0xc0u;
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply) == 0u);
    query[12] = 63u;
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply) == 0u);
    query[12] = 3u;
    query[2] = 0x81u;
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply) == 0u);
    query[2] = 1u;
    query[5] = 2u;
    assert(portal_dns_reply(query, sizeof query, reply, sizeof reply) == 0u);
    assert(portal_dns_reply(NULL, sizeof query, reply, sizeof reply) == 0u);
}

int main(void)
{
    credentials();
    origins();
    transactions();
    dns();
    return 0;
}
