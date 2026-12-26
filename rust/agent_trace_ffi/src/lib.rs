//! Typed `#[repr(C)]` C-ABI staticlib bridge for the `duck_agent_trace` `DuckDB` extension.

pub mod engine;
pub mod ffi_types;

use std::ffi::{c_char, CString};
use std::panic::{self, AssertUnwindSafe};
use std::ptr;
use std::slice;

use agent_trace_tail::{FileWatermarkState, ReadOptions, TraceDeltaLine};

use crate::ffi_types::{
    AgentTraceDiscoverRequest, AgentTraceDiscoverResult, AgentTraceNormalizeRequest,
    AgentTraceNormalizeResult, AgentTraceNormalizedStep, AgentTraceReadDeltasRequest,
    AgentTraceReadDeltasResult, AgentTraceStream, ReadDeltasOwner, SingleSliceOwner,
};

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
    if !out_result.is_null() {
        // SAFETY: Caller guarantees `out_result` is writable when non-null.
        unsafe { *out_result = ptr::null_mut() };
    }
    if !out_error.is_null() {
        // SAFETY: Caller guarantees `out_error` is writable when non-null.
        unsafe { *out_error = ptr::null_mut() };
    }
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
            engine::handle_discover(
                req.root_dir.as_opt_non_empty()?,
                req.harness.as_opt_non_empty()?,
                req.home_dir.as_opt_non_empty()?,
            )
        })
    }
}

/// Free a discovery result returned by [`agent_trace_ffi_discover_streams`].
///
/// # Safety
/// `result` must be `NULL` or a pointer returned by [`agent_trace_ffi_discover_streams`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_discover_result(
    result: *mut AgentTraceDiscoverResult,
) {
    if !result.is_null() {
        // SAFETY: `result` and `owner` were allocated via `Box::into_raw`.
        let boxed = unsafe { Box::from_raw(result) };
        if !boxed.owner.is_null() {
            drop(unsafe {
                Box::from_raw(boxed.owner.cast::<SingleSliceOwner<AgentTraceStream>>())
            });
        }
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
            let wm_slice = if req.watermarks.is_null() || req.watermarks_len == 0 {
                &[]
            } else {
                slice::from_raw_parts(req.watermarks, req.watermarks_len)
            };
            let watermarks = wm_slice
                .iter()
                .map(|wm| {
                    Ok(FileWatermarkState {
                        file_key: wm.file_key.as_str()?.to_owned(),
                        harness: wm.harness.as_str()?.to_owned(),
                        session_id: wm.session_id.as_str()?.to_owned(),
                        generation: wm.generation,
                        acked_offset: wm.acked_offset,
                        cursor_token: wm.cursor_token.as_opt_non_empty()?.map(str::to_owned),
                        prefix_4k_sha256: wm
                            .prefix_4k_sha256
                            .as_opt_non_empty()?
                            .map(str::to_owned),
                        last_mtime_ns: wm.last_mtime_ns,
                        last_size: wm.last_size,
                    })
                })
                .collect::<Result<Vec<_>, String>>()?;

            let opts = ReadOptions {
                max_bytes_per_stream: req.max_bytes_per_stream.into_option(),
                max_total_bytes: req.max_total_bytes.into_option(),
            };
            engine::handle_read_deltas(
                req.root_dir.as_opt_non_empty()?,
                req.harness.as_opt_non_empty()?,
                req.home_dir.as_opt_non_empty()?,
                watermarks,
                &opts,
            )
        })
    }
}

/// Free a delta-read result returned by [`agent_trace_ffi_read_deltas`].
///
/// # Safety
/// `result` must be `NULL` or a pointer returned by [`agent_trace_ffi_read_deltas`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_read_deltas_result(
    result: *mut AgentTraceReadDeltasResult,
) {
    if !result.is_null() {
        // SAFETY: `result` and `owner` were allocated via `Box::into_raw`.
        let boxed = unsafe { Box::from_raw(result) };
        if !boxed.owner.is_null() {
            drop(unsafe { Box::from_raw(boxed.owner.cast::<ReadDeltasOwner>()) });
        }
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
            let lines = line_slice
                .iter()
                .map(|item| {
                    Ok(TraceDeltaLine {
                        file_key: item.file_key.as_str()?.to_owned(),
                        harness: item.harness.as_str()?.to_owned(),
                        session_id: item.session_id.as_str()?.to_owned(),
                        generation: item.generation,
                        line_offset: item.line_offset,
                        line_bytes: item.line_bytes,
                        line: item.line.as_str()?.to_owned(),
                    })
                })
                .collect::<Result<Vec<_>, String>>()?;

            engine::handle_normalize_deltas(&lines)
        })
    }
}

