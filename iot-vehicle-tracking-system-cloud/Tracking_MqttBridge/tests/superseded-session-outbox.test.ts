import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import {
  createSupersededSessionEndFlusher,
  createSupersededSessionStartGate,
} from '../src/services/session-lifecycle.service';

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
    async pending() {
      return [...durableRows.values()].filter((row) => !row.published).map((row) => ({
        sessionId: row.sessionId,
        nextAttemptAt: new Date(0),
        claimUntil: null,
      }));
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

test('replacement start gate drains every predecessor on replay and waits for a background lease', async () => {
  const now = Date.now();
  const rows = new Map<number, {
    sessionId: number;
    deviceId: string;
    occurredAt: Date;
    attemptCount: number;
    claimToken: string | null;
    claimUntil: number | null;
    nextAttemptAt: number;
    published: boolean;
  }>();
  for (let sessionId = 1; sessionId <= 57; sessionId += 1) {
    rows.set(sessionId, {
      sessionId,
      deviceId: 'DEV-1',
      occurredAt: new Date(now),
      attemptCount: 0,
      claimToken: null,
      claimUntil: null,
      nextAttemptAt: now,
      published: false,
    });
  }
  rows.set(80, {
    sessionId: 80,
    deviceId: 'DEV-2',
    occurredAt: new Date(now),
    attemptCount: 0,
    claimToken: null,
    claimUntil: null,
    nextAttemptAt: now,
    published: false,
  });
  rows.set(101, {
    sessionId: 101,
    deviceId: 'DEV-1',
    occurredAt: new Date(now),
    attemptCount: 0,
    claimToken: null,
    claimUntil: null,
    nextAttemptAt: now,
    published: false,
  });
  const events: string[] = [];
  const outbox = {
    async claim(claimToken: string, limit: number, scope?: { deviceId: string }) {
      return [...rows.values()]
        .filter((row) => !row.published && row.nextAttemptAt <= Date.now() && (row.claimUntil === null || row.claimUntil <= Date.now()))
        .filter((row) => !scope || row.deviceId === scope.deviceId)
        .sort((left, right) => left.sessionId - right.sessionId)
        .slice(0, limit)
        .map((row) => {
          row.claimToken = claimToken;
          row.claimUntil = Date.now() + 30_000;
          row.attemptCount += 1;
          return { ...row, claimToken };
        });
    },
    async pending(scope: { deviceId: string }) {
      return [...rows.values()]
        .filter((row) => !row.published && row.deviceId === scope.deviceId)
        .map((row) => ({
          sessionId: row.sessionId,
          nextAttemptAt: new Date(row.nextAttemptAt),
          claimUntil: row.claimUntil === null ? null : new Date(row.claimUntil),
        }));
    },
    async published(sessionId: number, claimToken: string) {
      const row = rows.get(sessionId);
      if (row?.claimToken === claimToken) {
        row.published = true;
        row.claimToken = null;
        row.claimUntil = null;
      }
    },
    async failed(sessionId: number, claimToken: string) {
      const row = rows.get(sessionId);
      if (row?.claimToken === claimToken) {
        row.claimToken = null;
        row.claimUntil = null;
        row.nextAttemptAt = Date.now() + 60_000;
      }
    },
  };
  // Simulate a separate background process that already claimed the first row.
  const leased = rows.get(1)!;
  leased.claimToken = 'background-claim';
  leased.claimUntil = Date.now() + 150;
  leased.nextAttemptAt = Date.now() + 150;
  setTimeout(() => {
    events.push('ended:1');
    leased.published = true;
    leased.claimToken = null;
    leased.claimUntil = null;
  }, 70);

  const gate = createSupersededSessionStartGate(outbox, async (payload) => {
    events.push(`ended:${payload.session_id}`);
  });
  await gate({
    deviceId: 'DEV-1',
    sessionId: 100,
    retiredSessionIds: [], // Replayed start: retirement committed before the prior process stopped.
    timestampMs: now,
  });
  events.push('started:100');

  assert.equal(events.filter((event) => event.startsWith('ended:')).length, 58, 'the gate drains beyond one 50-row sweep and includes a higher-ID retired session');
  assert.equal(events.at(-1), 'started:100', 'replacement is published only after every predecessor closure');
  assert.equal(rows.get(80)?.published, false, 'another device is not included');
  assert.equal(rows.get(101)?.published, true, 'the higher-ID running session retired by identity reconciliation is closed');
});

test('a leased or unavailable outbox fails boundedly while another device can progress', async () => {
  const now = Date.now();
  const blocked = new Map<number, { sessionId: number; deviceId: string; occurredAt: Date; attemptCount: number; claimToken: string | null; claimUntil: number | null; nextAttemptAt: number; published: boolean }>();
  blocked.set(900, {
    sessionId: 900,
    deviceId: 'DEV-BLOCKED',
    occurredAt: new Date(now),
    attemptCount: 0,
    claimToken: 'other-worker',
    claimUntil: now + 60_000,
    nextAttemptAt: now + 60_000,
    published: false,
  });
  let unavailable = false;
  const outbox = {
    async claim(claimToken: string, _limit: number, scope?: { deviceId: string }) {
      if (unavailable) throw new Error('database unavailable');
      return [...blocked.values()].filter((row) => row.deviceId === scope?.deviceId && !row.published && row.nextAttemptAt <= Date.now() && (row.claimUntil === null || row.claimUntil <= Date.now())).map((row) => ({ ...row, claimToken }));
    },
    async pending(scope: { deviceId: string }) {
      if (unavailable) throw new Error('database unavailable');
      return [...blocked.values()].filter((row) => row.deviceId === scope.deviceId && !row.published).map((row) => ({
        sessionId: row.sessionId,
        nextAttemptAt: new Date(row.nextAttemptAt),
        claimUntil: row.claimUntil === null ? null : new Date(row.claimUntil),
      }));
    },
    async published(sessionId: number) { const row = blocked.get(sessionId); if (row) row.published = true; },
    async failed() {},
  };
  const gate = createSupersededSessionStartGate(outbox, async () => {});
  const input = (deviceId: string, sessionId: number) => ({ deviceId, sessionId, retiredSessionIds: [], timestampMs: now });

  const startedAt = Date.now();
  const stalled = gate(input('DEV-BLOCKED', 1));
  await gate(input('DEV-OTHER', 2));
  await assert.rejects(stalled, /Pending superseded-session closures remain/);
  assert.ok(Date.now() - startedAt < 2_000, 'a persistent lease does not block shared ingress indefinitely');

  unavailable = true;
  await assert.rejects(gate(input('DEV-UNAVAILABLE', 3)), /database unavailable/);
});
