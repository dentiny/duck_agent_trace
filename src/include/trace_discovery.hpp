#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class ClientContext;
class ExtensionLoader;
class FileHandle;
class FileSystem;

inline constexpr idx_t TRACE_PREFIX_HASH_BYTES = 4096;

struct DiscoveredTraceStream {
	string file_key;
	string harness;
	string session_id;
	string path;
	bool is_chunked = false;
	vector<string> chunk_files;
	int64_t size_bytes = 0;
	int64_t mtime_ns = 0;
	string prefix_4k_sha256;
};

string ComputeSha256Hex(const_data_ptr_t data, idx_t len);
string ReadFilePrefix(FileSystem &fs, FileHandle &handle, idx_t max_bytes);

vector<DiscoveredTraceStream> DiscoverTraceStreams(ClientContext &context, const string &root,
                                                   const string &harness_filter);

void RegisterTraceDiscovery(ExtensionLoader &loader);

} // namespace duckdb
