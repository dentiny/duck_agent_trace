#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

inline constexpr const char *ATIF_SCHEMA_VERSION = "ATIF-v1.8";

struct AtifToolCall {
	string tool_call_id;
	string function_name;
	string arguments_json;
};

struct AtifObservationResult {
	string source_call_id;
	string content;
};

struct AtifMetrics {
	bool has_input_tokens = false;
	bool has_cached_tokens = false;
	bool has_output_tokens = false;
	bool has_cost_usd = false;
	int64_t input_tokens = 0;
	int64_t cached_tokens = 0;
	int64_t output_tokens = 0;
	double cost_usd = 0.0;

	bool Empty() const {
		return !has_input_tokens && !has_cached_tokens && !has_output_tokens && !has_cost_usd;
	}
};

struct SessionMetadataUpdate {
	string harness;
	string session_id;
	string workspace_uri;
	string git_repo;
	string git_branch;
	string title;
	string parent_session_id;
	string model_provider;
	string model_name;
	string first_event_ts;
	string last_event_ts;

	void MergeFrom(const SessionMetadataUpdate &other) {
		if (harness.empty()) {
			harness = other.harness;
		}
		if (session_id.empty()) {
			session_id = other.session_id;
		}
		if (!other.workspace_uri.empty()) {
			workspace_uri = other.workspace_uri;
		}
		if (!other.git_repo.empty()) {
			git_repo = other.git_repo;
		}
		if (!other.git_branch.empty()) {
			git_branch = other.git_branch;
		}
		if (!other.title.empty()) {
			title = other.title;
		}
		if (!other.parent_session_id.empty()) {
			parent_session_id = other.parent_session_id;
		}
		if (!other.model_provider.empty()) {
			model_provider = other.model_provider;
		}
		if (!other.model_name.empty()) {
			model_name = other.model_name;
		}
		if (!other.first_event_ts.empty() && (first_event_ts.empty() || other.first_event_ts < first_event_ts)) {
			first_event_ts = other.first_event_ts;
		}
		if (!other.last_event_ts.empty() && (last_event_ts.empty() || other.last_event_ts > last_event_ts)) {
			last_event_ts = other.last_event_ts;
		}
	}
};

struct NormalizedTraceStep {
	string file_key;
	string harness;
	string session_id;
	int64_t generation = 1;
	int64_t line_offset = 0;

	string timestamp;
	string source;
	string model_name;
	string message;
	string reasoning_content;
	vector<AtifToolCall> tool_calls;
	vector<AtifObservationResult> observations;
	AtifMetrics metrics;
	string extra_json;
};

struct NormalizedTraceBatch {
	vector<NormalizedTraceStep> steps;
	unordered_map<string, SessionMetadataUpdate> session_metadata;
	idx_t skipped_malformed_lines = 0;

	void RecordSessionMetadata(const SessionMetadataUpdate &update) {
		const string key = update.harness + ":" + update.session_id;
		auto &entry = session_metadata[key];
		entry.MergeFrom(update);
	}
};

} // namespace duckdb
