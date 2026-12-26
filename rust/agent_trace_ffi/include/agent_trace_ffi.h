#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Every FFI function accepts a UTF-8 JSON request payload (`req_json`, `req_len`) and returns a
// heap-allocated NUL-terminated UTF-8 JSON envelope:
//   {"ok": <result>}   on success
//   {"error": "<msg>"} on failure
//
// Callers MUST free every non-NULL returned pointer using `agent_trace_ffi_free_string`.
char *agent_trace_ffi_discover_streams(const char *req_json, size_t req_len);
char *agent_trace_ffi_read_deltas(const char *req_json, size_t req_len);
char *agent_trace_ffi_normalize_deltas(const char *req_json, size_t req_len);
char *agent_trace_ffi_sync_lance(const char *req_json, size_t req_len);
char *agent_trace_ffi_dataset_stats(const char *req_json, size_t req_len);
char *agent_trace_ffi_compact_dataset(const char *req_json, size_t req_len);

void agent_trace_ffi_free_string(char *ptr);

#ifdef __cplusplus
}
#endif
