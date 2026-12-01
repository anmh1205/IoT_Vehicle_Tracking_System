/**
 * @file src/queue/queue_peek.c
 * @brief Storage-task file peeking and cross-task access to a bounded prefix of unread frames.
 *
 * The worker owns SD reads and fills an unpublished cache. The slot mutex publishes that
 * cache and guards copies, the token and the pending count without holding the lock over I/O.
 */
#include "queue/queue.h"
#include "platform/platform.h"
#include <string.h>
#include "platform/log.h"
#include <errno.h>

/** @brief Encoded frame and the cursor immediately following it. */
typedef struct
{
    uint32_t segment, next_off; /**< Segment ID and following byte offset used to advance an acknowledged prefix. */
    uint8_t len; /**< Encoded frame payload length in bytes. */
    uint8_t data[IVTS_RECORD_MAX_SIZE]; /**< Encoded record copied under the prefix-slot mutex. */
} peek_frame_t;

static platform_mutex_t s_slot_mutex; /**< Protects cross-task copies of slots and their counters. */
static peek_frame_t
    s_frames[STORAGE_QUEUE_PEEK_MAX]; /**< Prefix cache populated by the worker and copied under the slot mutex. */
static size_t s_count; /**< Nonzero only when readers can copy frames from the cache. */
static uint32_t s_pending; /**< Pending record count, including cached frames. */
static uint32_t s_token; /**< Sequence used to assign a new nonzero token. */

void storage_queue_slot_init(void) { s_slot_mutex = platform_mutex_create(); }

void storage_queue_slot_set_count(uint32_t v)
{
    platform_mutex_lock(s_slot_mutex);
    s_pending = v;
    platform_mutex_unlock(s_slot_mutex);
}

uint32_t storage_queue_count(void)
{
    if (s_slot_mutex == NULL)
    {
        return 0;
    }
    platform_mutex_lock(s_slot_mutex);
    uint32_t v = s_pending;
    platform_mutex_unlock(s_slot_mutex);
    return v;
}

ivts_err_t storage_queue_peek_copy(size_t index, uint8_t *out, size_t cap, size_t *len, uint32_t *token)
{
    if (out == NULL || len == NULL || token == NULL || s_slot_mutex == NULL)
    {
        return IVTS_ERR_INVALID_ARG;
    }
    platform_mutex_lock(s_slot_mutex);
    ivts_err_t r = IVTS_ERR_NOT_FOUND;
    if (index < s_count)
    {
        const peek_frame_t *frame = &s_frames[index];
        if (cap < frame->len)
        {
            r = IVTS_ERR_FULL;
        }
        else
        {
            memcpy(out, frame->data, frame->len);
            *len = frame->len;
            *token = s_token;
            r = IVTS_OK;
        }
    }
    platform_mutex_unlock(s_slot_mutex);
    return r;
}

bool storage_queue_slot_is_initialized(void) { return s_slot_mutex != NULL; }

void storage_queue_slot_reset(uint32_t count)
{
    platform_mutex_lock(s_slot_mutex);
    s_count = 0;
    s_pending = count;
    platform_mutex_unlock(s_slot_mutex);
}

void storage_queue_slot_evict(uint32_t segment, uint32_t lost)
{
    platform_mutex_lock(s_slot_mutex);
    if (s_count != 0u && s_frames[0].segment == segment)
    {
        s_count = 0;
    }
    s_pending = s_pending > lost ? s_pending - lost : 0;
    platform_mutex_unlock(s_slot_mutex);
}

void storage_queue_slot_note_push(void)
{
    platform_mutex_lock(s_slot_mutex);
    s_pending++;
    platform_mutex_unlock(s_slot_mutex);
}

bool storage_queue_slot_consume(uint32_t token, size_t count, uint32_t *segment, uint32_t *offset)
{
    platform_mutex_lock(s_slot_mutex);
    bool matches = s_token == token && count != 0u && count <= s_count && count <= s_pending;
    if (matches)
    {
        const peek_frame_t *last = &s_frames[count - 1u];
        *segment = last->segment;
        *offset = last->next_off;
        s_count = 0;
        s_pending -= (uint32_t)count;
    }
    platform_mutex_unlock(s_slot_mutex);
    return matches;
}

