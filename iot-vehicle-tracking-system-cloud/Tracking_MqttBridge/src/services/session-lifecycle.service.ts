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
const MAX_START_GATE_SWEEPS = 3;
const START_GATE_RETRY_DELAY_MS = 250;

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
    // Session row IDs are not a lineage order: identity reconciliation can
    // retain an older row while retiring a newer running row. Every pending
    // closure for this device is therefore a barrier before a new start.
    const scope = { deviceId: input.deviceId };
    for (let sweep = 0; sweep < MAX_START_GATE_SWEEPS; sweep += 1) {
      await flushPending(scope);
      const pending = await outbox.pending(scope);
      if (pending.length === 0) return;

      // A leased or backed-off row must not stall shared QoS1 ingress
      // indefinitely. Fail promptly so ingress withholds PUBACK and the broker
      // redelivers on its normal reconnect cadence (currently five seconds).
      if (sweep + 1 < MAX_START_GATE_SWEEPS) {
        await new Promise((resolve) => setTimeout(resolve, START_GATE_RETRY_DELAY_MS));
      }
    }
    throw new Error(`Pending superseded-session closures remain for device ${input.deviceId}; defer replacement start`);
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
