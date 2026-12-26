#include "harness/jsonl_trace_harness.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

void JsonlTraceHarness::Discover(FileSystem &fs, const string &root_dir, bool default_layout,
                                 vector<DiscoveredTraceStream> &out) const {
	vector<string> rel_parts;
	WalkDir(fs, root_dir, default_layout, rel_parts, out);
}

bool JsonlTraceHarness::ShouldIncludeFile(const vector<string> &, bool) const {
	return true;
}

string JsonlTraceHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	const string filename = rel_parts.empty() ? file_path : rel_parts.back();
	return StripJsonlSuffix(filename);
}

void JsonlTraceHarness::WalkDir(FileSystem &fs, const string &dir, bool default_layout, vector<string> &rel_parts,
                                vector<DiscoveredTraceStream> &out) const {
	const auto entries = ListSortedDirectoryEntries(fs, dir);
	for (const auto &entry : entries) {
		const string child_path = fs.JoinPath(dir, entry.first);
		rel_parts.push_back(entry.first);
		if (entry.second) {
			WalkDir(fs, child_path, default_layout, rel_parts, out);
		} else if (StringUtil::EndsWith(entry.first, TRACE_JSONL_SUFFIX) &&
		           ShouldIncludeFile(rel_parts, default_layout)) {
			const string session_id = ExtractSessionId(child_path, rel_parts);
			DiscoveredTraceStream stream;
			if (TryBuildSingleFileTraceStream(fs, Name(), session_id, child_path, stream)) {
				out.push_back(std::move(stream));
			}
		}
		rel_parts.pop_back();
	}
}

} // namespace duckdb
