#pragma once

namespace duckdb {

class ExtensionLoader;

// Registers the `discover_agent_trace_files(...)` table function backed by Rust `agent-trace-tail`.
void RegisterTraceDiscovery(ExtensionLoader &loader);

} // namespace duckdb
