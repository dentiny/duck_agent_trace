#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_harness.hpp"

#include <utility>

namespace duckdb {

class FileHandle;
class FileSystem;

inline constexpr idx_t TRACE_PREFIX_HASH_BYTES = 4096;
inline constexpr const char *TRACE_JSONL_SUFFIX = ".jsonl";

bool IsBlankString(const string &input);
string StripJsonlSuffix(const string &filename);
string ComputeSha256Hex(const_data_ptr_t data, idx_t len);
string ReadFilePrefix(FileSystem &fs, FileHandle &handle, idx_t max_bytes);
int64_t GetFileMtimeNs(FileSystem &fs, FileHandle &handle);
vector<std::pair<string, bool>> ListSortedDirectoryEntries(FileSystem &fs, const string &dir);
DiscoveredTraceStream BuildSingleFileTraceStream(FileSystem &fs, const string &harness, const string &session_id,
                                                 const string &file_path);

} // namespace duckdb
