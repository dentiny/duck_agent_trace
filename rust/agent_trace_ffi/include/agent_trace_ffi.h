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

typedef struct AgentTraceOptI64 {
	bool is_some;
	int64_t value;
} AgentTraceOptI64;

typedef struct AgentTraceOptU64 {
	bool is_some;
	uint64_t value;
} AgentTraceOptU64;

typedef struct AgentTraceOptF64 {
	bool is_some;
	double value;
} AgentTraceOptF64;

typedef struct AgentTraceKV {
	AgentTraceStr key;
	AgentTraceStr value;
} AgentTraceKV;

typedef struct AgentTraceDiscoverRequest {
	AgentTraceStr root_dir;
	AgentTraceStr harness;
	AgentTraceStr home_dir;
} AgentTraceDiscoverRequest;

typedef struct AgentTraceStream {
	AgentTraceStr file_key;
	AgentTraceStr harness;
	AgentTraceStr session_id;
	AgentTraceStr path;
	uint64_t size_bytes;
	int64_t mtime_ns;
} AgentTraceStream;

typedef struct AgentTraceDiscoverResult {
	const AgentTraceStream *items;
	size_t len;
	void *owner;
} AgentTraceDiscoverResult;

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

typedef struct AgentTraceDeltaLine {
	AgentTraceStr file_key;
	AgentTraceStr harness;
	AgentTraceStr session_id;
	uint64_t generation;
	uint64_t line_offset;
	uint64_t line_bytes;
	AgentTraceStr line;
} AgentTraceDeltaLine;

typedef struct AgentTraceReadDeltasRequest {
	AgentTraceStr root_dir;
	AgentTraceStr harness;
	AgentTraceStr home_dir;
	const AgentTraceWatermark *watermarks;
	size_t watermarks_len;
	AgentTraceOptU64 max_bytes_per_stream;
	AgentTraceOptU64 max_total_bytes;
} AgentTraceReadDeltasRequest;

typedef struct AgentTraceReadDeltasResult {
	const AgentTraceDeltaLine *lines;
	size_t lines_len;
	const AgentTraceWatermark *updated_watermarks;
	size_t updated_watermarks_len;
	void *owner;
} AgentTraceReadDeltasResult;

typedef struct AgentTraceNormalizeRequest {
	const AgentTraceDeltaLine *lines;
	size_t lines_len;
} AgentTraceNormalizeRequest;

typedef struct AgentTraceNormalizedStep {
	AgentTraceStr file_key;
	AgentTraceStr harness;
	AgentTraceStr session_id;
	uint64_t generation;
	uint64_t line_offset;
	int64_t step_id;
	AgentTraceStr timestamp;
	AgentTraceStr source;
	AgentTraceStr model_name;
	AgentTraceStr message;
	AgentTraceStr reasoning_content;
	AgentTraceStr tool_calls_json;
	AgentTraceStr observation_json;
	AgentTraceOptI64 input_tokens;
	AgentTraceOptI64 cached_tokens;
	AgentTraceOptI64 output_tokens;
	AgentTraceOptF64 cost_usd;
	AgentTraceStr atif_step_json;
} AgentTraceNormalizedStep;

typedef struct AgentTraceNormalizeResult {
	const AgentTraceNormalizedStep *steps;
	size_t steps_len;
	uint64_t malformed_lines;
	void *owner;
} AgentTraceNormalizeResult;

typedef struct AgentTraceSyncLanceRequest {
	AgentTraceStr root_dir;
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
	AgentTraceOptU64 max_bytes_per_stream;
	AgentTraceOptU64 max_total_bytes;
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

// Returns a NUL-terminated UTF-8 crate version string (free via agent_trace_ffi_free_string).
char *agent_trace_ffi_version(void);

// All typed FFI functions return 0 on success (populating *out_result) or non-zero on error
// (populating *out_error with a NUL-terminated UTF-8 message to be freed via
// agent_trace_ffi_free_string).
int32_t agent_trace_ffi_discover_streams(const AgentTraceDiscoverRequest *req,
                                         AgentTraceDiscoverResult **out_result, char **out_error);
void agent_trace_ffi_free_discover_result(AgentTraceDiscoverResult *result);

int32_t agent_trace_ffi_read_deltas(const AgentTraceReadDeltasRequest *req,
                                    AgentTraceReadDeltasResult **out_result, char **out_error);
void agent_trace_ffi_free_read_deltas_result(AgentTraceReadDeltasResult *result);

int32_t agent_trace_ffi_normalize_deltas(const AgentTraceNormalizeRequest *req,
                                         AgentTraceNormalizeResult **out_result, char **out_error);
void agent_trace_ffi_free_normalize_result(AgentTraceNormalizeResult *result);

int32_t agent_trace_ffi_sync_lance(const AgentTraceSyncLanceRequest *req,
                                   AgentTraceSyncLanceResult **out_result, char **out_error);
void agent_trace_ffi_free_sync_lance_result(AgentTraceSyncLanceResult *result);

int32_t agent_trace_ffi_dataset_stats(const AgentTraceLanceTargetRequest *req,
                                      AgentTraceDatasetStats *out_result, char **out_error);

int32_t agent_trace_ffi_compact_dataset(const AgentTraceCompactRequest *req,
                                        AgentTraceCompactionReport *out_result, char **out_error);

void agent_trace_ffi_free_string(char *ptr);

#ifdef __cplusplus
} // extern "C"
#endif
