UPDATE {{catalog}}.agent_trace_state.subscriptions
SET
    source = $2,
    lance = $3,
    user_id = $4,
    poll_interval_ms = $5,
    updated_at = now()
WHERE name = $1;
