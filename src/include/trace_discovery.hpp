#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_harness.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;

vector<DiscoveredTraceStream> DiscoverTraceStreams(ClientContext &context, const string &root,
                                                   const string &harness_filter);

void RegisterTraceDiscovery(ExtensionLoader &loader);

} // namespace duckdb
