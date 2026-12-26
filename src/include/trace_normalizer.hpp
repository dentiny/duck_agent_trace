#pragma once

namespace duckdb {

class ExtensionLoader;

// Registers the `normalize_agent_trace_deltas(...)` table function backed by Rust `agent-trace-core`.
void RegisterTraceNormalizer(ExtensionLoader &loader);

} // namespace duckdb
