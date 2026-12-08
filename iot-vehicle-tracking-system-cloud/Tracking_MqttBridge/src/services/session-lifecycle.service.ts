import { randomUUID } from 'node:crypto';
import {
  claimPendingSupersededSessionEnds,
  findPendingSupersededSessionEnds,
  markSupersededSessionEndFailed,
  markSupersededSessionEndPublished,
  type PendingSupersededSessionEnd,
  type PendingSupersededSessionEndState,
  type SupersededSessionEndScope,
} from '../infrastructure/database';
import { logger } from '../infrastructure/logger';
import { publishInternalEventDurable } from '../publishers/internal-event.publisher';

interface SupersededSessionEventInput {
  deviceId: string;
  sessionId: number;
  retiredSessionIds: number[];
  timestampMs: number;
  messageId?: string;
  schemaVersion?: string;
  seqNo?: number;
}

interface SessionLifecycleOutbox {
  claim(claimToken: string, limit: number, scope?: SupersededSessionEndScope): Promise<PendingSupersededSessionEnd[]>;
  pending(scope: SupersededSessionEndScope): Promise<PendingSupersededSessionEndState[]>;
  published(sessionId: number, claimToken: string): Promise<void>;
  failed(sessionId: number, claimToken: string, attempts: number, error: string): Promise<void>;
}

type SessionEventPublisher = (payload: Record<string, unknown>) => Promise<void>;

const MAX_BATCH_SIZE = 50;

/**
 * Publish durable rows one by one. A failure leaves its row retryable; capped
 * database backoff limits traffic while retaining the closure until accepted.
 */
export const createSupersededSessionEndFlusher = (
  outbox: SessionLifecycleOutbox,
  publish: SessionEventPublisher,
) => async (scope?: SupersededSessionEndScope): Promise<number> => {
  const claimToken = randomUUID();
  const rows = await outbox.claim(claimToken, MAX_BATCH_SIZE, scope);
  let publishedCount = 0;
  let firstError: unknown;

  for (const row of rows) {
    try {
      await publish({
        device_id: row.deviceId,
        session_id: row.sessionId,
        action: 'ended',
        boundary_source: 'bridge_superseded',
        canonical_session_id: String(row.sessionId),
        end_reason: 'superseded',
        // Stable across retries so consumers can recognize delivery ambiguity.
        message_id: `superseded-session:${row.sessionId}`,
        timestamp: new Date(row.occurredAt).toISOString(),
      });
      await outbox.published(row.sessionId, row.claimToken);
      publishedCount += 1;
    } catch (err) {
      try {
        await outbox.failed(
          row.sessionId,
          row.claimToken,
          row.attemptCount,
          err instanceof Error ? err.message : String(err),
        );
      } catch (markError) {
        logger.error(
          { err: markError, sessionId: row.sessionId, event: 'superseded_session_retry_schedule_failed' },
          'Failed to schedule superseded-session closure retry',
        );
      }
      firstError ??= err;
    }
  }

  if (firstError) throw firstError;
  return publishedCount;
};

/**
 * The same gate is used by ingress handlers and can be exercised with a
 * durable repository adapter in focused lifecycle tests.
 */
export const createSupersededSessionStartGate = (
  outbox: SessionLifecycleOutbox,
  publish: SessionEventPublisher,
) => {
  const flushPending = createSupersededSessionEndFlusher(outbox, publish);
  return async (input: SupersededSessionEventInput): Promise<void> => {
    const scope = { deviceId: input.deviceId, beforeSessionId: input.sessionId };
    while (true) {
      await flushPending(scope);
      const pending = await outbox.pending(scope);
      if (pending.length === 0) return;

      // A background flusher may hold an older claim, or a previous attempt may
      // be in backoff. Wait for that durable row to settle before the new start
      // can publish; replaying a start uses the same predecessor barrier.
      const nextAt = Math.min(...pending.map((row) => {
        const nextAttemptAt = new Date(row.nextAttemptAt).getTime();
        const claimUntil = row.claimUntil === null ? 0 : new Date(row.claimUntil).getTime();
        return Math.max(nextAttemptAt, claimUntil);
      }));
      await new Promise((resolve) => setTimeout(resolve, Math.max(25, Math.min(1_000, nextAt - Date.now()))));
    }
  };
};

const sessionLifecycleOutbox: SessionLifecycleOutbox = {
  claim: claimPendingSupersededSessionEnds,
  pending: findPendingSupersededSessionEnds,
  published: markSupersededSessionEndPublished,
  failed: markSupersededSessionEndFailed,
};

const flushPending = createSupersededSessionEndFlusher(
  sessionLifecycleOutbox,
  (payload) => publishInternalEventDurable('session', payload),
);

export const publishSupersededSessionEnds = createSupersededSessionStartGate(
  sessionLifecycleOutbox,
  (payload) => publishInternalEventDurable('session', payload),
);

let retryTimer: NodeJS.Timeout | undefined;
let flushInProgress = false;

const flushInBackground = async (): Promise<void> => {
  if (flushInProgress) return;
  flushInProgress = true;
  try {
    await flushPending();
  } catch (err) {
    logger.warn({ err, event: 'superseded_session_outbox_flush_failed' }, 'Will retry pending session closures');
  } finally {
    flushInProgress = false;
  }
};

/** Recover before ingress resumes, then poll with a fixed bounded batch cadence. */
export const startSupersededSessionEndRecovery = async (): Promise<void> => {
  if (retryTimer) return;
  await flushInBackground();
  retryTimer = setInterval(() => void flushInBackground(), 5_000);
  retryTimer.unref();
};

export const stopSupersededSessionEndRecovery = (): void => {
  if (retryTimer) clearInterval(retryTimer);
  retryTimer = undefined;
};
