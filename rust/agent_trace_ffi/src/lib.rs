//! C-ABI staticlib scaffold bridging `agent-trace-core`, `agent-trace-tail`, and
//! `agent-trace-lance` into the `duck_agent_trace` `DuckDB` extension.

use std::ffi::{c_char, CString};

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

/// Frees a UTF-8 C string returned by any `agent_trace_ffi_*` function.
///
/// # Safety
/// `ptr` must either be `NULL` or a pointer returned by an `agent_trace_ffi_*` function that has
/// not already been freed.
#[no_mangle]
pub unsafe extern "C" fn agent_trace_ffi_free_string(ptr: *mut c_char) {
    if ptr.is_null() {
        return;
    }
    // SAFETY: `ptr` was allocated by `CString::into_raw` in this library.
    drop(unsafe { CString::from_raw(ptr) });
}

#[cfg(test)]
mod tests {
    use std::ffi::CStr;

    use super::*;

    #[test]
    fn ffi_version_and_crate_dependencies_link() {
        let raw = agent_trace_ffi_version();
        assert!(!raw.is_null());
        // SAFETY: `raw` was just allocated by `agent_trace_ffi_version`.
        let version = unsafe { CStr::from_ptr(raw) }.to_str().unwrap().to_owned();
        // SAFETY: `raw` is freed once here.
        unsafe { agent_trace_ffi_free_string(raw) };
        assert_eq!(version, env!("CARGO_PKG_VERSION"));

        // Smoke-check all three upstream crates resolve cleanly.
        let normalizer = agent_trace_core::create_normalizer("codex");
        let parsed = normalizer
            .parse_line(r#"{"role":"user","text":"hi"}"#)
            .unwrap();
        assert_eq!(parsed.steps.len(), 1);

        let read_opts = agent_trace_tail::ReadOptions::default();
        assert!(read_opts.max_total_bytes.is_none());

        let cursor = agent_trace_lance::SessionCursor::new("codex", "smoke-session");
        assert_eq!(cursor.next_segment_idx, 0);
    }
}
