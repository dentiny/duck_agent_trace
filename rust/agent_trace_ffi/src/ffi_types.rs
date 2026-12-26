//! Typed `#[repr(C)]` FFI structs and stable heap arena helpers.

use std::ffi::{c_char, c_void};
use std::ptr;
use std::slice;

use agent_trace_tail::FileWatermarkState;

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
        value.map_or(AgentTraceStr::empty(), |v| self.push(v))
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AgentTraceOpt<T> {
    pub is_some: bool,
    pub value: T,
}

impl<T: Default> From<Option<T>> for AgentTraceOpt<T> {
    fn from(opt: Option<T>) -> Self {
        match opt {
            Some(value) => Self {
                is_some: true,
                value,
            },
            None => Self {
                is_some: false,
                value: T::default(),
            },
        }
    }
}

impl<T: Copy> AgentTraceOpt<T> {
    pub fn into_option(self) -> Option<T> {
        self.is_some.then_some(self.value)
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceKV {
    pub key: AgentTraceStr,
    pub value: AgentTraceStr,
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

impl AgentTraceWatermark {
    pub fn from_state(arena: &mut StringArena, wm: FileWatermarkState) -> Self {
        Self {
            file_key: arena.push(wm.file_key),
            harness: arena.push(wm.harness),
            session_id: arena.push(wm.session_id),
            generation: wm.generation,
            acked_offset: wm.acked_offset,
            cursor_token: arena.push_opt(wm.cursor_token),
            prefix_4k_sha256: arena.push_opt(wm.prefix_4k_sha256),
            last_mtime_ns: wm.last_mtime_ns,
            last_size: wm.last_size,
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceSessionCursor {
    pub harness: AgentTraceStr,
    pub session_id: AgentTraceStr,
    pub flushed_step_idx: i64,
    pub next_segment_idx: u32,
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
    pub max_bytes_per_stream: AgentTraceOpt<u64>,
    pub max_total_bytes: AgentTraceOpt<u64>,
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
    pub input_tokens: AgentTraceOpt<i64>,
    pub cached_tokens: AgentTraceOpt<i64>,
    pub output_tokens: AgentTraceOpt<i64>,
    pub cost_usd: AgentTraceOpt<f64>,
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

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceSyncLanceRequest {
    pub root_dir: AgentTraceStr,
    pub harness: AgentTraceStr,
    pub home_dir: AgentTraceStr,
    pub lance_uri: AgentTraceStr,
    pub storage_options: *const AgentTraceKV,
    pub storage_options_len: usize,
    pub user_id: AgentTraceStr,
    pub max_steps_per_segment: u32,
    pub compact_min_fragments: AgentTraceOpt<u64>,
    pub watermarks: *const AgentTraceWatermark,
    pub watermarks_len: usize,
    pub cursors: *const AgentTraceSessionCursor,
    pub cursors_len: usize,
}

#[repr(C)]
#[derive(Debug)]
pub struct AgentTraceSyncLanceResult {
    pub lines_read: u64,
    pub steps_normalized: u64,
    pub malformed_lines: u64,
    pub segments_written: u64,
    pub lance_version: AgentTraceOpt<u64>,
    pub compacted: bool,
    pub updated_watermarks: *const AgentTraceWatermark,
    pub updated_watermarks_len: usize,
    pub updated_cursors: *const AgentTraceSessionCursor,
    pub updated_cursors_len: usize,
    pub owner: *mut c_void,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceLanceTargetRequest {
    pub lance_uri: AgentTraceStr,
    pub storage_options: *const AgentTraceKV,
    pub storage_options_len: usize,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AgentTraceDatasetStats {
    pub exists: bool,
    pub lance_version: u64,
    pub row_count: u64,
    pub fragment_count: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AgentTraceCompactRequest {
    pub lance_uri: AgentTraceStr,
    pub storage_options: *const AgentTraceKV,
    pub storage_options_len: usize,
    pub target_rows_per_fragment: AgentTraceOpt<u64>,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AgentTraceCompactionReport {
    pub fragments_removed: u64,
    pub fragments_added: u64,
    pub files_removed: u64,
    pub files_added: u64,
    pub lance_version: u64,
}

/// Backing storage kept alive for the lifetime of an FFI result handle.
#[derive(Debug)]
pub struct SingleSliceOwner<T> {
    pub items: Box<[T]>,
    pub arena: StringArena,
}

/// Backing storage kept alive for [`AgentTraceReadDeltasResult`].
#[derive(Debug)]
pub struct ReadDeltasOwner {
    pub lines: Box<[AgentTraceDeltaLine]>,
    pub watermarks: Box<[AgentTraceWatermark]>,
    pub arena: StringArena,
}

/// Backing storage kept alive for [`AgentTraceSyncLanceResult`].
#[derive(Debug)]
pub struct SyncLanceOwner {
    pub watermarks: Box<[AgentTraceWatermark]>,
    pub cursors: Box<[AgentTraceSessionCursor]>,
    pub arena: StringArena,
}
