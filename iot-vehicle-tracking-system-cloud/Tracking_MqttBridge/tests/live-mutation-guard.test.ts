import test from 'node:test';
import assert from 'node:assert/strict';

import { applyTimestampTrust, shouldAcceptLiveMutation } from '../src/utils/session-runtime.util';
import { rawDataSchema, statusSchema } from '../src/validators/payload.validator';

test('timestamp trust preserves current behavior when absent and rejects explicitly untrusted live mutations', () => {
  const fresh = shouldAcceptLiveMutation({ incomingTimestampMs: 200_000, persistedWatermarkMs: 100_000 });
  const stale = shouldAcceptLiveMutation({ incomingTimestampMs: 10_000, persistedWatermarkMs: 100_000 });

  assert.equal(applyTimestampTrust(fresh, true).accept, true);
  assert.equal(applyTimestampTrust(fresh, undefined).accept, true);
  assert.equal(applyTimestampTrust(stale, undefined).accept, false);
  assert.deepEqual(applyTimestampTrust(fresh, false), {
    accept: false,
    reason: 'timestamp_untrusted',
    watermarkMs: 100_000,
  });
});

test('raw and status validators preserve trusted flags and accept older payloads without them', () => {
  const raw = {
    device_id: 'DEV-A',
    auth_token: 'token',
    timestamp: 200_000,
    data: {},
  };
  const status = {
    device_id: 'DEV-A',
    auth_token: 'token',
    status: 'heartbeat',
    timestamp: 200_000,
  };

  assert.equal(rawDataSchema.parse({ ...raw, timestamp_trusted: false }).timestamp_trusted, false);
  assert.equal(rawDataSchema.parse(raw).timestamp_trusted, undefined);
  assert.equal(statusSchema.parse({ ...status, timestamp_trusted: true }).timestamp_trusted, true);
  assert.equal(statusSchema.parse(status).timestamp_trusted, undefined);
});

test('accepts live mutation when no watermark exists', () => {
  const decision = shouldAcceptLiveMutation({
    incomingTimestampMs: 1_000,
  });

  assert.equal(decision.accept, true);
  assert.equal(decision.reason, 'fresh');
  assert.equal(decision.watermarkMs, null);
});

test('rejects stale timestamp behind persisted watermark', () => {
  const decision = shouldAcceptLiveMutation({
    incomingTimestampMs: 100_000,
    persistedWatermarkMs: 140_000,
  });

  assert.equal(decision.accept, false);
  assert.equal(decision.reason, 'stale_timestamp');
  assert.equal(decision.watermarkMs, 140_000);
});

test('rejects lower sequence number on the same boot lineage', () => {
  const decision = shouldAcceptLiveMutation({
    incomingTimestampMs: 200_000,
    incomingSeqNo: 18,
    incomingRuntimeBootId: 'boot-a',
    cachedLastPayloadTimestampMs: 190_000,
    cachedLastSeqNo: 24,
    cachedRuntimeBootId: 'boot-a',
  });

  assert.equal(decision.accept, false);
  assert.equal(decision.reason, 'stale_seq');
});

test('rejects conflicting session identity that arrives no newer than current lineage', () => {
  const decision = shouldAcceptLiveMutation({
    incomingTimestampMs: 200_000,
    incomingRuntimeBootId: 'runtime-a',
    incomingSessionBootId: 'session-a',
    incomingLocalSessionKey: 9,
    cachedLastPayloadTimestampMs: 200_000,
    cachedRuntimeBootId: 'runtime-a',
    cachedSessionBootId: 'session-a',
    cachedLocalSessionKey: 10,
  });

  assert.equal(decision.accept, false);
  assert.equal(decision.reason, 'stale_session_identity');
});

test('accepts sequence reset on a new runtime boot while session identity is preserved', () => {
  const decision = shouldAcceptLiveMutation({
    incomingTimestampMs: 201_000,
    incomingSeqNo: 1,
    incomingRuntimeBootId: 'runtime-b',
    incomingSessionBootId: 'session-a',
    incomingLocalSessionKey: 10,
    cachedLastPayloadTimestampMs: 200_000,
    cachedLastSeqNo: 24,
    cachedRuntimeBootId: 'runtime-a',
    cachedSessionBootId: 'session-a',
    cachedLocalSessionKey: 10,
  });

  assert.equal(decision.accept, true);
  assert.equal(decision.reason, 'fresh');
});

test('still rejects lower sequence numbers within one physical runtime boot', () => {
  const decision = shouldAcceptLiveMutation({
    incomingTimestampMs: 201_000,
    incomingSeqNo: 1,
    incomingRuntimeBootId: 'runtime-a',
    incomingSessionBootId: 'session-a',
    cachedLastPayloadTimestampMs: 200_000,
    cachedLastSeqNo: 24,
    cachedRuntimeBootId: 'runtime-a',
    cachedSessionBootId: 'session-a',
  });

  assert.equal(decision.accept, false);
  assert.equal(decision.reason, 'stale_seq');
});
