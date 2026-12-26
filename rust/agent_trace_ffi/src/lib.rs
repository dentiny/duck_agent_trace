//! Typed `#[repr(C)]` C-ABI staticlib bridge for the `duck_agent_trace` `DuckDB` extension.

pub mod ffi_types;
pub mod lance_engine;
pub mod ui_server;

use std::collections::HashMap;
use std::ffi::{c_char, c_void, CString};
use std::panic::{self, AssertUnwindSafe};
use std::ptr;
use std::slice;

use agent_trace_lance::{LanceTarget, SessionCursor};
use agent_trace_tail::FileWatermarkState;

use crate::ffi_types::{
    AgentTraceCompactRequest, AgentTraceCompactionReport, AgentTraceDatasetStats, AgentTraceKV,
    AgentTraceLanceTargetRequest, AgentTraceSessionCursor, AgentTraceStr,
    AgentTraceSyncLanceRequest, AgentTraceSyncLanceResult, AgentTraceUiDatasetTarget,
    AgentTraceUiStartRequest, AgentTraceUiStartResult, AgentTraceWatermark, SyncLanceOwner,
};
use crate::lance_engine::SyncLanceParams;
use crate::ui_server::{start_ui_server, UiDatasetConfig, UiServerHandle};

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
                filepath: req.filepath.as_opt_non_empty()?,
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

unsafe fn parse_ui_datasets(
    ptr: *const AgentTraceUiDatasetTarget,
    len: usize,
) -> Result<Vec<UiDatasetConfig>, String> {
    let slice = if ptr.is_null() || len == 0 {
        &[]
    } else {
        // SAFETY: Caller guarantees `ptr` points to `len` readable dataset targets.
        unsafe { slice::from_raw_parts(ptr, len) }
    };
    slice
        .iter()
        .map(|d| {
            // SAFETY: Caller guarantees all string/KV views in `d` are valid for this call.
            unsafe {
                let target =
                    parse_lance_target(d.lance_uri, d.storage_options, d.storage_options_len)?;
                let name = d
                    .name
                    .as_opt_non_empty()?
                    .map_or_else(|| target.uri.clone(), str::to_owned);
                Ok(UiDatasetConfig {
                    name,
                    target,
                    harness: d.harness.as_opt_non_empty()?.map(str::to_owned),
                    filepath: d.filepath.as_opt_non_empty()?.map(str::to_owned),
                })
            }
        })
        .collect()
}

/// Start the embedded Harbor Trajectory Viewer + Lance Data Viewer HTTP server.
///
/// # Safety
/// `req` must point to a valid [`AgentTraceUiStartRequest`] and `out_result` must be writable.
/// Free `out_result->handle` via [`agent_trace_ffi_ui_stop`] and `*out_error` via
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_ui_start(
    req: *const AgentTraceUiStartRequest,
    out_result: *mut AgentTraceUiStartResult,
    out_error: *mut *mut c_char,
) -> i32 {
    // SAFETY: Output pointer validity is part of this C-ABI contract.
    unsafe {
        run_ffi_value(out_result, out_error, || {
            let req = req
                .as_ref()
                .ok_or_else(|| "request pointer must not be NULL".to_owned())?;
            let host = req.host.as_str()?;
            let datasets = parse_ui_datasets(req.datasets, req.datasets_len)?;
            let (handle, bound_port) = start_ui_server(host, req.port, datasets)?;
            Ok(AgentTraceUiStartResult {
                handle: Box::into_raw(handle).cast::<c_void>(),
                bound_port,
            })
        })
    }
}

