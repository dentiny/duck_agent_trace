#include "trace_discovery.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "mbedtls_wrapper.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace duckdb {
namespace {

constexpr const char *JSONL_SUFFIX = ".jsonl";

struct DiscoverBindData : public TableFunctionData {
	string root;
	string harness;
};

struct DiscoverState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<DiscoveredTraceStream> streams;
	idx_t offset = 0;
};

bool IsBlank(const string &input) {
	return std::all_of(input.begin(), input.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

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

string ExtractSessionId(const string &harness, const string &file_path, const vector<string> &rel_parts) {
	const auto parts = rel_parts.empty() ? SplitPathComponents(file_path) : rel_parts;
	const string filename = parts.empty() ? file_path : parts.back();
	const string stem = StripJsonlSuffix(filename);

	if (harness == "codex") {
		if (stem.size() >= 36) {
			const string tail = stem.substr(stem.size() - 36);
			if (IsUuid(tail)) {
				return tail;
			}
		}
		return stem;
	}

	if (harness == "claude-code") {
		if (parts.size() >= 3 && parts[parts.size() - 2] == "subagents") {
			return parts[parts.size() - 3];
		}
		return stem;
	}

	if (harness == "cursor") {
		for (size_t i = 0; i + 1 < parts.size(); i++) {
			if (parts[i] == "agent-transcripts") {
				return StripJsonlSuffix(parts[i + 1]);
			}
		}
		return stem;
	}

	return stem;
}

DiscoveredTraceStream BuildSingleFileStream(FileSystem &fs, const string &harness, const string &file_path,
                                            const vector<string> &rel_parts) {
	auto handle = fs.OpenFile(file_path, FileOpenFlags::FILE_FLAGS_READ);
	DiscoveredTraceStream stream;
	stream.file_key = fs.CanonicalizePath(file_path);
	stream.harness = harness;
	stream.session_id = ExtractSessionId(harness, stream.file_key, rel_parts);
	stream.path = stream.file_key;
	stream.is_chunked = false;
	stream.size_bytes = fs.GetFileSize(*handle);
	stream.mtime_ns = GetMtimeNs(fs, *handle);
	const string prefix = ReadFilePrefix(fs, *handle, TRACE_PREFIX_HASH_BYTES);
	stream.prefix_4k_sha256 =
	    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix.data()), static_cast<idx_t>(prefix.size()));
	return stream;
}

bool TryBuildAntigravityChunkStream(FileSystem &fs, const string &chunk_dir, const vector<string> &rel_parts,
                                    DiscoveredTraceStream &out) {
	vector<string> chunk_names;
	fs.ListFiles(chunk_dir, [&](const string &name, bool is_dir) {
		if (!is_dir && StringUtil::EndsWith(name, JSONL_SUFFIX)) {
			chunk_names.push_back(name);
		}
	});
	if (chunk_names.empty()) {
		return false;
	}
	std::sort(chunk_names.begin(), chunk_names.end());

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
			first_prefix_hash =
			    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix.data()), static_cast<idx_t>(prefix.size()));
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
	out.is_chunked = true;
	out.chunk_files = std::move(chunk_names);
	out.size_bytes = total_size;
	out.mtime_ns = max_mtime_ns;
	out.prefix_4k_sha256 = std::move(first_prefix_hash);
	return true;
}

void ScanDirectoryRecursive(FileSystem &fs, const string &dir, const string &harness, bool require_cursor_transcripts,
                            vector<string> &rel_parts, vector<DiscoveredTraceStream> &out) {
	if (harness == "antigravity" && rel_parts.size() >= 2 && rel_parts.back() == "transcript_full" &&
	    rel_parts[rel_parts.size() - 2] == "chunks") {
		DiscoveredTraceStream chunk_stream;
		if (TryBuildAntigravityChunkStream(fs, dir, rel_parts, chunk_stream)) {
			out.push_back(std::move(chunk_stream));
		}
		return;
	}

	vector<std::pair<string, bool>> entries;
	fs.ListFiles(dir, [&](const string &name, bool is_dir) { entries.emplace_back(name, is_dir); });
	std::sort(entries.begin(), entries.end());

	for (const auto &entry : entries) {
		const string child_path = fs.JoinPath(dir, entry.first);
		rel_parts.push_back(entry.first);
		if (entry.second) {
			ScanDirectoryRecursive(fs, child_path, harness, require_cursor_transcripts, rel_parts, out);
		} else if (StringUtil::EndsWith(entry.first, JSONL_SUFFIX)) {
			bool include_file = true;
			if (require_cursor_transcripts) {
				include_file = std::find(rel_parts.begin(), rel_parts.end(), "agent-transcripts") != rel_parts.end();
			}
			if (include_file) {
				out.push_back(BuildSingleFileStream(fs, harness, child_path, rel_parts));
			}
		}
		rel_parts.pop_back();
	}
}

