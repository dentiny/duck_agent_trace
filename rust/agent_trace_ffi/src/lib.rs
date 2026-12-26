//! Typed `#[repr(C)]` C-ABI staticlib bridge for the `duck_agent_trace` `DuckDB` extension.

pub mod ffi_types;
pub mod lance_engine;

use std::collections::HashMap;
use std::ffi::{c_char, CString};
use std::panic::{self, AssertUnwindSafe};
use std::ptr;
use std::slice;

use agent_trace_lance::{LanceTarget, SessionCursor};
use agent_trace_tail::FileWatermarkState;

use crate::ffi_types::{
    AgentTraceCompactRequest, AgentTraceCompactionReport, AgentTraceDatasetStats, AgentTraceKV,
    AgentTraceLanceTargetRequest, AgentTraceSessionCursor, AgentTraceStr,
    AgentTraceSyncLanceRequest, AgentTraceSyncLanceResult, AgentTraceWatermark, SyncLanceOwner,
};
use crate::lance_engine::SyncLanceParams;

unsafe fn write_error(out_error: *mut *mut c_char, message: &str) {
    if !out_error.is_null() {
        let ptr = CString::new(message.replace('\0', " "))
            .expect("NUL bytes stripped")
            .into_raw();
        // SAFETY: Caller passed a valid writable pointer for `out_error`.
        unsafe { *out_error = ptr };
    }
}

unsafe fn run_ffi<T, F>(out_result: *mut *mut T, out_error: *mut *mut c_char, f: F) -> i32
where
    F: FnOnce() -> Result<Box<T>, String>,
{
    // SAFETY: Output pointer validity is forwarded from caller preconditions.
    unsafe { run_ffi_value(out_result, out_error, || f().map(Box::into_raw)) }
}

unsafe fn run_ffi_value<T: Copy, F>(out_result: *mut T, out_error: *mut *mut c_char, f: F) -> i32
where
    F: FnOnce() -> Result<T, String>,
{
    if !out_error.is_null() {
        // SAFETY: Caller guarantees `out_error` is writable when non-null.
        unsafe { *out_error = ptr::null_mut() };
    }
    if out_result.is_null() {
        // SAFETY: `out_error` checked inside `write_error`.
        unsafe { write_error(out_error, "out_result pointer must not be NULL") };
        return 1;
    }
    // SAFETY: `out_result` is non-null and writable per caller preconditions.
    unsafe { ptr::write_bytes(out_result, 0, 1) };

    match panic::catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(val)) => {
            // SAFETY: `out_result` is non-null and writable per caller preconditions.
            unsafe { *out_result = val };
            0
        }
        Ok(Err(msg)) => {
            // SAFETY: `out_error` checked inside `write_error`.
            unsafe { write_error(out_error, &msg) };
            1
        }
        Err(_) => {
            // SAFETY: `out_error` checked inside `write_error`.
            unsafe { write_error(out_error, "panic across agent_trace_ffi boundary") };
            1
        }
    }
}

unsafe fn parse_watermarks(
    ptr: *const AgentTraceWatermark,
    len: usize,
) -> Result<Vec<FileWatermarkState>, String> {
    let wm_slice = if ptr.is_null() || len == 0 {
        &[]
    } else {
        // SAFETY: Caller guarantees `ptr` points to `len` readable watermarks.
        unsafe { slice::from_raw_parts(ptr, len) }
    };
    wm_slice
        .iter()
        .map(|wm| {
            // SAFETY: Caller guarantees all string views in `wm` are valid for this call.
            unsafe {
                Ok(FileWatermarkState {
                    file_key: wm.file_key.as_str()?.to_owned(),
                    harness: wm.harness.as_str()?.to_owned(),
                    session_id: wm.session_id.as_str()?.to_owned(),
                    generation: wm.generation,
                    acked_offset: wm.acked_offset,
                    cursor_token: wm.cursor_token.as_opt_non_empty()?.map(str::to_owned),
                    prefix_4k_sha256: wm.prefix_4k_sha256.as_opt_non_empty()?.map(str::to_owned),
                    last_mtime_ns: wm.last_mtime_ns,
                    last_size: wm.last_size,
                })
            }
        })
        .collect()
}

