#include "trace_utils.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"

#include <algorithm>

namespace duckdb {

bool IsBlankString(const string &input) {
	string trimmed = input;
	StringUtil::Trim(trimmed);
	return trimmed.empty();
}

string StripJsonlSuffix(const string &filename) {
	if (StringUtil::EndsWith(filename, TRACE_JSONL_SUFFIX)) {
		return filename.substr(0, filename.size() - 6);
	}
	return filename;
}

int64_t GetMetadataMtimeNs(const FileMetadata &stats) {
	int64_t mtime_ns = 0;
	if (!Timestamp::TryGetEpochNanoSeconds(stats.last_modification_time, mtime_ns)) {
		return 0;
	}
	return mtime_ns;
}

vector<std::pair<string, bool>> ListSortedDirectoryEntries(FileSystem &fs, const string &dir) {
	vector<std::pair<string, bool>> entries;
	fs.ListFiles(dir, [&](const string &name, bool is_dir) { entries.emplace_back(name, is_dir); });
	std::sort(entries.begin(), entries.end());
	return entries;
}

bool TryBuildSingleFileTraceStream(FileSystem &fs, const string &harness, const string &session_id,
                                   const string &file_path, DiscoveredTraceStream &out) {
	const auto stats = fs.GetStatsIfExists(file_path);
	if (!stats) {
		return false;
	}
	const string canonical_path = fs.CanonicalizePath(file_path);
	out.file_key = canonical_path;
	out.harness = harness;
	out.session_id = session_id;
	out.path = canonical_path;
	out.size_bytes = stats->file_size;
	out.mtime_ns = GetMetadataMtimeNs(*stats);
	return true;
}

} // namespace duckdb
