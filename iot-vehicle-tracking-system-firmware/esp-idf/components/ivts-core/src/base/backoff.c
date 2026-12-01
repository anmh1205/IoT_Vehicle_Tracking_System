/**
 * @file src/base/backoff.c
 * @brief Capped exponential backoff with deterministic caller-supplied jitter.
 *
 * The modem link and OBD reconnect loops call this calculation with their own
 * attempt counts and seeds. It keeps no state. Each caller owns the retry
 * schedule and performs any wait.
 */
#include "ivts_core/base/backoff.h"
#include <stddef.h>

#define BACKOFF_MAX_SHIFT 31u /**< Shift cap in bits. A 32-bit base shifted this far fits in uint64_t. */

uint32_t ivts_backoff_ms(const ivts_backoff_t *p, uint32_t attempt, uint32_t seed)
{
    if (p == NULL)
    {
        return 1u;
    }

    uint64_t base = (p->base_ms != 0u) ? (uint64_t)p->base_ms : 1u;
    uint64_t max = ((uint64_t)p->max_ms < base) ? base : (uint64_t)p->max_ms;

    uint32_t shift = (attempt < BACKOFF_MAX_SHIFT) ? attempt : BACKOFF_MAX_SHIFT;
    uint64_t curve = base << shift;
    if (curve > max)
    {
        curve = max;
    }

    /* Add jitter after capping the exponential delay to spread retries at the cap. */
    uint64_t total = curve + ((uint64_t)seed % ((uint64_t)p->jitter_ms + 1u));
    return (total > UINT32_MAX) ? UINT32_MAX : (uint32_t)total;
}
