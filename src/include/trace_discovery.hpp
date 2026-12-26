#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_harness.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

//! Discover agent trace streams on disk.
//! - `root_dir`: optional directory path to scan. When `harness_filter` is empty, treated as a home-style root
//!   containing built-in harness subdirectories (defaults to the user's home directory when empty). When
//!   `harness_filter` is non-empty, scanned directly as that harness's trace directory (defaults to the built-in
//!   harness's `DefaultRoot` when empty; required for custom harnesses).
//! - `harness_filter`: optional harness name to restrict discovery to a single harness (e.g. `"codex"`,
//!   `"claude-code"`, `"antigravity"`, `"cursor"`, or a custom name such as `"grok-bot"`). When empty, scans all
//!   built-in harnesses.
vector<DiscoveredTraceStream> DiscoverTraceStreams(ClientContext &context, const string &root_dir,
                                                   const string &harness_filter);

void RegisterTraceDiscovery(ExtensionLoader &loader);

} // namespace duckdb
