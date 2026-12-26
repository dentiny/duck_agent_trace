#include "harness/antigravity_harness.hpp"

#include "atif_types.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "json_utils.hpp"
#include "trace_utils.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace duckdb {
namespace {

struct AntigravityCursor {
	string last_chunk_name;
	string carry_over;
	int64_t first_chunk_size = 0;
};

bool TryParseLengthPrefixedField(const string &token, size_t &pos, string &out) {
	const size_t colon = token.find(':', pos);
	if (colon == string::npos || colon == pos) {
		return false;
	}
	const string len_str = token.substr(pos, colon - pos);
	char *end_ptr = nullptr;
	const unsigned long field_len = std::strtoul(len_str.c_str(), &end_ptr, 10);
	if (!end_ptr || *end_ptr != '\0') {
		return false;
	}
	pos = colon + 1;
	if (field_len > token.size() - pos) {
		return false;
	}
	out.assign(token, pos, field_len);
	pos += field_len;
	return true;
}

//! Opaque cursor format owned by AntigravityHarness:
//! `v1:<chunk_len>:<chunk_name>:<carry_len>:<carry_over>:<first_chunk_size>`
bool ParseAntigravityCursor(const string &token, AntigravityCursor &out) {
	if (!StringUtil::StartsWith(token, "v1:")) {
		return false;
	}
	size_t pos = 3;
	if (!TryParseLengthPrefixedField(token, pos, out.last_chunk_name)) {
		return false;
	}
	if (pos >= token.size() || token[pos] != ':') {
		return false;
	}
	pos++;
	if (!TryParseLengthPrefixedField(token, pos, out.carry_over)) {
		return false;
	}
	if (pos >= token.size() || token[pos] != ':') {
		return false;
	}
	pos++;
	const string size_str = token.substr(pos);
	if (size_str.empty()) {
		return false;
	}
	char *end_ptr = nullptr;
	const long long parsed_size = std::strtoll(size_str.c_str(), &end_ptr, 10);
	if (!end_ptr || *end_ptr != '\0' || parsed_size < 0) {
		return false;
	}
	out.first_chunk_size = static_cast<int64_t>(parsed_size);
	return true;
}

string EncodeAntigravityCursor(const AntigravityCursor &cursor) {
	return "v1:" + std::to_string(cursor.last_chunk_name.size()) + ":" + cursor.last_chunk_name + ":" +
	       std::to_string(cursor.carry_over.size()) + ":" + cursor.carry_over + ":" +
	       std::to_string(cursor.first_chunk_size);
}

string ExtractChunkSessionId(FileSystem &fs, const string &canonical_dir) {
	const string normalized = fs.ConvertSeparators(canonical_dir);
	vector<string> parts;
	for (const auto &part : StringUtil::Split(normalized, fs.PathSeparator(normalized))) {
		if (!part.empty()) {
			parts.push_back(part);
		}
	}
	return parts.size() >= 3 ? parts[parts.size() - 3] : "antigravity";
}

} // namespace

string AntigravityHarness::Name() const {
	return "antigravity";
}

string AntigravityHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".gemini", "antigravity");
}

