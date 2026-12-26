CREATE TABLE agent_trace_state.file_watermarks_v1 (
    file_key           VARCHAR PRIMARY KEY CHECK (regexp_matches(file_key, '\S')),
    harness            VARCHAR NOT NULL CHECK (regexp_matches(harness, '\S')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    generation         BIGINT  NOT NULL DEFAULT 1 CHECK (generation >= 1),
    acked_offset       BIGINT  NOT NULL DEFAULT 0 CHECK (acked_offset >= 0),
    cursor_token       VARCHAR,
    prefix_4k_sha256   VARCHAR,
    last_mtime_ns      BIGINT  NOT NULL,
    last_size          BIGINT  NOT NULL CHECK (last_size >= 0),
    updated_at         TIMESTAMPTZ NOT NULL
);

INSERT INTO agent_trace_state.file_watermarks_v1 (
    file_key, harness, session_id, generation, acked_offset,
    cursor_token, prefix_4k_sha256, last_mtime_ns, last_size, updated_at
)
SELECT
    file_key, harness, session_id, generation, acked_offset,
    cursor_token, prefix_4k_sha256, last_mtime_ns, last_size, updated_at
FROM agent_trace_state.file_watermarks
WHERE subscription_name = '__default__';

DROP TABLE agent_trace_state.file_watermarks;
ALTER TABLE agent_trace_state.file_watermarks_v1 RENAME TO file_watermarks;

CREATE TABLE agent_trace_state.session_cursors_v1 (
    harness            VARCHAR NOT NULL CHECK (regexp_matches(harness, '\S')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    total_steps        BIGINT  NOT NULL DEFAULT 0 CHECK (total_steps >= 0),
    flushed_step_idx   BIGINT  NOT NULL DEFAULT -1 CHECK (flushed_step_idx >= -1),
    next_segment_idx   INTEGER NOT NULL DEFAULT 0 CHECK (next_segment_idx >= 0),
    last_event_ts      TIMESTAMPTZ,
    dirty              BOOLEAN NOT NULL DEFAULT false,
    PRIMARY KEY (harness, session_id)
);

INSERT INTO agent_trace_state.session_cursors_v1 (
    harness, session_id, total_steps, flushed_step_idx,
    next_segment_idx, last_event_ts, dirty
)
SELECT
    harness, session_id, total_steps, flushed_step_idx,
    next_segment_idx, last_event_ts, dirty
FROM agent_trace_state.session_cursors
WHERE subscription_name = '__default__';

DROP TABLE agent_trace_state.session_cursors;
ALTER TABLE agent_trace_state.session_cursors_v1 RENAME TO session_cursors;

DROP TABLE IF EXISTS agent_trace_state.subscriptions;