/// Stop and free a viewer server handle returned by [`agent_trace_ffi_ui_start`].
///
/// # Safety
/// `handle` must be `NULL` or a pointer returned by [`agent_trace_ffi_ui_start`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_ui_stop(handle: *mut c_void) {
    if !handle.is_null() {
        // SAFETY: `handle` was created via `Box::into_raw(Box<UiServerHandle>)`.
        let mut boxed = unsafe { Box::from_raw(handle.cast::<UiServerHandle>()) };
        boxed.stop();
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
            filepath: AgentTraceStr::from_str_ref(trace_dir.to_str().unwrap()),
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
    fn single_file_filepath_syncs_only_target_codex_session() {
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
            filepath: AgentTraceStr::from_str_ref(target_file.to_str().unwrap()),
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

    fn http_get(port: u16, path: &str) -> (u16, String) {
        use std::io::Read;
        use std::net::TcpStream;

        let mut stream = TcpStream::connect(("127.0.0.1", port)).unwrap();
        let req =
            format!("GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n\r\n");
        stream.write_all(req.as_bytes()).unwrap();
        let mut resp = String::new();
        stream.read_to_string(&mut resp).unwrap();
        let (head, body) = resp.split_once("\r\n\r\n").unwrap();
        let status: u16 = head
            .lines()
            .next()
            .unwrap()
            .split_whitespace()
            .nth(1)
            .unwrap()
            .parse()
            .unwrap();
        (status, body.to_owned())
    }

    #[test]
    fn embedded_ui_server_serves_trajectories_and_lance_inspector() {
        let (dir, trace_dir, _log_file) = create_sample_trace_dir();
        let lance_path = dir.path().join("ui_test.lance");
        let lance_uri = lance_path.to_str().unwrap();

        let sync_req = AgentTraceSyncLanceRequest {
            filepath: AgentTraceStr::from_str_ref(trace_dir.to_str().unwrap()),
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
        let (mut sync_out, mut err) = (ptr::null_mut(), ptr::null_mut());
        assert_eq!(
            unsafe {
                agent_trace_ffi_sync_lance(&raw const sync_req, &raw mut sync_out, &raw mut err)
            },
            0
        );
        unsafe { agent_trace_ffi_free_sync_lance_result(sync_out) };

        let ds = AgentTraceUiDatasetTarget {
            name: AgentTraceStr::from_str_ref("test-traces"),
            lance_uri: AgentTraceStr::from_str_ref(lance_uri),
            harness: AgentTraceStr::from_str_ref("claude-code"),
            filepath: AgentTraceStr::from_str_ref(trace_dir.to_str().unwrap()),
            storage_options: ptr::null(),
            storage_options_len: 0,
        };
        let ui_req = AgentTraceUiStartRequest {
            host: AgentTraceStr::from_str_ref("127.0.0.1"),
            port: 0,
            datasets: &raw const ds,
            datasets_len: 1,
        };
        let mut started = AgentTraceUiStartResult {
            handle: ptr::null_mut(),
            bound_port: 0,
        };
        assert_eq!(
            unsafe { agent_trace_ffi_ui_start(&raw const ui_req, &raw mut started, &raw mut err) },
            0
        );
        assert!(!started.handle.is_null());
        assert!(started.bound_port > 0);

        let (status, html) = http_get(started.bound_port, "/");
        assert_eq!(status, 200);
        assert!(html.contains("Agent Trace Viewer"));

        let (status, body) = http_get(started.bound_port, "/api/datasets");
        assert_eq!(status, 200);
        let ds_json: serde_json::Value = serde_json::from_str(&body).unwrap();
        assert_eq!(ds_json["datasets"][0]["name"], "test-traces");
        assert_eq!(ds_json["datasets"][0]["exists"], true);
        assert_eq!(ds_json["datasets"][0]["row_count"], 1);

        let (status, body) = http_get(started.bound_port, "/api/datasets/0/sessions");
        assert_eq!(status, 200);
        let sessions_json: serde_json::Value = serde_json::from_str(&body).unwrap();
        assert_eq!(sessions_json["sessions"].as_array().unwrap().len(), 1);
        let session_id = sessions_json["sessions"][0]["session_id"].as_str().unwrap();

        let (status, body) = http_get(
            started.bound_port,
            &format!("/api/datasets/0/sessions/{session_id}?harness=claude-code"),
        );
        assert_eq!(status, 200);
        let detail_json: serde_json::Value = serde_json::from_str(&body).unwrap();
        assert_eq!(detail_json["steps"].as_array().unwrap().len(), 2);

        let (status, body) = http_get(started.bound_port, "/api/datasets/0/lance/overview");
        assert_eq!(status, 200);
        let ov_json: serde_json::Value = serde_json::from_str(&body).unwrap();
        assert_eq!(ov_json["row_count"], 1);
        assert_eq!(ov_json["fragment_count"], 1);
        assert!(!ov_json["schema"].as_array().unwrap().is_empty());

        let (status, body) = http_get(
            started.bound_port,
            "/api/datasets/0/lance/rows?offset=0&limit=10",
        );
        assert_eq!(status, 200);
        let rows_json: serde_json::Value = serde_json::from_str(&body).unwrap();
        assert_eq!(rows_json["rows"].as_array().unwrap().len(), 1);

        unsafe { agent_trace_ffi_ui_stop(started.handle) };
    }
}
