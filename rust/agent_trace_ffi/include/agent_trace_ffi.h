#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Non-owning UTF-8 byte slice passed across the C++ <-> Rust FFI boundary.
// For optional fields, ptr == NULL or len == 0 represents absence / SQL NULL.
typedef struct AgentTraceStr {
	const char *ptr;
	size_t len;
} AgentTraceStr;

typedef struct AgentTraceOptU64 {
	bool is_some;
	uint64_t value;
} AgentTraceOptU64;

typedef struct AgentTraceKV {
	AgentTraceStr key;
	AgentTraceStr value;
} AgentTraceKV;

typedef struct AgentTraceWatermark {
	AgentTraceStr file_key;
	AgentTraceStr harness;
	AgentTraceStr session_id;
	uint64_t generation;
	uint64_t acked_offset;
	AgentTraceStr cursor_token;
	AgentTraceStr prefix_4k_sha256;
	int64_t last_mtime_ns;
	uint64_t last_size;
} AgentTraceWatermark;

typedef struct AgentTraceSessionCursor {
	AgentTraceStr harness;
	AgentTraceStr session_id;
	int64_t flushed_step_idx;
	uint32_t next_segment_idx;
} AgentTraceSessionCursor;

typedef struct AgentTraceSyncLanceRequest {
	AgentTraceStr filepath;
	AgentTraceStr harness;
	AgentTraceStr home_dir;
	AgentTraceStr lance_uri;
	const AgentTraceKV *storage_options;
	size_t storage_options_len;
	AgentTraceStr user_id;
	uint32_t max_steps_per_segment;
	AgentTraceOptU64 compact_min_fragments;
	const AgentTraceWatermark *watermarks;
	size_t watermarks_len;
	const AgentTraceSessionCursor *cursors;
	size_t cursors_len;
} AgentTraceSyncLanceRequest;

typedef struct AgentTraceSyncLanceResult {
	uint64_t lines_read;
	uint64_t steps_normalized;
	uint64_t malformed_lines;
	uint64_t segments_written;
	AgentTraceOptU64 lance_version;
	bool compacted;
	const AgentTraceWatermark *updated_watermarks;
	size_t updated_watermarks_len;
	const AgentTraceSessionCursor *updated_cursors;
	size_t updated_cursors_len;
	void *owner;
} AgentTraceSyncLanceResult;

typedef struct AgentTraceLanceTargetRequest {
	AgentTraceStr lance_uri;
	const AgentTraceKV *storage_options;
	size_t storage_options_len;
} AgentTraceLanceTargetRequest;

typedef struct AgentTraceDatasetStats {
	bool exists;
	uint64_t lance_version;
	uint64_t row_count;
	uint64_t fragment_count;
} AgentTraceDatasetStats;

typedef struct AgentTraceCompactRequest {
	AgentTraceStr lance_uri;
	const AgentTraceKV *storage_options;
	size_t storage_options_len;
	AgentTraceOptU64 target_rows_per_fragment;
} AgentTraceCompactRequest;

typedef struct AgentTraceCompactionReport {
	uint64_t fragments_removed;
	uint64_t fragments_added;
	uint64_t files_removed;
	uint64_t files_added;
	uint64_t lance_version;
} AgentTraceCompactionReport;

typedef struct AgentTraceUiDatasetTarget {
	AgentTraceStr name;
	AgentTraceStr lance_uri;
	AgentTraceStr harness;
	AgentTraceStr filepath;
	const AgentTraceKV *storage_options;
	size_t storage_options_len;
} AgentTraceUiDatasetTarget;

typedef struct AgentTraceUiStartRequest {
	AgentTraceStr host;
	uint16_t port;
	const AgentTraceUiDatasetTarget *datasets;
	size_t datasets_len;
} AgentTraceUiStartRequest;

typedef struct AgentTraceUiStartResult {
	void *handle;
	uint16_t bound_port;
} AgentTraceUiStartResult;

// Returns a NUL-terminated UTF-8 crate version string (free via agent_trace_ffi_free_string).
char *agent_trace_ffi_version(void);

// All typed FFI functions return 0 on success (populating *out_result) or non-zero on error
// (populating *out_error with a NUL-terminated UTF-8 message to be freed via
// agent_trace_ffi_free_string).
int32_t agent_trace_ffi_sync_lance(const AgentTraceSyncLanceRequest *req, AgentTraceSyncLanceResult **out_result,
                                   char **out_error);
void agent_trace_ffi_free_sync_lance_result(AgentTraceSyncLanceResult *result);

int32_t agent_trace_ffi_dataset_stats(const AgentTraceLanceTargetRequest *req, AgentTraceDatasetStats *out_result,
                                      char **out_error);

int32_t agent_trace_ffi_compact_dataset(const AgentTraceCompactRequest *req, AgentTraceCompactionReport *out_result,
                                        char **out_error);

int32_t agent_trace_ffi_ui_start(const AgentTraceUiStartRequest *req, AgentTraceUiStartResult *out_result,
                                 char **out_error);
void agent_trace_ffi_ui_stop(void *handle);

void agent_trace_ffi_free_string(char *ptr);

#ifdef __cplusplus
} // extern "C"
#endif
