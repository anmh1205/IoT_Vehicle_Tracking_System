import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import test from 'node:test';
import mqtt, { type MqttClient } from 'mqtt';
import { installBridgeIngress } from '../src/mqtt/ingress';
import { getStatus, setStatus } from '../src/cache/device-state.cache';
import { handleRawDataBatch } from '../src/handlers/rawdata.handler';
import { logger } from '../src/infrastructure/logger';
import { pool } from '../src/infrastructure/pool';
import { connectMqtt, connectPublisherMqtt, disconnectMqtt } from '../src/mqtt/client';
import { INTERNAL_TOPICS } from '../src/constants/topics';

const deviceId = 'raw-batch-test-device';
const envelope = (records: unknown[]) => Buffer.from(JSON.stringify({ v: 1, records }));

test('invalid and oversized batch envelopes are rejected before processing any record', async (t) => {
  const warnings = t.mock.method(logger, 'warn', () => {});
  const query = t.mock.method(pool, 'query', () => assert.fail('Invalid envelope reached the database'));
  for (const payload of [
    Buffer.from('{'),
    Buffer.from(JSON.stringify({ v: 2, records: [{}] })),
    envelope([]),
    envelope(Array.from({ length: 33 }, () => ({}))),
    envelope(['x'.repeat(8192)]),
  ]) {
    await handleRawDataBatch(deviceId, payload);
  }
  assert.equal(query.mock.callCount(), 0);
  assert.deepEqual(warnings.mock.calls.map(({ arguments: [entry] }) => entry.event),
    Array.from({ length: 5 }, () => 'rawdata_batch_invalid'));
});

test('batch validates and authenticates each record in order and forwards only history', async (t) => {
  const timestamp = Date.now();
  const raw = (seqNo: number) => ({
    device_id: deviceId,
    auth_token: 'test-token',
    timestamp: timestamp + seqNo,
    data: { latitude: 10, longitude: 106 },
    metadata: {
      schema_version: 'v2.0.0',
      message_id: `00000000-0000-8000-8000-00000000000${seqNo}`,
      boot_id: '00000020',
      seq_no: seqNo,
      sent_at: timestamp + seqNo,
    },
  });

  const authTokens: unknown[] = [];
  const persistedMessageIds = new Set<string>();
  const metricWrites: string[] = [];
  t.mock.method(pool, 'query', async (sql: string, params: unknown[]) => {
    if (sql.includes('FROM devices')) {
      assert.equal(params[0], deviceId);
      authTokens.push(params[1]);
      return { rows: params[1] === 'test-token' ? [{
        device_id: deviceId, current_status: 'online', payload_updated_at: new Date(timestamp).toISOString(),
      }] : [] };
    }
    if (sql.includes('INSERT INTO event_logs')) {
      const metadata = JSON.parse(String(params[4])) as { message_id: string };
      if (persistedMessageIds.has(metadata.message_id)) return { rows: [], rowCount: 0 };
      persistedMessageIds.add(metadata.message_id);
      return { rows: [{ id: persistedMessageIds.size }], rowCount: 1 };
    }
    assert.match(sql, /SELECT id\s+FROM device_sessions/);
    assert.equal(params[0], deviceId);
    return { rows: [], rowCount: 0 };
  });
  t.mock.method(globalThis, 'fetch', async (input: string | URL | Request, init?: RequestInit) => {
    if (String(input).includes('/api/v1/import/prometheus')) {
      metricWrites.push(String(init?.body ?? ''));
    }
    return new Response(null, { status: 204 });
  });

  const forwarded: Record<string, unknown>[] = [];
  const client = Object.assign(new EventEmitter(), {
    connected: true,
    publish(topic: string, message: string, options: { qos: number }, callback: () => void) {
      assert.equal(topic, INTERNAL_TOPICS.DEVICE_DATA);
      assert.equal(options.qos, 0);
      forwarded.push(JSON.parse(message).payload);
      queueMicrotask(callback);
    },
    end(_force: boolean, _options: object, callback: () => void) { callback(); },
  });
  t.mock.method(mqtt, 'connect', () => {
    queueMicrotask(() => client.emit('connect'));
    return client;
  });
  const messages = t.mock.method(logger, 'info', () => {});
  const warnings = t.mock.method(logger, 'warn', () => {});
  setStatus(deviceId, 'online', { lastPayloadTimestampMs: timestamp, lastSeqNo: 0 });
  await connectPublisherMqtt();
  await connectMqtt();
  try {
    await handleRawDataBatch(deviceId, envelope([
      raw(1), null, { ...raw(2), device_id: 'other-device' }, { ...raw(3), auth_token: 'bad-token' }, raw(4), raw(1),
    ]));
    assert.deepEqual(authTokens, ['test-token', 'bad-token', 'test-token', 'test-token']);
    assert.deepEqual(warnings.mock.calls.map(({ arguments: [entry] }) => entry.event), [
      'rawdata_payload_validation_failed', 'rawdata_device_id_mismatch', 'device_auth_failed',
    ]);
    assert.deepEqual(forwarded.map((event) => event.seq_no), [1, 4, 1]);
    assert.equal(forwarded[0].message_id, forwarded[2].message_id);
    assert.equal(metricWrites.length, 2, 'duplicate message_id must not write VictoriaMetrics twice');
    assert.ok(forwarded.every((event) => event.live_mutation === false && event.stale_reason === 'offline_replay'));
    assert.ok(forwarded.every((event) => !('auth_token' in (event.raw_payload as Record<string, unknown>))));
    assert.equal(getStatus(deviceId)?.lastSeqNo, 0);
    const summary = messages.mock.calls.map(({ arguments: [entry] }) => entry)
      .find((entry) => entry.event === 'rawdata_batch_processed');
    assert.deepEqual(summary, { deviceId, records: 6, accepted: 3, rejected: 3, unfinished: 0, event: 'rawdata_batch_processed' });
  } finally {
    await disconnectMqtt();
  }
});


