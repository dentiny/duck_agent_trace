#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

struct DiscoveredTraceStream {
	string file_key;
	string harness;
	string session_id;
	string path;
	int64_t size_bytes = 0;
	int64_t mtime_ns = 0;
};

struct FileWatermarkState {
	string file_key;
	string harness;
	string session_id;
	int64_t generation = 1;
	int64_t acked_offset = 0;
	string cursor_token;
	string prefix_4k_sha256;
	int64_t last_mtime_ns = 0;
	int64_t last_size = 0;
};

struct TraceDeltaLine {
	string file_key;
	string harness;
	string session_id;
	int64_t generation = 1;
	int64_t line_offset = 0;
	int64_t line_bytes = 0;
	string line;
};

struct TraceDeltaBatch {
	vector<TraceDeltaLine> lines;
	vector<FileWatermarkState> updated_watermarks;
};

struct NormalizedTraceStep {
	string file_key;
	string harness;
	string session_id;
	int64_t generation = 1;
	int64_t line_offset = 0;
	int64_t step_id = 0;
	string timestamp;
	string source;
	string model_name;
	string message;
	string reasoning_content;
	string tool_calls_json;
	string observation_json;
	bool has_input_tokens = false;
	int64_t input_tokens = 0;
	bool has_cached_tokens = false;
	int64_t cached_tokens = 0;
	bool has_output_tokens = false;
	int64_t output_tokens = 0;
	bool has_cost_usd = false;
	double cost_usd = 0.0;
	string atif_step_json;
};

} // namespace duckdb
