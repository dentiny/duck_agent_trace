//! End-to-end Lance sync, dataset stats, and native Lance compaction routines.

use std::collections::{BTreeMap, HashMap};
use std::ffi::c_void;
use std::path::Path;
use std::sync::OnceLock;

use agent_trace_core::{create_normalizer, NormalizedStep, SessionMetadata, TraceNormalizer};
use agent_trace_lance::{
    append_segments, compact_dataset, dataset_stats, segment_steps, CompactionOptions, LanceTarget,
    SegmentConfig, SessionCursor, TraceSegment, DEFAULT_REDACTION_VERSION,
};
use agent_trace_tail::{
    discover_streams, read_deltas_with_options, FileWatermarkState, ReadOptions, TraceDeltaLine,
};
use tokio::runtime::{Builder, Runtime};
use uuid::Uuid;

use crate::ffi_types::{
    AgentTraceCompactionReport, AgentTraceDatasetStats, AgentTraceOpt, AgentTraceSessionCursor,
    AgentTraceSyncLanceResult, AgentTraceWatermark, StringArena, SyncLanceOwner,
};

static TOKIO_RUNTIME: OnceLock<Result<Runtime, String>> = OnceLock::new();

fn tokio_runtime() -> Result<&'static Runtime, String> {
    let result = TOKIO_RUNTIME.get_or_init(|| {
        Builder::new_multi_thread()
            .enable_all()
            .thread_name("agent-trace-lance")
            .build()
            .map_err(|e| format!("failed to initialize Tokio runtime: {e}"))
    });
    match result {
        Ok(rt) => Ok(rt),
        Err(msg) => Err(msg.clone()),
    }
}

/// Parameters for one incremental tail -> normalize -> segment -> Lance append cycle.
#[derive(Debug)]
pub struct SyncLanceParams<'a> {
    pub root_dir: Option<&'a str>,
    pub harness: Option<&'a str>,
    pub home_dir: Option<&'a str>,
    pub target: LanceTarget,
    pub user_id: Option<String>,
    pub max_steps_per_segment: usize,
    pub compact_min_fragments: Option<usize>,
    pub watermarks: Vec<FileWatermarkState>,
    pub cursors: Vec<SessionCursor>,
    pub read_options: ReadOptions,
}

#[derive(Debug, Default)]
struct SessionBatch {
    steps: Vec<NormalizedStep>,
    metadata: SessionMetadata,
}

struct SegmentedBatch {
    segments: Vec<TraceSegment>,
    updated_cursors: Vec<SessionCursor>,
    steps_normalized: u64,
    malformed_lines: u64,
}

fn normalize_and_segment(
    lines: &[TraceDeltaLine],
    cursors: Vec<SessionCursor>,
    seg_cfg: &SegmentConfig,
) -> Result<SegmentedBatch, String> {
    let mut normalizers: HashMap<String, Box<dyn TraceNormalizer>> = HashMap::new();
    let mut per_session: BTreeMap<(String, String), SessionBatch> = BTreeMap::new();
    let mut steps_normalized: u64 = 0;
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

        let entry = per_session
            .entry((delta.harness.clone(), delta.session_id.clone()))
            .or_default();
        if let Some(meta) = parsed.metadata {
            entry.metadata.merge_from_owned(meta);
        }
        steps_normalized = steps_normalized.saturating_add(parsed.steps.len() as u64);
        entry.steps.extend(parsed.steps);
    }

    let mut cursor_map: HashMap<(String, String), SessionCursor> = cursors
        .into_iter()
        .map(|c| ((c.harness.clone(), c.session_id.clone()), c))
        .collect();

    let mut segments = Vec::new();
    let mut updated_cursors = Vec::new();
    for ((harness, session_id), session_batch) in per_session {
        if session_batch.steps.is_empty() {
            continue;
        }
        let mut cursor = cursor_map
            .remove(&(harness.clone(), session_id.clone()))
            .unwrap_or_else(|| SessionCursor::new(harness, session_id));
        let produced = segment_steps(
            session_batch.steps,
            &session_batch.metadata,
            &mut cursor,
            seg_cfg,
        )
        .map_err(|e| e.to_string())?;
        segments.extend(produced);
        updated_cursors.push(cursor);
    }

    Ok(SegmentedBatch {
        segments,
        updated_cursors,
        steps_normalized,
        malformed_lines,
    })
}

fn append_and_maybe_compact(
    target: &LanceTarget,
    segments: &[TraceSegment],
    compact_min_fragments: Option<usize>,
) -> Result<(Option<u64>, bool), String> {
    if segments.is_empty() {
        return Ok((None, false));
    }
    let rt = tokio_runtime()?;
    rt.block_on(async {
        let receipts = append_segments(target.clone(), segments)
            .await
            .map_err(|e| e.to_string())?;
        let mut latest_ver = receipts.last().map(|r| r.lance_version);
        let mut did_compact = false;

        if let Some(min_frags) = compact_min_fragments {
            if let Some(stats) = dataset_stats(target.clone())
                .await
                .map_err(|e| e.to_string())?
            {
                if stats.fragment_count >= min_frags {
                    let report = compact_dataset(target.clone(), None)
                        .await
                        .map_err(|e| e.to_string())?;
                    latest_ver = Some(report.lance_version);
                    did_compact = report.fragments_removed > 0 || report.fragments_added > 0;
                }
            }
        }
        Ok((latest_ver, did_compact))
    })
}

