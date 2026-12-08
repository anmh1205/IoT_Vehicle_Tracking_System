import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { createSupersededSessionEndFlusher } from '../src/services/session-lifecycle.service';

const databaseSource = readFileSync(
  new URL('../src/infrastructure/database.ts', import.meta.url),
  'utf8',
);
const tripServiceSource = readFileSync(
  new URL('../../Tracking_Backend/src/domain/trip/services/trip-auto.service.ts', import.meta.url),
  'utf8',
);

test('retirement and its lifecycle outbox row share the committing transaction', () => {
  const ensure = databaseSource.slice(
    databaseSource.indexOf('export const ensureDeviceSession'),
    databaseSource.indexOf('export const claimPendingSupersededSessionEnds'),
  );
  const beginAt = ensure.indexOf("await client.query('BEGIN')");
  const retireAt = ensure.indexOf('UPDATE device_sessions');
  const outboxAt = ensure.indexOf('INSERT INTO device_session_lifecycle_outbox');
  const commitAt = ensure.indexOf("await client.query('COMMIT')");

  assert.ok(beginAt >= 0 && beginAt < retireAt, 'session reconciliation has a transaction boundary');
  assert.ok(retireAt >= 0, 'the old running session is retired');
  assert.ok(outboxAt > retireAt, 'retirement creates a durable closure row');
  assert.ok(commitAt > outboxAt, 'the closure row commits atomically with retirement');
});

test('publish ambiguity survives restart and retry has one effective trip closure', async () => {
  const durableRows = new Map<number, {
    sessionId: number;
    deviceId: string;
    occurredAt: Date;
    attemptCount: number;
    claimToken: string;
    published: boolean;
  }>([[41, {
    sessionId: 41,
    deviceId: 'DEV-1',
    occurredAt: new Date('2026-12-08T10:00:00.000Z'),
    attemptCount: 0,
    claimToken: '',
    published: false,
  }]]);
  const downstreamMessages: Record<string, unknown>[] = [];
  let autoTripStatus = 'in_progress';
  let effectiveClosures = 0;
  const fakeOutbox = {
    async claim(claimToken: string, limit: number) {
      const rows = [...durableRows.values()].filter((row) => !row.published).slice(0, limit);
      return rows.map((row) => {
        row.claimToken = claimToken;
        row.attemptCount += 1;
        return { ...row };
      });
    },
    async published(sessionId: number, claimToken: string) {
      const row = durableRows.get(sessionId);
      if (row?.claimToken === claimToken) row.published = true;
    },
    async failed(sessionId: number, claimToken: string) {
      const row = durableRows.get(sessionId);
      if (row?.claimToken === claimToken) row.claimToken = '';
    },
  };
  const consume = (payload: Record<string, unknown>) => {
    downstreamMessages.push(payload);
    // Mirrors the backend's completed-trip guard keyed by device/session.
    if (autoTripStatus !== 'completed') {
      autoTripStatus = 'completed';
      effectiveClosures += 1;
    }
  };

  const firstProcess = createSupersededSessionEndFlusher(fakeOutbox, async (payload) => {
    consume(payload);
    throw new Error('publisher failed after broker/backend accepted the event');
  });
  await assert.rejects(firstProcess(), /publisher failed/);
  assert.equal(autoTripStatus, 'completed');
  assert.equal(durableRows.get(41)?.published, false, 'failed acknowledgment keeps committed row pending');

  // A new process claims the same committed row after the first process exits.
  const restartedProcess = createSupersededSessionEndFlusher(fakeOutbox, async (payload) => {
    consume(payload);
  });
  assert.equal(await restartedProcess(), 1);
  assert.equal(durableRows.get(41)?.published, true);
  assert.equal(downstreamMessages.length, 2, 'at-least-once delivery may repeat after an ambiguous ACK');
  assert.deepEqual(
    downstreamMessages.map((message) => message.message_id),
    ['superseded-session:41', 'superseded-session:41'],
  );
  assert.equal(effectiveClosures, 1, 'duplicate boundary has one effective trip closure');
  assert.equal(await restartedProcess(), 0, 'published outbox rows are not sent again');

  assert.match(tripServiceSource, /if \(trip\.status === 'completed'\)/);
});
