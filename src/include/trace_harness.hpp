#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class FileSystem;
struct NormalizedTraceBatch;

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

class TraceHarness {
public:
	virtual ~TraceHarness() = default;

	//! Stable harness identifier (e.g. "codex", "claude-code", "antigravity", "cursor").
	virtual string Name() const = 0;

	//! Default trace root under a user home directory, or empty if no built-in default path exists.
	virtual string DefaultRoot(FileSystem &fs, const string &home_dir) const {
		return "";
	}

	//! Discover trace streams under an existing root directory.
	//! `default_layout` is true when scanning the harness's built-in home subdirectory.
	virtual void Discover(FileSystem &fs, const string &root_dir, bool default_layout,
	                      vector<DiscoveredTraceStream> &out) const = 0;

	//! Read newly appended complete records from `stream`, resuming from `existing` watermark if present.
	//! Harness-private state is serialized into `FileWatermarkState::cursor_token` and parsed only by this harness.
	virtual void ReadDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
	                       TraceDeltaBatch &batch) const = 0;

	//! Normalize a single raw JSONL line into ATIF-v1.8 steps and/or session metadata updates.
	virtual void NormalizeLine(const TraceDeltaLine &delta, NormalizedTraceBatch &out) const = 0;
};

} // namespace duckdb
