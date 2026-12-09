/**
 * @file src/publish/replay.c
 * @brief Offline RAW replay with a token-checked prefix pop after broker PUBACK.
 *
 * The app task builds a batch from the storage worker's peek cache. The worker owns
 * SD reads and cursor updates. This queue stores RAW captures only.
 */
#include "publish/publish.h"
#include "app_internal.h"
#include "device/device.h"
#include "platform/log.h"
#include "sdkconfig.h"
#include "session/session_tracker.h"
#include "storage/storage.h"
#include <string.h>

#define REPLAY_SINGLE_WAIT_MS 600u /**< Give a lone queued sample one more 2 Hz capture window. */

static const char s_batch_header[] = "{\"v\":1,\"records\":[";
static char s_batch[MODEM_REPLAY_PAYLOAD_MAX + 1u]; /**< App-owned batch buffer copied into the modem slot on send. */
static uint32_t s_replay_token; /**< Storage prefix token retained until replay acknowledgment. */
static size_t s_replay_count, s_replay_bytes; /**< Number of submitted records, followed by encoded batch bytes. */
static uint32_t s_pop_token; /**< Acknowledged prefix token whose pop request may still need enqueueing. */
static size_t s_pop_count; /**< Number of acknowledged records awaiting a storage pop request. */
static bool s_awaiting_peek; /**< A storage peek notification or retry deadline is pending. */
static uint64_t s_batch_hold_since_ms; /**< Uptime when a short backlog began waiting for a fuller batch, 0 if not. */
static uint64_t s_peek_requested_at_ms,
    s_single_peek_at_ms; /**< Peek request uptime, followed by the start of a lone-record batching wait. */

/** @brief Retry a missing peek notification without submitting a request on every tick. */
static void app_replay_request_peek(bool wait_for_pair)
{
    uint64_t now_ms = app_now();
    if (s_awaiting_peek && now_ms - s_peek_requested_at_ms < PEEK_RETRY_MS)
    {
        return;
    }
    /* One publish per sample can leave the tail at one record when capture and replay align. */
    if (wait_for_pair && !s_awaiting_peek)
    {
        if (s_single_peek_at_ms == 0u)
        {
            s_single_peek_at_ms = now_ms + REPLAY_SINGLE_WAIT_MS;
        }
        if (now_ms < s_single_peek_at_ms)
        {
            return;
        }
    }
    if (storage_queue_request_peek() == IVTS_OK)
    {
        s_awaiting_peek = true;
        s_peek_requested_at_ms = now_ms;
        s_single_peek_at_ms = 0u;
    }
}

/** @brief Mark the prefix for removal and retain it locally until the worker accepts the request. */
static void app_replay_pop(uint32_t token, size_t count)
{
    s_pop_token = token;
    s_pop_count = storage_queue_pop(token, count) == IVTS_OK ? 0u : count;
}

/** @brief An assigned canonical ID does not change the local session identity. */
static bool app_replay_same_session(const ivts_record_t *first, const ivts_record_t *record)
{
    return record->boot_id == first->boot_id && record->session.boot_id == first->session.boot_id &&
           record->session.local_key == first->session.local_key &&
           (record->session.local_key != 0u || record->session.canonical_id == first->session.canonical_id);
}

