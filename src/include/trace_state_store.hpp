#pragma once

#include "agent_trace_ffi.h"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include <cstddef>
#include <cstdint>

namespace duckdb {

class Connection;

// Persisted row from `<state_catalog>.agent_trace_state.file_watermarks`.
struct StoredWatermark {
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

// Persisted row from `<state_catalog>.agent_trace_state.session_cursors`.
struct StoredCursor {
	string harness;
	string session_id;
	int64_t flushed_step_idx = -1;
	uint32_t next_segment_idx = 0;
};

vector<StoredWatermark> LoadFileWatermarks(Connection &conn, const Identifier &state_catalog,
                                           const string &subscription);
void UpsertFileWatermarks(Connection &conn, const Identifier &state_catalog, const string &subscription,
                          const AgentTraceWatermark *watermarks, size_t len);
vector<AgentTraceWatermark> ToFfiWatermarks(const vector<StoredWatermark> &watermarks);

vector<StoredCursor> LoadSessionCursors(Connection &conn, const Identifier &state_catalog, const string &subscription);
void UpsertSessionCursors(Connection &conn, const Identifier &state_catalog, const string &subscription,
                          const AgentTraceSessionCursor *cursors, size_t len);
vector<AgentTraceSessionCursor> ToFfiCursors(const vector<StoredCursor> &cursors);

} // namespace duckdb
