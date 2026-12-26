#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "rust_ffi.hpp"
#include "trace_utils.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

// Reads newly-appended JSONL delta lines relative to file watermarks stored in `state_catalog`
// (scoped to `subscription_name`) via the Rust `agent-trace-tail` FFI. When `commit_watermarks`
// is true, atomically upserts updated watermarks in `state_catalog` (requires autocommit mode).
ReadDeltasResultPtr ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root_dir,
                                    const string &harness_filter, bool commit_watermarks,
                                    const string &subscription_name = DEFAULT_SUBSCRIPTION_NAME);

// Registers the `read_agent_trace_deltas(...)` table function with DuckDB.
void RegisterTraceDeltaReader(ExtensionLoader &loader);

} // namespace duckdb