void AntigravityHarness::ReadDelta(FileSystem &fs, const DiscoveredTraceStream &stream,
                                   const FileWatermarkState *existing, TraceDeltaBatch &batch) const {
	if (!fs.DirectoryExists(stream.path)) {
		JsonlTraceHarness::ReadDelta(fs, stream, existing, batch);
		return;
	}

	vector<string> chunks;
	fs.ListFiles(stream.path, [&](const string &name, bool is_dir) {
		if (!is_dir && StringUtil::EndsWith(name, TRACE_JSONL_SUFFIX)) {
			chunks.push_back(name);
		}
	});
	if (chunks.empty()) {
		return;
	}
	std::sort(chunks.begin(), chunks.end());

	AntigravityCursor prev_cursor;
	const bool has_valid_cursor = existing && ParseAntigravityCursor(existing->cursor_token, prev_cursor);

	// Fast-path skip when aggregate stat metadata is unchanged and the latest chunk was fully consumed.
	if (existing && has_valid_cursor && stream.size_bytes == existing->last_size &&
	    stream.mtime_ns == existing->last_mtime_ns && prev_cursor.last_chunk_name == chunks.back() &&
	    prev_cursor.carry_over.empty()) {
		const auto last_stats = fs.GetStatsIfExists(fs.JoinPath(stream.path, chunks.back()));
		if (last_stats && existing->acked_offset == last_stats->file_size) {
			return;
		}
	}

	// Open the first chunk to compute its prefix hash and detect stream rewrites.
	auto first_handle = fs.OpenFile(fs.JoinPath(stream.path, chunks.front()), FileOpenFlags::FILE_FLAGS_READ);
	const auto first_stats = fs.Stats(*first_handle);
	const int64_t first_size = first_stats.file_size;
	const int64_t first_prefix_end = MinValue<int64_t>(first_size, static_cast<int64_t>(TRACE_PREFIX_HASH_BYTES));
	const string first_prefix_buf = ReadFileRange(fs, *first_handle, 0, first_prefix_end);
	const string current_prefix_hash = ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(first_prefix_buf.data()),
	                                                    static_cast<idx_t>(first_prefix_buf.size()));

	int64_t total_size = first_size;
	int64_t max_mtime_ns = GetMetadataMtimeNs(first_stats);
	vector<int64_t> chunk_sizes(chunks.size(), 0);
	chunk_sizes[0] = first_size;
	for (size_t i = 1; i < chunks.size(); i++) {
		const auto stats = fs.GetStatsIfExists(fs.JoinPath(stream.path, chunks[i]));
		if (stats) {
			chunk_sizes[i] = stats->file_size;
			total_size += stats->file_size;
			max_mtime_ns = MaxValue<int64_t>(max_mtime_ns, GetMetadataMtimeNs(*stats));
		}
	}

	int64_t generation = 1;
	size_t start_chunk_idx = 0;
	int64_t start_offset = 0;
	string carry_over;

	if (existing) {
		bool rewritten = !has_valid_cursor || (total_size < existing->last_size);
		if (!rewritten && prev_cursor.first_chunk_size > 0 && !existing->prefix_4k_sha256.empty()) {
			const idx_t prev_prefix_len =
			    MinValue<idx_t>(static_cast<idx_t>(prev_cursor.first_chunk_size), TRACE_PREFIX_HASH_BYTES);
			if (first_prefix_buf.size() < prev_prefix_len) {
				rewritten = true;
			} else {
				const string prev_slice_hash =
				    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(first_prefix_buf.data()), prev_prefix_len);
				rewritten = (prev_slice_hash != existing->prefix_4k_sha256);
			}
		}

		size_t found_idx = chunks.size();
		if (!rewritten) {
			for (size_t i = 0; i < chunks.size(); i++) {
				if (chunks[i] == prev_cursor.last_chunk_name) {
					found_idx = i;
					break;
				}
			}
			if (found_idx == chunks.size() || chunk_sizes[found_idx] < existing->acked_offset) {
				rewritten = true;
			}
		}

		if (rewritten) {
			generation = existing->generation + 1;
		} else {
			generation = existing->generation;
			start_chunk_idx = found_idx;
			start_offset = existing->acked_offset;
			carry_over = prev_cursor.carry_over;
		}
	}

	int64_t chunk_stream_offset = 0;
	for (size_t i = 0; i < start_chunk_idx; i++) {
		chunk_stream_offset += chunk_sizes[i];
	}

	int64_t final_acked_offset = start_offset;
	for (size_t idx = start_chunk_idx; idx < chunks.size(); idx++) {
		const bool is_last_chunk = (idx + 1 == chunks.size());
		const int64_t chunk_start = (idx == start_chunk_idx) ? start_offset : 0;

		unique_ptr<FileHandle> chunk_handle;
		FileHandle &active_handle =
		    (idx == 0)
		        ? *first_handle
		        : *(chunk_handle = fs.OpenFile(fs.JoinPath(stream.path, chunks[idx]), FileOpenFlags::FILE_FLAGS_READ));
		const int64_t chunk_size = chunk_sizes[idx];
		const string delta_buf = ReadFileRange(fs, active_handle, chunk_start, chunk_size);
		const size_t consumed = EmitCompleteJsonlLines(stream, generation, chunk_stream_offset + chunk_start, delta_buf,
		                                               carry_over, batch.lines);
		chunk_stream_offset += chunk_size;

		if (!is_last_chunk) {
			// Sealed chunk: carry any incomplete trailing fragment into the next chunk.
			if (consumed < delta_buf.size()) {
				carry_over.append(delta_buf.data() + consumed, delta_buf.size() - consumed);
			}
			final_acked_offset = chunk_size;
		} else {
			// Active chunk: leave any partial trailing line unacked until its newline arrives.
			final_acked_offset = chunk_start + static_cast<int64_t>(consumed);
		}
	}

	AntigravityCursor next_cursor;
	next_cursor.last_chunk_name = chunks.back();
	next_cursor.carry_over = std::move(carry_over);
	next_cursor.first_chunk_size = first_size;

	FileWatermarkState next_wm;
	next_wm.file_key = stream.file_key;
	next_wm.harness = stream.harness;
	next_wm.session_id = stream.session_id;
	next_wm.generation = generation;
	next_wm.acked_offset = final_acked_offset;
	next_wm.cursor_token = EncodeAntigravityCursor(next_cursor);
	next_wm.prefix_4k_sha256 = current_prefix_hash;
	next_wm.last_mtime_ns = max_mtime_ns;
	next_wm.last_size = total_size;
	batch.updated_watermarks.push_back(std::move(next_wm));
}

