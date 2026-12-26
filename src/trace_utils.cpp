#include "trace_utils.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/value.hpp"
#include "mbedtls_wrapper.hpp"

#include <utility>

namespace duckdb {

bool IsBlankString(const string &input) {
	string trimmed = input;
	StringUtil::Trim(trimmed);
	return trimmed.empty();
}

string ParseNonBlankString(const Value &value, const char *param_name) {
	if (value.IsNull()) {
		throw InvalidInputException("%s must not be NULL", param_name);
	}
	auto result = StringValue::Get(value);
	if (IsBlankString(result)) {
		throw InvalidInputException("%s must not be empty", param_name);
	}
	return result;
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

int64_t GetMetadataMtimeNs(const FileMetadata &stats) {
	int64_t mtime_ns = 0;
	return Timestamp::TryGetEpochNanoSeconds(stats.last_modification_time, mtime_ns) ? mtime_ns : 0;
}

bool TryBuildSingleFileTraceStream(FileSystem &fs, const string &harness, const string &session_id,
                                   const string &file_path, DiscoveredTraceStream &out) {
	const auto stats = fs.GetStatsIfExists(file_path);
	if (!stats) {
		return false;
	}
	const string canonical_path = fs.CanonicalizePath(file_path);
	out.file_key = canonical_path;
	out.harness = harness;
	out.session_id = session_id;
	out.path = canonical_path;
	out.size_bytes = stats->file_size;
	out.mtime_ns = GetMetadataMtimeNs(*stats);
	return true;
}

size_t EmitCompleteJsonlLines(const DiscoveredTraceStream &stream, int64_t generation, int64_t base_offset,
                              const string &delta_buf, string &carry_over, vector<TraceDeltaLine> &out_lines) {
	size_t line_start = 0;
	for (size_t pos = 0; pos < delta_buf.size(); pos++) {
		if (delta_buf[pos] != '\n') {
			continue;
		}
		const size_t raw_len = pos - line_start + 1;
		const int64_t carry_bytes = static_cast<int64_t>(carry_over.size());
		const int64_t total_bytes = static_cast<int64_t>(raw_len) + carry_bytes;
		string line_text;
		if (!carry_over.empty()) {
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
			delta.line_offset = MaxValue<int64_t>(0, base_offset + static_cast<int64_t>(line_start) - carry_bytes);
			delta.line_bytes = total_bytes;
			delta.line = std::move(line_text);
			out_lines.push_back(std::move(delta));
		}
		line_start = pos + 1;
	}
	return line_start;
}

} // namespace duckdb