app_replay_result_t app_replay_until(const ivts_session_boundary_t *boundary)
{
    /* The live ACK decides whether a staged copy needs replay or can be discarded. */
    if (app_publisher_is_busy())
    {
        return REPLAY_BUSY;
    }
    bool writing = storage_queue_has_unflushed_push();
    uint32_t pending = storage_queue_count();
    if (pending == 0u)
    {
        s_pop_count = 0u;
        s_single_peek_at_ms = 0u;
        s_batch_hold_since_ms = 0u;
        return writing ? REPLAY_BUSY : REPLAY_EMPTY;
    }
#if CONFIG_IVTS_REPLAY_BATCH_MIN > 1 && CONFIG_IVTS_REPLAY_BATCH_MAX_WAIT_MS > 0
    /* Ordinary replay waits for a fuller batch rather than sending a few records per publish. Live RAW
     * keeps flowing meanwhile. A boundary flush never waits. */
    if (boundary == NULL && pending < CONFIG_IVTS_REPLAY_BATCH_MIN)
    {
        uint64_t now_ms = app_now();
        if (s_batch_hold_since_ms == 0u)
        {
            s_batch_hold_since_ms = now_ms != 0u ? now_ms : 1u;
        }
        if (now_ms - s_batch_hold_since_ms < CONFIG_IVTS_REPLAY_BATCH_MAX_WAIT_MS)
        {
            return REPLAY_BUSY;
        }
    }
#endif

    uint8_t frame[IVTS_RECORD_MAX_SIZE];
    size_t frame_len;
    uint32_t token;
    if (storage_queue_peek_copy(0u, frame, sizeof frame, &frame_len, &token) != IVTS_OK)
    {
        s_pop_count = 0u;
        app_replay_request_peek(boundary == NULL && pending == 1u);
        return REPLAY_BUSY;
    }
    s_awaiting_peek = false;
    if (token == s_pop_token)
    {
        /* A queued pop can leave the old token visible until the worker handles it. */
        if (s_pop_count != 0u)
        {
            app_replay_pop(token, s_pop_count);
        }
        return REPLAY_BUSY;
    }
    s_pop_count = 0u;

    size_t count = 0;
    size_t bytes = sizeof s_batch_header - 1u;
    memcpy(s_batch, s_batch_header, bytes);
    ivts_record_t first;
    do
    {
        ivts_record_t record;
        if (ivts_record_decode(frame, frame_len, &record) != IVTS_OK || app_messages_is_acked_live_record(&record))
        {
            /* A later undecodable or ACKed live copy gets its own pop once it reaches the head. */
            if (count == 0u)
            {
                app_replay_pop(token, 1u);
            }
            break;
        }
        if (boundary != NULL && !ivts_record_precedes_boundary(&record, boundary))
        {
            if (count == 0u)
            {
                return REPLAY_DONE_BEFORE_BOUNDARY;
            }
            break;
        }
        if (count == 0u)
        {
            first = record;
        }
        else if (!app_replay_same_session(&first, &record))
        {
            break;
        }

        size_t start = bytes + (count != 0u);
        size_t object_len;
        /* Reserve two bytes for the closing array and object, plus the encoder's NUL. */
        if (start + 2u >= sizeof s_batch ||
            app_messages_encode_replay_record(&record, s_batch + start, sizeof s_batch - start - 2u, &object_len) !=
                IVTS_OK)
        {
            break;
        }
        if (count != 0u)
        {
            s_batch[bytes] = ',';
        }
        bytes = start + object_len;
        count++;
        uint32_t next_token;
        if (count == STORAGE_QUEUE_PEEK_MAX ||
            storage_queue_peek_copy(count, frame, sizeof frame, &frame_len, &next_token) != IVTS_OK ||
            next_token != token)
        {
            break;
        }
    } while (true);

    if (count == 0u)
    {
        return REPLAY_BUSY;
    }
    memcpy(s_batch + bytes, "]}", sizeof "]}");
    bytes += sizeof "]}" - 1u;
    if (app_publisher_send(APP_MSG_RAW_REPLAY, MODEM_TOPIC_RAWDATA_BATCH, s_batch, bytes))
    {
        s_replay_token = token;
        s_replay_count = count;
        s_replay_bytes = bytes;
        s_batch_hold_since_ms = 0u;
    }
    else
    {
        IVTS_LOGI(APP_TAG, "replay batch records=%u bytes=%u result=submit_failed", (unsigned)count, (unsigned)bytes);
    }
    return REPLAY_BUSY;
}

void app_replay_tick(void)
{
    if (app_link_is_broker_up() && !app_session_has_unsent_boundary())
    {
        (void)app_replay_until(NULL);
    }
}

void app_replay_on_ack(bool ok)
{
    IVTS_LOGI(APP_TAG, "replay batch records=%u bytes=%u result=%s", (unsigned)s_replay_count, (unsigned)s_replay_bytes,
              ok ? "acked" : "failed");
    if (ok)
    {
        app_replay_pop(s_replay_token, s_replay_count);
    }
}

void app_replay_on_queue_ready(void) { s_awaiting_peek = false; }
