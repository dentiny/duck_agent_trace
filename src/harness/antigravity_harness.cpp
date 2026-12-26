#include "harness/antigravity_harness.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {
namespace {

string ExtractChunkSessionId(FileSystem &fs, const string &canonical_dir) {
	const string normalized = fs.ConvertSeparators(canonical_dir);
	vector<string> parts;
	for (const auto &part : StringUtil::Split(normalized, fs.PathSeparator(normalized))) {
		if (!part.empty()) {
			parts.push_back(part);
		}
	}
	return parts.size() >= 3 ? parts[parts.size() - 3] : "antigravity";
}

} // namespace

string AntigravityHarness::Name() const {
	return "antigravity";
}

string AntigravityHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".gemini", "antigravity");
}

bool AntigravityHarness::TryHandleDirectory(FileSystem &fs, const string &dir, const vector<string> &rel_parts,
                                            vector<DiscoveredTraceStream> &out) const {
	if (rel_parts.size() < 2 || rel_parts.back() != "transcript_full" || rel_parts[rel_parts.size() - 2] != "chunks") {
		return false;
	}

	int64_t total_size = 0;
	int64_t max_mtime_ns = 0;
	bool found_any = false;
	fs.ListFiles(dir, [&](const string &name, bool is_dir) {
		if (is_dir || !StringUtil::EndsWith(name, TRACE_JSONL_SUFFIX)) {
			return;
		}
		if (const auto stats = fs.GetStatsIfExists(fs.JoinPath(dir, name))) {
			found_any = true;
			total_size += stats->file_size;
			max_mtime_ns = MaxValue<int64_t>(max_mtime_ns, GetMetadataMtimeNs(*stats));
		}
	});
	if (!found_any) {
		return true;
	}

	const string canonical_dir = fs.CanonicalizePath(dir);
	DiscoveredTraceStream stream;
	stream.file_key = canonical_dir;
	stream.harness = Name();
	stream.session_id = ExtractChunkSessionId(fs, canonical_dir);
	stream.path = canonical_dir;
	stream.size_bytes = total_size;
	stream.mtime_ns = max_mtime_ns;
	out.push_back(std::move(stream));
	return true;
}

} // namespace duckdb
