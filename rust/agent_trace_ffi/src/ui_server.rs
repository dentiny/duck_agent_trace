//! Embedded HTTP server for the Harbor Trajectory Viewer and Lance Data Viewer.

use std::collections::{BTreeMap, BTreeSet};
use std::num::NonZeroU64;
use std::sync::Arc;

use agent_trace_lance::{dataset_stats, LanceTarget};
use arrow_json::writer::JsonArray;
use arrow_json::WriterBuilder;
use axum::extract::{Path as AxumPath, Query, State};
use axum::http::header::{CONTENT_SECURITY_POLICY, CONTENT_TYPE};
use axum::http::StatusCode;
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::{Json, Router};
use futures::TryStreamExt;
use lance::dataset::builder::DatasetBuilder;
use lance::Dataset;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use tokio::net::TcpListener;
use tokio::sync::oneshot;

use crate::lance_engine::tokio_runtime;

const INDEX_HTML: &str = include_str!("../ui/index.html");
const APP_CSS: &str = include_str!("../ui/app.css");
const APP_JS: &str = include_str!("../ui/app.js");

const CSP_HEADER: &str = "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'";

const SESSION_META_COLUMNS: &[&str] = &[
    "harness",
    "session_id",
    "user_id",
    "segment_idx",
    "step_count",
    "model_name",
    "workspace_uri",
    "git_repo",
    "git_branch",
    "first_event_ts",
    "last_event_ts",
    "total_input_tokens",
    "total_cached_tokens",
    "total_output_tokens",
    "total_cost_usd",
    "quarantined",
    "schema_version",
];

const SESSION_DETAIL_COLUMNS: &[&str] = &[
    "trajectory_id",
    "harness",
    "session_id",
    "user_id",
    "segment_idx",
    "step_start",
    "step_end",
    "step_count",
    "model_name",
    "workspace_uri",
    "git_repo",
    "git_branch",
    "first_event_ts",
    "last_event_ts",
    "total_input_tokens",
    "total_cached_tokens",
    "total_output_tokens",
    "total_cost_usd",
    "quarantined",
    "schema_version",
    "atif_trajectory_json",
];

/// Configured Lance dataset exposed in the embedded viewer.
#[derive(Debug, Clone)]
pub struct UiDatasetConfig {
    pub name: String,
    pub target: LanceTarget,
    pub harness: Option<String>,
    pub filepath: Option<String>,
}

/// Opaque handle owning the background axum server shutdown trigger.
#[derive(Debug)]
pub struct UiServerHandle {
    shutdown_tx: Option<oneshot::Sender<()>>,
    pub bound_port: u16,
}

impl UiServerHandle {
    pub fn stop(&mut self) {
        if let Some(tx) = self.shutdown_tx.take() {
            let _ = tx.send(());
        }
    }
}

impl Drop for UiServerHandle {
    fn drop(&mut self) {
        self.stop();
    }
}

#[derive(Debug)]
struct AppState {
    datasets: Vec<UiDatasetConfig>,
}

#[derive(Debug, Serialize)]
struct DatasetEntryDto {
    index: usize,
    name: String,
    lance_uri: String,
    harness: Option<String>,
    filepath: Option<String>,
    exists: bool,
    lance_version: u64,
    row_count: u64,
    fragment_count: u64,
}

#[derive(Debug, Serialize)]
struct SessionSummaryDto {
    harness: String,
    session_id: String,
    user_id: Option<String>,
    segment_count: usize,
    step_count: i64,
    models: Vec<String>,
    workspace_uri: Option<String>,
    git_repo: Option<String>,
    git_branch: Option<String>,
    first_event_ts: Option<String>,
    last_event_ts: Option<String>,
    total_input_tokens: i64,
    total_cached_tokens: i64,
    total_output_tokens: i64,
    total_cost_usd: f64,
    quarantined: bool,
    schema_version: String,
}

#[derive(Debug, Deserialize)]
struct SessionDetailQuery {
    harness: Option<String>,
}

#[derive(Debug, Deserialize)]
struct VersionQuery {
    version: Option<u64>,
}

#[derive(Debug, Deserialize)]
struct RowsQuery {
    version: Option<u64>,
    offset: Option<usize>,
    limit: Option<usize>,
}

