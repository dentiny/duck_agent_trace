# agent_trace

DuckDB extension for continuous coding-agent trajectory collection, ATIF-v1.8 normalization, incremental Lance ingestion, and background polling sync.

## Architecture

![duck_agent_trace architecture](docs/architecture.svg)


## Quick Start

```sql
LOAD agent_trace;

-- 1. Attach a persistent DuckDB database to store subscriptions, watermarks, and cursors
ATTACH 'trace_state.duckdb' AS state_db;

-- 2. Register a subscription (auto-migrates sync_state schema on first call)
SELECT * FROM agent_trace_subscribe(
    state_catalog := 'state_db',
    name := 'local_all',
    source := {'filepath': '~/.claude/projects', 'harness': 'claude-code'},
    lance := {'uri': '/tmp/agent_traces.lance', 'max_steps_per_segment': 100, 'compact_min_fragments': 8},
    user_id := 'alice',
    poll_interval_ms := 30000
);

-- 3a. Run a one-shot incremental sync
SELECT * FROM agent_trace_sync_once(state_catalog := 'state_db', subscription := 'local_all');

-- 3b. Or start the continuous background polling worker
SELECT * FROM agent_trace_start(state_catalog := 'state_db', initial_sync := true);
SELECT * FROM agent_trace_status();
SELECT * FROM agent_trace_stop();

-- 4. Query the written ATIF-v1.8 trajectory segments with DuckDB's lance extension
INSTALL lance;
LOAD lance;

SELECT trajectory_id, harness, session_id, segment_idx, step_count,
       model_name, total_input_tokens, total_output_tokens, schema_version
FROM '/tmp/agent_traces.lance'
ORDER BY session_id, segment_idx;
-- 5. Launch the embedded Harbor Trajectory Viewer + Lance Data Viewer web UI
SELECT * FROM agent_trace_ui_start(state_catalog := 'state_db', port := 4215);
-- Or inspect any standalone Lance dataset directly:
-- SELECT * FROM agent_trace_ui_start(lance_uri := '/tmp/agent_traces.lance', port := 4215);
SELECT * FROM agent_trace_ui_status();
SELECT * FROM agent_trace_ui_stop();
```

## Cloud Object Storage Credentials

Credentials are **never** persisted into `agent_trace_state.subscriptions`. Register standard DuckDB secrets in memory and `agent_trace` resolves them ephemerally per sync / stats / compact call via `SecretManager`:

```sql
CREATE SECRET team_s3 (
    TYPE S3,
    KEY_ID '...',
    SECRET '...',
    REGION 'us-west-2',
    SCOPE 's3://team-traces/'
);

SELECT * FROM agent_trace_subscribe(
    state_catalog := 'state_db',
    name := 'team_s3',
    lance := {'uri': 's3://team-traces/trajectories.lance', 'compact_min_fragments': 16},
    user_id := 'alice'
);
```

Supported URI schemes and DuckDB secret types:
- `s3://`, `s3a://`, `s3n://`, `r2://` -> `s3` / `r2` secrets
- `gs://`, `gcs://` -> `gcs` secrets
- `az://`, `abfs://`, `abfss://` -> `azure` secrets

## SQL Reference

### Subscription Management

| Function | Parameters | Returns |
| --- | --- | --- |
| `agent_trace_subscribe` | `state_catalog` (default: current DB), `name` (required), `source := STRUCT(filepath VARCHAR, harness VARCHAR)` (`filepath` accepts a directory or a single `.jsonl` session file when `harness` is set), `lance := STRUCT(uri VARCHAR, max_steps_per_segment INTEGER, compact_min_fragments INTEGER)` (`uri` required; `max_steps_per_segment` defaults to `100`; `compact_min_fragments` `>= 2` or `NULL`), `user_id`, `poll_interval_ms` (default: `300000`, `>= 100`) | `name, source, lance, user_id, poll_interval_ms, created_at, updated_at` |
| `agent_trace_update_subscription` | `state_catalog`, `name` (required), plus any subset of `source`, `lance`, `user_id`, `poll_interval_ms` (preserves untouched sibling struct fields; explicit `NULL` clears nullable fields) | `name, source, lance, user_id, poll_interval_ms, created_at, updated_at` |
| `agent_trace_unsubscribe` | `state_catalog`, `name` (required), `purge_state` (`BOOLEAN`, default `false` — when `true`, deletes scoped `file_watermarks` and `session_cursors`) | `name, removed, watermarks_purged, cursors_purged` |
| `agent_trace_subscriptions` | `state_catalog`, `name` (optional filter) | `name, source, lance, user_id, poll_interval_ms, created_at, updated_at` |

