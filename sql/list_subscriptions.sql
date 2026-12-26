SELECT
    name,
    source,
    lance,
    user_id,
    poll_interval_ms,
    created_at,
    updated_at
FROM {{catalog}}.agent_trace_state.subscriptions
WHERE ($1 IS NULL OR name = $1)
ORDER BY name;