#[derive(Debug, Serialize)]
struct SchemaFieldDto {
    id: i32,
    name: String,
    data_type: String,
    nullable: bool,
}

#[derive(Debug, Serialize)]
struct VersionDto {
    version: u64,
    timestamp: String,
    metadata: BTreeMap<String, String>,
}

#[derive(Debug, Serialize)]
struct DataFileDto {
    path: String,
    format_version: String,
    file_size_bytes: Option<u64>,
}

#[derive(Debug, Serialize)]
struct FragmentDto {
    id: u64,
    physical_rows: usize,
    visible_rows: usize,
    deleted_rows: usize,
    data_files: Vec<DataFileDto>,
}

fn api_error(status: StatusCode, message: impl Into<String>) -> Response {
    (status, Json(json!({ "error": message.into() }))).into_response()
}

fn lookup_dataset(state: &AppState, idx: usize) -> Result<&UiDatasetConfig, Response> {
    state.datasets.get(idx).ok_or_else(|| {
        api_error(
            StatusCode::NOT_FOUND,
            format!("unknown dataset index {idx}"),
        )
    })
}

async fn open_lance_dataset(
    target: &LanceTarget,
    version: Option<u64>,
) -> Result<Dataset, Response> {
    let mut builder = DatasetBuilder::from_uri(&target.uri);
    if !target.storage_options.is_empty() {
        builder = builder.with_storage_options(target.storage_options.clone());
    }
    let ds = builder.load().await.map_err(|e| {
        api_error(
            StatusCode::NOT_FOUND,
            format!("failed to open dataset: {e}"),
        )
    })?;
    match version {
        Some(ver) => ds.checkout_version(ver).await.map_err(|e| {
            api_error(
                StatusCode::BAD_REQUEST,
                format!("failed to checkout version {ver}: {e}"),
            )
        }),
        None => Ok(ds),
    }
}

async fn scan_projected_json_rows(
    ds: &Dataset,
    requested_cols: &[&str],
    filter: Option<&str>,
    offset: Option<usize>,
    limit: Option<usize>,
) -> Result<Vec<serde_json::Map<String, Value>>, Response> {
    let schema_names: BTreeSet<&str> = ds.schema().fields.iter().map(|f| f.name.as_str()).collect();
    let cols: Vec<&str> = requested_cols
        .iter()
        .copied()
        .filter(|c| schema_names.contains(c))
        .collect();

    let mut scanner = ds.scan();
    if !cols.is_empty() {
        scanner.project(&cols).map_err(|e| {
            api_error(
                StatusCode::INTERNAL_SERVER_ERROR,
                format!("projection error: {e}"),
            )
        })?;
    }
    if let Some(expr) = filter {
        scanner
            .filter(expr)
            .map_err(|e| api_error(StatusCode::BAD_REQUEST, format!("filter error: {e}")))?;
    }
    if limit.is_some() || offset.is_some() {
        let lim = limit.map(|v| i64::try_from(v).unwrap_or(i64::MAX));
        let off = offset.map(|v| i64::try_from(v).unwrap_or(i64::MAX));
        scanner
            .limit(lim, off)
            .map_err(|e| api_error(StatusCode::BAD_REQUEST, format!("limit/offset error: {e}")))?;
    }

    let batches: Vec<_> = scanner
        .try_into_stream()
        .await
        .map_err(|e| {
            api_error(
                StatusCode::INTERNAL_SERVER_ERROR,
                format!("scan error: {e}"),
            )
        })?
        .try_collect()
        .await
        .map_err(|e| {
            api_error(
                StatusCode::INTERNAL_SERVER_ERROR,
                format!("read error: {e}"),
            )
        })?;

    let refs: Vec<&_> = batches.iter().collect();
    if refs.is_empty() {
        return Ok(Vec::new());
    }
    let mut writer = WriterBuilder::new()
        .with_explicit_nulls(true)
        .build::<_, JsonArray>(Vec::new());
    writer.write_batches(&refs).map_err(|e| {
        api_error(
            StatusCode::INTERNAL_SERVER_ERROR,
            format!("JSON conversion error: {e}"),
        )
    })?;
    writer.finish().map_err(|e| {
        api_error(
            StatusCode::INTERNAL_SERVER_ERROR,
            format!("JSON writer finish error: {e}"),
        )
    })?;
    serde_json::from_slice(&writer.into_inner()).map_err(|e| {
        api_error(
            StatusCode::INTERNAL_SERVER_ERROR,
            format!("JSON parse error: {e}"),
        )
    })
}

