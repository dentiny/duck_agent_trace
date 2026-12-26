#include "trace_harness.hpp"

#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "mbedtls_wrapper.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace duckdb {
namespace {

constexpr const char *JSONL_SUFFIX = ".jsonl";

bool IsHexDigit(char c) {
	return std::isxdigit(static_cast<unsigned char>(c)) != 0;
}

bool IsUuid(const string &str) {
	if (str.size() != 36) {
		return false;
	}
	for (size_t i = 0; i < str.size(); i++) {
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (str[i] != '-') {
				return false;
			}
		} else if (!IsHexDigit(str[i])) {
			return false;
		}
	}
	return true;
}

vector<string> SplitPathComponents(const string &path) {
	vector<string> parts;
	size_t start = 0;
	while (start < path.size()) {
		while (start < path.size() && (path[start] == '/' || path[start] == '\\')) {
			start++;
		}
		if (start >= path.size()) {
			break;
		}
		size_t end = start;
		while (end < path.size() && path[end] != '/' && path[end] != '\\') {
			end++;
		}
		parts.push_back(path.substr(start, end - start));
		start = end;
	}
	return parts;
}

string StripJsonlSuffix(const string &filename) {
	if (StringUtil::EndsWith(filename, JSONL_SUFFIX)) {
		return filename.substr(0, filename.size() - 6);
	}
	return filename;
}

int64_t GetMtimeNs(FileSystem &fs, FileHandle &handle) {
	int64_t mtime_ns = 0;
	const auto mtime = fs.GetLastModifiedTime(handle);
	if (!Timestamp::TryGetEpochNanoSeconds(mtime, mtime_ns)) {
		return 0;
	}
	return mtime_ns;
}

DiscoveredTraceStream BuildSingleFileStream(FileSystem &fs, const string &harness, const string &session_id,
                                            const string &file_path) {
	auto handle = fs.OpenFile(file_path, FileOpenFlags::FILE_FLAGS_READ);
	DiscoveredTraceStream stream;
	stream.file_key = fs.CanonicalizePath(file_path);
	stream.harness = harness;
	stream.session_id = session_id;
	stream.path = stream.file_key;
	stream.size_bytes = fs.GetFileSize(*handle);
	stream.mtime_ns = GetMtimeNs(fs, *handle);
	const string prefix = ReadFilePrefix(fs, *handle, TRACE_PREFIX_HASH_BYTES);
	stream.prefix_4k_sha256 =
	    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix.data()), static_cast<idx_t>(prefix.size()));
	return stream;
}

vector<std::pair<string, bool>> ListSortedEntries(FileSystem &fs, const string &dir) {
	vector<std::pair<string, bool>> entries;
	fs.ListFiles(dir, [&](const string &name, bool is_dir) { entries.emplace_back(name, is_dir); });
	std::sort(entries.begin(), entries.end());
	return entries;
}

class JsonlTraceHarness : public TraceHarness {
public:
	void Discover(FileSystem &fs, const string &root_dir, bool default_layout,
	              vector<DiscoveredTraceStream> &out) const override {
		vector<string> rel_parts;
		WalkDir(fs, root_dir, default_layout, rel_parts, out);
	}

protected:
	virtual bool ShouldIncludeFile(const vector<string> &rel_parts, bool default_layout) const {
		return true;
	}

	virtual string ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
		const string filename = rel_parts.empty() ? file_path : rel_parts.back();
		return StripJsonlSuffix(filename);
	}

private:
	void WalkDir(FileSystem &fs, const string &dir, bool default_layout, vector<string> &rel_parts,
	             vector<DiscoveredTraceStream> &out) const {
		const auto entries = ListSortedEntries(fs, dir);
		for (const auto &entry : entries) {
			const string child_path = fs.JoinPath(dir, entry.first);
			rel_parts.push_back(entry.first);
			if (entry.second) {
				WalkDir(fs, child_path, default_layout, rel_parts, out);
			} else if (StringUtil::EndsWith(entry.first, JSONL_SUFFIX) &&
			           ShouldIncludeFile(rel_parts, default_layout)) {
				const string session_id = ExtractSessionId(child_path, rel_parts);
				out.push_back(BuildSingleFileStream(fs, Name(), session_id, child_path));
			}
			rel_parts.pop_back();
		}
	}
};

