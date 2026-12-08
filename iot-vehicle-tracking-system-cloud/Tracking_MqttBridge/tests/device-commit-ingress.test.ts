import test from 'node:test';
import assert from 'node:assert/strict';
import { EventEmitter } from 'node:events';
import { readFileSync } from 'node:fs';
import type { MqttClient } from 'mqtt';
import { installBridgeIngress } from '../src/mqtt/ingress';
import { createCommittedBatchQueue } from '../src/services/committed-batch-queue';
import { subscribeToDeviceTopics } from '../src/mqtt/subscriptions';
import { DEVICE_TOPICS } from '../src/constants/topics';

const queueFor = (writeBatch: (values: readonly string[]) => Promise<void>, waitTimeoutMs = 1000) =>
  createCommittedBatchQueue<string>({
    capacity: 10, batchSize: 10, waitTimeoutMs, writeBatch,
    onDropped: () => {}, onFailure: () => {},
  });

test('sequential live updates commit promptly without a periodic flush', { timeout: 900 }, async () => {
  let writes = 0;
  const queue = queueFor(async () => { writes++; }, 250);
  for (let i = 0; i < 20; i++) await queue.enqueue('device');
  assert.equal(writes, 20);
  await queue.stop();
});

test('updates arriving during an active write trigger a follow-up without a timer', async () => {
  let release!: () => void;
  let started!: () => void;
  const startedWrite = new Promise<void>((resolve) => { started = resolve; });
  const blocked = new Promise<void>((resolve) => { release = resolve; });
  const batches: string[][] = [];
  const queue = queueFor(async (values) => {
    batches.push([...values]);
    if (batches.length === 1) { started(); await blocked; }
  });
  const first = queue.enqueue('first');
  await startedWrite;
  const second = queue.enqueue('second');
  const third = queue.enqueue('third');
  release();
  await Promise.all([first, second, third]);
  assert.deepEqual(batches, [['first'], ['second', 'third']]);
  await queue.stop();
});

test('live rawdata subscription requires QoS 1', async () => {
  let requested = -1;
  const client = {
    subscribe: (topics: Record<string, { qos: number }>, cb: (err: null, grants: { topic: string; qos: number }[]) => void) => {
      requested = topics[DEVICE_TOPICS.RAW_DATA].qos;
      cb(null, Object.entries(topics).map(([topic, value]) => ({ topic, qos: value.qos })));
    },
  } as unknown as MqttClient;
  await subscribeToDeviceTopics(client);
  assert.equal(requested, 1);
});

test('live rawdata awaits the writer and ingress waits for its commit', async () => {
  const source = readFileSync(new URL('../src/handlers/rawdata.handler.ts', import.meta.url), 'utf8');
  assert.match(source, /if \(shouldMutateLiveState\)\s*\{\s*await addUpdate\(/);
  let release!: () => void;
  const commit = new Promise<void>((resolve) => { release = resolve; });
  const queue = queueFor(async () => commit);
  const client = new EventEmitter() as MqttClient;
  installBridgeIngress(client, async () => { await queue.enqueue('device'); });
  const packet = { qos: 1, messageId: 1 } as Parameters<MqttClient['handleMessage']>[0];
  client.emit('message', 'v1/device/rawdata', Buffer.from('{}'), packet);
  let completed = false;
  const done = new Promise<void>((resolve, reject) => client.handleMessage(packet, (err) => {
    completed = true;
    if (err) reject(err); else resolve();
  }));
  await new Promise((resolve) => setImmediate(resolve));
  const flush = queue.flush();
  await new Promise((resolve) => setImmediate(resolve));
  assert.equal(completed, false);
  release();
  await flush;
  await done;
  assert.equal(completed, true);
});

test('failed commit reaches ingress as an error and the queued batch remains retryable', async () => {
  let fail = true;
  const queue = queueFor(async () => { if (fail) throw new Error('commit failed'); });
  const client = new EventEmitter() as MqttClient;
  let disconnected = false;
  client.stream = { destroy: () => { disconnected = true; } } as MqttClient['stream'];
  installBridgeIngress(client, async () => { await queue.enqueue('device'); });
  const packet = { qos: 1, messageId: 2 } as Parameters<MqttClient['handleMessage']>[0];
  client.emit('message', 'v1/device/rawdata', Buffer.from('{}'), packet);
  const done = new Promise<void>((resolve, reject) => client.handleMessage(packet, (err) => err ? reject(err) : resolve()));
  const rejected = assert.rejects(done, /commit failed/);
  await new Promise((resolve) => setImmediate(resolve));
  assert.equal(await queue.flush(), false);
  await rejected;
  assert.equal(disconnected, true);
  assert.equal(queue.pendingCount(), 1);
  fail = false;
  assert.equal(await queue.flush(true), true);
});

test('same-device updates in one transaction settle every waiter after commit', async () => {
  let release!: () => void;
  const commit = new Promise<void>((resolve) => { release = resolve; });
  const saved: string[][] = [];
  const queue = queueFor(async (values) => { saved.push([...values]); await commit; });
  let settled = 0;
  const first = queue.enqueue('device').then(() => { settled++; });
  const second = queue.enqueue('device').then(() => { settled++; });
  const flushing = queue.flush();
  await new Promise((resolve) => setImmediate(resolve));
  assert.equal(settled, 0);
  release();
  await Promise.all([first, second, flushing]);
  assert.deepEqual(saved, [['device', 'device']]);
  assert.equal(settled, 2);
});

test('shutdown flushes and settles pending work, and timeout rejects a stuck write', async () => {
  const queue = queueFor(async () => {});
  const pending = queue.enqueue('device');
  await Promise.all([pending, queue.stop()]);
  await assert.rejects(queue.enqueue('late'), /stopping/);

  const stuck = queueFor(() => new Promise<void>(() => {}), 25);
  const waiting = assert.rejects(stuck.enqueue('device'), /Timed out/);
  void stuck.flush();
  await waiting;
  await assert.rejects(stuck.stop(), /Timed out/);
});