void AntigravityHarness::NormalizeLine(const TraceDeltaLine &delta, NormalizedTraceBatch &out) const {
	using namespace duckdb_yyjson; // NOLINT(google-build-using-namespace)

	auto doc = ParseJsonLine(delta.line);
	yyjson_val *root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
	if (!root || !yyjson_is_obj(root)) {
		out.skipped_malformed_lines++;
		return;
	}

	yyjson_val *parts = yyjson_obj_get(root, "parts");
	if (!parts || !yyjson_is_arr(parts)) {
		JsonlTraceHarness::NormalizeLine(delta, out);
		return;
	}

	auto step = InitStepFromDelta(delta);
	step.timestamp = GetJsonString(root, "timestamp");
	step.source = NormalizeAtifSource(GetJsonString(root, "role"));
	step.model_name = GetJsonString(root, "model");
	if (step.model_name.empty()) {
		step.model_name = GetJsonString(root, "modelVersion");
	}

	ForEachJsonArrayItem(parts, [&](yyjson_val *part) {
		if (!yyjson_is_obj(part)) {
			return;
		}
		yyjson_val *thought_flag = yyjson_obj_get(part, "thought");
		const bool is_thought = thought_flag && yyjson_is_bool(thought_flag) && yyjson_get_bool(thought_flag);
		const string text = GetJsonString(part, "text");
		if (!text.empty()) {
			if (is_thought) {
				AppendTextLine(step.reasoning_content, text);
			} else {
				AppendTextLine(step.message, text);
			}
		}
		if (yyjson_val *fc = yyjson_obj_get(part, "functionCall")) {
			AtifToolCall call;
			call.tool_call_id = GetJsonString(fc, "id");
			call.function_name = GetJsonString(fc, "name");
			call.arguments_json = WriteJsonValue(yyjson_obj_get(fc, "args"));
			if (call.arguments_json.empty()) {
				call.arguments_json = "{}";
			}
			step.tool_calls.push_back(std::move(call));
		}
		if (yyjson_val *fr = yyjson_obj_get(part, "functionResponse")) {
			AtifObservationResult obs;
			obs.source_call_id = GetJsonString(fr, "id");
			if (obs.source_call_id.empty()) {
				obs.source_call_id = GetJsonString(fr, "name");
			}
			obs.content = ExtractJsonTextContent(yyjson_obj_get(fr, "response"));
			step.observations.push_back(std::move(obs));
		}
	});

	ParseTokenMetrics(yyjson_obj_get(root, "usageMetadata"), step.metrics);

	if (!step.timestamp.empty() || !step.model_name.empty()) {
		SessionMetadataUpdate meta;
		meta.harness = delta.harness;
		meta.session_id = delta.session_id;
		meta.model_name = step.model_name;
		meta.first_event_ts = step.timestamp;
		meta.last_event_ts = step.timestamp;
		out.RecordSessionMetadata(meta);
	}
	out.steps.push_back(std::move(step));
}

bool AntigravityHarness::TryHandleDirectory(FileSystem &fs, const string &dir, const vector<string> &rel_parts,
                                            vector<DiscoveredTraceStream> &out) const {
	if (rel_parts.size() < 2 || rel_parts.back() != "transcript_full" || rel_parts[rel_parts.size() - 2] != "chunks") {
		return false;
	}

	int64_t total_size = 0;
	int64_t max_mtime_ns = 0;
	bool found_any = false;
	fs.ListFiles(dir, [&](const string &name, bool is_dir) {
		if (is_dir || !StringUtil::EndsWith(name, TRACE_JSONL_SUFFIX)) {
			return;
		}
		if (const auto stats = fs.GetStatsIfExists(fs.JoinPath(dir, name))) {
			found_any = true;
			total_size += stats->file_size;
			max_mtime_ns = MaxValue<int64_t>(max_mtime_ns, GetMetadataMtimeNs(*stats));
		}
	});
	if (!found_any) {
		return true;
	}

	const string canonical_dir = fs.CanonicalizePath(dir);
	DiscoveredTraceStream stream;
	stream.file_key = canonical_dir;
	stream.harness = Name();
	stream.session_id = ExtractChunkSessionId(fs, canonical_dir);
	stream.path = canonical_dir;
	stream.size_bytes = total_size;
	stream.mtime_ns = max_mtime_ns;
	out.push_back(std::move(stream));
	return true;
}

} // namespace duckdb
