#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_types.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root_dir,
                                const string &harness_filter, bool commit_watermarks);

void CommitFileWatermarks(ClientContext &context, const Identifier &state_catalog,
                          const vector<FileWatermarkState> &watermarks);

void RegisterTraceDeltaReader(ExtensionLoader &loader);

} // namespace duckdb
