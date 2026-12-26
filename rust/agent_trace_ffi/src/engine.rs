//! Core execution routines invoked by the C-ABI entry points.

use std::collections::{BTreeMap, HashMap};
use std::path::Path;
use std::sync::OnceLock;

use agent_trace_core::{
    create_normalizer, serialize_observation_json, serialize_tool_calls_json, NormalizedStep,
    SessionMetadata, TraceNormalizer,
};
use agent_trace_lance::{
    append_segments, compact_dataset, dataset_stats, segment_steps, CompactionOptions,
    CompactionReport, DatasetStats, LanceTarget, SegmentConfig, SessionCursor, TraceSegment,
    WrittenSegmentReceipt, DEFAULT_MAX_STEPS_PER_SEGMENT, DEFAULT_REDACTION_VERSION,
};
use agent_trace_tail::{
    discover_streams, read_deltas_with_options, FileWatermarkState, TraceDeltaLine,
};
use tokio::runtime::{Builder, Runtime};

use crate::protocol::{
    CompactDatasetRequest, CompactDatasetResponse, DatasetStatsRequest, DatasetStatsResponse,
    DiscoverRequest, DiscoverResponse, NormalizeDeltasRequest, NormalizeDeltasResponse,
    NormalizedStepRow, ReadDeltasRequest, ReadDeltasResponse, SegmentCatalogEntry,
    SessionSyncSummary, SyncCompactionTrigger, SyncLanceRequest, SyncLanceResponse,
    SyncSegmentOptions,
};

type SessionBuckets = BTreeMap<(String, String), (Vec<NormalizedStep>, SessionMetadata)>;

fn runtime() -> Result<&'static Runtime, String> {
    static RT: OnceLock<Result<Runtime, String>> = OnceLock::new();
    match RT.get_or_init(|| {
        Builder::new_multi_thread()
            .enable_all()
            .thread_name("agent-trace-tokio")
            .build()
            .map_err(|e| format!("failed to initialize tokio runtime: {e}"))
    }) {
        Ok(rt) => Ok(rt),
        Err(msg) => Err(msg.clone()),
    }
}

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

fn group_normalized_deltas(lines: &[TraceDeltaLine]) -> (SessionBuckets, u64) {
    let mut normalizers: HashMap<String, Box<dyn TraceNormalizer>> = HashMap::new();
    let mut per_session: SessionBuckets = BTreeMap::new();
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
            entry.1.merge_from_owned(meta);
        }
        entry.0.extend(parsed.steps);
    }

    (per_session, malformed_lines)
}

fn build_segment_config(opts: SyncSegmentOptions) -> SegmentConfig {
    SegmentConfig {
        max_steps_per_segment: opts
            .max_steps_per_segment
            .unwrap_or(DEFAULT_MAX_STEPS_PER_SEGMENT),
        max_bytes_per_segment: opts.max_bytes_per_segment,
        user_id: opts.user_id,
        redaction_version: opts
            .redaction_version
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| DEFAULT_REDACTION_VERSION.to_owned()),
        opt_in_training: opts.opt_in_training,
        ..SegmentConfig::default()
    }
}

struct SegmentedBatch {
    segments: Vec<TraceSegment>,
    updated_cursors: Vec<SessionCursor>,
    sessions: Vec<SessionSyncSummary>,
    steps_normalized: usize,
}

fn segment_session_buckets(
    per_session: SessionBuckets,
    cursors: Vec<SessionCursor>,
    config: &SegmentConfig,
) -> Result<SegmentedBatch, String> {
    let mut cursor_map: HashMap<(String, String), SessionCursor> = cursors
        .into_iter()
        .map(|c| ((c.harness.clone(), c.session_id.clone()), c))
        .collect();

    let mut segments = Vec::new();
    let mut updated_cursors = Vec::new();
    let mut sessions = Vec::new();
    let mut steps_normalized: usize = 0;

    for ((harness, session_id), (steps, metadata)) in per_session {
        let mut input_tokens_added: i64 = 0;
        let mut cached_tokens_added: i64 = 0;
        let mut output_tokens_added: i64 = 0;
        let mut cost_usd_added: f64 = 0.0;
        for step in &steps {
            input_tokens_added =
                input_tokens_added.saturating_add(step.metrics.input_tokens.unwrap_or(0));
            cached_tokens_added =
                cached_tokens_added.saturating_add(step.metrics.cached_tokens.unwrap_or(0));
            output_tokens_added =
                output_tokens_added.saturating_add(step.metrics.output_tokens.unwrap_or(0));
            cost_usd_added += step.metrics.cost_usd.unwrap_or(0.0);
        }

        let steps_len = steps.len();
        steps_normalized += steps_len;
        if steps_len > 0 {
            let mut cursor = cursor_map
                .remove(&(harness.clone(), session_id.clone()))
                .unwrap_or_else(|| SessionCursor::new(harness.clone(), session_id.clone()));
            let segs =
                segment_steps(steps, &metadata, &mut cursor, config).map_err(|e| e.to_string())?;
            segments.extend(segs);
            updated_cursors.push(cursor);
        }

        if steps_len > 0 || !metadata.is_empty() {
            sessions.push(SessionSyncSummary {
                harness,
                session_id,
                steps_added: i64::try_from(steps_len).unwrap_or(i64::MAX),
                input_tokens_added,
                cached_tokens_added,
                output_tokens_added,
                cost_usd_added,
                metadata,
            });
        }
    }

    Ok(SegmentedBatch {
        segments,
        updated_cursors,
        sessions,
        steps_normalized,
    })
}