### Sync, Inspection & Compaction

| Function | Parameters | Returns |
| --- | --- | --- |
| `agent_trace_sync_once` | `state_catalog`, `subscription` (optional — syncs all subscriptions in `state_catalog` when omitted) | `subscription, lance_uri, lines_read, steps_normalized, malformed_lines, segments_written, lance_version, compacted` |
| `agent_trace_dataset_stats` | `state_catalog`, exactly one of `lance_uri` or `subscription` | `lance_uri, exists, lance_version, row_count, fragment_count` |
| `agent_trace_compact` | `state_catalog`, exactly one of `lance_uri` or `subscription`, `target_rows_per_fragment` (optional `BIGINT > 0`) | `lance_uri, fragments_removed, fragments_added, files_removed, files_added, lance_version` |

### Background Polling Worker

Subscriptions are reloaded dynamically on every wake cycle so `subscribe` / `update_subscription` / `unsubscribe` changes take effect without restarting the worker, and each subscription runs on its own `poll_interval_ms` schedule.

| Function | Parameters | Returns |
| --- | --- | --- |
| `agent_trace_start` | `state_catalog`, `subscription` (optional filter), `initial_sync` (`BOOLEAN`, default `false` — when `true`, waits for the background thread to complete its first sync cycle) | `running, state_catalog, subscription_filter, started_at` |
| `agent_trace_stop` | _(none)_ | `was_running, state_catalog, cycles_completed, total_segments_written, total_errors` |
| `agent_trace_status` | _(none)_ | `running, state_catalog, subscription, cycles_completed, total_lines_read, total_steps_normalized, total_segments_written, error_count, last_sync_at, last_lance_version, last_error` |

### Built-in Web UI (Harbor Trajectory Viewer + Lance Storage Viewer)

Serves a self-contained dual-tab web UI over HTTP on the shared Rust Tokio runtime (zero external assets, strict CSP):
- **Trajectories (Harbor Viewer)**: Two-level Harbor workflow — a searchable/filterable **Sessions** catalog with 5-column KPI metrics, drilling down into a stitched **ATIF-v1.8 Trajectory Viewer** with `Previous`/`Next` session navigation, mouse-wheel horizontal step jump strip, role-colored step cards, collapsed single-line previews for reasoning/tool calls/observations, 5-line system prompt toggle, raw segment JSON, and optional 5s auto-refresh.
- **Lance Storage**: Version history & time-travel snapshots, Arrow schema inspector, fragment/data-file storage breakdown, paginated rows, and a cell inspector that auto-detects ATIF trajectory cells (with `Trajectory`, `JSON` tree, `Markdown`, and `Raw` views).

| Function | Parameters | Returns |
| --- | --- | --- |
| `agent_trace_ui_start` | `state_catalog` (default: current DB), `subscription` (optional filter), `lance_uri` (optional standalone Lance dataset URI — mutually exclusive with `subscription`), `host` (default `'127.0.0.1'`), `port` (default `4215`, `0` for ephemeral port) | `running, url, host, port, dataset_count, started_at` |
| `agent_trace_ui_stop` | _(none)_ | `was_running, url` |
| `agent_trace_ui_status` | _(none)_ | `running, url, host, port, dataset_count, started_at` |

![Harbor Sessions Catalog](docs/images/ui-harbor-sessions.png)
![Harbor ATIF Trajectory Viewer](docs/images/ui-harbor-trajectory.png)
![Lance Storage Viewer](docs/images/ui-lance-storage.png)

### Schema Migrations

| Function | Parameters | Returns |
| --- | --- | --- |
| `migrate_agent_trace_schema` | `catalog` (default: current DB), `scope` (`'catalog'` or `'sync_state'`, default `'catalog'`) | `catalog, scope, schema_version` |

## Lance Output Schema

Each synced row in a Lance dataset is a validated **ATIF-v1.8** trajectory segment written by `agent-trace-lance`:

- Identity & cursor: `trajectory_id`, `trial_id`, `job_id`, `user_id`, `harness`, `session_id`, `segment_idx`, `step_start`, `step_end`, `step_count`
- Context & metrics: `model_name`, `workspace_uri`, `git_repo`, `git_branch`, `first_event_ts`, `last_event_ts`, `total_input_tokens`, `total_cached_tokens`, `total_output_tokens`, `total_cost_usd`
- Governance & payload: `redaction_version`, `redaction_hits`, `quarantined`, `quarantine_reason`, `opt_in_training`, `schema_version` (`'ATIF-v1.8'`), `atif_trajectory_json`
