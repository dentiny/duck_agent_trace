#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Every JSON FFI function takes a UTF-8 JSON request buffer (req_json, req_len) and returns a
// newly-allocated NUL-terminated UTF-8 JSON response envelope:
//   {"ok": <payload>}   on success
//   {"error": "<msg>"}  on failure
// Callers MUST release every non-NULL return value via agent_trace_ffi_free_string().

char *agent_trace_ffi_version(void);
char *agent_trace_ffi_discover_streams(const char *req_json, size_t req_len);
char *agent_trace_ffi_read_deltas(const char *req_json, size_t req_len);
char *agent_trace_ffi_normalize_deltas(const char *req_json, size_t req_len);

void agent_trace_ffi_free_string(char *ptr);

#ifdef __cplusplus
} // extern "C"
#endif
