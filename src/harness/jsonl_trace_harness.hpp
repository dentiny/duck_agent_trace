#pragma once

#include "trace_harness.hpp"

namespace duckdb {

class JsonlTraceHarness : public TraceHarness {
public:
	void Discover(FileSystem &fs, const string &root_dir, bool default_layout,
	              vector<DiscoveredTraceStream> &out) const override;
	void ReadDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
	               TraceDeltaBatch &batch) const override;
	void NormalizeLine(const TraceDeltaLine &delta, NormalizedTraceBatch &out) const override;

protected:
	//! Return true if this directory is handled as a stream itself (skipping recursion into it).
	virtual bool TryHandleDirectory(FileSystem &fs, const string &dir, const vector<string> &rel_parts,
	                                vector<DiscoveredTraceStream> &out) const;
	virtual bool ShouldIncludeFile(const vector<string> &rel_parts, bool default_layout) const;
	virtual string ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const;

private:
	void WalkDir(FileSystem &fs, const string &dir, bool default_layout, vector<string> &rel_parts,
	             vector<DiscoveredTraceStream> &out) const;
};

} // namespace duckdb