fn pack_sync_result(
    lines_read: u64,
    segmented: SegmentedBatch,
    lance_version: Option<u64>,
    compacted: bool,
    updated_watermarks: Vec<FileWatermarkState>,
) -> AgentTraceSyncLanceResult {
    let segments_written = segmented.segments.len() as u64;
    let mut arena = StringArena::default();
    let wms_box: Box<[AgentTraceWatermark]> = updated_watermarks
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
    let cursors_box: Box<[AgentTraceSessionCursor]> = segmented
        .updated_cursors
        .into_iter()
        .map(|c| AgentTraceSessionCursor {
            harness: arena.push(c.harness),
            session_id: arena.push(c.session_id),
            flushed_step_idx: c.flushed_step_idx,
            next_segment_idx: c.next_segment_idx,
        })
        .collect();

    let (wms_ptr, wms_len) = (wms_box.as_ptr(), wms_box.len());
    let (cur_ptr, cur_len) = (cursors_box.as_ptr(), cursors_box.len());
    let owner = Box::new(SyncLanceOwner {
        watermarks: wms_box,
        cursors: cursors_box,
        arena,
    });

    AgentTraceSyncLanceResult {
        lines_read,
        steps_normalized: segmented.steps_normalized,
        malformed_lines: segmented.malformed_lines,
        segments_written,
        lance_version: AgentTraceOpt::from(lance_version),
        compacted,
        updated_watermarks: wms_ptr,
        updated_watermarks_len: wms_len,
        updated_cursors: cur_ptr,
        updated_cursors_len: cur_len,
        owner: Box::into_raw(owner).cast::<c_void>(),
    }
}

/// Tail new deltas, normalize to ATIF-v1.8, segment per session, append to Lance, and optionally
/// auto-compact when `fragment_count >= compact_min_fragments`.
///
/// # Errors
/// Returns an error string on invalid input, filesystem tail error, segmentation error, or Lance I/O error.
pub fn handle_sync_lance(
    params: SyncLanceParams<'_>,
) -> Result<Box<AgentTraceSyncLanceResult>, String> {
    if params.target.uri.trim().is_empty() {
        return Err("lance_uri must not be empty".to_owned());
    }
    if params.max_steps_per_segment == 0 {
        return Err("max_steps_per_segment must be > 0".to_owned());
    }
    if let Some(min_frags) = params.compact_min_fragments {
        if min_frags < 2 {
            return Err("compact_min_fragments must be >= 2".to_owned());
        }
    }

    let streams = discover_streams(
        params.root_dir.map(Path::new),
        params.harness,
        params.home_dir.map(Path::new),
    )
    .map_err(|e| e.to_string())?;

    let wm_map: HashMap<String, FileWatermarkState> = params
        .watermarks
        .into_iter()
        .map(|wm| (wm.file_key.clone(), wm))
        .collect();
    let batch = read_deltas_with_options(&streams, &wm_map, &params.read_options)
        .map_err(|e| e.to_string())?;

    let seg_cfg = SegmentConfig {
        max_steps_per_segment: params.max_steps_per_segment,
        max_bytes_per_segment: None,
        job_id: Uuid::new_v4(),
        user_id: params.user_id,
        redaction_version: DEFAULT_REDACTION_VERSION.to_owned(),
        opt_in_training: false,
    };

    let lines_read = batch.lines.len() as u64;
    let segmented = normalize_and_segment(&batch.lines, params.cursors, &seg_cfg)?;
    let (lance_version, compacted) = append_and_maybe_compact(
        &params.target,
        &segmented.segments,
        params.compact_min_fragments,
    )?;

    Ok(Box::new(pack_sync_result(
        lines_read,
        segmented,
        lance_version,
        compacted,
        batch.updated_watermarks,
    )))
}

/// Inspect Lance dataset manifest statistics without scanning segment rows.
///
/// # Errors
/// Returns an error string if the target URI is blank or Lance I/O fails.
pub fn handle_dataset_stats(target: LanceTarget) -> Result<AgentTraceDatasetStats, String> {
    let rt = tokio_runtime()?;
    let stats = rt
        .block_on(dataset_stats(target))
        .map_err(|e| e.to_string())?;
    Ok(match stats {
        Some(s) => AgentTraceDatasetStats {
            exists: true,
            lance_version: s.lance_version,
            row_count: s.row_count as u64,
            fragment_count: s.fragment_count as u64,
        },
        None => AgentTraceDatasetStats::default(),
    })
}

/// Compact fragments on an existing Lance dataset via Lance's native `compact_files`.
///
/// # Errors
/// Returns an error string if inputs are invalid or Lance compaction fails.
pub fn handle_compact_dataset(
    target: LanceTarget,
    target_rows_per_fragment: Option<u64>,
) -> Result<AgentTraceCompactionReport, String> {
    let options = match target_rows_per_fragment {
        Some(0) => return Err("target_rows_per_fragment must be > 0".to_owned()),
        Some(rows) => {
            let target_rows = usize::try_from(rows)
                .map_err(|_| "target_rows_per_fragment overflows usize".to_owned())?;
            Some(CompactionOptions {
                target_rows_per_fragment: target_rows,
                ..CompactionOptions::default()
            })
        }
        None => None,
    };

    let rt = tokio_runtime()?;
    let report = rt
        .block_on(compact_dataset(target, options))
        .map_err(|e| e.to_string())?;
    Ok(AgentTraceCompactionReport {
        fragments_removed: report.fragments_removed as u64,
        fragments_added: report.fragments_added as u64,
        files_removed: report.files_removed as u64,
        files_added: report.files_added as u64,
        lance_version: report.lance_version,
    })
}
