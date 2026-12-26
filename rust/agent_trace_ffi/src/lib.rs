//! C-ABI staticlib bridge for the `duck_agent_trace` `DuckDB` extension.

pub mod engine;
pub mod protocol;

use std::ffi::{c_char, CString};
use std::panic::{self, AssertUnwindSafe};
use std::slice;

use serde::de::DeserializeOwned;
use serde::Serialize;

#[derive(Serialize)]
#[serde(rename_all = "snake_case")]
enum Envelope<T: Serialize> {
    Ok(T),
    Error(String),
}

fn to_c_string(json: String) -> *mut c_char {
    match CString::new(json) {
        Ok(cs) => cs.into_raw(),
        Err(_) => CString::new(r#"{"error":"FFI response contained interior NUL byte"}"#)
            .expect("static error JSON contains no NUL bytes")
            .into_raw(),
    }
}

fn encode_result<T: Serialize>(result: Result<T, String>) -> *mut c_char {
    let envelope = match result {
        Ok(val) => Envelope::Ok(val),
        Err(msg) => Envelope::Error(msg),
    };
    let json = serde_json::to_string(&envelope)
        .unwrap_or_else(|e| format!(r#"{{"error":"failed to serialize FFI response: {e}"}}"#));
    to_c_string(json)
}

unsafe fn parse_request<Req: DeserializeOwned>(
    req_json: *const c_char,
    req_len: usize,
) -> Result<Req, String> {
    if req_json.is_null() {
        return Err("request JSON pointer must not be NULL".to_owned());
    }
    // SAFETY: Caller passes a valid buffer of `req_len` bytes for the duration of the FFI call.
    let bytes = unsafe { slice::from_raw_parts(req_json.cast::<u8>(), req_len) };
    let text = std::str::from_utf8(bytes).map_err(|e| format!("request JSON is not UTF-8: {e}"))?;
    serde_json::from_str(text).map_err(|e| format!("invalid FFI request JSON: {e}"))
}

unsafe fn dispatch<Req, Resp, F>(req_json: *const c_char, req_len: usize, f: F) -> *mut c_char
where
    Req: DeserializeOwned,
    Resp: Serialize,
    F: FnOnce(Req) -> Result<Resp, String>,
{
    let outcome = panic::catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Forwarded directly from the C-ABI caller with verified non-null check.
        let req = unsafe { parse_request::<Req>(req_json, req_len) }?;
        f(req)
    }));

    match outcome {
        Ok(res) => encode_result(res),
        Err(_) => encode_result::<()>(Err("panic across agent_trace_ffi boundary".to_owned())),
    }
}

/// Discover local coding-agent trace streams on disk.
///
/// # Safety
/// `req_json` must point to `req_len` readable UTF-8 bytes. Free the returned pointer with
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_discover_streams(
    req_json: *const c_char,
    req_len: usize,
) -> *mut c_char {
    // SAFETY: Preconditions documented on this `extern "C"` entry point.
    unsafe {
        dispatch(req_json, req_len, |req: protocol::DiscoverRequest| {
            engine::handle_discover(&req)
        })
    }
}

/// Read newly-appended JSONL delta lines relative to persisted file watermarks.
///
/// # Safety
/// `req_json` must point to `req_len` readable UTF-8 bytes. Free the returned pointer with
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_read_deltas(
    req_json: *const c_char,
    req_len: usize,
) -> *mut c_char {
    // SAFETY: Preconditions documented on this `extern "C"` entry point.
    unsafe { dispatch(req_json, req_len, engine::handle_read_deltas) }
}

/// Normalize JSONL delta lines into ATIF-v1.8 steps across harnesses.
///
/// # Safety
/// `req_json` must point to `req_len` readable UTF-8 bytes. Free the returned pointer with
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_normalize_deltas(
    req_json: *const c_char,
    req_len: usize,
) -> *mut c_char {
    // SAFETY: Preconditions documented on this `extern "C"` entry point.
    unsafe {
        dispatch(
            req_json,
            req_len,
            |req: protocol::NormalizeDeltasRequest| engine::handle_normalize_deltas(&req),
        )
    }
}

/// Execute one end-to-end tail -> normalize -> segment -> append (+ optional compact) pass.
///
/// # Safety
/// `req_json` must point to `req_len` readable UTF-8 bytes. Free the returned pointer with
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_sync_lance(
    req_json: *const c_char,
    req_len: usize,
) -> *mut c_char {
    // SAFETY: Preconditions documented on this `extern "C"` entry point.
    unsafe { dispatch(req_json, req_len, engine::handle_sync_lance) }
}

