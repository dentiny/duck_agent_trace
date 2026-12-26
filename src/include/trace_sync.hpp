#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/string.hpp"
#include "trace_subscription.hpp"

#include <cstdint>
#include <optional>

namespace duckdb {

class ClientContext;
class ExtensionLoader;

// Result summary for one incremental subscription sync into Lance.
struct TraceSyncOutcome {
	string subscription;
	string lance_uri;
	uint64_t lines_read = 0;
	uint64_t steps_normalized = 0;
	uint64_t malformed_lines = 0;
	uint64_t segments_written = 0;
	std::optional<uint64_t> lance_version;
	bool compacted = false;
};

// Executes one incremental tail -> normalize -> segment -> Lance append (+ optional auto-compact)
// cycle for `sub` and atomically commits updated file watermarks and session cursors.
TraceSyncOutcome SyncSubscriptionOnce(ClientContext &context, const Identifier &state_catalog,
                                      const TraceSubscriptionConfig &sub,
                                      std::optional<uint64_t> max_bytes_per_stream = std::nullopt,
                                      std::optional<uint64_t> max_total_bytes = std::nullopt);

// Registers `agent_trace_sync_once`, `agent_trace_dataset_stats`, and `agent_trace_compact`.
void RegisterTraceSync(ExtensionLoader &loader);

} // namespace duckdb
