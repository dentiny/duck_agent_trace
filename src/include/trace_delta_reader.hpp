#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "trace_harness.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root,
                                const string &harness_filter, bool commit_watermarks);

void RegisterTraceDeltaReader(ExtensionLoader &loader);

} // namespace duckdb