unsafe fn parse_cursors(
    ptr: *const AgentTraceSessionCursor,
    len: usize,
) -> Result<Vec<SessionCursor>, String> {
    let cur_slice = if ptr.is_null() || len == 0 {
        &[]
    } else {
        // SAFETY: Caller guarantees `ptr` points to `len` readable cursors.
        unsafe { slice::from_raw_parts(ptr, len) }
    };
    cur_slice
        .iter()
        .map(|c| {
            // SAFETY: Caller guarantees all string views in `c` are valid for this call.
            unsafe {
                Ok(SessionCursor {
                    harness: c.harness.as_str()?.to_owned(),
                    session_id: c.session_id.as_str()?.to_owned(),
                    flushed_step_idx: c.flushed_step_idx,
                    next_segment_idx: c.next_segment_idx,
                })
            }
        })
        .collect()
}

unsafe fn parse_lance_target(
    uri: AgentTraceStr,
    opts_ptr: *const AgentTraceKV,
    opts_len: usize,
) -> Result<LanceTarget, String> {
    // SAFETY: Caller guarantees `uri` is valid for this call.
    let uri_str = unsafe { uri.as_str() }?.trim().to_owned();
    let kv_slice = if opts_ptr.is_null() || opts_len == 0 {
        &[]
    } else {
        // SAFETY: Caller guarantees `opts_ptr` points to `opts_len` readable KV pairs.
        unsafe { slice::from_raw_parts(opts_ptr, opts_len) }
    };
    let mut storage_options = HashMap::with_capacity(kv_slice.len());
    for kv in kv_slice {
        // SAFETY: Caller guarantees KV string views are valid for this call.
        let key = unsafe { kv.key.as_str() }?.trim();
        // SAFETY: Caller guarantees KV string views are valid for this call.
        let val = unsafe { kv.value.as_str() }?;
        if !key.is_empty() {
            storage_options.insert(key.to_owned(), val.to_owned());
        }
    }
    Ok(LanceTarget::new(uri_str).with_storage_options(storage_options))
}

/// Returns the NUL-terminated UTF-8 version string of `agent_trace_ffi`.
///
/// # Panics
/// Never panics because `CARGO_PKG_VERSION` is ASCII semver with no interior NUL bytes.
#[no_mangle]
pub extern "C" fn agent_trace_ffi_version() -> *mut c_char {
    CString::new(env!("CARGO_PKG_VERSION"))
        .expect("CARGO_PKG_VERSION never contains NUL bytes")
        .into_raw()
}

/// Tail, normalize, segment, and append coding-agent trace deltas into a Lance dataset.
///
/// # Safety
/// `req` must point to a valid [`AgentTraceSyncLanceRequest`] and `out_result` must be writable.
/// Free `*out_result` via [`agent_trace_ffi_free_sync_lance_result`] and `*out_error` via
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_sync_lance(
    req: *const AgentTraceSyncLanceRequest,
    out_result: *mut *mut AgentTraceSyncLanceResult,
    out_error: *mut *mut c_char,
) -> i32 {
    // SAFETY: Output pointer validity is part of this C-ABI contract.
    unsafe {
        run_ffi(out_result, out_error, || {
            let req = req
                .as_ref()
                .ok_or_else(|| "request pointer must not be NULL".to_owned())?;
            let target =
                parse_lance_target(req.lance_uri, req.storage_options, req.storage_options_len)?;
            let watermarks = parse_watermarks(req.watermarks, req.watermarks_len)?;
            let cursors = parse_cursors(req.cursors, req.cursors_len)?;
            let compact_min_fragments = req
                .compact_min_fragments
                .into_option()
                .map(|v| {
                    usize::try_from(v)
                        .map_err(|_| "compact_min_fragments overflows usize".to_owned())
                })
                .transpose()?;

            lance_engine::handle_sync_lance(SyncLanceParams {
                root_dir: req.root_dir.as_opt_non_empty()?,
                harness: req.harness.as_opt_non_empty()?,
                home_dir: req.home_dir.as_opt_non_empty()?,
                target,
                user_id: req.user_id.as_opt_non_empty()?.map(str::to_owned),
                max_steps_per_segment: req.max_steps_per_segment as usize,
                compact_min_fragments,
                watermarks,
                cursors,
            })
        })
    }
}