string DefaultHarnessSubdir(FileSystem &fs, const string &home_root, const string &harness) {
	if (harness == "codex") {
		return fs.JoinPath(home_root, ".codex", "sessions");
	}
	if (harness == "claude-code") {
		return fs.JoinPath(home_root, ".claude", "projects");
	}
	if (harness == "antigravity") {
		return fs.JoinPath(home_root, ".gemini", "antigravity");
	}
	if (harness == "cursor") {
		return fs.JoinPath(home_root, ".cursor", "projects");
	}
	return "";
}

unique_ptr<FunctionData> BindDiscover(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                      vector<Identifier> &names) {
	auto data = make_uniq<DiscoverBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "root") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("root must not be NULL");
			}
			data->root = StringValue::Get(parameter.second);
			if (IsBlank(data->root)) {
				throw InvalidInputException("root must not be empty");
			}
		} else if (param_name == "harness") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("harness must not be NULL");
			}
			data->harness = StringValue::Get(parameter.second);
			if (IsBlank(data->harness)) {
				throw InvalidInputException("harness must not be empty");
			}
		}
	}

	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::BOOLEAN, LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::VARCHAR};
	names = {"file_key", "harness", "session_id", "path", "is_chunked", "size_bytes", "mtime_ns", "prefix_4k_sha256"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitDiscover(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<DiscoverState>();
}

void DiscoverFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<DiscoverState>();
	if (!state.initialized) {
		const auto &bind_data = input.bind_data->Cast<DiscoverBindData>();
		state.streams = DiscoverTraceStreams(context, bind_data.root, bind_data.harness);
		state.initialized = true;
	}
	if (state.offset >= state.streams.size()) {
		output.SetCardinality(0);
		return;
	}

	const idx_t count = MinValue<idx_t>(state.streams.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &stream = state.streams[state.offset + i];
		output.SetValue(0, i, Value(stream.file_key));
		output.SetValue(1, i, Value(stream.harness));
		output.SetValue(2, i, Value(stream.session_id));
		output.SetValue(3, i, Value(stream.path));
		output.SetValue(4, i, Value::BOOLEAN(stream.is_chunked));
		output.SetValue(5, i, Value::BIGINT(stream.size_bytes));
		output.SetValue(6, i, Value::BIGINT(stream.mtime_ns));
		output.SetValue(7, i, Value(stream.prefix_4k_sha256));
	}
	state.offset += count;
	output.SetCardinality(count);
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

vector<DiscoveredTraceStream> DiscoverTraceStreams(ClientContext &context, const string &root,
                                                   const string &harness_filter) {
	auto &fs = FileSystem::GetFileSystem(context);
	vector<DiscoveredTraceStream> streams;

	if (!harness_filter.empty()) {
		string target_dir;
		bool require_cursor_transcripts = false;
		if (!root.empty()) {
			target_dir = fs.CanonicalizePath(fs.ExpandPath(root));
			if (!fs.DirectoryExists(target_dir)) {
				throw InvalidInputException("Trace root directory '%s' does not exist", target_dir);
			}
		} else {
			const string home_dir = fs.GetHomeDirectory();
			target_dir = DefaultHarnessSubdir(fs, home_dir, harness_filter);
			if (target_dir.empty()) {
				throw InvalidInputException("root parameter is required for custom harness '%s'", harness_filter);
			}
			if (!fs.DirectoryExists(target_dir)) {
				return streams;
			}
			require_cursor_transcripts = (harness_filter == "cursor");
		}
		vector<string> rel_parts;
		ScanDirectoryRecursive(fs, target_dir, harness_filter, require_cursor_transcripts, rel_parts, streams);
	} else {
		string home_root;
		if (!root.empty()) {
			home_root = fs.CanonicalizePath(fs.ExpandPath(root));
			if (!fs.DirectoryExists(home_root)) {
				throw InvalidInputException("Trace root directory '%s' does not exist", home_root);
			}
		} else {
			home_root = fs.GetHomeDirectory();
		}

		const vector<string> default_harnesses = {"codex", "claude-code", "antigravity", "cursor"};
		for (const auto &harness : default_harnesses) {
			const string subdir = DefaultHarnessSubdir(fs, home_root, harness);
			if (!fs.DirectoryExists(subdir)) {
				continue;
			}
			vector<string> rel_parts;
			ScanDirectoryRecursive(fs, subdir, harness, harness == "cursor", rel_parts, streams);
		}
	}

	std::sort(streams.begin(), streams.end(), [](const DiscoveredTraceStream &a, const DiscoveredTraceStream &b) {
		if (a.harness != b.harness) {
			return a.harness < b.harness;
		}
		if (a.session_id != b.session_id) {
			return a.session_id < b.session_id;
		}
		return a.file_key < b.file_key;
	});
	return streams;
}

void RegisterTraceDiscovery(ExtensionLoader &loader) {
	TableFunction function("discover_agent_trace_files", {}, DiscoverFunction, BindDiscover, InitDiscover);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("root", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
