CREATE SCHEMA IF NOT EXISTS agent_trace_local;

CREATE TABLE agent_trace_local.local_file_watermarks (
    file_key           VARCHAR PRIMARY KEY CHECK (regexp_matches(file_key, '\S')),
    harness            VARCHAR NOT NULL CHECK (harness IN ('codex', 'claude-code', 'antigravity', 'cursor')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    generation         BIGINT  NOT NULL DEFAULT 1 CHECK (generation >= 1),
    acked_offset       BIGINT  NOT NULL DEFAULT 0 CHECK (acked_offset >= 0),
    last_chunk_name    VARCHAR,
    carry_over_buf     VARCHAR,
    prefix_4k_sha256   VARCHAR,
    last_mtime_ns      BIGINT  NOT NULL,
    last_size          BIGINT  NOT NULL CHECK (last_size >= 0),
    updated_at         TIMESTAMPTZ NOT NULL
);

CREATE TABLE agent_trace_local.local_session_cursors (
    harness            VARCHAR NOT NULL CHECK (harness IN ('codex', 'claude-code', 'antigravity', 'cursor')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    total_steps        BIGINT  NOT NULL DEFAULT 0 CHECK (total_steps >= 0),
    flushed_step_idx   BIGINT  NOT NULL DEFAULT -1 CHECK (flushed_step_idx >= -1),
    next_segment_idx   INTEGER NOT NULL DEFAULT 0 CHECK (next_segment_idx >= 0),
    last_event_ts      TIMESTAMPTZ,
    dirty              BOOLEAN NOT NULL DEFAULT false,
    PRIMARY KEY (harness, session_id)
);

CREATE TABLE agent_trace_local.local_media_hashes (
    harness            VARCHAR NOT NULL CHECK (harness IN ('codex', 'claude-code', 'antigravity', 'cursor')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    rel_path           VARCHAR NOT NULL CHECK (regexp_matches(rel_path, '\S')),
    sha256             VARCHAR NOT NULL CHECK (regexp_matches(sha256, '\S')),
    size_bytes         BIGINT  NOT NULL CHECK (size_bytes >= 0),
    updated_at         TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (harness, session_id, rel_path)
);
