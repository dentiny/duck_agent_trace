SELECT
    file_key,
    harness,
    session_id,
    generation,
    acked_offset,
    COALESCE(cursor_token, ''),
    COALESCE(prefix_4k_sha256, ''),
    last_mtime_ns,
    last_size
FROM {{catalog}}.agent_trace_state.file_watermarks
WHERE subscription_name = $1;