fn str_field(row: &serde_json::Map<String, Value>, key: &str) -> Option<String> {
    row.get(key)
        .and_then(Value::as_str)
        .map(str::to_owned)
        .filter(|s| !s.is_empty())
}

fn i64_field(row: &serde_json::Map<String, Value>, key: &str) -> i64 {
    row.get(key).and_then(Value::as_i64).unwrap_or(0)
}

fn f64_field(row: &serde_json::Map<String, Value>, key: &str) -> f64 {
    row.get(key).and_then(Value::as_f64).unwrap_or(0.0)
}

fn bool_field(row: &serde_json::Map<String, Value>, key: &str) -> bool {
    row.get(key).and_then(Value::as_bool).unwrap_or(false)
}

fn sql_quote(raw: &str) -> String {
    format!("'{}'", raw.replace('\'', "''"))
}

struct SessionAgg {
    user_id: Option<String>,
    segment_count: usize,
    step_count: i64,
    models: BTreeSet<String>,
    workspace_uri: Option<String>,
    git_repo: Option<String>,
    git_branch: Option<String>,
    first_event_ts: Option<String>,
    last_event_ts: Option<String>,
    total_input_tokens: i64,
    total_cached_tokens: i64,
    total_output_tokens: i64,
    total_cost_usd: f64,
    quarantined: bool,
    schema_version: String,
}

impl Default for SessionAgg {
    fn default() -> Self {
        Self {
            user_id: None,
            segment_count: 0,
            step_count: 0,
            models: BTreeSet::new(),
            workspace_uri: None,
            git_repo: None,
            git_branch: None,
            first_event_ts: None,
            last_event_ts: None,
            total_input_tokens: 0,
            total_cached_tokens: 0,
            total_output_tokens: 0,
            total_cost_usd: 0.0,
            quarantined: false,
            schema_version: String::new(),
        }
    }
}

impl SessionAgg {
    fn merge_row(&mut self, row: &serde_json::Map<String, Value>) {
        self.segment_count += 1;
        self.step_count += i64_field(row, "step_count");
        self.total_input_tokens += i64_field(row, "total_input_tokens");
        self.total_cached_tokens += i64_field(row, "total_cached_tokens");
        self.total_output_tokens += i64_field(row, "total_output_tokens");
        self.total_cost_usd += f64_field(row, "total_cost_usd");
        self.quarantined |= bool_field(row, "quarantined");

        if self.user_id.is_none() {
            self.user_id = str_field(row, "user_id");
        }
        if let Some(m) = str_field(row, "model_name") {
            self.models.insert(m);
        }
        if self.workspace_uri.is_none() {
            self.workspace_uri = str_field(row, "workspace_uri");
        }
        if self.git_repo.is_none() {
            self.git_repo = str_field(row, "git_repo");
        }
        if self.git_branch.is_none() {
            self.git_branch = str_field(row, "git_branch");
        }
        if self.schema_version.is_empty() {
            if let Some(v) = str_field(row, "schema_version") {
                self.schema_version = v;
            }
        }
        if let Some(ts) = str_field(row, "first_event_ts") {
            let replace = self
                .first_event_ts
                .as_ref()
                .is_none_or(|cur| ts.as_str() < cur.as_str());
            if replace {
                self.first_event_ts = Some(ts);
            }
        }
        if let Some(ts) = str_field(row, "last_event_ts") {
            let replace = self
                .last_event_ts
                .as_ref()
                .is_none_or(|cur| ts.as_str() > cur.as_str());
            if replace {
                self.last_event_ts = Some(ts);
            }
        }
    }

