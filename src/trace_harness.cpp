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
constexpr const char *ANTIGRAVITY_TOKEN_PREFIX = "v1:";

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

string ReadFileRange(FileSystem &fs, FileHandle &handle, int64_t start_offset, int64_t end_offset) {
	if (end_offset <= start_offset) {
		return "";
	}
	const idx_t to_read = static_cast<idx_t>(end_offset - start_offset);
	string buffer(to_read, '\0');
	handle.Seek(static_cast<idx_t>(start_offset));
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

void ReadSingleFileJsonlDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
                              TraceDeltaBatch &batch) {
	auto handle = fs.OpenFile(stream.path, FileOpenFlags::FILE_FLAGS_READ);
	const int64_t file_size = fs.GetFileSize(*handle);
	const int64_t mtime_ns = GetMtimeNs(fs, *handle);

	if (existing && file_size == existing->last_size && mtime_ns == existing->last_mtime_ns &&
	    existing->acked_offset == file_size) {
		return;
	}

	const string prefix_buf = ReadFilePrefix(fs, *handle, TRACE_PREFIX_HASH_BYTES);
	const string current_prefix_hash =
	    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix_buf.data()), static_cast<idx_t>(prefix_buf.size()));

	int64_t generation = 1;
	int64_t start_offset = 0;
	if (existing) {
		bool rewritten = (file_size < existing->acked_offset) || (file_size < existing->last_size);
		if (!rewritten && existing->last_size > 0 && !existing->prefix_4k_sha256.empty()) {
			const idx_t prev_prefix_len =
			    MinValue<idx_t>(static_cast<idx_t>(existing->last_size), TRACE_PREFIX_HASH_BYTES);
			if (prefix_buf.size() < prev_prefix_len) {
				rewritten = true;
			} else {
				const string prev_slice_hash =
				    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix_buf.data()), prev_prefix_len);
				if (prev_slice_hash != existing->prefix_4k_sha256) {
					rewritten = true;
				}
			}
		}
		if (rewritten) {
			generation = existing->generation + 1;
			start_offset = 0;
		} else {
			generation = existing->generation;
			start_offset = existing->acked_offset;
		}
	}

	const string delta_buf = ReadFileRange(fs, *handle, start_offset, file_size);
	size_t line_start = 0;
	for (size_t pos = 0; pos < delta_buf.size(); pos++) {
		if (delta_buf[pos] != '\n') {
			continue;
		}
		const size_t raw_len = pos - line_start + 1;
		size_t content_len = pos - line_start;
		if (content_len > 0 && delta_buf[line_start + content_len - 1] == '\r') {
			content_len--;
		}
		if (content_len > 0) {
			TraceDeltaLine delta;
			delta.file_key = stream.file_key;
			delta.harness = stream.harness;
			delta.session_id = stream.session_id;
			delta.generation = generation;
			delta.line_offset = start_offset + static_cast<int64_t>(line_start);
			delta.line_bytes = static_cast<int64_t>(raw_len);
			delta.line = delta_buf.substr(line_start, content_len);
			batch.lines.push_back(std::move(delta));
		}
		line_start = pos + 1;
	}

	FileWatermarkState next_wm;
	next_wm.file_key = stream.file_key;
	next_wm.harness = stream.harness;
	next_wm.session_id = stream.session_id;
	next_wm.generation = generation;
	next_wm.acked_offset = start_offset + static_cast<int64_t>(line_start);
	next_wm.prefix_4k_sha256 = current_prefix_hash;
	next_wm.last_mtime_ns = mtime_ns;
	next_wm.last_size = file_size;
	batch.updated_watermarks.push_back(std::move(next_wm));
}

bool ParseLengthPrefixedField(const string &token, size_t &pos, string &out) {
	if (pos >= token.size() || !std::isdigit(static_cast<unsigned char>(token[pos]))) {
		return false;
	}
	size_t field_len = 0;
	while (pos < token.size() && std::isdigit(static_cast<unsigned char>(token[pos]))) {
		const size_t digit = static_cast<size_t>(token[pos] - '0');
		if (field_len > (token.size() - digit) / 10) {
			return false;
		}
		field_len = field_len * 10 + digit;
		pos++;
	}
	if (pos >= token.size() || token[pos] != ':') {
		return false;
	}
	pos++;
	if (field_len > token.size() - pos) {
		return false;
	}
	out = token.substr(pos, field_len);
	pos += field_len;
	return true;
}

