#pragma once

#include "harness/jsonl_trace_harness.hpp"

namespace duckdb {

class AntigravityHarness final : public JsonlTraceHarness {
public:
	string Name() const override;
	string DefaultRoot(FileSystem &fs, const string &home_dir) const override;
	void ReadDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
	               TraceDeltaBatch &batch) const override;
	void NormalizeLine(const TraceDeltaLine &delta, NormalizedTraceBatch &out) const override;

protected:
	bool TryHandleDirectory(FileSystem &fs, const string &dir, const vector<string> &rel_parts,
	                        vector<DiscoveredTraceStream> &out) const override;
};

} // namespace duckdb
