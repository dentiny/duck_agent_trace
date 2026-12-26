#pragma once

namespace duckdb {

class ExtensionLoader;

// Registers `agent_trace_ui_start`, `agent_trace_ui_stop`, and `agent_trace_ui_status`.
void RegisterTraceUi(ExtensionLoader &loader);

} // namespace duckdb