    fn into_dto(self, harness: String, session_id: String) -> SessionSummaryDto {
        SessionSummaryDto {
            harness,
            session_id,
            user_id: self.user_id,
            segment_count: self.segment_count,
            step_count: self.step_count,
            models: self.models.into_iter().collect(),
            workspace_uri: self.workspace_uri,
            git_repo: self.git_repo,
            git_branch: self.git_branch,
            first_event_ts: self.first_event_ts,
            last_event_ts: self.last_event_ts,
            total_input_tokens: self.total_input_tokens,
            total_cached_tokens: self.total_cached_tokens,
            total_output_tokens: self.total_output_tokens,
            total_cost_usd: self.total_cost_usd,
            quarantined: self.quarantined,
            schema_version: self.schema_version,
        }
    }
}

// ---- HTTP Handlers ----

async fn serve_index() -> Response {
    (
        [
            (CONTENT_TYPE, "text/html; charset=utf-8"),
            (CONTENT_SECURITY_POLICY, CSP_HEADER),
        ],
        INDEX_HTML,
    )
        .into_response()
}

async fn serve_css() -> Response {
    ([(CONTENT_TYPE, "text/css; charset=utf-8")], APP_CSS).into_response()
}

async fn serve_js() -> Response {
    (
        [(CONTENT_TYPE, "application/javascript; charset=utf-8")],
        APP_JS,
    )
        .into_response()
}

async fn handle_list_datasets(State(state): State<Arc<AppState>>) -> Response {
    let mut out = Vec::with_capacity(state.datasets.len());
    for (index, cfg) in state.datasets.iter().enumerate() {
        let ds_stats = dataset_stats(cfg.target.clone()).await.ok().flatten();
        out.push(DatasetEntryDto {
            index,
            name: cfg.name.clone(),
            lance_uri: cfg.target.uri.clone(),
            harness: cfg.harness.clone(),
            filepath: cfg.filepath.clone(),
            exists: ds_stats.is_some(),
            lance_version: ds_stats.as_ref().map_or(0, |s| s.lance_version),
            row_count: ds_stats.as_ref().map_or(0, |s| s.row_count as u64),
            fragment_count: ds_stats.as_ref().map_or(0, |s| s.fragment_count as u64),
        });
    }
    Json(json!({ "datasets": out })).into_response()
}

async fn handle_list_sessions(
    State(state): State<Arc<AppState>>,
    AxumPath(idx): AxumPath<usize>,
) -> Response {
    let cfg = match lookup_dataset(&state, idx) {
        Ok(c) => c,
        Err(resp) => return resp,
    };
    let Ok(ds) = open_lance_dataset(&cfg.target, None).await else {
        return Json(json!({ "sessions": [] })).into_response();
    };
    let rows = match scan_projected_json_rows(&ds, SESSION_META_COLUMNS, None, None, None).await {
        Ok(r) => r,
        Err(resp) => return resp,
    };

    let mut grouped: BTreeMap<(String, String), SessionAgg> = BTreeMap::new();
    for row in &rows {
        let Some(session_id) = str_field(row, "session_id") else {
            continue;
        };
        let harness = str_field(row, "harness").unwrap_or_else(|| "unknown".to_owned());
        grouped
            .entry((harness, session_id))
            .or_default()
            .merge_row(row);
    }

    let mut sessions: Vec<SessionSummaryDto> = grouped
        .into_iter()
        .map(|((h, sid), agg)| agg.into_dto(h, sid))
        .collect();
    sessions.sort_by(|a, b| {
        b.last_event_ts
            .cmp(&a.last_event_ts)
            .then_with(|| a.session_id.cmp(&b.session_id))
    });

    Json(json!({ "sessions": sessions })).into_response()
}