async fn write_and_maybe_compact(
    target: &LanceTarget,
    segments: &[TraceSegment],
    compaction: &SyncCompactionTrigger,
) -> Result<
    (
        Vec<WrittenSegmentReceipt>,
        Option<DatasetStats>,
        Option<CompactionReport>,
    ),
    String,
> {
    let receipts = append_segments(target, segments)
        .await
        .map_err(|e| e.to_string())?;
    let mut stats = dataset_stats(target).await.map_err(|e| e.to_string())?;

    let should_compact = if stats.is_none() {
        false
    } else if compaction.force {
        true
    } else if let Some(min_frags) = compaction.min_fragments {
        stats.is_some_and(|s| s.fragment_count >= min_frags)
    } else {
        false
    };

    let compaction_report = if should_compact {
        let opts = compaction
            .target_rows_per_fragment
            .map(|rows| CompactionOptions {
                target_rows_per_fragment: rows,
                ..CompactionOptions::default()
            });
        let report = compact_dataset(target, opts)
            .await
            .map_err(|e| e.to_string())?;
        stats = dataset_stats(target).await.map_err(|e| e.to_string())?;
        Some(report)
    } else {
        None
    };

    Ok((receipts, stats, compaction_report))
}

fn build_catalog_entries(
    segments: Vec<TraceSegment>,
    receipts: &[WrittenSegmentReceipt],
) -> Vec<SegmentCatalogEntry> {
    segments
        .into_iter()
        .zip(receipts.iter())
        .map(|(seg, receipt)| SegmentCatalogEntry {
            harness: seg.harness,
            session_id: seg.session_id,
            segment_idx: seg.segment_idx,
            trial_id: seg.trial_id,
            job_id: seg.job_id,
            trajectory_id: seg.trajectory_id,
            step_start: seg.step_start,
            step_end: seg.step_end,
            step_count: seg.step_count,
            lance_uri: receipt.lance_uri.clone(),
            row_offset: receipt.row_offset,
            lance_version: receipt.lance_version,
            redaction_version: seg.redaction_version,
            redaction_hits: seg.redaction_hits,
            quarantined: seg.quarantined,
            quarantine_reason: seg.quarantine_reason,
            opt_in_training: seg.opt_in_training,
        })
        .collect()
}

/// Run one end-to-end tail -> normalize -> segment -> Lance append (+ optional compaction) pass.
///
/// # Errors
/// Returns an error string if discovery, tailing, segmentation, Lance write, or compaction fails.
pub fn handle_sync_lance(req: SyncLanceRequest) -> Result<SyncLanceResponse, String> {
    let streams = discover_streams(
        non_empty_path(req.root_dir.as_deref()),
        non_empty_str(req.harness.as_deref()),
        non_empty_path(req.home_dir.as_deref()),
    )
    .map_err(|e| e.to_string())?;
    let files_scanned = streams.len();

    let wm_map: HashMap<String, FileWatermarkState> = req
        .watermarks
        .into_iter()
        .map(|wm| (wm.file_key.clone(), wm))
        .collect();
    let batch = read_deltas_with_options(&streams, &wm_map, &req.read_options)
        .map_err(|e| e.to_string())?;
    let lines_read = batch.lines.len();

    let (per_session, malformed_lines) = group_normalized_deltas(&batch.lines);
    let segment_config = build_segment_config(req.segment_options);
    let segmented = segment_session_buckets(per_session, req.cursors, &segment_config)?;

    let rt = runtime()?;
    let (receipts, stats, compaction_report) = rt.block_on(write_and_maybe_compact(
        &req.target,
        &segmented.segments,
        &req.compaction,
    ))?;

    let segments = build_catalog_entries(segmented.segments, &receipts);

    Ok(SyncLanceResponse {
        files_scanned,
        lines_read,
        steps_normalized: segmented.steps_normalized,
        malformed_lines,
        segments_written: receipts.len(),
        updated_watermarks: batch.updated_watermarks,
        updated_cursors: segmented.updated_cursors,
        sessions: segmented.sessions,
        segments,
        receipts,
        dataset_stats: stats,
        compaction_report,
    })
}

/// Inspect Lance dataset manifest statistics without scanning segment rows.
///
/// # Errors
/// Returns an error string if the tokio runtime or Lance dataset metadata lookup fails.
pub fn handle_dataset_stats(req: &DatasetStatsRequest) -> Result<DatasetStatsResponse, String> {
    let rt = runtime()?;
    let stats = rt
        .block_on(dataset_stats(&req.target))
        .map_err(|e| e.to_string())?;
    Ok(DatasetStatsResponse { stats })
}

/// Compact fragments in-place on a Lance dataset via Lance SDK's `compact_files`.
///
/// # Errors
/// Returns an error string if the tokio runtime or Lance compaction fails.
pub fn handle_compact_dataset(
    req: &CompactDatasetRequest,
) -> Result<CompactDatasetResponse, String> {
    let opts = req.target_rows_per_fragment.map(|rows| CompactionOptions {
        target_rows_per_fragment: rows,
        ..CompactionOptions::default()
    });
    let rt = runtime()?;
    let report = rt
        .block_on(compact_dataset(&req.target, opts))
        .map_err(|e| e.to_string())?;
    Ok(CompactDatasetResponse { report })
}
