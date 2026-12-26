CREATE SCHEMA IF NOT EXISTS agent_sessions;

CREATE TABLE agent_sessions.sessions (
    user_id             VARCHAR NOT NULL CHECK (regexp_matches(user_id, '\S')),
    owner_email         VARCHAR NOT NULL CHECK (regexp_matches(owner_email, '\S')),
    harness             VARCHAR NOT NULL CHECK (harness IN ('codex', 'claude-code', 'antigravity', 'cursor')),
    session_id          VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    host_id             VARCHAR NOT NULL CHECK (regexp_matches(host_id, '\S')),
    cluster             VARCHAR NOT NULL CHECK (regexp_matches(cluster, '\S')),
    workspace_uri       VARCHAR,
    git_repo            VARCHAR,
    git_branch          VARCHAR,
    title               VARCHAR,
    parent_session_id   VARCHAR,
    model_provider      VARCHAR,
    model_name          VARCHAR,
    total_steps         BIGINT  NOT NULL DEFAULT 0 CHECK (total_steps >= 0),
    flushed_steps       BIGINT  NOT NULL DEFAULT 0 CHECK (flushed_steps >= 0),
    total_input_tokens  BIGINT  CHECK (total_input_tokens >= 0),
    total_cached_tokens BIGINT  CHECK (total_cached_tokens >= 0),
    total_output_tokens BIGINT  CHECK (total_output_tokens >= 0),
    cost_usd            DOUBLE  CHECK (cost_usd >= 0),
    opt_in_training     BOOLEAN NOT NULL DEFAULT false,
    status              VARCHAR NOT NULL DEFAULT 'active' CHECK (status IN ('active', 'idle', 'archived')),
    first_event_ts      TIMESTAMPTZ,
    last_event_ts       TIMESTAMPTZ,
    updated_at          TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (user_id, harness, session_id)
);

CREATE TABLE agent_sessions.segments (
    user_id              VARCHAR NOT NULL CHECK (regexp_matches(user_id, '\S')),
    harness              VARCHAR NOT NULL CHECK (harness IN ('codex', 'claude-code', 'antigravity', 'cursor')),
    session_id           VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    segment_idx          INTEGER NOT NULL CHECK (segment_idx >= 0),
    trial_id             UUID    NOT NULL UNIQUE,
    job_id               UUID    NOT NULL,
    trajectory_id        VARCHAR NOT NULL UNIQUE CHECK (regexp_matches(trajectory_id, '\S')),
    step_start           INTEGER NOT NULL CHECK (step_start >= 0),
    step_end             INTEGER NOT NULL CHECK (step_end >= step_start),
    step_count           INTEGER NOT NULL CHECK (step_count > 0),
    staging_lance_uri    VARCHAR NOT NULL CHECK (regexp_matches(staging_lance_uri, '\S')),
    staging_row_offset   BIGINT  NOT NULL CHECK (staging_row_offset >= 0),
    staging_lance_ver    BIGINT,
    compacted_lance_uri  VARCHAR,
    compacted_row_offset BIGINT  CHECK (compacted_row_offset >= 0),
    compacted_version    BIGINT,
    quarantined          BOOLEAN NOT NULL DEFAULT false,
    quarantine_reason    VARCHAR,
    redaction_version    VARCHAR NOT NULL CHECK (regexp_matches(redaction_version, '\S')),
    redaction_hits       INTEGER NOT NULL DEFAULT 0 CHECK (redaction_hits >= 0),
    opt_in_training      BOOLEAN NOT NULL DEFAULT false,
    created_at           TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (user_id, harness, session_id, segment_idx)
);

CREATE TABLE agent_sessions.restore_snapshots (
    user_id             VARCHAR NOT NULL CHECK (regexp_matches(user_id, '\S')),
    harness             VARCHAR NOT NULL CHECK (harness IN ('codex', 'claude-code', 'antigravity', 'cursor')),
    session_id          VARCHAR NOT NULL CHECK (regexp_matches(session_id, '\S')),
    artifact_key        VARCHAR NOT NULL CHECK (regexp_matches(artifact_key, '\S')),
    s3_uri              VARCHAR NOT NULL CHECK (regexp_matches(s3_uri, '\S')),
    sha256              VARCHAR NOT NULL CHECK (regexp_matches(sha256, '\S')),
    size_bytes          BIGINT  NOT NULL CHECK (size_bytes >= 0),
    updated_at          TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (user_id, harness, session_id, artifact_key)
);