/** @brief Publish a nonzero prefix token and count under the slot mutex, then notify the app. */
static void storage_queue_slot_publish(size_t count, uint32_t pending)
{
    platform_mutex_lock(s_slot_mutex);
    if (++s_token == 0u)
    {
        s_token++;
    }
    s_count = count;
    platform_mutex_unlock(s_slot_mutex);

    ivts_event_t ev = {.type = IVTS_EV_QUEUE_READY, .ts_ms = platform_uptime_ms()};
    ev.u.queue_ready.pending = pending;
    storage_emit(&ev);
}

/** @brief Read consecutive frames in one open segment, retaining any valid prefix before an error. */
static int storage_queue_read_prefix(const char *path, uint32_t segment, uint32_t offset, uint32_t limit, size_t *count,
                                     bool *exists)
{
    FILE *file = fopen(path, "rb");
    *exists = file != NULL;
    if (file == NULL)
    {
        return errno == ENOENT ? FRAME_END : FRAME_IO;
    }
    int result = FRAME_END;
    while (*count < STORAGE_QUEUE_PEEK_MAX && offset < limit)
    {
        peek_frame_t *frame = &s_frames[*count];
        size_t len;
        result = storage_queue_read_frame(file, offset, frame->data, &len);
        if (result <= 0)
        {
            break;
        }
        if ((uint32_t)result > limit - offset)
        {
            result = FRAME_CORRUPT;
            break;
        }
        offset += (uint32_t)result;
        frame->segment = segment;
        frame->next_off = offset;
        frame->len = (uint8_t)len;
        (*count)++;
    }
    return fclose(file) == 0 ? result : FRAME_IO;
}

/** @brief Reclaim an exhausted or corrupt cursor segment and checkpoint the next position. */
static ivts_err_t storage_queue_advance_segment(storage_queue_state_t *queue, const char *path, bool exists)
{
    uint32_t previous = queue->read_segment;
    uint32_t next = previous + 1u;
    if (!storage_queue_next_segment(queue, next, &next))
    {
        return IVTS_ERR_IO;
    }
    if (exists && remove(path) != 0 && errno != ENOENT)
    {
        return IVTS_ERR_IO;
    }
    queue->read_segment = next;
    queue->read_offset = 0;
    /* A batch spanning segments can leave older consumed files for the tail rotation to reclaim. */
    if (queue->head == previous)
    {
        queue->head = next;
    }
    storage_queue_cursor_save(queue);
    return IVTS_OK;
}

ivts_err_t storage_queue_peek_record(storage_queue_state_t *queue)
{
    if (!queue->is_open)
    {
        return IVTS_ERR_INVALID_STATE;
    }
    platform_mutex_lock(s_slot_mutex);
    bool cached = s_count != 0u;
    uint32_t pending = s_pending;
    platform_mutex_unlock(s_slot_mutex);
    if (cached || pending == 0u)
    {
        return IVTS_OK;
    }

    size_t count = 0;
    uint32_t segment = queue->read_segment;
    uint32_t offset = queue->read_offset;
    while (segment <= queue->tail)
    {
        if (segment == queue->tail && offset >= queue->tail_size)
        {
            break;
        }
        char path[48];
        storage_queue_segment_path(path, sizeof path, segment);
        bool exists;
        /* A failed append may leave bytes past the last successfully closed tail frame. */
        uint32_t limit = segment == queue->tail ? queue->tail_size : UINT32_MAX;
        int result = storage_queue_read_prefix(path, segment, offset, limit, &count, &exists);
        if (result == FRAME_IO || (!exists && segment == queue->tail))
        {
            if (count == 0u)
            {
                return IVTS_ERR_IO;
            }
            break;
        }
        if (count == 0u && result == FRAME_CORRUPT)
        {
            IVTS_LOGW(STORAGE_TAG, "queue corrupt_frame file=%s offset=%lu action=skip_segment_rest", path,
                      (unsigned long)offset);
        }
        if (count == STORAGE_QUEUE_PEEK_MAX || segment == queue->tail)
        {
            break;
        }
        if (count != 0u)
        {
            /* Look ahead across clean EOFs without moving the committed cursor. */
            if (result == FRAME_CORRUPT || !storage_queue_next_segment(queue, segment + 1u, &segment))
            {
                break;
            }
        }
        else
        {
            ivts_err_t error = storage_queue_advance_segment(queue, path, exists);
            if (error != IVTS_OK)
            {
                return error;
            }
            segment = queue->read_segment;
        }
        offset = 0;
    }
    if (count != 0u)
    {
        storage_queue_slot_publish(count, pending);
    }
    else
    {
        storage_queue_slot_set_count(0);
    }
    return IVTS_OK;
}
