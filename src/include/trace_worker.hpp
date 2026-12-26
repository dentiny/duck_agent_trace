#pragma once

namespace duckdb {

class ExtensionLoader;

// Registers background polling worker table functions:
// `agent_trace_start`, `agent_trace_stop`, and `agent_trace_status`.
void RegisterTraceWorker(ExtensionLoader &loader);

} // namespace duckdb
