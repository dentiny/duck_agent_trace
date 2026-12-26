#include "harness/codex_harness.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/uuid.hpp"

namespace duckdb {

string CodexHarness::Name() const {
	return "codex";
}

string CodexHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".codex", "sessions");
}

string CodexHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	const string stem = JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
	if (stem.size() >= UUID::STRING_SIZE) {
		const string tail = stem.substr(stem.size() - UUID::STRING_SIZE);
		hugeint_t parsed_uuid;
		if (UUID::FromString(string_t(tail), parsed_uuid, true)) {
			return tail;
		}
	}
	return stem;
}

} // namespace duckdb
