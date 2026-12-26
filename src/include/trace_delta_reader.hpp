#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_harness.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

//! Discover trace streams and read newly appended complete JSONL lines relative to watermarks stored in
//! `<state_catalog>.agent_trace_state.file_watermarks`.
//! - `state_catalog`: DuckDB catalog containing the migrated `sync_state` schema (defaults to the active catalog).
//! - `root_dir` / `harness_filter`: forwarded to `DiscoverTraceStreams`.
//! - `commit_watermarks`: when true, atomically upserts `batch.updated_watermarks` into `file_watermarks`
//!   (requires autocommit mode so the internal write connection cannot deadlock with an outer transaction).
TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root_dir,
                                const string &harness_filter, bool commit_watermarks);

//! Atomically upsert `watermarks` into `<state_catalog>.agent_trace_state.file_watermarks`.
void CommitFileWatermarks(ClientContext &context, const Identifier &state_catalog,
                          const vector<FileWatermarkState> &watermarks);

void RegisterTraceDeltaReader(ExtensionLoader &loader);

} // namespace duckdb
