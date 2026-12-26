#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_types.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

// Discovers local coding-agent trace streams via the Rust `agent-trace-tail` FFI.
// An empty `root_dir` scans built-in harness defaults under the user's home directory;
// an empty `harness_filter` includes all built-in harnesses.
vector<DiscoveredTraceStream> DiscoverTraceStreams(ClientContext &context, const string &root_dir,
                                                   const string &harness_filter);

// Registers the `discover_agent_trace_files(...)` table function with DuckDB.
void RegisterTraceDiscovery(ExtensionLoader &loader);

} // namespace duckdb
