//! Core discovery, incremental delta reading, and ATIF-v1.8 normalization routines invoked by the
//! C-ABI entry points.

use std::collections::HashMap;
use std::path::Path;

use agent_trace_core::{
    create_normalizer, serialize_observation_json, serialize_tool_calls_json, TraceNormalizer,
};
use agent_trace_tail::{discover_streams, read_deltas_with_options, FileWatermarkState};

use crate::protocol::{
    DiscoverRequest, DiscoverResponse, NormalizeDeltasRequest, NormalizeDeltasResponse,
    NormalizedStepRow, ReadDeltasRequest, ReadDeltasResponse,
};

fn non_empty_path(raw: Option<&str>) -> Option<&Path> {
    raw.map(str::trim).filter(|s| !s.is_empty()).map(Path::new)
}

fn non_empty_str(raw: Option<&str>) -> Option<&str> {
    raw.map(str::trim).filter(|s| !s.is_empty())
}

/// Discover local trace stream files matching the request.
///
/// # Errors
/// Returns an error string if filesystem discovery fails.
pub fn handle_discover(req: &DiscoverRequest) -> Result<DiscoverResponse, String> {
    let streams = discover_streams(
        non_empty_path(req.root_dir.as_deref()),
        non_empty_str(req.harness.as_deref()),
        non_empty_path(req.home_dir.as_deref()),
    )
    .map_err(|e| e.to_string())?;
    Ok(DiscoverResponse { streams })
}

/// Read newly-appended delta lines relative to supplied file watermarks.
///
/// # Errors
/// Returns an error string if stream discovery or file delta reading fails.
pub fn handle_read_deltas(req: ReadDeltasRequest) -> Result<ReadDeltasResponse, String> {
    let streams = discover_streams(
        non_empty_path(req.root_dir.as_deref()),
        non_empty_str(req.harness.as_deref()),
        non_empty_path(req.home_dir.as_deref()),
    )
    .map_err(|e| e.to_string())?;

    let wm_map: HashMap<String, FileWatermarkState> = req
        .watermarks
        .into_iter()
        .map(|wm| (wm.file_key.clone(), wm))
        .collect();

    let batch = read_deltas_with_options(&streams, &wm_map, &req.read_options)
        .map_err(|e| e.to_string())?;
    Ok(ReadDeltasResponse {
        lines: batch.lines,
        updated_watermarks: batch.updated_watermarks,
    })
}

/// Normalize JSONL delta lines into ATIF-v1.8 step rows.
///
/// # Errors
/// Returns an error string if ATIF JSON serialization fails.
pub fn handle_normalize_deltas(
    req: &NormalizeDeltasRequest,
) -> Result<NormalizeDeltasResponse, String> {
    let mut normalizers: HashMap<String, Box<dyn TraceNormalizer>> = HashMap::new();
    let mut per_session_seq: HashMap<(String, String), i64> = HashMap::new();
    let mut steps = Vec::new();
    let mut malformed_lines: u64 = 0;

    for delta in &req.lines {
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
                .entry((delta.harness.clone(), delta.session_id.clone()))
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

    Ok(NormalizeDeltasResponse {
        steps,
        malformed_lines,
    })
}
