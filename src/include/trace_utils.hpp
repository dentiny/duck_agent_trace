#pragma once

#include "duckdb/common/types.hpp"
#include "trace_harness.hpp"

#include <cstddef>

namespace duckdb {

class FileHandle;
struct FileMetadata;
class FileSystem;
class Value;

inline constexpr idx_t TRACE_PREFIX_HASH_BYTES = 4096;
inline constexpr const char *TRACE_JSONL_SUFFIX = ".jsonl";

bool IsBlankString(const string &input);
string ParseNonBlankString(const Value &value, const char *param_name);
string StripJsonlSuffix(const string &filename);
string ComputeSha256Hex(const_data_ptr_t data, idx_t len);
string ReadFileRange(FileSystem &fs, FileHandle &handle, int64_t start_offset, int64_t end_offset);
int64_t GetMetadataMtimeNs(const FileMetadata &stats);
bool TryBuildSingleFileTraceStream(FileSystem &fs, const string &harness, const string &session_id,
                                   const string &file_path, DiscoveredTraceStream &out);

//! Split `delta_buf` on `\n`, prepending and clearing `carry_over` on the first complete line.
//! Returns the number of consumed bytes (up to and including the last `\n`).
size_t EmitCompleteJsonlLines(const DiscoveredTraceStream &stream, int64_t generation, int64_t base_offset,
                              const string &delta_buf, string &carry_over, vector<TraceDeltaLine> &out_lines);

} // namespace duckdb
