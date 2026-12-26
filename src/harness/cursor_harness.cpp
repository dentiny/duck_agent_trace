#include "harness/cursor_harness.hpp"

#include "duckdb/common/file_system.hpp"
#include "trace_utils.hpp"

#include <algorithm>

namespace duckdb {

string CursorHarness::Name() const {
	return "cursor";
}

string CursorHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".cursor", "projects");
}

bool CursorHarness::ShouldIncludeFile(const vector<string> &rel_parts, bool default_layout) const {
	if (!default_layout) {
		return true;
	}
	return std::find(rel_parts.begin(), rel_parts.end(), "agent-transcripts") != rel_parts.end();
}

string CursorHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	for (size_t i = 0; i + 1 < rel_parts.size(); i++) {
		if (rel_parts[i] == "agent-transcripts") {
			return StripJsonlSuffix(rel_parts[i + 1]);
		}
	}
	return JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
}

} // namespace duckdb
