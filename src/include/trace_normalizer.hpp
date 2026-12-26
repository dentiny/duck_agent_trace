#pragma once

#include "duckdb/common/vector.hpp"
#include "trace_types.hpp"

namespace duckdb {

class ExtensionLoader;

// Normalizes raw JSONL trace delta lines into ATIF-v1.8 steps via the Rust `agent-trace-core` FFI.
// Assigns sequential 1-based `step_id` values per (harness, session_id) within `deltas` and skips
// blank or malformed lines without failing the batch.
vector<NormalizedTraceStep> NormalizeTraceDeltas(const vector<TraceDeltaLine> &deltas);

// Registers the `normalize_agent_trace_deltas(...)` table function with DuckDB.
void RegisterTraceNormalizer(ExtensionLoader &loader);

} // namespace duckdb