async fn handle_session_detail(
    State(state): State<Arc<AppState>>,
    AxumPath((idx, session_id)): AxumPath<(usize, String)>,
    Query(q): Query<SessionDetailQuery>,
) -> Response {
    let cfg = match lookup_dataset(&state, idx) {
        Ok(c) => c,
        Err(resp) => return resp,
    };
    let ds = match open_lance_dataset(&cfg.target, None).await {
        Ok(d) => d,
        Err(resp) => return resp,
    };

    let filter = match q.harness.as_deref().filter(|s| !s.is_empty()) {
        Some(h) => format!(
            "session_id = {} AND harness = {}",
            sql_quote(&session_id),
            sql_quote(h)
        ),
        None => format!("session_id = {}", sql_quote(&session_id)),
    };

    let mut rows = match scan_projected_json_rows(
        &ds,
        SESSION_DETAIL_COLUMNS,
        Some(&filter),
        None,
        None,
    )
    .await
    {
        Ok(r) => r,
        Err(resp) => return resp,
    };
    if rows.is_empty() {
        return api_error(
            StatusCode::NOT_FOUND,
            format!("session '{session_id}' not found"),
        );
    }

    rows.sort_by_key(|r| i64_field(r, "segment_idx"));

    let mut agg = SessionAgg::default();
    let mut stitched_steps: Vec<Value> = Vec::new();
    let mut raw_segments: Vec<Value> = Vec::new();
    let mut resolved_harness = String::new();

    for row in &rows {
        if resolved_harness.is_empty() {
            resolved_harness = str_field(row, "harness").unwrap_or_else(|| "unknown".to_owned());
        }
        agg.merge_row(row);

        let segment_idx = i64_field(row, "segment_idx");
        let step_start = i64_field(row, "step_start");
        let step_end = i64_field(row, "step_end");
        let step_count = i64_field(row, "step_count");
        let schema_version = str_field(row, "schema_version").unwrap_or_default();

        let parsed_atif: Value = row
            .get("atif_trajectory_json")
            .and_then(Value::as_str)
            .and_then(|s| serde_json::from_str(s).ok())
            .unwrap_or_else(|| json!({}));

        if let Some(steps) = parsed_atif.get("steps").and_then(Value::as_array) {
            for (local_idx, step) in steps.iter().enumerate() {
                let mut step_obj = step.clone();
                if let Some(map) = step_obj.as_object_mut() {
                    map.insert("segment_idx".to_owned(), json!(segment_idx));
                    let global_idx = step_start + i64::try_from(local_idx).unwrap_or(0);
                    map.insert("global_step_idx".to_owned(), json!(global_idx));
                }
                stitched_steps.push(step_obj);
            }
        }

        raw_segments.push(json!({
            "segment_idx": segment_idx,
            "step_start": step_start,
            "step_end": step_end,
            "step_count": step_count,
            "schema_version": schema_version,
            "atif": parsed_atif,
        }));
    }

    let session_dto = agg.into_dto(resolved_harness, session_id);
    Json(json!({
        "session": session_dto,
        "steps": stitched_steps,
        "raw_segments": raw_segments,
    }))
    .into_response()
}

async fn handle_lance_overview(
    State(state): State<Arc<AppState>>,
    AxumPath(idx): AxumPath<usize>,
    Query(q): Query<VersionQuery>,
) -> Response {
    let cfg = match lookup_dataset(&state, idx) {
        Ok(c) => c,
        Err(resp) => return resp,
    };
    let ds = match open_lance_dataset(&cfg.target, q.version).await {
        Ok(d) => d,
        Err(resp) => return resp,
    };

    let active_version = ds.version().version;
    let row_count = ds.count_rows(None).await.unwrap_or(0);
    let deleted_row_count = ds.count_deleted_rows().await.unwrap_or(0);

    let mut versions: Vec<VersionDto> = ds
        .versions()
        .await
        .unwrap_or_default()
        .into_iter()
        .map(|v| VersionDto {
            version: v.version,
            timestamp: v.timestamp.to_rfc3339(),
            metadata: v.metadata,
        })
        .collect();
    versions.sort_by_key(|v| std::cmp::Reverse(v.version));

    let schema: Vec<SchemaFieldDto> = ds
        .schema()
        .fields
        .iter()
        .map(|f| SchemaFieldDto {
            id: f.id,
            name: f.name.clone(),
            data_type: format!("{:?}", f.data_type()),
            nullable: f.nullable,
        })
        .collect();

    let mut fragments = Vec::new();
    let mut total_data_file_bytes: u64 = 0;
    for frag in ds.get_fragments() {
        let meta = frag.metadata();
        let visible_rows = frag.count_rows(None).await.unwrap_or(0);
        let deleted_rows = frag.count_deletions().await.unwrap_or(0);
        let physical_rows = meta.physical_rows.unwrap_or(visible_rows + deleted_rows);
        let data_files: Vec<DataFileDto> = meta
            .files
            .iter()
            .map(|df| {
                let size = df.file_size_bytes.get().map(NonZeroU64::get);
                if let Some(bytes) = size {
                    total_data_file_bytes = total_data_file_bytes.saturating_add(bytes);
                }
                DataFileDto {
                    path: df.path.clone(),
                    format_version: format!("{}.{}", df.file_major_version, df.file_minor_version),
                    file_size_bytes: size,
                }
            })
            .collect();
        fragments.push(FragmentDto {
            id: meta.id,
            physical_rows,
            visible_rows,
            deleted_rows,
            data_files,
        });
    }

    Json(json!({
        "lance_uri": cfg.target.uri,
        "version": active_version,
        "row_count": row_count,
        "deleted_row_count": deleted_row_count,
        "fragment_count": fragments.len(),
        "total_data_file_bytes": total_data_file_bytes,
        "schema": schema,
        "versions": versions,
        "fragments": fragments,
    }))
    .into_response()
}

