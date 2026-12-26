#pragma once

#include "duckdb/common/vector.hpp"
#include "trace_types.hpp"

namespace duckdb {

class ExtensionLoader;

vector<NormalizedTraceStep> NormalizeTraceDeltas(const vector<TraceDeltaLine> &deltas);

void RegisterTraceNormalizer(ExtensionLoader &loader);

} // namespace duckdb
