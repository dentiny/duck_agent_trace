CREATE TABLE agent_trace_state.subscriptions (
    name                             VARCHAR PRIMARY KEY CHECK (regexp_matches(name, '\S')),
    root_dir                         VARCHAR CHECK (root_dir IS NULL OR regexp_matches(root_dir, '\S')),
    harness                          VARCHAR CHECK (harness IS NULL OR regexp_matches(harness, '\S')),
    lance_uri                        VARCHAR NOT NULL CHECK (regexp_matches(lance_uri, '\S')),
    quack_uri                        VARCHAR CHECK (quack_uri IS NULL OR regexp_matches(quack_uri, '\S')),
    user_id                          VARCHAR CHECK (user_id IS NULL OR regexp_matches(user_id, '\S')),
    owner_email                      VARCHAR CHECK (owner_email IS NULL OR regexp_matches(owner_email, '\S')),
    host_id                          VARCHAR CHECK (host_id IS NULL OR regexp_matches(host_id, '\S')),
    cluster                          VARCHAR CHECK (cluster IS NULL OR regexp_matches(cluster, '\S')),
    poll_interval_ms                 BIGINT  NOT NULL DEFAULT 5000 CHECK (poll_interval_ms >= 100),
    max_steps_per_segment            INTEGER NOT NULL DEFAULT 100 CHECK (max_steps_per_segment > 0),
    max_bytes_per_segment            BIGINT  CHECK (max_bytes_per_segment IS NULL OR max_bytes_per_segment > 0),
    redaction_version                VARCHAR NOT NULL DEFAULT 'v1' CHECK (regexp_matches(redaction_version, '\S')),
    opt_in_training                  BOOLEAN NOT NULL DEFAULT false,
    compact_every_flushes            INTEGER CHECK (compact_every_flushes IS NULL OR compact_every_flushes > 0),
    compact_min_fragments            INTEGER CHECK (compact_min_fragments IS NULL OR compact_min_fragments >= 2),
    compact_interval_sec             BIGINT  CHECK (compact_interval_sec IS NULL OR compact_interval_sec > 0),
    compact_target_rows_per_fragment INTEGER CHECK (compact_target_rows_per_fragment IS NULL OR compact_target_rows_per_fragment > 0),
    flushes_since_compact            INTEGER NOT NULL DEFAULT 0 CHECK (flushes_since_compact >= 0),
    last_compact_at                  TIMESTAMPTZ,
    enabled                          BOOLEAN NOT NULL DEFAULT true,
    created_at                       TIMESTAMPTZ NOT NULL,
    updated_at                       TIMESTAMPTZ NOT NULL
);

CREATE TABLE agent_trace_state.file_watermarks_v2 (
    subscription_name  VARCHAR NOT NULL DEFAULT '__default__' CHECK (regexp_matches(subscription_name, '\S')),
    file_key           VARCHAR NOT NULL CHECK (regexp_matches(file_key, '\S')),
    harness            VARCHAR NOT NULL CHECK (regexp_matches(harness, '\S')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    generation         BIGINT  NOT NULL DEFAULT 1 CHECK (generation >= 1),
    acked_offset       BIGINT  NOT NULL DEFAULT 0 CHECK (acked_offset >= 0),
    cursor_token       VARCHAR,
    prefix_4k_sha256   VARCHAR,
    last_mtime_ns      BIGINT  NOT NULL,
    last_size          BIGINT  NOT NULL CHECK (last_size >= 0),
    updated_at         TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (subscription_name, file_key)
);

INSERT INTO agent_trace_state.file_watermarks_v2 (
    subscription_name, file_key, harness, session_id, generation, acked_offset,
    cursor_token, prefix_4k_sha256, last_mtime_ns, last_size, updated_at
)
SELECT
    '__default__', file_key, harness, session_id, generation, acked_offset,
    cursor_token, prefix_4k_sha256, last_mtime_ns, last_size, updated_at
FROM agent_trace_state.file_watermarks;

DROP TABLE agent_trace_state.file_watermarks;
ALTER TABLE agent_trace_state.file_watermarks_v2 RENAME TO file_watermarks;

CREATE TABLE agent_trace_state.session_cursors_v2 (
    subscription_name  VARCHAR NOT NULL DEFAULT '__default__' CHECK (regexp_matches(subscription_name, '\S')),
    harness            VARCHAR NOT NULL CHECK (regexp_matches(harness, '\S')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    total_steps        BIGINT  NOT NULL DEFAULT 0 CHECK (total_steps >= 0),
    flushed_step_idx   BIGINT  NOT NULL DEFAULT -1 CHECK (flushed_step_idx >= -1),
    next_segment_idx   INTEGER NOT NULL DEFAULT 0 CHECK (next_segment_idx >= 0),
    last_event_ts      TIMESTAMPTZ,
    dirty              BOOLEAN NOT NULL DEFAULT false,
    PRIMARY KEY (subscription_name, harness, session_id)
);

INSERT INTO agent_trace_state.session_cursors_v2 (
    subscription_name, harness, session_id, total_steps, flushed_step_idx,
    next_segment_idx, last_event_ts, dirty
)
SELECT
    '__default__', harness, session_id, total_steps, flushed_step_idx,
    next_segment_idx, last_event_ts, dirty
FROM agent_trace_state.session_cursors;

DROP TABLE agent_trace_state.session_cursors;
ALTER TABLE agent_trace_state.session_cursors_v2 RENAME TO session_cursors;
