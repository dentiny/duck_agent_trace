#include "trace_utils.hpp"

#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "mbedtls_wrapper.hpp"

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

int64_t GetFileMtimeNs(FileSystem &fs, FileHandle &handle) {
	int64_t mtime_ns = 0;
	const auto mtime = fs.GetLastModifiedTime(handle);
	if (!Timestamp::TryGetEpochNanoSeconds(mtime, mtime_ns)) {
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

DiscoveredTraceStream BuildSingleFileTraceStream(FileSystem &fs, const string &harness, const string &session_id,
                                                 const string &file_path) {
	auto handle = fs.OpenFile(file_path, FileOpenFlags::FILE_FLAGS_READ);
	DiscoveredTraceStream stream;
	stream.file_key = fs.CanonicalizePath(file_path);
	stream.harness = harness;
	stream.session_id = session_id;
	stream.path = stream.file_key;
	stream.size_bytes = fs.GetFileSize(*handle);
	stream.mtime_ns = GetFileMtimeNs(fs, *handle);
	const string prefix = ReadFilePrefix(fs, *handle, TRACE_PREFIX_HASH_BYTES);
	stream.prefix_4k_sha256 =
	    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix.data()), static_cast<idx_t>(prefix.size()));
	return stream;
}

} // namespace duckdb
