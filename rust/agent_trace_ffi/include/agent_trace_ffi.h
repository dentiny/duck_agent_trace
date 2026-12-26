#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Returns a NUL-terminated UTF-8 crate version string (e.g. "0.1.0").
// Caller must release the returned pointer with agent_trace_ffi_free_string().
char *agent_trace_ffi_version(void);

// Frees a NUL-terminated string allocated by any agent_trace_ffi_* entry point.
// Passing NULL is a no-op.
void agent_trace_ffi_free_string(char *ptr);

#ifdef __cplusplus
} // extern "C"
#endif