/// Free a sync result returned by [`agent_trace_ffi_sync_lance`].
///
/// # Safety
/// `result` must be `NULL` or a pointer returned by [`agent_trace_ffi_sync_lance`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_sync_lance_result(
    result: *mut AgentTraceSyncLanceResult,
) {
    if !result.is_null() {
        // SAFETY: `result` and `owner` were allocated via `Box::into_raw`.
        let boxed = unsafe { Box::from_raw(result) };
        if !boxed.owner.is_null() {
            drop(unsafe { Box::from_raw(boxed.owner.cast::<SyncLanceOwner>()) });
        }
    }
}

/// Fetch lightweight manifest statistics for a Lance dataset.
///
/// # Safety
/// `req` must point to a valid [`AgentTraceLanceTargetRequest`] and `out_result` must be writable.
/// Free `*out_error` via [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_dataset_stats(
    req: *const AgentTraceLanceTargetRequest,
    out_result: *mut AgentTraceDatasetStats,
    out_error: *mut *mut c_char,
) -> i32 {
    // SAFETY: Output pointer validity is part of this C-ABI contract.
    unsafe {
        run_ffi_value(out_result, out_error, || {
            let req = req
                .as_ref()
                .ok_or_else(|| "request pointer must not be NULL".to_owned())?;
            let target =
                parse_lance_target(req.lance_uri, req.storage_options, req.storage_options_len)?;
            lance_engine::handle_dataset_stats(target)
        })
    }
}

/// Compact fragments in-place on an existing Lance dataset.
///
/// # Safety
/// `req` must point to a valid [`AgentTraceCompactRequest`] and `out_result` must be writable.
/// Free `*out_error` via [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_compact_dataset(
    req: *const AgentTraceCompactRequest,
    out_result: *mut AgentTraceCompactionReport,
    out_error: *mut *mut c_char,
) -> i32 {
    // SAFETY: Output pointer validity is part of this C-ABI contract.
    unsafe {
        run_ffi_value(out_result, out_error, || {
            let req = req
                .as_ref()
                .ok_or_else(|| "request pointer must not be NULL".to_owned())?;
            let target =
                parse_lance_target(req.lance_uri, req.storage_options, req.storage_options_len)?;
            lance_engine::handle_compact_dataset(target, req.target_rows_per_fragment.into_option())
        })
    }
}

/// Free a UTF-8 C string returned by `agent_trace_ffi_version` or as `*out_error`.
///
/// # Safety
/// `ptr` must either be `NULL` or a pointer allocated by this library.
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_string(ptr: *mut c_char) {
    if !ptr.is_null() {
        // SAFETY: `ptr` was created by `CString::into_raw` in this library.
        drop(unsafe { CString::from_raw(ptr) });
    }
}

#[cfg(test)]
mod tests {
    use std::fs;
    use std::io::Write;

    use tempfile::TempDir;

    use crate::ffi_types::{AgentTraceOpt, AgentTraceStr};

    use super::*;

