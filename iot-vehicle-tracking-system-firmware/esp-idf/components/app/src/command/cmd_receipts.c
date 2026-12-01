/**
 * @file src/command/cmd_receipts.c
 * @brief Deduplication and durable command receipt checkpoints.
 *
 * Startup loads the recent successful command IDs. The app task owns the ring and checkpoints it
 * before ACK submission. The inbox retries a failed checkpoint without rerunning the handler in
 * the current boot. The record layer owns NVS layout and I/O.
 */
#include "persist/persist.h"
#include "command/command.h"
#include <string.h>
#include "app_internal.h"
#include "platform/log.h"
#include "storage/storage.h"

/* Startup loads the ring. The app task owns it and its checkpoint flags after startup. */
static ivts_cmd_receipts_t s_receipts; /**< Recent successful command IDs restored from NVS. */
static bool s_receipts_ready; /**< Receipt recovery permits deduplicated command execution. */
static bool s_needs_checkpoint; /**< Receipt changes still require an NVS commit. */

/** @brief Treat a missing receipt record as an empty window and report other errors. */
static bool load_receipts(void)
{
    ivts_err_t e = app_records_command_receipts_load(&s_receipts);
    if (e != IVTS_OK && e != IVTS_ERR_NOT_FOUND)
    {
        IVTS_LOGW(APP_TAG, "cmd receipts_load result=%s", ivts_err_name(e));
        return false;
    }
    return true;
}

void cmd_receipts_init(void)
{
    s_needs_checkpoint = false;
    s_receipts_ready = load_receipts();
}

bool cmd_receipts_ready(void)
{
    if (!s_receipts_ready)
    {
        s_receipts_ready = load_receipts();
    }
    return s_receipts_ready;
}

bool cmd_receipts_contains(const char *id)
{
    for (size_t i = 0; i < IVTS_CMD_RECEIPTS_COUNT; i++)
    {
        if (strcmp(s_receipts.id[i], id) == 0)
        {
            return true;
        }
    }
    return false;
}

void cmd_receipts_append(const char *id)
{
    memcpy(s_receipts.id[s_receipts.next], id, sizeof s_receipts.id[s_receipts.next]);
    s_receipts.next = (uint8_t)((s_receipts.next + 1u) % IVTS_CMD_RECEIPTS_COUNT);
    s_needs_checkpoint = true;
}

bool cmd_receipts_needs_checkpoint(void) { return s_needs_checkpoint; }

bool cmd_receipts_flush(void)
{
    if (app_records_command_receipts_save(&s_receipts) != IVTS_OK)
    {
        return false;
    }
    s_needs_checkpoint = false;
    return true;
}

bool app_cmd_retain_receipt(const char *id)
{
    if (!cmd_receipts_ready())
    {
        return false;
    }
    if (!cmd_receipts_contains(id))
    {
        cmd_receipts_append(id);
    }
    return !cmd_receipts_needs_checkpoint() || cmd_receipts_flush();
}
