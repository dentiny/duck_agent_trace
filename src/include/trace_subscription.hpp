#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector.hpp"

#include <cstdint>
#include <optional>

namespace duckdb {

class ClientContext;
class ExtensionLoader;

// Input trace discovery source configuration for one subscription.
struct TraceSourceConfig {
	string root_dir;
	string harness;
};

// Lance destination, segmentation, and auto-compaction configuration for one subscription.
// Note: storage credentials are never stored here; they are resolved from DuckDB's SecretManager at sync time.
struct LanceSinkConfig {
	string uri;
	int32_t max_steps_per_segment = 100;
	std::optional<int32_t> compact_min_fragments;
};

// Persisted configuration for one named trace sync subscription.
struct TraceSubscriptionConfig {
	string name;
	TraceSourceConfig source;
	LanceSinkConfig lance;
	string user_id;
	int64_t poll_interval_ms = 300000;
	Value created_at = Value(LogicalType::TIMESTAMP_TZ);
	Value updated_at = Value(LogicalType::TIMESTAMP_TZ);
};

// Loads persisted subscriptions from `<state_catalog>.agent_trace_state.subscriptions`.
// When `name_filter` is non-empty, returns only the matching subscription (or empty if not found).
vector<TraceSubscriptionConfig> LoadSubscriptions(ClientContext &context, const Identifier &state_catalog,
                                                  const string &name_filter = "");

// Registers `agent_trace_subscribe`, `agent_trace_update_subscription`,
// `agent_trace_unsubscribe`, and `agent_trace_subscriptions`.
void RegisterTraceSubscriptions(ExtensionLoader &loader);

} // namespace duckdb
