//! JSON request/response types for discovery, delta reading, and ATIF-v1.8 normalization across
//! the C++ <-> Rust FFI boundary.

use agent_trace_tail::{DiscoveredTraceStream, FileWatermarkState, ReadOptions, TraceDeltaLine};
use serde::{Deserialize, Serialize};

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
