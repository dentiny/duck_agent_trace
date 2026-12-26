#include "harness/antigravity_harness.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "trace_utils.hpp"

#include <algorithm>
#include <utility>

namespace duckdb {
namespace {

vector<string> ListChunkFiles(FileSystem &fs, const string &chunk_dir) {
	vector<string> chunk_names;
	fs.ListFiles(chunk_dir, [&](const string &name, bool is_dir) {
		if (!is_dir && StringUtil::EndsWith(name, TRACE_JSONL_SUFFIX)) {
			chunk_names.push_back(name);
		}
	});
	std::sort(chunk_names.begin(), chunk_names.end());
	return chunk_names;
}

bool TryBuildChunkStream(FileSystem &fs, const string &chunk_dir, const vector<string> &rel_parts,
                         DiscoveredTraceStream &out) {
	const auto chunk_names = ListChunkFiles(fs, chunk_dir);
	if (chunk_names.empty()) {
		return false;
	}

	int64_t total_size = 0;
	int64_t max_mtime_ns = 0;
	bool found_any = false;
	for (const auto &chunk_name : chunk_names) {
		const string chunk_path = fs.JoinPath(chunk_dir, chunk_name);
		const auto stats = fs.GetStatsIfExists(chunk_path);
		if (!stats) {
			continue;
		}
		found_any = true;
		total_size += stats->file_size;
		max_mtime_ns = MaxValue<int64_t>(max_mtime_ns, GetMetadataMtimeNs(*stats));
	}
	if (!found_any) {
		return false;
	}

	const string canonical_dir = fs.CanonicalizePath(chunk_dir);
	string session_id = "antigravity";
	if (rel_parts.size() >= 3) {
		session_id = rel_parts[rel_parts.size() - 3];
	} else {
		const string normalized = fs.ConvertSeparators(canonical_dir);
		const auto raw_parts = StringUtil::Split(normalized, fs.PathSeparator(normalized));
		vector<string> parts;
		for (const auto &part : raw_parts) {
			if (!part.empty()) {
				parts.push_back(part);
			}
		}
		if (parts.size() >= 3) {
			session_id = parts[parts.size() - 3];
		}
	}

	out.file_key = canonical_dir;
	out.harness = "antigravity";
	out.session_id = std::move(session_id);
	out.path = canonical_dir;
	out.size_bytes = total_size;
	out.mtime_ns = max_mtime_ns;
	return true;
}

} // namespace

string AntigravityHarness::Name() const {
	return "antigravity";
}

string AntigravityHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".gemini", "antigravity");
}

void AntigravityHarness::Discover(FileSystem &fs, const string &root_dir, bool,
                                  vector<DiscoveredTraceStream> &out) const {
	vector<string> rel_parts;
	WalkDir(fs, root_dir, rel_parts, out);
}

void AntigravityHarness::WalkDir(FileSystem &fs, const string &dir, vector<string> &rel_parts,
                                 vector<DiscoveredTraceStream> &out) const {
	if (rel_parts.size() >= 2 && rel_parts.back() == "transcript_full" && rel_parts[rel_parts.size() - 2] == "chunks") {
		DiscoveredTraceStream chunk_stream;
		if (TryBuildChunkStream(fs, dir, rel_parts, chunk_stream)) {
			out.push_back(std::move(chunk_stream));
		}
		return;
	}

	const auto entries = ListSortedDirectoryEntries(fs, dir);
	for (const auto &entry : entries) {
		const string child_path = fs.JoinPath(dir, entry.first);
		rel_parts.push_back(entry.first);
		if (entry.second) {
			WalkDir(fs, child_path, rel_parts, out);
		} else if (StringUtil::EndsWith(entry.first, TRACE_JSONL_SUFFIX)) {
			DiscoveredTraceStream stream;
			if (TryBuildSingleFileTraceStream(fs, Name(), StripJsonlSuffix(entry.first), child_path, stream)) {
				out.push_back(std::move(stream));
			}
		}
		rel_parts.pop_back();
	}
}

} // namespace duckdb
