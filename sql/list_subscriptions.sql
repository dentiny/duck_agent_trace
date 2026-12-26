SELECT
    name,
    root_dir,
    harness,
    lance_uri,
    quack_uri,
    user_id,
    owner_email,
    host_id,
    cluster,
    poll_interval_ms,
    max_steps_per_segment,
    max_bytes_per_segment,
    redaction_version,
    opt_in_training,
    compact_every_flushes,
    compact_min_fragments,
    compact_interval_sec,
    compact_target_rows_per_fragment,
    flushes_since_compact,
    last_compact_at,
    enabled
FROM {{catalog}}.agent_trace_state.subscriptions
WHERE ($1 IS NULL OR name = $1)
ORDER BY name;
