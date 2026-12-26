#pragma once

#include "duckdb/common/types.hpp"
#include "trace_harness.hpp"

namespace duckdb {

struct FileMetadata;
class FileSystem;

inline constexpr const char *TRACE_JSONL_SUFFIX = ".jsonl";

bool IsBlankString(const string &input);
string StripJsonlSuffix(const string &filename);
int64_t GetMetadataMtimeNs(const FileMetadata &stats);
bool TryBuildSingleFileTraceStream(FileSystem &fs, const string &harness, const string &session_id,
                                   const string &file_path, DiscoveredTraceStream &out);

} // namespace duckdb
