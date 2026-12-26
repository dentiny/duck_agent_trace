#include "trace_utils.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"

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
	return Timestamp::TryGetEpochNanoSeconds(stats.last_modification_time, mtime_ns) ? mtime_ns : 0;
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
