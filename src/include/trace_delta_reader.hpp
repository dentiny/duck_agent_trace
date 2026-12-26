#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_types.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

// Reads newly-appended JSONL delta lines relative to file watermarks stored in `state_catalog`
// via the Rust `agent-trace-tail` FFI. When `commit_watermarks` is true, persists updated
// watermarks atomically (requires autocommit mode).
TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root_dir,
                                const string &harness_filter, bool commit_watermarks);

// Atomically upserts `watermarks` into `<state_catalog>.agent_trace_state.file_watermarks` inside
// a single internal DuckDB transaction (requires autocommit mode).
void CommitFileWatermarks(ClientContext &context, const Identifier &state_catalog,
                          const vector<FileWatermarkState> &watermarks);

// Registers the `read_agent_trace_deltas(...)` table function with DuckDB.
void RegisterTraceDeltaReader(ExtensionLoader &loader);

} // namespace duckdb
