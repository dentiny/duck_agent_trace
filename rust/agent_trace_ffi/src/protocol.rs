//! JSON request/response types shared across the C++ <-> Rust FFI boundary.

use std::collections::HashMap;

use agent_trace_core::SessionMetadata;
use agent_trace_lance::{
    CompactionReport, DatasetStats, LanceTarget, SessionCursor, WrittenSegmentReceipt,
};
use agent_trace_tail::{DiscoveredTraceStream, FileWatermarkState, ReadOptions, TraceDeltaLine};
use serde::{Deserialize, Serialize};
use uuid::Uuid;

#[derive(Debug, Default, Deserialize)]
pub struct DiscoverRequest {
    #[serde(default)]
    pub root_dir: Option<String>,
    #[serde(default)]
    pub harness: Option<String>,
    #[serde(default)]
    pub home_dir: Option<String>,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct DiscoverResponse {
    pub streams: Vec<DiscoveredTraceStream>,
}

#[derive(Debug, Default, Deserialize)]
pub struct ReadDeltasRequest {
    #[serde(default)]
    pub root_dir: Option<String>,
    #[serde(default)]
    pub harness: Option<String>,
    #[serde(default)]
    pub home_dir: Option<String>,
    #[serde(default)]
    pub watermarks: Vec<FileWatermarkState>,
    #[serde(default)]
    pub read_options: ReadOptions,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct ReadDeltasResponse {
    pub lines: Vec<TraceDeltaLine>,
    pub updated_watermarks: Vec<FileWatermarkState>,
}

#[derive(Debug, Default, Deserialize)]
pub struct NormalizeDeltasRequest {
    #[serde(default)]
    pub lines: Vec<TraceDeltaLine>,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct NormalizedStepRow {
    pub file_key: String,
    pub harness: String,
    pub session_id: String,
    pub generation: u64,
    pub line_offset: u64,
    pub step_id: i64,
    pub timestamp: Option<String>,
    pub source: String,
    pub model_name: Option<String>,
    pub message: String,
    pub reasoning_content: Option<String>,
    pub tool_calls_json: Option<String>,
    pub observation_json: Option<String>,
    pub input_tokens: Option<i64>,
    pub cached_tokens: Option<i64>,
    pub output_tokens: Option<i64>,
    pub cost_usd: Option<f64>,
    pub atif_step_json: String,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct NormalizeDeltasResponse {
    pub steps: Vec<NormalizedStepRow>,
    pub malformed_lines: u64,
}

#[derive(Debug, Deserialize)]
pub struct SyncSegmentOptions {
    pub max_steps_per_segment: Option<usize>,
    pub max_bytes_per_segment: Option<usize>,
    pub user_id: Option<String>,
    pub redaction_version: Option<String>,
    #[serde(default)]
    pub opt_in_training: bool,
}

#[derive(Debug, Default, Deserialize)]
pub struct SyncCompactionTrigger {
    /// Force compaction on this tick regardless of fragment count.
    #[serde(default)]
    pub force: bool,
    /// Trigger compaction if dataset `fragment_count >= min_fragments` after append.
    pub min_fragments: Option<usize>,
    /// Optional target rows per fragment passed to Lance `CompactionOptions`.
    pub target_rows_per_fragment: Option<usize>,
}

#[derive(Debug, Deserialize)]
pub struct SyncLanceRequest {
    #[serde(default)]
    pub root_dir: Option<String>,
    #[serde(default)]
    pub harness: Option<String>,
    #[serde(default)]
    pub home_dir: Option<String>,
    #[serde(default)]
    pub watermarks: Vec<FileWatermarkState>,
    #[serde(default)]
    pub cursors: Vec<SessionCursor>,
    #[serde(default)]
    pub read_options: ReadOptions,
    pub segment_options: SyncSegmentOptions,
    pub target: LanceTarget,
    #[serde(default)]
    pub compaction: SyncCompactionTrigger,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct SessionSyncSummary {
    pub harness: String,
    pub session_id: String,
    pub steps_added: i64,
    pub input_tokens_added: i64,
    pub cached_tokens_added: i64,
    pub output_tokens_added: i64,
    pub cost_usd_added: f64,
    pub metadata: SessionMetadata,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct SegmentCatalogEntry {
    pub harness: String,
    pub session_id: String,
    pub segment_idx: i32,
    pub trial_id: Uuid,
    pub job_id: Uuid,
    pub trajectory_id: String,
    pub step_start: i32,
    pub step_end: i32,
    pub step_count: i32,
    pub lance_uri: String,
    pub row_offset: i64,
    pub lance_version: u64,
    pub redaction_version: String,
    pub redaction_hits: i32,
    pub quarantined: bool,
    pub quarantine_reason: Option<String>,
    pub opt_in_training: bool,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct SyncLanceResponse {
    pub files_scanned: usize,
    pub lines_read: usize,
    pub steps_normalized: usize,
    pub malformed_lines: u64,
    pub segments_written: usize,
    pub updated_watermarks: Vec<FileWatermarkState>,
    pub updated_cursors: Vec<SessionCursor>,
    pub sessions: Vec<SessionSyncSummary>,
    pub segments: Vec<SegmentCatalogEntry>,
    pub receipts: Vec<WrittenSegmentReceipt>,
    pub dataset_stats: Option<DatasetStats>,
    pub compaction_report: Option<CompactionReport>,
}

#[derive(Debug, Deserialize)]
pub struct DatasetStatsRequest {
    pub target: LanceTarget,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct DatasetStatsResponse {
    pub stats: Option<DatasetStats>,
}

#[derive(Debug, Deserialize)]
pub struct CompactDatasetRequest {
    pub target: LanceTarget,
    pub target_rows_per_fragment: Option<usize>,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct CompactDatasetResponse {
    pub report: CompactionReport,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct TargetOptions {
    pub uri: String,
    #[serde(default)]
    pub storage_options: HashMap<String, String>,
}