/// Free a normalization result returned by [`agent_trace_ffi_normalize_deltas`].
///
/// # Safety
/// `result` must be `NULL` or a pointer returned by [`agent_trace_ffi_normalize_deltas`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_normalize_result(
    result: *mut AgentTraceNormalizeResult,
) {
    if !result.is_null() {
        // SAFETY: `result` and `owner` were allocated via `Box::into_raw`.
        let boxed = unsafe { Box::from_raw(result) };
        if !boxed.owner.is_null() {
            drop(unsafe {
                Box::from_raw(
                    boxed
                        .owner
                        .cast::<SingleSliceOwner<AgentTraceNormalizedStep>>(),
                )
            });
        }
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
    use std::slice;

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

    #[test]
    fn typed_ffi_discover_streams() {
        let (_dir, trace_dir, _log_file) = create_sample_trace_dir();
        let discover_input = AgentTraceDiscoverRequest {
            root_dir: AgentTraceStr::from_str_ref(trace_dir.to_str().unwrap()),
            harness: AgentTraceStr::from_str_ref("claude_code"),
            home_dir: AgentTraceStr::empty(),
        };
        let (mut discover_out, mut err) = (ptr::null_mut(), ptr::null_mut());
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
            assert_eq!((*discover_out).len, 1);
            assert_eq!(
                (*(*discover_out).items).harness.as_str().unwrap(),
                "claude-code"
            );
            agent_trace_ffi_free_discover_result(discover_out);
        }
    }

    #[test]
    fn typed_ffi_read_deltas_and_normalize() {
        let (_dir, trace_dir, log_file) = create_sample_trace_dir();
        let root = AgentTraceStr::from_str_ref(trace_dir.to_str().unwrap());
        let harness = AgentTraceStr::from_str_ref("claude-code");

        let delta_input = AgentTraceReadDeltasRequest {
            root_dir: root,
            harness,
            home_dir: AgentTraceStr::empty(),
            watermarks: ptr::null(),
            watermarks_len: 0,
            max_bytes_per_stream: AgentTraceOpt::default(),
            max_total_bytes: AgentTraceOpt::default(),
        };
        let (mut delta_out, mut err) = (ptr::null_mut(), ptr::null_mut());
        assert_eq!(
            unsafe {
                agent_trace_ffi_read_deltas(
                    &raw const delta_input,
                    &raw mut delta_out,
                    &raw mut err,
                )
            },
            0
        );

        unsafe {
            let rr = &*delta_out;
            assert_eq!(rr.lines_len, 3);

            let normalize_input = AgentTraceNormalizeRequest {
                lines: rr.lines,
                lines_len: rr.lines_len,
            };
            let mut normalize_out = ptr::null_mut();
            assert_eq!(
                agent_trace_ffi_normalize_deltas(
                    &raw const normalize_input,
                    &raw mut normalize_out,
                    &raw mut err,
                ),
                0
            );
            let nr = &*normalize_out;
            assert_eq!((nr.steps_len, nr.malformed_lines), (2, 1));
            let steps = slice::from_raw_parts(nr.steps, nr.steps_len);
            assert_eq!(steps[0].message.as_str().unwrap(), "hello");
            assert_eq!(steps[1].model_name.as_str().unwrap(), "claude-sonnet-4");
            assert_eq!(steps[1].input_tokens.into_option(), Some(10));
            agent_trace_ffi_free_normalize_result(normalize_out);

            let mut f = fs::OpenOptions::new().append(true).open(&log_file).unwrap();
            writeln!(
                f,
                r#"{{"type":"user","timestamp":"2026-12-25T10:00:02Z","message":{{"role":"user","content":"follow-up"}}}}"#
            )
            .unwrap();

            let followup_input = AgentTraceReadDeltasRequest {
                watermarks: rr.updated_watermarks,
                watermarks_len: rr.updated_watermarks_len,
                ..delta_input
            };
            let mut followup_out = ptr::null_mut();
            assert_eq!(
                agent_trace_ffi_read_deltas(
                    &raw const followup_input,
                    &raw mut followup_out,
                    &raw mut err,
                ),
                0
            );
            assert_eq!((*followup_out).lines_len, 1);
            agent_trace_ffi_free_read_deltas_result(followup_out);
            agent_trace_ffi_free_read_deltas_result(delta_out);
        }
    }
}
