#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

struct FileWatermarkState {
	string file_key;
	string harness;
	string session_id;
	int64_t generation = 1;
	int64_t acked_offset = 0;
	string last_chunk_name;
	string carry_over_buf;
	string prefix_4k_sha256;
	int64_t last_mtime_ns = 0;
	int64_t last_size = 0;
};

struct TraceDeltaLine {
	string file_key;
	string harness;
	string session_id;
	int64_t generation = 1;
	string chunk_name;
	int64_t line_offset = 0;
	int64_t line_bytes = 0;
	string line;
};

struct TraceDeltaBatch {
	vector<TraceDeltaLine> lines;
	vector<FileWatermarkState> updated_watermarks;
};

TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root,
                                const string &harness_filter, bool commit_watermarks);

void RegisterTraceDeltaReader(ExtensionLoader &loader);

} // namespace duckdb
