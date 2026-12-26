INSERT INTO {{catalog}}.agent_trace_state.file_watermarks (
    subscription_name,
    file_key,
    harness,
    session_id,
    generation,
    acked_offset,
    cursor_token,
    prefix_4k_sha256,
    last_mtime_ns,
    last_size,
    updated_at
)
VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, now())
ON CONFLICT (subscription_name, file_key) DO UPDATE SET
    harness = EXCLUDED.harness,
    session_id = EXCLUDED.session_id,
    generation = EXCLUDED.generation,
    acked_offset = EXCLUDED.acked_offset,
    cursor_token = EXCLUDED.cursor_token,
    prefix_4k_sha256 = EXCLUDED.prefix_4k_sha256,
    last_mtime_ns = EXCLUDED.last_mtime_ns,
    last_size = EXCLUDED.last_size,
    updated_at = now();
