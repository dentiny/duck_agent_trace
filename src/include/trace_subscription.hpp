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

// Persisted configuration and compaction counters for one named trace sync subscription.
// Note: storage credentials are never stored here; they are resolved from DuckDB's SecretManager at sync time.
struct TraceSubscriptionConfig {
	string name;
	string root_dir;
	string harness;
	string lance_uri;
	string quack_uri;
	string user_id;
	string owner_email;
	string host_id;
	string cluster;
	int64_t poll_interval_ms = 300000;
	int32_t max_steps_per_segment = 100;
	std::optional<int64_t> max_bytes_per_segment;
	bool opt_in_training = false;
	std::optional<int32_t> compact_every_flushes;
	std::optional<int32_t> compact_min_fragments;
	std::optional<int64_t> compact_interval_sec;
	std::optional<int32_t> compact_target_rows_per_fragment;
	int32_t flushes_since_compact = 0;
	Value last_compact_at = Value(LogicalType::TIMESTAMP_TZ);
	bool enabled = true;
};

// Loads persisted subscriptions from `<state_catalog>.agent_trace_state.subscriptions`.
// When `name_filter` is non-empty, returns only the matching subscription (or empty if not found).
vector<TraceSubscriptionConfig> LoadSubscriptions(ClientContext &context, const Identifier &state_catalog,
                                                  const string &name_filter = "");

// Registers `agent_trace_subscribe`, `agent_trace_unsubscribe`, and `agent_trace_subscriptions`.
void RegisterTraceSubscriptions(ExtensionLoader &loader);

} // namespace duckdb
