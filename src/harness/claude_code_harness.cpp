#include "harness/claude_code_harness.hpp"

#include "duckdb/common/file_system.hpp"

namespace duckdb {

string ClaudeCodeHarness::Name() const {
	return "claude-code";
}

string ClaudeCodeHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".claude", "projects");
}

string ClaudeCodeHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	if (rel_parts.size() >= 3 && rel_parts[rel_parts.size() - 2] == "subagents") {
		return rel_parts[rel_parts.size() - 3];
	}
	return JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
}

} // namespace duckdb
