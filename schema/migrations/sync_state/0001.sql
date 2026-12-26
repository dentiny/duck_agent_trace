CREATE SCHEMA IF NOT EXISTS agent_trace_state;

CREATE TABLE agent_trace_state.subscriptions (
    name              VARCHAR PRIMARY KEY CHECK (regexp_matches(name, '\S')),
    source            STRUCT(
                          root_dir VARCHAR,
                          harness  VARCHAR
                      ) NOT NULL
                      CHECK (
                          (source.root_dir IS NULL OR regexp_matches(source.root_dir, '\S'))
                          AND (source.harness IS NULL OR regexp_matches(source.harness, '\S'))
                      ),
    lance             STRUCT(
                          uri                   VARCHAR,
                          max_steps_per_segment INTEGER,
                          compact_min_fragments INTEGER
                      ) NOT NULL
                      CHECK (
                          lance.uri IS NOT NULL AND regexp_matches(lance.uri, '\S')
                          AND lance.max_steps_per_segment IS NOT NULL AND lance.max_steps_per_segment > 0
                          AND (lance.compact_min_fragments IS NULL OR lance.compact_min_fragments >= 2)
                      ),
    user_id           VARCHAR CHECK (user_id IS NULL OR regexp_matches(user_id, '\S')),
    poll_interval_ms  BIGINT  NOT NULL DEFAULT 300000 CHECK (poll_interval_ms >= 100),
    enabled           BOOLEAN NOT NULL DEFAULT true,
    updated_at        TIMESTAMPTZ NOT NULL
);

CREATE TABLE agent_trace_state.file_watermarks (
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

CREATE TABLE agent_trace_state.session_cursors (
    subscription_name  VARCHAR NOT NULL DEFAULT '__default__' CHECK (regexp_matches(subscription_name, '\S')),
    harness            VARCHAR NOT NULL CHECK (regexp_matches(harness, '\S')),
    session_id         VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    flushed_step_idx   BIGINT  NOT NULL DEFAULT -1 CHECK (flushed_step_idx >= -1),
    next_segment_idx   INTEGER NOT NULL DEFAULT 0 CHECK (next_segment_idx >= 0),
    updated_at         TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (subscription_name, harness, session_id)
);
