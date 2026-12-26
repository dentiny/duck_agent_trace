//! Core discovery, incremental delta reading, and ATIF-v1.8 normalization routines.

use std::collections::HashMap;
use std::ffi::c_void;
use std::path::Path;

use agent_trace_core::{
    create_normalizer, serialize_observation_json, serialize_tool_calls_json, TraceNormalizer,
};
use agent_trace_tail::{
    discover_streams, read_deltas_with_options, FileWatermarkState, ReadOptions, TraceDeltaLine,
};

use crate::ffi_types::{
    AgentTraceDeltaLine, AgentTraceDiscoverResult, AgentTraceNormalizeResult,
    AgentTraceNormalizedStep, AgentTraceOpt, AgentTraceReadDeltasResult, AgentTraceStream,
    AgentTraceWatermark, ReadDeltasOwner, SingleSliceOwner, StringArena,
};

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
struct SessionKey {
    harness: String,
    session_id: String,
}

/// Discover local trace streams and pack directly into an FFI result.
///
/// # Errors
/// Returns an error string if filesystem discovery fails.
pub fn handle_discover(
    root_dir: Option<&str>,
    harness: Option<&str>,
    home_dir: Option<&str>,
) -> Result<Box<AgentTraceDiscoverResult>, String> {
    let streams = discover_streams(root_dir.map(Path::new), harness, home_dir.map(Path::new))
        .map_err(|e| e.to_string())?;

    let mut arena = StringArena::default();
    let items: Box<[AgentTraceStream]> = streams
        .into_iter()
        .map(|s| AgentTraceStream {
            file_key: arena.push(s.file_key),
            harness: arena.push(s.harness),
            session_id: arena.push(s.session_id),
            path: arena.push(s.path.to_string_lossy().into_owned()),
            size_bytes: s.size_bytes,
            mtime_ns: s.mtime_ns,
        })
        .collect();

    let (ptr, len) = (items.as_ptr(), items.len());
    let owner = Box::new(SingleSliceOwner { items, arena });
    Ok(Box::new(AgentTraceDiscoverResult {
        items: ptr,
        len,
        owner: Box::into_raw(owner).cast::<c_void>(),
    }))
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
) -> Result<Box<AgentTraceReadDeltasResult>, String> {
    let streams = discover_streams(root_dir.map(Path::new), harness, home_dir.map(Path::new))
        .map_err(|e| e.to_string())?;

    // file_key -> last committed file watermark state
    let wm_map: HashMap<String, FileWatermarkState> = watermarks
        .into_iter()
        .map(|wm| (wm.file_key.clone(), wm))
        .collect();

    let batch =
        read_deltas_with_options(&streams, &wm_map, read_options).map_err(|e| e.to_string())?;

    let mut arena = StringArena::default();
    let lines: Box<[AgentTraceDeltaLine]> = batch
        .lines
        .into_iter()
        .map(|line| AgentTraceDeltaLine {
            file_key: arena.push(line.file_key),
            harness: arena.push(line.harness),
            session_id: arena.push(line.session_id),
            generation: line.generation,
            line_offset: line.line_offset,
            line_bytes: line.line_bytes,
            line: arena.push(line.line),
        })
        .collect();
    let updated: Box<[AgentTraceWatermark]> = batch
        .updated_watermarks
        .into_iter()
        .map(|wm| AgentTraceWatermark {
            file_key: arena.push(wm.file_key),
            harness: arena.push(wm.harness),
            session_id: arena.push(wm.session_id),
            generation: wm.generation,
            acked_offset: wm.acked_offset,
            cursor_token: arena.push_opt(wm.cursor_token),
            prefix_4k_sha256: arena.push_opt(wm.prefix_4k_sha256),
            last_mtime_ns: wm.last_mtime_ns,
            last_size: wm.last_size,
        })
        .collect();

    let (lines_ptr, lines_len) = (lines.as_ptr(), lines.len());
    let (wms_ptr, wms_len) = (updated.as_ptr(), updated.len());
    let owner = Box::new(ReadDeltasOwner {
        lines,
        watermarks: updated,
        arena,
    });
    Ok(Box::new(AgentTraceReadDeltasResult {
        lines: lines_ptr,
        lines_len,
        updated_watermarks: wms_ptr,
        updated_watermarks_len: wms_len,
        owner: Box::into_raw(owner).cast::<c_void>(),
    }))
}

/// Normalize JSONL delta lines into ATIF-v1.8 step rows.
///
/// # Errors
/// Returns an error string if ATIF JSON serialization fails.
pub fn handle_normalize_deltas(
    lines: &[TraceDeltaLine],
) -> Result<Box<AgentTraceNormalizeResult>, String> {
    // harness name -> lazily-created TraceNormalizer for that harness
    let mut normalizers: HashMap<String, Box<dyn TraceNormalizer>> = HashMap::new();
    // session identity -> last assigned 1-based ATIF step_id within this batch
    let mut per_session_seq: HashMap<SessionKey, i64> = HashMap::new();
    let mut arena = StringArena::default();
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

            let tool_calls =
                serialize_tool_calls_json(&step.tool_calls).map_err(|e| e.to_string())?;
            let observation =
                serialize_observation_json(&step.observations).map_err(|e| e.to_string())?;
            let atif_step = step.to_atif_step_json(step_id).map_err(|e| e.to_string())?;

            steps.push(AgentTraceNormalizedStep {
                file_key: arena.push(delta.file_key.clone()),
                harness: arena.push(delta.harness.clone()),
                session_id: arena.push(delta.session_id.clone()),
                generation: delta.generation,
                line_offset: delta.line_offset,
                step_id,
                timestamp: arena.push_opt(step.timestamp.filter(|s| !s.is_empty())),
                source: arena.push(step.source.as_str().to_owned()),
                model_name: arena.push_opt(step.model_name.filter(|s| !s.is_empty())),
                message: arena.push(step.message),
                reasoning_content: arena.push_opt(step.reasoning_content.filter(|s| !s.is_empty())),
                tool_calls_json: arena.push_opt(tool_calls),
                observation_json: arena.push_opt(observation),
                input_tokens: AgentTraceOpt::from(step.metrics.input_tokens),
                cached_tokens: AgentTraceOpt::from(step.metrics.cached_tokens),
                output_tokens: AgentTraceOpt::from(step.metrics.output_tokens),
                cost_usd: AgentTraceOpt::from(step.metrics.cost_usd),
                atif_step_json: arena.push(atif_step),
            });
        }
    }

    let steps_box = steps.into_boxed_slice();
    let (steps_ptr, steps_len) = (steps_box.as_ptr(), steps_box.len());
    let owner = Box::new(SingleSliceOwner {
        items: steps_box,
        arena,
    });
    Ok(Box::new(AgentTraceNormalizeResult {
        steps: steps_ptr,
        steps_len,
        malformed_lines,
        owner: Box::into_raw(owner).cast::<c_void>(),
    }))
}
