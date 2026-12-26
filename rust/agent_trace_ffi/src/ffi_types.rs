//! Typed `#[repr(C)]` FFI data structures and backing-arena helpers.
//!
//! All serialization and JSON parsing stays inside Rust; C++ exchanges plain typed C structs and
//! frees each result handle with a single destructor call.

use std::ffi::{c_char, c_void};
use std::ptr;
use std::slice;

/// Non-owning UTF-8 byte slice across the C-ABI boundary.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceStr {
    pub ptr: *const c_char,
    pub len: usize,
}

impl Default for AgentTraceStr {
    fn default() -> Self {
        Self::empty()
    }
}

impl AgentTraceStr {
    pub const fn empty() -> Self {
        Self {
            ptr: ptr::null(),
            len: 0,
        }
    }

    pub const fn from_str_ref(s: &str) -> Self {
        if s.is_empty() {
            Self::empty()
        } else {
            Self {
                ptr: s.as_ptr().cast::<c_char>(),
                len: s.len(),
            }
        }
    }

    /// Borrow as UTF-8 `&str`. Returns `Ok("")` when `ptr` is null or `len == 0`.
    ///
    /// # Errors
    /// Returns an error if the byte slice is not valid UTF-8.
    ///
    /// # Safety
    /// When `ptr` is non-null and `len > 0`, `ptr` must be valid for `len` bytes for `'a`.
    pub unsafe fn as_str<'a>(self) -> Result<&'a str, String> {
        if self.ptr.is_null() || self.len == 0 {
            return Ok("");
        }
        // SAFETY: Caller guarantees `ptr` points to `len` readable bytes.
        let bytes = unsafe { slice::from_raw_parts(self.ptr.cast::<u8>(), self.len) };
        std::str::from_utf8(bytes).map_err(|e| format!("FFI string is not valid UTF-8: {e}"))
    }

    /// Borrow as `Option<&str>`, treating null/empty/whitespace-only as `None`.
    ///
    /// # Errors
    /// Returns an error if the byte slice is not valid UTF-8.
    ///
    /// # Safety
    /// Same preconditions as [`Self::as_str`].
    pub unsafe fn as_opt_non_empty<'a>(self) -> Result<Option<&'a str>, String> {
        // SAFETY: Forwarded from caller preconditions.
        let s = unsafe { self.as_str() }?.trim();
        Ok((!s.is_empty()).then_some(s))
    }
}

/// Stable heap string arena whose allocations keep fixed addresses until dropped.
#[derive(Debug, Default)]
pub struct StringArena {
    strings: Vec<Box<str>>,
}

impl StringArena {
    pub fn push(&mut self, value: String) -> AgentTraceStr {
        if value.is_empty() {
            return AgentTraceStr::empty();
        }
        let boxed: Box<str> = value.into_boxed_str();
        let view = AgentTraceStr::from_str_ref(&boxed);
        self.strings.push(boxed);
        view
    }