class JsonlTraceHarness : public TraceHarness {
public:
	void Discover(FileSystem &fs, const string &root_dir, bool default_layout,
	              vector<DiscoveredTraceStream> &out) const override {
		vector<string> rel_parts;
		WalkDir(fs, root_dir, default_layout, rel_parts, out);
	}

	void ReadDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
	               TraceDeltaBatch &batch) const override {
		ReadSingleFileJsonlDelta(fs, stream, existing, batch);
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

	void ReadDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
	               TraceDeltaBatch &batch) const override {
		if (!fs.DirectoryExists(stream.path)) {
			ReadSingleFileJsonlDelta(fs, stream, existing, batch);
			return;
		}

		const auto chunk_files = ListChunkFiles(fs, stream.path);
		if (chunk_files.empty()) {
			return;
		}

		const string first_chunk_path = fs.JoinPath(stream.path, chunk_files.front());
		auto first_handle = fs.OpenFile(first_chunk_path, FileOpenFlags::FILE_FLAGS_READ);
		const string first_prefix_buf = ReadFilePrefix(fs, *first_handle, TRACE_PREFIX_HASH_BYTES);
		const string first_prefix_hash = ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(first_prefix_buf.data()),
		                                                  static_cast<idx_t>(first_prefix_buf.size()));

		int64_t generation = 1;
		size_t start_chunk_idx = 0;
		int64_t start_offset = 0;
		string carry_over;

		if (existing) {
			bool rewritten = false;
			ChunkCursor cursor;
			if (!DecodeCursorToken(existing->cursor_token, cursor)) {
				rewritten = true;
			} else {
				auto it = std::find(chunk_files.begin(), chunk_files.end(), cursor.last_chunk_name);
				if (it == chunk_files.end()) {
					rewritten = true;
				} else {
					start_chunk_idx = static_cast<size_t>(it - chunk_files.begin());
					const string resume_chunk_path = fs.JoinPath(stream.path, *it);
					auto resume_handle = fs.OpenFile(resume_chunk_path, FileOpenFlags::FILE_FLAGS_READ);
					const int64_t resume_size = fs.GetFileSize(*resume_handle);
					const int64_t resume_mtime_ns = GetMtimeNs(fs, *resume_handle);

					if (start_chunk_idx + 1 == chunk_files.size() && resume_size == existing->last_size &&
					    resume_mtime_ns == existing->last_mtime_ns && existing->acked_offset == resume_size &&
					    cursor.carry_over_buf.empty()) {
						return;
					}

					if (resume_size < existing->acked_offset) {
						rewritten = true;
					} else if (!existing->prefix_4k_sha256.empty()) {
						const idx_t check_len =
						    (start_chunk_idx == 0)
						        ? MinValue<idx_t>(static_cast<idx_t>(MaxValue<int64_t>(existing->last_size, 0)),
						                          TRACE_PREFIX_HASH_BYTES)
						        : static_cast<idx_t>(first_prefix_buf.size());
						if (first_prefix_buf.size() < check_len) {
							rewritten = true;
						} else {
							const string slice_hash = ComputeSha256Hex(
							    reinterpret_cast<const_data_ptr_t>(first_prefix_buf.data()), check_len);
							if (slice_hash != existing->prefix_4k_sha256) {
								rewritten = true;
							}
						}
					}
				}
			}

			if (rewritten) {
				generation = existing->generation + 1;
				start_chunk_idx = 0;
				start_offset = 0;
				carry_over.clear();
			} else {
				generation = existing->generation;
				start_offset = existing->acked_offset;
				carry_over = std::move(cursor.carry_over_buf);
			}
		}

		string final_chunk_name = chunk_files[start_chunk_idx];
		int64_t final_acked_offset = start_offset;
		int64_t final_size = 0;
		int64_t final_mtime_ns = 0;

		for (size_t idx = start_chunk_idx; idx < chunk_files.size(); idx++) {
			const string &chunk_name = chunk_files[idx];
			const string chunk_path = fs.JoinPath(stream.path, chunk_name);
			auto handle = fs.OpenFile(chunk_path, FileOpenFlags::FILE_FLAGS_READ);
			const int64_t chunk_size = fs.GetFileSize(*handle);
			const int64_t chunk_mtime_ns = GetMtimeNs(fs, *handle);
			const int64_t read_from = (idx == start_chunk_idx) ? start_offset : 0;
			const bool has_next_chunk = (idx + 1 < chunk_files.size());

			const string delta_buf = ReadFileRange(fs, *handle, read_from, chunk_size);
			size_t line_start = 0;
			for (size_t pos = 0; pos < delta_buf.size(); pos++) {
				if (delta_buf[pos] != '\n') {
					continue;
				}
				const size_t raw_chunk_len = pos - line_start + 1;
				string line_text;
				int64_t total_line_bytes = static_cast<int64_t>(raw_chunk_len);
				if (!carry_over.empty()) {
					total_line_bytes += static_cast<int64_t>(carry_over.size());
					line_text = std::move(carry_over);
					carry_over.clear();
				}
				line_text.append(delta_buf.data() + line_start, pos - line_start);
				if (!line_text.empty() && line_text.back() == '\r') {
					line_text.pop_back();
				}
				if (!line_text.empty()) {
					TraceDeltaLine delta;
					delta.file_key = stream.file_key;
					delta.harness = stream.harness;
					delta.session_id = stream.session_id;
					delta.generation = generation;
					delta.line_offset = read_from + static_cast<int64_t>(line_start);
					delta.line_bytes = total_line_bytes;
					delta.line = std::move(line_text);
					batch.lines.push_back(std::move(delta));
				}
				line_start = pos + 1;
			}

			if (has_next_chunk) {
				if (line_start < delta_buf.size()) {
					carry_over.append(delta_buf.data() + line_start, delta_buf.size() - line_start);
				}
			} else {
				final_chunk_name = chunk_name;
				final_acked_offset = read_from + static_cast<int64_t>(line_start);
				final_size = chunk_size;
				final_mtime_ns = chunk_mtime_ns;
			}
		}

		FileWatermarkState next_wm;
		next_wm.file_key = stream.file_key;
		next_wm.harness = stream.harness;
		next_wm.session_id = stream.session_id;
		next_wm.generation = generation;
		next_wm.acked_offset = final_acked_offset;
		next_wm.cursor_token = EncodeCursorToken({final_chunk_name, carry_over});
		next_wm.prefix_4k_sha256 = first_prefix_hash;
		next_wm.last_mtime_ns = final_mtime_ns;
		next_wm.last_size = final_size;
		batch.updated_watermarks.push_back(std::move(next_wm));
	}

private:
	struct ChunkCursor {
		string last_chunk_name;
		string carry_over_buf;
	};

	static string EncodeCursorToken(const ChunkCursor &cursor) {
		return string(ANTIGRAVITY_TOKEN_PREFIX) + std::to_string(cursor.last_chunk_name.size()) + ":" +
		       cursor.last_chunk_name + ":" + std::to_string(cursor.carry_over_buf.size()) + ":" +
		       cursor.carry_over_buf;
	}

	static bool DecodeCursorToken(const string &token, ChunkCursor &out) {
		if (!StringUtil::StartsWith(token, ANTIGRAVITY_TOKEN_PREFIX)) {
			return false;
		}
		size_t pos = std::char_traits<char>::length(ANTIGRAVITY_TOKEN_PREFIX);
		if (!ParseLengthPrefixedField(token, pos, out.last_chunk_name)) {
			return false;
		}
		if (pos >= token.size() || token[pos] != ':') {
			return false;
		}
		pos++;
		if (!ParseLengthPrefixedField(token, pos, out.carry_over_buf)) {
			return false;
		}
		return pos == token.size() && !out.last_chunk_name.empty();
	}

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