class CodexHarness final : public JsonlTraceHarness {
public:
	string Name() const override {
		return "codex";
	}

	string DefaultRoot(FileSystem &fs, const string &home_dir) const override {
		return fs.JoinPath(home_dir, ".codex", "sessions");
	}

protected:
	string ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const override {
		const string stem = JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
		if (stem.size() >= 36) {
			const string tail = stem.substr(stem.size() - 36);
			if (IsUuid(tail)) {
				return tail;
			}
		}
		return stem;
	}
};

class ClaudeCodeHarness final : public JsonlTraceHarness {
public:
	string Name() const override {
		return "claude-code";
	}

	string DefaultRoot(FileSystem &fs, const string &home_dir) const override {
		return fs.JoinPath(home_dir, ".claude", "projects");
	}

protected:
	string ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const override {
		if (rel_parts.size() >= 3 && rel_parts[rel_parts.size() - 2] == "subagents") {
			return rel_parts[rel_parts.size() - 3];
		}
		return JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
	}
};

class CursorHarness final : public JsonlTraceHarness {
public:
	string Name() const override {
		return "cursor";
	}

	string DefaultRoot(FileSystem &fs, const string &home_dir) const override {
		return fs.JoinPath(home_dir, ".cursor", "projects");
	}

protected:
	bool ShouldIncludeFile(const vector<string> &rel_parts, bool default_layout) const override {
		if (!default_layout) {
			return true;
		}
		return std::find(rel_parts.begin(), rel_parts.end(), "agent-transcripts") != rel_parts.end();
	}

	string ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const override {
		for (size_t i = 0; i + 1 < rel_parts.size(); i++) {
			if (rel_parts[i] == "agent-transcripts") {
				return StripJsonlSuffix(rel_parts[i + 1]);
			}
		}
		return JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
	}
};

class AntigravityHarness final : public TraceHarness {
public:
	string Name() const override {
		return "antigravity";
	}

	string DefaultRoot(FileSystem &fs, const string &home_dir) const override {
		return fs.JoinPath(home_dir, ".gemini", "antigravity");
	}

	void Discover(FileSystem &fs, const string &root_dir, bool, vector<DiscoveredTraceStream> &out) const override {
		vector<string> rel_parts;
		WalkDir(fs, root_dir, rel_parts, out);
	}

private:
	static vector<string> ListChunkFiles(FileSystem &fs, const string &chunk_dir) {
		vector<string> chunk_names;
		fs.ListFiles(chunk_dir, [&](const string &name, bool is_dir) {
			if (!is_dir && StringUtil::EndsWith(name, JSONL_SUFFIX)) {
				chunk_names.push_back(name);
			}
		});
		std::sort(chunk_names.begin(), chunk_names.end());
		return chunk_names;
	}

