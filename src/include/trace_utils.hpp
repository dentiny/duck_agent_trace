#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_harness.hpp"

#include <utility>

namespace duckdb {

struct FileMetadata;
class FileSystem;

inline constexpr const char *TRACE_JSONL_SUFFIX = ".jsonl";

bool IsBlankString(const string &input);
string StripJsonlSuffix(const string &filename);
int64_t GetMetadataMtimeNs(const FileMetadata &stats);
vector<std::pair<string, bool>> ListSortedDirectoryEntries(FileSystem &fs, const string &dir);
bool TryBuildSingleFileTraceStream(FileSystem &fs, const string &harness, const string &session_id,
                                   const string &file_path, DiscoveredTraceStream &out);

} // namespace duckdb