/// Inspect Lance dataset manifest statistics without scanning segment rows.
///
/// # Safety
/// `req_json` must point to `req_len` readable UTF-8 bytes. Free the returned pointer with
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_dataset_stats(
    req_json: *const c_char,
    req_len: usize,
) -> *mut c_char {
    // SAFETY: Preconditions documented on this `extern "C"` entry point.
    unsafe {
        dispatch(req_json, req_len, |req: protocol::DatasetStatsRequest| {
            engine::handle_dataset_stats(&req)
        })
    }
}

/// Compact fragments in-place on a Lance dataset via Lance SDK's `compact_files`.
///
/// # Safety
/// `req_json` must point to `req_len` readable UTF-8 bytes. Free the returned pointer with
/// [`agent_trace_ffi_free_string`].
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_compact_dataset(
    req_json: *const c_char,
    req_len: usize,
) -> *mut c_char {
    // SAFETY: Preconditions documented on this `extern "C"` entry point.
    unsafe {
        dispatch(req_json, req_len, |req: protocol::CompactDatasetRequest| {
            engine::handle_compact_dataset(&req)
        })
    }
}

/// Free a UTF-8 C string returned by any `agent_trace_ffi_*` function.
///
/// # Safety
/// `ptr` must either be `NULL` or a pointer returned by an `agent_trace_ffi_*` function that has
/// not already been freed.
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
    use std::ffi::CStr;
    use std::fs;
    use std::io::Write;

    use serde_json::json;
    use tempfile::TempDir;

    use super::*;

    fn call_ffi(
        func: unsafe extern "C" fn(*const c_char, usize) -> *mut c_char,
        req: &serde_json::Value,
    ) -> serde_json::Value {
        let payload = req.to_string();
        // SAFETY: `payload` is valid UTF-8 for the duration of the call and returned pointer is freed.
        let raw = unsafe { func(payload.as_ptr().cast::<c_char>(), payload.len()) };
        assert!(!raw.is_null());
        let text = unsafe { CStr::from_ptr(raw) }.to_str().unwrap().to_owned();
        unsafe { agent_trace_ffi_free_string(raw) };
        serde_json::from_str(&text).unwrap()
    }

    #[test]
    fn ffi_end_to_end_discover_normalize_sync_stats_and_compact() {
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
                "\n"
            ),
        )
        .unwrap();

        let lance_uri = dir.path().join("out.lance");
        let lance_str = lance_uri.to_str().unwrap();

        // 1. Discover
        let disc = call_ffi(
            agent_trace_ffi_discover_streams,
            &json!({ "root_dir": trace_dir.to_str().unwrap(), "harness": "claude_code" }),
        );
        assert_eq!(disc["ok"]["streams"].as_array().unwrap().len(), 1);
        assert_eq!(disc["ok"]["streams"][0]["harness"], "claude-code");

        // 2. Sync batch 1 -> Lance
        let sync1 = call_ffi(
            agent_trace_ffi_sync_lance,
            &json!({
                "root_dir": trace_dir.to_str().unwrap(),
                "harness": "claude-code",
                "segment_options": { "max_steps_per_segment": 10, "user_id": "u1" },
                "target": { "uri": lance_str }
            }),
        );
        assert_eq!(sync1["ok"]["segments_written"], 1);
        assert_eq!(sync1["ok"]["steps_normalized"], 2);
        assert_eq!(sync1["ok"]["dataset_stats"]["fragment_count"], 1);

        // 3. Append another line and sync batch 2 with min_fragments compaction trigger
        let mut f = fs::OpenOptions::new().append(true).open(&log_file).unwrap();
        writeln!(
            f,
            r#"{{"type":"user","timestamp":"2026-12-25T10:00:02Z","message":{{"role":"user","content":"follow-up"}}}}"#
        )
        .unwrap();

        let sync2 = call_ffi(
            agent_trace_ffi_sync_lance,
            &json!({
                "root_dir": trace_dir.to_str().unwrap(),
                "harness": "claude-code",
                "watermarks": sync1["ok"]["updated_watermarks"],
                "cursors": sync1["ok"]["updated_cursors"],
                "segment_options": { "max_steps_per_segment": 10, "user_id": "u1" },
                "target": { "uri": lance_str },
                "compaction": { "min_fragments": 2, "target_rows_per_fragment": 1000 }
            }),
        );
        assert_eq!(sync2["ok"]["segments_written"], 1);
        assert_eq!(sync2["ok"]["compaction_report"]["fragments_removed"], 2);
        assert_eq!(sync2["ok"]["dataset_stats"]["fragment_count"], 1);
        assert_eq!(sync2["ok"]["dataset_stats"]["row_count"], 2);

        // 4. Direct dataset_stats check
        let stats = call_ffi(
            agent_trace_ffi_dataset_stats,
            &json!({ "target": { "uri": lance_str } }),
        );
        assert_eq!(stats["ok"]["stats"]["row_count"], 2);
        assert_eq!(stats["ok"]["stats"]["fragment_count"], 1);
    }
}