async fn handle_lance_rows(
    State(state): State<Arc<AppState>>,
    AxumPath(idx): AxumPath<usize>,
    Query(q): Query<RowsQuery>,
) -> Response {
    let cfg = match lookup_dataset(&state, idx) {
        Ok(c) => c,
        Err(resp) => return resp,
    };
    let ds = match open_lance_dataset(&cfg.target, q.version).await {
        Ok(d) => d,
        Err(resp) => return resp,
    };

    let active_version = ds.version().version;
    let total_rows = ds.count_rows(None).await.unwrap_or(0);
    let offset = q.offset.unwrap_or(0);
    let limit = q.limit.unwrap_or(20).clamp(1, 200);

    let columns: Vec<Value> = ds
        .schema()
        .fields
        .iter()
        .map(|f| json!({ "name": f.name, "data_type": format!("{:?}", f.data_type()) }))
        .collect();

    let rows = match scan_projected_json_rows(&ds, &[], None, Some(offset), Some(limit)).await {
        Ok(r) => r,
        Err(resp) => return resp,
    };

    Json(json!({
        "version": active_version,
        "total_rows": total_rows,
        "offset": offset,
        "limit": limit,
        "columns": columns,
        "rows": rows,
    }))
    .into_response()
}

fn build_router(state: Arc<AppState>) -> Router {
    Router::new()
        .route("/", get(serve_index))
        .route("/app.css", get(serve_css))
        .route("/app.js", get(serve_js))
        .route("/api/datasets", get(handle_list_datasets))
        .route("/api/datasets/{idx}/sessions", get(handle_list_sessions))
        .route(
            "/api/datasets/{idx}/sessions/{session_id}",
            get(handle_session_detail),
        )
        .route(
            "/api/datasets/{idx}/lance/overview",
            get(handle_lance_overview),
        )
        .route("/api/datasets/{idx}/lance/rows", get(handle_lance_rows))
        .with_state(state)
}

/// Bind `host:port` and start the embedded viewer server on the shared Tokio runtime.
///
/// # Errors
/// Returns an error if the host/port cannot be bound or the runtime cannot be initialized.
pub fn start_ui_server(
    host: &str,
    port: u16,
    datasets: Vec<UiDatasetConfig>,
) -> Result<(Box<UiServerHandle>, u16), String> {
    if datasets.is_empty() {
        return Err("at least one Lance dataset target is required to start the viewer".to_owned());
    }
    let bind_host = if host.trim().is_empty() {
        "127.0.0.1"
    } else {
        host.trim()
    };
    let rt = tokio_runtime()?;
    let addr_str = format!("{bind_host}:{port}");
    let listener = rt
        .block_on(TcpListener::bind(&addr_str))
        .map_err(|e| format!("failed to bind viewer server on {addr_str}: {e}"))?;
    let bound_port = listener
        .local_addr()
        .map(|addr| addr.port())
        .map_err(|e| format!("failed to inspect bound socket address: {e}"))?;

    let state = Arc::new(AppState { datasets });
    let app = build_router(state);
    let (shutdown_tx, shutdown_rx) = oneshot::channel::<()>();

    rt.spawn(async move {
        let server = axum::serve(listener, app).with_graceful_shutdown(async move {
            let _ = shutdown_rx.await;
        });
        let _ = server.await;
    });

    Ok((
        Box::new(UiServerHandle {
            shutdown_tx: Some(shutdown_tx),
            bound_port,
        }),
        bound_port,
    ))
}
