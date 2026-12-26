#include "trace_utils.hpp"

#include "duckdb/common/file_system.hpp"
#include "mbedtls_wrapper.hpp"

namespace duckdb {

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

} // namespace duckdb
