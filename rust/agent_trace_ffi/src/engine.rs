//! Core discovery, incremental delta reading, and ATIF-v1.8 normalization routines backing the
//! typed `#[repr(C)]` FFI entry points.

use std::collections::HashMap;
use std::path::Path;

use agent_trace_core::{
    create_normalizer, serialize_observation_json, serialize_tool_calls_json, TraceNormalizer,
};
use agent_trace_tail::{
    discover_streams, read_deltas_with_options, DiscoveredTraceStream, FileWatermarkState,
    ReadOptions, TraceDeltaLine,
};

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
struct SessionKey {
    harness: String,
    session_id: String,
}

#[derive(Debug)]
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

#[derive(Debug)]
pub struct NormalizeBatch {
    pub steps: Vec<NormalizedStepRow>,
    pub malformed_lines: u64,
}

#[derive(Debug)]
pub struct DeltaReadBatch {
    pub lines: Vec<TraceDeltaLine>,
    pub updated_watermarks: Vec<FileWatermarkState>,
}

/// Discover local trace stream files matching the filter criteria.
///
/// # Errors
/// Returns an error string if filesystem discovery fails.
pub fn handle_discover(
    root_dir: Option<&str>,
    harness: Option<&str>,
    home_dir: Option<&str>,
) -> Result<Vec<DiscoveredTraceStream>, String> {
    discover_streams(root_dir.map(Path::new), harness, home_dir.map(Path::new))
        .map_err(|e| e.to_string())
}

/// Read newly-appended delta lines relative to supplied file watermarks.
///
/// # Errors
/// Returns an error string if stream discovery or file delta reading fails.
pub fn handle_read_deltas(
    root_dir: Option<&str>,
    harness: Option<&str>,
    home_dir: Option<&str>,
    watermarks: Vec<FileWatermarkState>,
    read_options: &ReadOptions,
) -> Result<DeltaReadBatch, String> {
    let streams = discover_streams(root_dir.map(Path::new), harness, home_dir.map(Path::new))
        .map_err(|e| e.to_string())?;

    // file_key -> last committed file watermark state
    let wm_map: HashMap<String, FileWatermarkState> = watermarks
        .into_iter()
        .map(|wm| (wm.file_key.clone(), wm))
        .collect();

    let batch =
        read_deltas_with_options(&streams, &wm_map, read_options).map_err(|e| e.to_string())?;
    Ok(DeltaReadBatch {
        lines: batch.lines,
        updated_watermarks: batch.updated_watermarks,
    })
}

/// Normalize JSONL delta lines into ATIF-v1.8 step rows.
///
/// # Errors
/// Returns an error string if ATIF JSON serialization fails.
pub fn handle_normalize_deltas(lines: &[TraceDeltaLine]) -> Result<NormalizeBatch, String> {
    // harness name -> lazily-created TraceNormalizer for that harness
    let mut normalizers: HashMap<String, Box<dyn TraceNormalizer>> = HashMap::new();
    // session identity -> last assigned 1-based ATIF step_id within this batch
    let mut per_session_seq: HashMap<SessionKey, i64> = HashMap::new();
    let mut steps = Vec::new();
    let mut malformed_lines: u64 = 0;

    for delta in lines {
        let trimmed = delta.line.trim();
        if trimmed.is_empty() {
            continue;
        }
        let normalizer = normalizers
            .entry(delta.harness.clone())
            .or_insert_with(|| create_normalizer(&delta.harness));
        let Ok(parsed) = normalizer.parse_line(trimmed) else {
            malformed_lines = malformed_lines.saturating_add(1);
            continue;
        };

        for step in parsed.steps {
            let seq = per_session_seq
                .entry(SessionKey {
                    harness: delta.harness.clone(),
                    session_id: delta.session_id.clone(),
                })
                .or_insert(0);
            *seq += 1;
            let step_id = *seq;

            let tool_calls_json =
                serialize_tool_calls_json(&step.tool_calls).map_err(|e| e.to_string())?;
            let observation_json =
                serialize_observation_json(&step.observations).map_err(|e| e.to_string())?;
            let atif_step_json = step.to_atif_step_json(step_id).map_err(|e| e.to_string())?;

            steps.push(NormalizedStepRow {
                file_key: delta.file_key.clone(),
                harness: delta.harness.clone(),
                session_id: delta.session_id.clone(),
                generation: delta.generation,
                line_offset: delta.line_offset,
                step_id,
                timestamp: step.timestamp.filter(|s| !s.is_empty()),
                source: step.source.as_str().to_owned(),
                model_name: step.model_name.filter(|s| !s.is_empty()),
                message: step.message,
                reasoning_content: step.reasoning_content.filter(|s| !s.is_empty()),
                tool_calls_json,
                observation_json,
                input_tokens: step.metrics.input_tokens,
                cached_tokens: step.metrics.cached_tokens,
                output_tokens: step.metrics.output_tokens,
                cost_usd: step.metrics.cost_usd,
                atif_step_json,
            });
        }
    }

    Ok(NormalizeBatch {
        steps,
        malformed_lines,
    })
}
