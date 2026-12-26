//! Typed `#[repr(C)]` C-ABI staticlib bridge for the `duck_agent_trace` `DuckDB` extension.

pub mod engine;
pub mod ffi_types;

use std::ffi::{c_char, c_void, CString};
use std::panic::{self, AssertUnwindSafe};
use std::ptr;
use std::slice;

use agent_trace_tail::{FileWatermarkState, ReadOptions, TraceDeltaLine};

use crate::ffi_types::{
    AgentTraceDeltaLine, AgentTraceDiscoverRequest, AgentTraceDiscoverResult,
    AgentTraceNormalizeRequest, AgentTraceNormalizeResult, AgentTraceNormalizedStep,
    AgentTraceOptF64, AgentTraceOptI64, AgentTraceReadDeltasRequest, AgentTraceReadDeltasResult,
    AgentTraceStream, AgentTraceWatermark, DiscoverOwner, NormalizeOwner, ReadDeltasOwner,
    StringArena,
};

fn alloc_error_string(message: &str) -> *mut c_char {
    let sanitized = message.replace('\0', " ");
    CString::new(sanitized)
        .expect("NUL bytes were stripped")
        .into_raw()
}

unsafe fn write_error(out_error: *mut *mut c_char, message: &str) {
    if !out_error.is_null() {
        // SAFETY: Caller passed a valid writable pointer for `out_error`.
        unsafe { *out_error = alloc_error_string(message) };
    }
}

unsafe fn clear_outputs<T>(out_result: *mut *mut T, out_error: *mut *mut c_char) {
    if !out_result.is_null() {
        // SAFETY: Caller passed a valid writable pointer for `out_result`.
        unsafe { *out_result = ptr::null_mut() };
    }
    if !out_error.is_null() {
        // SAFETY: Caller passed a valid writable pointer for `out_error`.
        unsafe { *out_error = ptr::null_mut() };
    }
}