test('QoS1 batch insert failure fails ingress and retry persists mixed records once', async (t) => {
  const timestamp = Date.now();
  const raw = (seqNo: number) => ({
    device_id: deviceId, auth_token: 'test-token', timestamp: timestamp + seqNo,
    data: { latitude: 10, longitude: 106 },
    metadata: { schema_version: 'v2.0.0', message_id: `00000000-0000-8000-8000-00000000000${seqNo}`,
      boot_id: '00000020', seq_no: seqNo, sent_at: timestamp + seqNo },
  });
  const stored = new Set<string>();
  const attempts: string[] = [];
  const metricWrites: string[] = [];
  let failInsert = true;
  const failure = new Error('injected event_logs failure');
  t.mock.method(pool, 'query', async (sql: string, params: unknown[]) => {
    if (sql.includes('FROM devices')) return { rows: params[1] === 'test-token' ? [{ device_id: deviceId, current_status: 'online' }] : [] };
    if (sql.includes('INSERT INTO event_logs')) {
      const id = (JSON.parse(String(params[4])) as { message_id: string }).message_id;
      attempts.push(id);
      if (id.endsWith('2') && failInsert) { failInsert = false; throw failure; }
      if (stored.has(id)) return { rows: [], rowCount: 0 };
      stored.add(id);
      return { rows: [{ id: stored.size }], rowCount: 1 };
    }
    assert.match(sql, /SELECT id\s+FROM device_sessions/);
    return { rows: [], rowCount: 0 };
  });
  t.mock.method(globalThis, 'fetch', async (input: string | URL | Request, init?: RequestInit) => {
    if (String(input).includes('/api/v1/import/prometheus')) metricWrites.push(String(init?.body ?? ''));
    return new Response(null, { status: 204 });
  });
  const forwarded: number[] = [];
  const client = Object.assign(new EventEmitter(), {
    connected: true,
    publish(_topic: string, message: string, _options: object, callback: () => void) {
      forwarded.push(JSON.parse(message).payload.seq_no);
      queueMicrotask(callback);
    },
    end(_force: boolean, _options: object, callback: () => void) { callback(); },
    handleMessage: (_packet: object, _callback: (error?: Error) => void) => {},
  });
  t.mock.method(mqtt, 'connect', () => { queueMicrotask(() => client.emit('connect')); return client; });
  t.mock.method(logger, 'error', () => {});
  const summaries = t.mock.method(logger, 'info', () => {});
  t.mock.method(logger, 'warn', () => {});
  await connectPublisherMqtt();
  await connectMqtt();
  installBridgeIngress(client as unknown as MqttClient, async (_topic, payload) => handleRawDataBatch(deviceId, payload));
  const payload = envelope([raw(1), null, { ...raw(3), auth_token: 'bad-token' }, raw(2), raw(4), raw(1)]);
  const deliver = () => new Promise<Error | undefined>((resolve) => {
    const packet = { qos: 1, messageId: 7 };
    client.emit('message', `v1/${deviceId}/rawdata/batch`, payload, packet);
    client.handleMessage(packet, resolve);
  });
  try {
    assert.equal(await deliver(), failure);
    assert.equal(stored.size, 1);
    assert.deepEqual(forwarded, [1]);
    const firstSummary = summaries.mock.calls.map(({ arguments: [entry] }) => entry)
      .find((entry) => entry.event === 'rawdata_batch_processed');
    assert.deepEqual(firstSummary, { deviceId, records: 6, accepted: 1, rejected: 2, unfinished: 3, event: 'rawdata_batch_processed' });
    assert.equal(await deliver(), undefined);
    assert.equal(await deliver(), undefined);
    assert.equal(stored.size, 3);
    assert.equal(metricWrites.length, 3);
    assert.deepEqual(attempts.map((id) => id.slice(-1)), ['1', '2', '1', '2', '4', '1', '1', '2', '4', '1']);
    assert.deepEqual(forwarded, [1, 1, 2, 4, 1, 1, 2, 4, 1]);
  } finally {
    await disconnectMqtt();
  }
});
