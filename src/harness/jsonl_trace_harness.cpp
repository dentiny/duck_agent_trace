#include "harness/jsonl_trace_harness.hpp"

#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

void JsonlTraceHarness::Discover(FileSystem &fs, const string &root_dir, bool default_layout,
                                 vector<DiscoveredTraceStream> &out) const {
	vector<string> rel_parts;
	WalkDir(fs, root_dir, default_layout, rel_parts, out);
}

void JsonlTraceHarness::ReadDelta(FileSystem &fs, const DiscoveredTraceStream &stream,
                                  const FileWatermarkState *existing, TraceDeltaBatch &batch) const {
	if (existing && stream.size_bytes == existing->last_size && stream.mtime_ns == existing->last_mtime_ns &&
	    existing->acked_offset == stream.size_bytes) {
		return;
	}

	auto handle = fs.OpenFile(stream.path, FileOpenFlags::FILE_FLAGS_READ);
	const auto stats = fs.Stats(*handle);
	const int64_t file_size = stats.file_size;
	const int64_t mtime_ns = GetMetadataMtimeNs(stats);

	if (existing && file_size == existing->last_size && mtime_ns == existing->last_mtime_ns &&
	    existing->acked_offset == file_size) {
		return;
	}

	const int64_t prefix_end = MinValue<int64_t>(file_size, static_cast<int64_t>(TRACE_PREFIX_HASH_BYTES));
	const string prefix_buf = ReadFileRange(fs, *handle, 0, prefix_end);
	const string current_prefix_hash =
	    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix_buf.data()), static_cast<idx_t>(prefix_buf.size()));

	int64_t generation = 1;
	int64_t start_offset = 0;
	if (existing) {
		bool rewritten = (file_size < existing->acked_offset) || (file_size < existing->last_size);
		if (!rewritten && existing->last_size > 0 && !existing->prefix_4k_sha256.empty()) {
			const idx_t prev_prefix_len =
			    MinValue<idx_t>(static_cast<idx_t>(existing->last_size), TRACE_PREFIX_HASH_BYTES);
			if (prefix_buf.size() < prev_prefix_len) {
				rewritten = true;
			} else {
				const string prev_slice_hash =
				    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(prefix_buf.data()), prev_prefix_len);
				rewritten = (prev_slice_hash != existing->prefix_4k_sha256);
			}
		}
		generation = rewritten ? (existing->generation + 1) : existing->generation;
		start_offset = rewritten ? 0 : existing->acked_offset;
	}

	const string delta_buf = ReadFileRange(fs, *handle, start_offset, file_size);
	string unused_carry_over;
	const size_t consumed =
	    EmitCompleteJsonlLines(stream, generation, start_offset, delta_buf, unused_carry_over, batch.lines);

	FileWatermarkState next_wm;
	next_wm.file_key = stream.file_key;
	next_wm.harness = stream.harness;
	next_wm.session_id = stream.session_id;
	next_wm.generation = generation;
	next_wm.acked_offset = start_offset + static_cast<int64_t>(consumed);
	next_wm.prefix_4k_sha256 = current_prefix_hash;
	next_wm.last_mtime_ns = mtime_ns;
	next_wm.last_size = file_size;
	batch.updated_watermarks.push_back(std::move(next_wm));
}

bool JsonlTraceHarness::TryHandleDirectory(FileSystem &, const string &, const vector<string> &,
                                           vector<DiscoveredTraceStream> &) const {
	return false;
}

bool JsonlTraceHarness::ShouldIncludeFile(const vector<string> &, bool) const {
	return true;
}

string JsonlTraceHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	return StripJsonlSuffix(rel_parts.empty() ? file_path : rel_parts.back());
}

void JsonlTraceHarness::WalkDir(FileSystem &fs, const string &dir, bool default_layout, vector<string> &rel_parts,
                                vector<DiscoveredTraceStream> &out) const {
	if (TryHandleDirectory(fs, dir, rel_parts, out)) {
		return;
	}
	fs.ListFiles(dir, [&](const string &name, bool is_dir) {
		const string child_path = fs.JoinPath(dir, name);
		rel_parts.push_back(name);
		if (is_dir) {
			WalkDir(fs, child_path, default_layout, rel_parts, out);
		} else if (StringUtil::EndsWith(name, TRACE_JSONL_SUFFIX) && ShouldIncludeFile(rel_parts, default_layout)) {
			DiscoveredTraceStream stream;
			if (TryBuildSingleFileTraceStream(fs, Name(), ExtractSessionId(child_path, rel_parts), child_path,
			                                  stream)) {
				out.push_back(std::move(stream));
			}
		}
		rel_parts.pop_back();
	});
}

} // namespace duckdb
