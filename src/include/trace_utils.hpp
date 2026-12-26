#pragma once

#include "duckdb/common/types.hpp"

namespace duckdb {

class FileHandle;
class FileSystem;

inline constexpr idx_t TRACE_PREFIX_HASH_BYTES = 4096;

string ComputeSha256Hex(const_data_ptr_t data, idx_t len);
string ReadFilePrefix(FileSystem &fs, FileHandle &handle, idx_t max_bytes);

} // namespace duckdb