    pub fn push_opt(&mut self, value: Option<String>) -> AgentTraceStr {
        match value {
            Some(v) => self.push(v),
            None => AgentTraceStr::empty(),
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AgentTraceOptI64 {
    pub is_some: bool,
    pub value: i64,
}

impl From<Option<i64>> for AgentTraceOptI64 {
    fn from(opt: Option<i64>) -> Self {
        match opt {
            Some(value) => Self {
                is_some: true,
                value,
            },
            None => Self {
                is_some: false,
                value: 0,
            },
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AgentTraceOptU64 {
    pub is_some: bool,
    pub value: u64,
}

impl AgentTraceOptU64 {
    pub const fn into_option(self) -> Option<u64> {
        if self.is_some {
            Some(self.value)
        } else {
            None
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AgentTraceOptF64 {
    pub is_some: bool,
    pub value: f64,
}

impl From<Option<f64>> for AgentTraceOptF64 {
    fn from(opt: Option<f64>) -> Self {
        match opt {
            Some(value) => Self {
                is_some: true,
                value,
            },
            None => Self {
                is_some: false,
                value: 0.0,
            },
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceDiscoverRequest {
    pub root_dir: AgentTraceStr,
    pub harness: AgentTraceStr,
    pub home_dir: AgentTraceStr,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceStream {
    pub file_key: AgentTraceStr,
    pub harness: AgentTraceStr,
    pub session_id: AgentTraceStr,
    pub path: AgentTraceStr,
    pub size_bytes: u64,
    pub mtime_ns: i64,
}

#[repr(C)]
#[derive(Debug)]
pub struct AgentTraceDiscoverResult {
    pub items: *const AgentTraceStream,
    pub len: usize,
    pub owner: *mut c_void,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceWatermark {
    pub file_key: AgentTraceStr,
    pub harness: AgentTraceStr,
    pub session_id: AgentTraceStr,
    pub generation: u64,
    pub acked_offset: u64,
    pub cursor_token: AgentTraceStr,
    pub prefix_4k_sha256: AgentTraceStr,
    pub last_mtime_ns: i64,
    pub last_size: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceDeltaLine {
    pub file_key: AgentTraceStr,
    pub harness: AgentTraceStr,
    pub session_id: AgentTraceStr,
    pub generation: u64,
    pub line_offset: u64,
    pub line_bytes: u64,
    pub line: AgentTraceStr,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceReadDeltasRequest {
    pub root_dir: AgentTraceStr,
    pub harness: AgentTraceStr,
    pub home_dir: AgentTraceStr,
    pub watermarks: *const AgentTraceWatermark,
    pub watermarks_len: usize,
    pub max_bytes_per_stream: AgentTraceOptU64,
    pub max_total_bytes: AgentTraceOptU64,
}

#[repr(C)]
#[derive(Debug)]
pub struct AgentTraceReadDeltasResult {
    pub lines: *const AgentTraceDeltaLine,
    pub lines_len: usize,
    pub updated_watermarks: *const AgentTraceWatermark,
    pub updated_watermarks_len: usize,
    pub owner: *mut c_void,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceNormalizeRequest {
    pub lines: *const AgentTraceDeltaLine,
    pub lines_len: usize,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceNormalizedStep {
    pub file_key: AgentTraceStr,
    pub harness: AgentTraceStr,
    pub session_id: AgentTraceStr,
    pub generation: u64,
    pub line_offset: u64,
    pub step_id: i64,
    pub timestamp: AgentTraceStr,
    pub source: AgentTraceStr,
    pub model_name: AgentTraceStr,
    pub message: AgentTraceStr,
    pub reasoning_content: AgentTraceStr,
    pub tool_calls_json: AgentTraceStr,
    pub observation_json: AgentTraceStr,
    pub input_tokens: AgentTraceOptI64,
    pub cached_tokens: AgentTraceOptI64,
    pub output_tokens: AgentTraceOptI64,
    pub cost_usd: AgentTraceOptF64,
    pub atif_step_json: AgentTraceStr,
}

#[repr(C)]
#[derive(Debug)]
pub struct AgentTraceNormalizeResult {
    pub steps: *const AgentTraceNormalizedStep,
    pub steps_len: usize,
    pub malformed_lines: u64,
    pub owner: *mut c_void,
}

/// Backing storage owned by [`AgentTraceDiscoverResult`].
#[derive(Debug)]
pub struct DiscoverOwner {
    pub items: Box<[AgentTraceStream]>,
    pub arena: StringArena,
}

/// Backing storage owned by [`AgentTraceReadDeltasResult`].
#[derive(Debug)]
pub struct ReadDeltasOwner {
    pub lines: Box<[AgentTraceDeltaLine]>,
    pub watermarks: Box<[AgentTraceWatermark]>,
    pub arena: StringArena,
}

/// Backing storage owned by [`AgentTraceNormalizeResult`].
#[derive(Debug)]
pub struct NormalizeOwner {
    pub steps: Box<[AgentTraceNormalizedStep]>,
    pub arena: StringArena,
}
