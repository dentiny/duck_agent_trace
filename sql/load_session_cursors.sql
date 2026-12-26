SELECT
    harness,
    session_id,
    flushed_step_idx,
    next_segment_idx
FROM {{catalog}}.agent_trace_state.session_cursors
WHERE subscription_name = $1;