    fn create_sample_trace_dir() -> (TempDir, std::path::PathBuf, std::path::PathBuf) {
        let dir = TempDir::new().unwrap();
        let trace_dir = dir.path().join("traces");
        fs::create_dir_all(&trace_dir).unwrap();
        let log_file = trace_dir.join("sess-1.jsonl");
        fs::write(
            &log_file,
            concat!(
                r#"{"type":"user","timestamp":"2026-12-25T10:00:00Z","cwd":"/repo","message":{"role":"user","content":"hello"}}"#,
                "\n",
                r#"{"type":"assistant","timestamp":"2026-12-25T10:00:01Z","message":{"role":"assistant","model":"claude-sonnet-4","content":[{"type":"text","text":"world"}],"usage":{"input_tokens":10,"output_tokens":5}}}"#,
                "\n",
                "not-json\n"
            ),
        )
        .unwrap();
        (dir, trace_dir, log_file)
    }

    fn fetch_stats(lance_uri: &str) -> AgentTraceDatasetStats {
        let req = AgentTraceLanceTargetRequest {
            lance_uri: AgentTraceStr::from_str_ref(lance_uri),
            storage_options: ptr::null(),
            storage_options_len: 0,
        };
        let (mut stats, mut err) = (AgentTraceDatasetStats::default(), ptr::null_mut());
        assert_eq!(
            unsafe { agent_trace_ffi_dataset_stats(&raw const req, &raw mut stats, &raw mut err) },
            0
        );
        stats
    }

    #[test]
    fn typed_ffi_sync_stats_and_compact_lance() {
        let (dir, trace_dir, log_file) = create_sample_trace_dir();
        let lance_path = dir.path().join("traces.lance");
        let lance_uri = lance_path.to_str().unwrap();

        assert!(!fetch_stats(lance_uri).exists);

        let sync_req1 = AgentTraceSyncLanceRequest {
            root_dir: AgentTraceStr::from_str_ref(trace_dir.to_str().unwrap()),
            harness: AgentTraceStr::from_str_ref("claude-code"),
            home_dir: AgentTraceStr::empty(),
            lance_uri: AgentTraceStr::from_str_ref(lance_uri),
            storage_options: ptr::null(),
            storage_options_len: 0,
            user_id: AgentTraceStr::from_str_ref("alice"),
            max_steps_per_segment: 100,
            compact_min_fragments: AgentTraceOpt::default(),
            watermarks: ptr::null(),
            watermarks_len: 0,
            cursors: ptr::null(),
            cursors_len: 0,
        };
        let (mut sync_out1, mut err) = (ptr::null_mut(), ptr::null_mut());
        assert_eq!(
            unsafe {
                agent_trace_ffi_sync_lance(&raw const sync_req1, &raw mut sync_out1, &raw mut err)
            },
            0
        );
        unsafe {
            let r1 = &*sync_out1;
            assert_eq!(
                (
                    r1.lines_read,
                    r1.steps_normalized,
                    r1.malformed_lines,
                    r1.segments_written
                ),
                (3, 2, 1, 1)
            );
            assert!(r1.lance_version.is_some && !r1.compacted);
            let c1 = &*r1.updated_cursors;
            assert_eq!((c1.flushed_step_idx, c1.next_segment_idx), (1, 1));

            let mut f = fs::OpenOptions::new().append(true).open(&log_file).unwrap();
            writeln!(
                f,
                r#"{{"type":"user","timestamp":"2026-12-25T10:00:05Z","message":{{"role":"user","content":"second turn"}}}}"#
            )
            .unwrap();

            let sync_req2 = AgentTraceSyncLanceRequest {
                watermarks: r1.updated_watermarks,
                watermarks_len: r1.updated_watermarks_len,
                cursors: r1.updated_cursors,
                cursors_len: r1.updated_cursors_len,
                compact_min_fragments: AgentTraceOpt::from(Some(2)),
                ..sync_req1
            };
            let mut sync_out2 = ptr::null_mut();
            assert_eq!(
                agent_trace_ffi_sync_lance(&raw const sync_req2, &raw mut sync_out2, &raw mut err),
                0
            );
            let r2 = &*sync_out2;
            assert_eq!(
                (r2.lines_read, r2.steps_normalized, r2.segments_written),
                (1, 1, 1)
            );
            assert!(r2.compacted);
            let c2 = &*r2.updated_cursors;
            assert_eq!((c2.flushed_step_idx, c2.next_segment_idx), (2, 2));

            let stats = fetch_stats(lance_uri);
            assert!(stats.exists && stats.row_count == 2 && stats.fragment_count == 1);

            let compact_req = AgentTraceCompactRequest {
                lance_uri: AgentTraceStr::from_str_ref(lance_uri),
                storage_options: ptr::null(),
                storage_options_len: 0,
                target_rows_per_fragment: AgentTraceOpt::from(Some(1000)),
            };
            let mut report = AgentTraceCompactionReport::default();
            assert_eq!(
                agent_trace_ffi_compact_dataset(
                    &raw const compact_req,
                    &raw mut report,
                    &raw mut err
                ),
                0
            );
            assert_eq!(report.fragments_removed, 0);

            agent_trace_ffi_free_sync_lance_result(sync_out2);
            agent_trace_ffi_free_sync_lance_result(sync_out1);
        }
    }