unsafe fn run_ffi<T, F>(out_result: *mut *mut T, out_error: *mut *mut c_char, f: F) -> i32
where
    F: FnOnce() -> Result<Box<T>, String>,
{
    // SAFETY: Caller guarantees out pointers are either null or valid writable slots.
    unsafe { clear_outputs(out_result, out_error) };
    if out_result.is_null() {
        // SAFETY: `out_error` checked inside `write_error`.
        unsafe { write_error(out_error, "out_result pointer must not be NULL") };
        return 1;
    }

    match panic::catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(boxed)) => {
            // SAFETY: `out_result` is non-null and writable per caller preconditions.
            unsafe { *out_result = Box::into_raw(boxed) };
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

/// Discover local coding-agent trace streams on disk.
///
/// # Safety
/// `req` must point to a valid [`AgentTraceDiscoverRequest`] and `out_result` must be writable.
/// Free `*out_result` via [`agent_trace_ffi_free_discover_result`] and `*out_error` via
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_discover_streams(
    req: *const AgentTraceDiscoverRequest,
    out_result: *mut *mut AgentTraceDiscoverResult,
    out_error: *mut *mut c_char,
) -> i32 {
    // SAFETY: Output pointer validity is part of this C-ABI contract.
    unsafe {
        run_ffi(out_result, out_error, || {
            let req = req
                .as_ref()
                .ok_or_else(|| "request pointer must not be NULL".to_owned())?;
            let root_dir = req.root_dir.as_opt_non_empty()?;
            let harness = req.harness.as_opt_non_empty()?;
            let home_dir = req.home_dir.as_opt_non_empty()?;

            let streams = engine::handle_discover(root_dir, harness, home_dir)?;
            let mut arena = StringArena::default();
            let mut ffi_items = Vec::with_capacity(streams.len());
            for s in streams {
                ffi_items.push(AgentTraceStream {
                    file_key: arena.push(s.file_key),
                    harness: arena.push(s.harness),
                    session_id: arena.push(s.session_id),
                    path: arena.push(s.path.to_string_lossy().into_owned()),
                    size_bytes: s.size_bytes,
                    mtime_ns: s.mtime_ns,
                });
            }

            let items_box = ffi_items.into_boxed_slice();
            let ptr = items_box.as_ptr();
            let len = items_box.len();
            let owner = Box::new(DiscoverOwner {
                items: items_box,
                arena,
            });
            Ok(Box::new(AgentTraceDiscoverResult {
                items: ptr,
                len,
                owner: Box::into_raw(owner).cast::<c_void>(),
            }))
        })
    }
}

/// Free a discovery result returned by [`agent_trace_ffi_discover_streams`].
///
/// # Safety
/// `result` must be `NULL` or a pointer returned by [`agent_trace_ffi_discover_streams`] that has
/// not already been freed.
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_discover_result(
    result: *mut AgentTraceDiscoverResult,
) {
    if result.is_null() {
        return;
    }
    // SAFETY: `result` and `owner` were created via `Box::into_raw` in `discover_streams`.
    let boxed = unsafe { Box::from_raw(result) };
    if !boxed.owner.is_null() {
        drop(unsafe { Box::from_raw(boxed.owner.cast::<DiscoverOwner>()) });
    }
}

/// Read newly-appended JSONL delta lines relative to persisted file watermarks.
///
/// # Safety
/// `req` must point to a valid [`AgentTraceReadDeltasRequest`] and `out_result` must be writable.
/// Free `*out_result` via [`agent_trace_ffi_free_read_deltas_result`] and `*out_error` via
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_read_deltas(
    req: *const AgentTraceReadDeltasRequest,
    out_result: *mut *mut AgentTraceReadDeltasResult,
    out_error: *mut *mut c_char,
) -> i32 {
    // SAFETY: Output pointer validity is part of this C-ABI contract.
    unsafe {
        run_ffi(out_result, out_error, || {
            let req = req
                .as_ref()
                .ok_or_else(|| "request pointer must not be NULL".to_owned())?;
            let root_dir = req.root_dir.as_opt_non_empty()?;
            let harness = req.harness.as_opt_non_empty()?;
            let home_dir = req.home_dir.as_opt_non_empty()?;

            let wm_slice = if req.watermarks.is_null() || req.watermarks_len == 0 {
                &[]
            } else {
                slice::from_raw_parts(req.watermarks, req.watermarks_len)
            };
            let mut watermarks = Vec::with_capacity(wm_slice.len());
            for wm in wm_slice {
                watermarks.push(FileWatermarkState {
                    file_key: wm.file_key.as_str()?.to_owned(),
                    harness: wm.harness.as_str()?.to_owned(),
                    session_id: wm.session_id.as_str()?.to_owned(),
                    generation: wm.generation,
                    acked_offset: wm.acked_offset,
                    cursor_token: wm.cursor_token.as_opt_non_empty()?.map(str::to_owned),
                    prefix_4k_sha256: wm.prefix_4k_sha256.as_opt_non_empty()?.map(str::to_owned),
                    last_mtime_ns: wm.last_mtime_ns,
                    last_size: wm.last_size,
                });
            }

            let read_options = ReadOptions {
                max_bytes_per_stream: req.max_bytes_per_stream.into_option(),
                max_total_bytes: req.max_total_bytes.into_option(),
            };
            let batch =
                engine::handle_read_deltas(root_dir, harness, home_dir, watermarks, &read_options)?;

            let mut arena = StringArena::default();
            let mut ffi_lines = Vec::with_capacity(batch.lines.len());
            for line in batch.lines {
                ffi_lines.push(AgentTraceDeltaLine {
                    file_key: arena.push(line.file_key),
                    harness: arena.push(line.harness),
                    session_id: arena.push(line.session_id),
                    generation: line.generation,
                    line_offset: line.line_offset,
                    line_bytes: line.line_bytes,
                    line: arena.push(line.line),
                });
            }
            let mut ffi_wms = Vec::with_capacity(batch.updated_watermarks.len());
            for wm in batch.updated_watermarks {
                ffi_wms.push(AgentTraceWatermark {
                    file_key: arena.push(wm.file_key),
                    harness: arena.push(wm.harness),
                    session_id: arena.push(wm.session_id),
                    generation: wm.generation,
                    acked_offset: wm.acked_offset,
                    cursor_token: arena.push_opt(wm.cursor_token),
                    prefix_4k_sha256: arena.push_opt(wm.prefix_4k_sha256),
                    last_mtime_ns: wm.last_mtime_ns,
                    last_size: wm.last_size,
                });
            }

            let lines_box = ffi_lines.into_boxed_slice();
            let wms_box = ffi_wms.into_boxed_slice();
            let lines_ptr = lines_box.as_ptr();
            let lines_len = lines_box.len();
            let wms_ptr = wms_box.as_ptr();
            let wms_len = wms_box.len();
            let owner = Box::new(ReadDeltasOwner {
                lines: lines_box,
                watermarks: wms_box,
                arena,
            });
            Ok(Box::new(AgentTraceReadDeltasResult {
                lines: lines_ptr,
                lines_len,
                updated_watermarks: wms_ptr,
                updated_watermarks_len: wms_len,
                owner: Box::into_raw(owner).cast::<c_void>(),
            }))
        })
    }
}

/// Free a delta-read result returned by [`agent_trace_ffi_read_deltas`].
///
/// # Safety
/// `result` must be `NULL` or a pointer returned by [`agent_trace_ffi_read_deltas`] that has not
/// already been freed.
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_read_deltas_result(
    result: *mut AgentTraceReadDeltasResult,
) {
    if result.is_null() {
        return;
    }
    // SAFETY: `result` and `owner` were created via `Box::into_raw` in `read_deltas`.
    let boxed = unsafe { Box::from_raw(result) };
    if !boxed.owner.is_null() {
        drop(unsafe { Box::from_raw(boxed.owner.cast::<ReadDeltasOwner>()) });
    }
}

/// Normalize JSONL delta lines into ATIF-v1.8 steps across harnesses.
///
/// # Safety
/// `req` must point to a valid [`AgentTraceNormalizeRequest`] and `out_result` must be writable.
/// Free `*out_result` via [`agent_trace_ffi_free_normalize_result`] and `*out_error` via
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_normalize_deltas(
    req: *const AgentTraceNormalizeRequest,
    out_result: *mut *mut AgentTraceNormalizeResult,
    out_error: *mut *mut c_char,
) -> i32 {
    // SAFETY: Output pointer validity is part of this C-ABI contract.
    unsafe {
        run_ffi(out_result, out_error, || {
            let req = req
                .as_ref()
                .ok_or_else(|| "request pointer must not be NULL".to_owned())?;
            let line_slice = if req.lines.is_null() || req.lines_len == 0 {
                &[]
            } else {
                slice::from_raw_parts(req.lines, req.lines_len)
            };

            let mut lines = Vec::with_capacity(line_slice.len());
            for item in line_slice {
                lines.push(TraceDeltaLine {
                    file_key: item.file_key.as_str()?.to_owned(),
                    harness: item.harness.as_str()?.to_owned(),
                    session_id: item.session_id.as_str()?.to_owned(),
                    generation: item.generation,
                    line_offset: item.line_offset,
                    line_bytes: item.line_bytes,
                    line: item.line.as_str()?.to_owned(),
                });
            }

            let batch = engine::handle_normalize_deltas(&lines)?;
            let mut arena = StringArena::default();
            let mut ffi_steps = Vec::with_capacity(batch.steps.len());
            for step in batch.steps {
                ffi_steps.push(AgentTraceNormalizedStep {
                    file_key: arena.push(step.file_key),
                    harness: arena.push(step.harness),
                    session_id: arena.push(step.session_id),
                    generation: step.generation,
                    line_offset: step.line_offset,
                    step_id: step.step_id,
                    timestamp: arena.push_opt(step.timestamp),
                    source: arena.push(step.source),
                    model_name: arena.push_opt(step.model_name),
                    message: arena.push(step.message),
                    reasoning_content: arena.push_opt(step.reasoning_content),
                    tool_calls_json: arena.push_opt(step.tool_calls_json),
                    observation_json: arena.push_opt(step.observation_json),
                    input_tokens: AgentTraceOptI64::from(step.input_tokens),
                    cached_tokens: AgentTraceOptI64::from(step.cached_tokens),
                    output_tokens: AgentTraceOptI64::from(step.output_tokens),
                    cost_usd: AgentTraceOptF64::from(step.cost_usd),
                    atif_step_json: arena.push(step.atif_step_json),
                });
            }

            let steps_box = ffi_steps.into_boxed_slice();
            let steps_ptr = steps_box.as_ptr();
            let steps_len = steps_box.len();
            let owner = Box::new(NormalizeOwner {
                steps: steps_box,
                arena,
            });
            Ok(Box::new(AgentTraceNormalizeResult {
                steps: steps_ptr,
                steps_len,
                malformed_lines: batch.malformed_lines,
                owner: Box::into_raw(owner).cast::<c_void>(),
            }))
        })
    }
}

/// Free a normalization result returned by [`agent_trace_ffi_normalize_deltas`].
///
/// # Safety
/// `result` must be `NULL` or a pointer returned by [`agent_trace_ffi_normalize_deltas`] that has
/// not already been freed.
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_normalize_result(
    result: *mut AgentTraceNormalizeResult,
) {
    if result.is_null() {
        return;
    }
    // SAFETY: `result` and `owner` were created via `Box::into_raw` in `normalize_deltas`.
    let boxed = unsafe { Box::from_raw(result) };
    if !boxed.owner.is_null() {
        drop(unsafe { Box::from_raw(boxed.owner.cast::<NormalizeOwner>()) });
    }
}

/// Free a UTF-8 C string returned by `agent_trace_ffi_version` or as `*out_error`.
///
/// # Safety
/// `ptr` must either be `NULL` or a pointer allocated by this library that has not already been
/// freed.
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_string(ptr: *mut c_char) {
    if ptr.is_null() {
        return;
    }
    // SAFETY: `ptr` was created by `CString::into_raw` in this library.
    drop(unsafe { CString::from_raw(ptr) });
}

#[cfg(test)]
mod tests {
    use std::fs;
    use std::io::Write;
    use std::slice;

    use tempfile::TempDir;

    use crate::ffi_types::{AgentTraceOptU64, AgentTraceStr};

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

    #[test]
    fn typed_ffi_discover_streams() {
        let (_dir, trace_dir, _log_file) = create_sample_trace_dir();
        let root_str = trace_dir.to_str().unwrap();

        let discover_input = AgentTraceDiscoverRequest {
            root_dir: AgentTraceStr::from_str_ref(root_str),
            harness: AgentTraceStr::from_str_ref("claude_code"),
            home_dir: AgentTraceStr::empty(),
        };
        let mut discover_out: *mut AgentTraceDiscoverResult = ptr::null_mut();
        let mut err: *mut c_char = ptr::null_mut();
        let rc = unsafe {
            agent_trace_ffi_discover_streams(
                &raw const discover_input,
                &raw mut discover_out,
                &raw mut err,
            )
        };
        assert_eq!(rc, 0);
        assert!(err.is_null());
        unsafe {
            let res = &*discover_out;
            assert_eq!(res.len, 1);
            let stream = &*res.items;
            assert_eq!(stream.harness.as_str().unwrap(), "claude-code");
            agent_trace_ffi_free_discover_result(discover_out);
        }
    }

    #[test]
    fn typed_ffi_read_deltas_and_normalize() {
        let (_dir, trace_dir, log_file) = create_sample_trace_dir();
        let root_str = trace_dir.to_str().unwrap();

        let delta_input = AgentTraceReadDeltasRequest {
            root_dir: AgentTraceStr::from_str_ref(root_str),
            harness: AgentTraceStr::from_str_ref("claude-code"),
            home_dir: AgentTraceStr::empty(),
            watermarks: ptr::null(),
            watermarks_len: 0,
            max_bytes_per_stream: AgentTraceOptU64::default(),
            max_total_bytes: AgentTraceOptU64::default(),
        };
        let mut delta_out: *mut AgentTraceReadDeltasResult = ptr::null_mut();
        let mut err: *mut c_char = ptr::null_mut();
        let rc = unsafe {
            agent_trace_ffi_read_deltas(&raw const delta_input, &raw mut delta_out, &raw mut err)
        };
        assert_eq!(rc, 0);
        assert!(err.is_null());

        unsafe {
            let rr = &*delta_out;
            assert_eq!(rr.lines_len, 3);

            let normalize_input = AgentTraceNormalizeRequest {
                lines: rr.lines,
                lines_len: rr.lines_len,
            };
            let mut normalize_out: *mut AgentTraceNormalizeResult = ptr::null_mut();
            let rc = agent_trace_ffi_normalize_deltas(
                &raw const normalize_input,
                &raw mut normalize_out,
                &raw mut err,
            );
            assert_eq!(rc, 0);
            assert!(err.is_null());

            let nr = &*normalize_out;
            assert_eq!(nr.steps_len, 2);
            assert_eq!(nr.malformed_lines, 1);
            let steps = slice::from_raw_parts(nr.steps, nr.steps_len);
            assert_eq!(steps[0].source.as_str().unwrap(), "user");
            assert_eq!(steps[0].message.as_str().unwrap(), "hello");
            assert_eq!(steps[1].source.as_str().unwrap(), "agent");
            assert_eq!(steps[1].model_name.as_str().unwrap(), "claude-sonnet-4");
            assert!(steps[1].input_tokens.is_some);
            assert_eq!(steps[1].input_tokens.value, 10);
            assert_eq!(steps[1].output_tokens.value, 5);
            agent_trace_ffi_free_normalize_result(normalize_out);

            let mut f = fs::OpenOptions::new().append(true).open(&log_file).unwrap();
            writeln!(
                f,
                r#"{{"type":"user","timestamp":"2026-12-25T10:00:02Z","message":{{"role":"user","content":"follow-up"}}}}"#
            )
            .unwrap();

            let followup_input = AgentTraceReadDeltasRequest {
                root_dir: AgentTraceStr::from_str_ref(root_str),
                harness: AgentTraceStr::from_str_ref("claude-code"),
                home_dir: AgentTraceStr::empty(),
                watermarks: rr.updated_watermarks,
                watermarks_len: rr.updated_watermarks_len,
                max_bytes_per_stream: AgentTraceOptU64::default(),
                max_total_bytes: AgentTraceOptU64::default(),
            };
            let mut followup_out: *mut AgentTraceReadDeltasResult = ptr::null_mut();
            let rc = agent_trace_ffi_read_deltas(
                &raw const followup_input,
                &raw mut followup_out,
                &raw mut err,
            );
            assert_eq!(rc, 0);
            assert_eq!((*followup_out).lines_len, 1);

            agent_trace_ffi_free_read_deltas_result(followup_out);
            agent_trace_ffi_free_read_deltas_result(delta_out);
        }
    }
}
