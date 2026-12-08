import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { Pool } from 'pg';

const databaseSource = readFileSync(new URL('../src/infrastructure/database.ts', import.meta.url), 'utf8');
const batchWriterSource = readFileSync(new URL('../src/services/batch-writer.service.ts', import.meta.url), 'utf8');
const insertStart = databaseSource.indexOf('`INSERT INTO event_logs (');
const insertEnd = databaseSource.indexOf('`', insertStart + 1);
const eventInsertSql = databaseSource.slice(insertStart + 1, insertEnd);
const updateStart = batchWriterSource.indexOf('`UPDATE devices');
const updateEnd = batchWriterSource.indexOf('`', updateStart + 1);
const deviceUpdateSql = batchWriterSource.slice(updateStart + 1, updateEnd);
const integrationTest = process.env.IVTS_PG_INTEGRATION === '1' ? test : test.skip;

integrationTest('PostgreSQL orders device live state by payload time and deduplicates event logs', async () => {
  assert.ok(eventInsertSql.includes('ON CONFLICT DO NOTHING'));
  assert.ok(deviceUpdateSql.includes('to_timestamp($13 / 1000.0) >= COALESCE(payload_updated_at'));

  const pool = new Pool({
    host: process.env.PGHOST ?? '127.0.0.1',
    port: Number(process.env.PGPORT ?? '5432'),
    user: process.env.PGUSER ?? 'ivts_test',
    password: process.env.PGPASSWORD ?? 'ivts_test_password',
    database: process.env.PGDATABASE ?? 'ivts_test',
  });
  const client = await pool.connect();
  try {
    await client.query('BEGIN');
    await client.query(`CREATE TABLE devices (
      device_id text PRIMARY KEY, current_status text, ignition_state text, motion_state text,
      vehicle_state text, device_state text, sleep_mode text, state_updated_at timestamptz,
      last_latitude double precision, last_longitude double precision, last_speed double precision,
      last_seen_at timestamptz, payload_updated_at timestamptz
    )`);
    await client.query(`CREATE TABLE device_sessions (id bigint PRIMARY KEY, status text NOT NULL)`);
    await client.query(`INSERT INTO devices (
      device_id, current_status, last_latitude, last_longitude, last_speed, last_seen_at, payload_updated_at
    ) VALUES ('DEV-A', 'running', 10, 20, 30, '2026-12-06T12:00:00Z', '2026-12-06T11:00:00Z')`);

    const update = (serverMs: number, payloadMs: number, latitude: number) => client.query(deviceUpdateSql, [
      'DEV-A', 'stopped', latitude, latitude + 1, latitude + 2, serverMs, null,
      null, null, null, null, null, payloadMs,
    ]);
    assert.equal(
      (await update(Date.parse('2026-12-06T13:00:00Z'), Date.parse('2026-12-06T10:00:00Z'), 99)).rowCount,
      0,
    );
    let state = await client.query('SELECT current_status, last_latitude, payload_updated_at FROM devices WHERE device_id = $1', ['DEV-A']);
    assert.deepEqual([state.rows[0].current_status, Number(state.rows[0].last_latitude)], ['running', 10]);

    await update(Date.parse('2026-12-06T13:01:00Z'), Date.parse('2026-12-06T11:30:00Z'), 11);
    state = await client.query('SELECT current_status, last_latitude FROM devices WHERE device_id = $1', ['DEV-A']);
    assert.deepEqual([state.rows[0].current_status, Number(state.rows[0].last_latitude)], ['stopped', 11]);

    await client.query(`CREATE TABLE event_logs (
      id bigserial PRIMARY KEY, correlation_id text, device_id text, session_id bigint,
      event_type text, event_code text, severity text, context jsonb, metadata jsonb,
      message text, device_timestamp timestamptz, server_timestamp timestamptz
    )`);
    await client.query(`CREATE UNIQUE INDEX uq_event_logs_mqtt_bridge_message
      ON event_logs(device_id, (metadata->>'message_id'))`);
    const params = [
      'bridge-1', 'DEV-A', null, JSON.stringify({ latitude: 1 }),
      JSON.stringify({ message_id: 'msg-1' }), 'MQTT Bridge telemetry forwarded', '2026-12-06T11:30:00Z',
    ];
    assert.equal((await client.query(eventInsertSql, params)).rowCount, 1);
    assert.equal((await client.query(eventInsertSql, params)).rowCount, 0);
  } finally {
    try { await client.query('ROLLBACK'); } finally { client.release(); await pool.end(); }
  }
});