    #[test]
    fn single_file_root_dir_syncs_only_target_codex_session() {
        let dir = TempDir::new().unwrap();
        let day_dir = dir.path().join("2026/12/20");
        fs::create_dir_all(&day_dir).unwrap();

        let target_uuid = "01a295a5-113b-7663-8592-11d9a028de20";
        let target_file = day_dir.join(format!("rollout-2026-12-20T14-49-12-{target_uuid}.jsonl"));
        let sibling_file =
            day_dir.join("rollout-2026-12-20T13-15-48-01a2954f-8e1b-7b00-a42e-111caac795ed.jsonl");

        let codex_user_line = r#"{"timestamp":"2026-12-20T14:49:12Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"hello single session"}]}}"#;
        let sibling_line = r#"{"timestamp":"2026-12-20T13:15:48Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"should be ignored"}]}}"#;
        fs::write(&target_file, format!("{codex_user_line}\n")).unwrap();
        fs::write(&sibling_file, format!("{sibling_line}\n")).unwrap();

        let lance_path = dir.path().join("single_codex.lance");
        let lance_uri = lance_path.to_str().unwrap();

        let req = AgentTraceSyncLanceRequest {
            root_dir: AgentTraceStr::from_str_ref(target_file.to_str().unwrap()),
            harness: AgentTraceStr::from_str_ref("codex"),
            home_dir: AgentTraceStr::empty(),
            lance_uri: AgentTraceStr::from_str_ref(lance_uri),
            storage_options: ptr::null(),
            storage_options_len: 0,
            user_id: AgentTraceStr::from_str_ref("haojiang"),
            max_steps_per_segment: 100,
            compact_min_fragments: AgentTraceOpt::default(),
            watermarks: ptr::null(),
            watermarks_len: 0,
            cursors: ptr::null(),
            cursors_len: 0,
        };
        let (mut out, mut err) = (ptr::null_mut(), ptr::null_mut());
        assert_eq!(
            unsafe { agent_trace_ffi_sync_lance(&raw const req, &raw mut out, &raw mut err) },
            0
        );
        unsafe {
            let r = &*out;
            assert_eq!(
                (
                    r.lines_read,
                    r.steps_normalized,
                    r.segments_written,
                    r.updated_watermarks_len,
                    r.updated_cursors_len,
                ),
                (1, 1, 1, 1, 1)
            );
            let cur = &*r.updated_cursors;
            assert_eq!(cur.harness.as_str().unwrap(), "codex");
            assert_eq!(cur.session_id.as_str().unwrap(), target_uuid);
            agent_trace_ffi_free_sync_lance_result(out);
        }
    }
}
