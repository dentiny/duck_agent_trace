#pragma once

#include "trace_harness.hpp"

namespace duckdb {

class AntigravityHarness final : public TraceHarness {
public:
	string Name() const override;
	string DefaultRoot(FileSystem &fs, const string &home_dir) const override;
	void Discover(FileSystem &fs, const string &root_dir, bool default_layout,
	              vector<DiscoveredTraceStream> &out) const override;

private:
	void WalkDir(FileSystem &fs, const string &dir, vector<string> &rel_parts,
	             vector<DiscoveredTraceStream> &out) const;
};

} // namespace duckdb
