INSERT INTO {{catalog}}.agent_trace_state.session_cursors (
    subscription_name,
    harness,
    session_id,
    flushed_step_idx,
    next_segment_idx,
    updated_at
)
VALUES ($1, $2, $3, $4, $5, now())
ON CONFLICT (subscription_name, harness, session_id) DO UPDATE SET
    flushed_step_idx = EXCLUDED.flushed_step_idx,
    next_segment_idx = EXCLUDED.next_segment_idx,
    updated_at = now();
