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

bool JsonlTraceHarness::TryHandleDirectory(FileSystem &, const string &, const vector<string> &,
                                           vector<DiscoveredTraceStream> &) const {
	return false;
}

bool JsonlTraceHarness::ShouldIncludeFile(const vector<string> &, bool) const {
	return true;
}

string JsonlTraceHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	return StripJsonlSuffix(rel_parts.empty() ? file_path : rel_parts.back());
}

void JsonlTraceHarness::WalkDir(FileSystem &fs, const string &dir, bool default_layout, vector<string> &rel_parts,
                                vector<DiscoveredTraceStream> &out) const {
	if (TryHandleDirectory(fs, dir, rel_parts, out)) {
		return;
	}
	fs.ListFiles(dir, [&](const string &name, bool is_dir) {
		const string child_path = fs.JoinPath(dir, name);
		rel_parts.push_back(name);
		if (is_dir) {
			WalkDir(fs, child_path, default_layout, rel_parts, out);
		} else if (StringUtil::EndsWith(name, TRACE_JSONL_SUFFIX) && ShouldIncludeFile(rel_parts, default_layout)) {
			DiscoveredTraceStream stream;
			if (TryBuildSingleFileTraceStream(fs, Name(), ExtractSessionId(child_path, rel_parts), child_path,
			                                  stream)) {
				out.push_back(std::move(stream));
			}
		}
		rel_parts.pop_back();
	});
}

} // namespace duckdb
