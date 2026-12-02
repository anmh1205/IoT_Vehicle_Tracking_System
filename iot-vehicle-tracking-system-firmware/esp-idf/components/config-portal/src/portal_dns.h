/** @file src/portal_dns.h
 * @brief Bounded DNS packet parser; produces one local A answer without SDK dependencies.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

size_t portal_dns_reply(const uint8_t *packet, size_t length, uint8_t *reply, size_t capacity);
