INSERT INTO {{catalog}}.agent_trace_state.subscriptions (
    name,
    source,
    lance,
    user_id,
    poll_interval_ms,
    created_at,
    updated_at
)
VALUES ($1, $2, $3, $4, $5, now(), now())
ON CONFLICT (name) DO UPDATE SET
    source = EXCLUDED.source,
    lance = EXCLUDED.lance,
    user_id = EXCLUDED.user_id,
    poll_interval_ms = EXCLUDED.poll_interval_ms,
    updated_at = now();