	static bool TryBuildChunkStream(FileSystem &fs, const string &chunk_dir, const vector<string> &rel_parts,
	                                DiscoveredTraceStream &out) {
		const auto chunk_names = ListChunkFiles(fs, chunk_dir);
		if (chunk_names.empty()) {
			return false;
		}

		int64_t total_size = 0;
		int64_t max_mtime_ns = 0;
		string first_prefix_hash;
		for (size_t i = 0; i < chunk_names.size(); i++) {
			const string chunk_path = fs.JoinPath(chunk_dir, chunk_names[i]);
			auto handle = fs.OpenFile(chunk_path, FileOpenFlags::FILE_FLAGS_READ);
			total_size += fs.GetFileSize(*handle);
			max_mtime_ns = MaxValue<int64_t>(max_mtime_ns, GetMtimeNs(fs, *handle));
			if (i == 0) {
				const string prefix = ReadFilePrefix(fs, *handle, TRACE_PREFIX_HASH_BYTES);
				first_prefix_hash = ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix.data()),
				                                     static_cast<idx_t>(prefix.size()));
			}
		}

		string session_id = "antigravity";
		if (rel_parts.size() >= 3) {
			session_id = rel_parts[rel_parts.size() - 3];
		} else {
			const auto full_parts = SplitPathComponents(fs.CanonicalizePath(chunk_dir));
			if (full_parts.size() >= 3) {
				session_id = full_parts[full_parts.size() - 3];
			}
		}

		out.file_key = fs.CanonicalizePath(chunk_dir);
		out.harness = "antigravity";
		out.session_id = std::move(session_id);
		out.path = out.file_key;
		out.size_bytes = total_size;
		out.mtime_ns = max_mtime_ns;
		out.prefix_4k_sha256 = std::move(first_prefix_hash);
		return true;
	}

	void WalkDir(FileSystem &fs, const string &dir, vector<string> &rel_parts,
	             vector<DiscoveredTraceStream> &out) const {
		if (rel_parts.size() >= 2 && rel_parts.back() == "transcript_full" &&
		    rel_parts[rel_parts.size() - 2] == "chunks") {
			DiscoveredTraceStream chunk_stream;
			if (TryBuildChunkStream(fs, dir, rel_parts, chunk_stream)) {
				out.push_back(std::move(chunk_stream));
			}
			return;
		}

		const auto entries = ListSortedEntries(fs, dir);
		for (const auto &entry : entries) {
			const string child_path = fs.JoinPath(dir, entry.first);
			rel_parts.push_back(entry.first);
			if (entry.second) {
				WalkDir(fs, child_path, rel_parts, out);
			} else if (StringUtil::EndsWith(entry.first, JSONL_SUFFIX)) {
				out.push_back(BuildSingleFileStream(fs, Name(), StripJsonlSuffix(entry.first), child_path));
			}
			rel_parts.pop_back();
		}
	}
};

class GenericJsonlHarness final : public JsonlTraceHarness {
public:
	explicit GenericJsonlHarness(string name_p) : name(std::move(name_p)) {
	}

	string Name() const override {
		return name;
	}

private:
	string name;
};

vector<unique_ptr<TraceHarness>> BuildBuiltinTraceHarnesses() {
	vector<unique_ptr<TraceHarness>> harnesses;
	harnesses.push_back(make_uniq<CodexHarness>());
	harnesses.push_back(make_uniq<ClaudeCodeHarness>());
	harnesses.push_back(make_uniq<AntigravityHarness>());
	harnesses.push_back(make_uniq<CursorHarness>());
	return harnesses;
}

} // namespace

string ComputeSha256Hex(const_data_ptr_t data, idx_t len) {
	duckdb_mbedtls::MbedTlsWrapper::SHA256State state;
	if (len > 0) {
		state.AddBytes(data, len);
	}
	string hex(duckdb_mbedtls::MbedTlsWrapper::SHA256_HASH_LENGTH_TEXT, '\0');
	state.FinishHex(hex.data());
	return hex;
}

string ReadFilePrefix(FileSystem &fs, FileHandle &handle, idx_t max_bytes) {
	const int64_t file_size = fs.GetFileSize(handle);
	if (file_size <= 0 || max_bytes == 0) {
		return "";
	}
	const idx_t to_read = MinValue<idx_t>(static_cast<idx_t>(file_size), max_bytes);
	string buffer(to_read, '\0');
	handle.Seek(0);
	idx_t total_read = 0;
	while (total_read < to_read) {
		const int64_t bytes = fs.Read(handle, buffer.data() + total_read, static_cast<int64_t>(to_read - total_read));
		if (bytes <= 0) {
			break;
		}
		total_read += static_cast<idx_t>(bytes);
	}
	buffer.resize(total_read);
	return buffer;
}

const vector<unique_ptr<TraceHarness>> &GetBuiltinTraceHarnesses() {
	static const auto harnesses = BuildBuiltinTraceHarnesses();
	return harnesses;
}

const TraceHarness *FindBuiltinTraceHarness(const string &name) {
	for (const auto &harness : GetBuiltinTraceHarnesses()) {
		if (harness->Name() == name) {
			return harness.get();
		}
	}
	return nullptr;
}

unique_ptr<TraceHarness> MakeGenericTraceHarness(string name) {
	return make_uniq<GenericJsonlHarness>(std::move(name));
}

} // namespace duckdb
