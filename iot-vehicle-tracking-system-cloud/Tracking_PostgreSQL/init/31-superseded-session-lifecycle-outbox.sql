-- Keep superseded-session closures durable across Bridge crashes and MQTT errors.
CREATE TABLE IF NOT EXISTS device_session_lifecycle_outbox (
    -- This is a durable event journal: parent cleanup must not erase an
    -- unpublished closure before the broker accepts it.
    session_id BIGINT PRIMARY KEY,
    device_id VARCHAR(50) NOT NULL,
    occurred_at TIMESTAMPTZ NOT NULL,
    attempt_count INT NOT NULL DEFAULT 0,
    next_attempt_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    claim_token UUID,
    claim_until TIMESTAMPTZ,
    published_at TIMESTAMPTZ,
    last_error TEXT,
    created_at TIMESTAMPTZ NOT NULL DEFAULT NOW()
);

CREATE INDEX IF NOT EXISTS idx_session_lifecycle_outbox_due
    ON device_session_lifecycle_outbox(next_attempt_at, created_at, session_id)
    WHERE published_at IS NULL;

-- Recover closures retired by earlier Bridge versions before this outbox existed.
INSERT INTO device_session_lifecycle_outbox (session_id, device_id, occurred_at)
SELECT id, device_id, COALESCE(server_session_end, updated_at, NOW())
FROM device_sessions
WHERE status = 'completed'
  AND end_reason = 'superseded'
  AND device_id IS NOT NULL
ON CONFLICT (session_id) DO NOTHING;
