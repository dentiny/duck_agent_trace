#include "trace_delta_reader.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "trace_discovery.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace duckdb {
namespace {

struct ReadDeltasBindData : public TableFunctionData {
	Identifier state_catalog;
	string root;
	string harness;
	bool commit_watermarks = false;
};

struct ReadDeltasState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<TraceDeltaLine> lines;
	idx_t offset = 0;
};

bool IsBlank(const string &input) {
	return std::all_of(input.begin(), input.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

string ResolveCatalogName(ClientContext &context, const Identifier &catalog) {
	const auto &raw_name = catalog.GetIdentifierName();
	if (IsBlank(raw_name)) {
		throw InvalidInputException("state_catalog must not be empty");
	}
	auto attached_db = DatabaseManager::Get(context).GetDatabase(catalog);
	if (!attached_db) {
		throw InvalidInputException("Catalog '%s' does not exist", raw_name);
	}
	return attached_db->GetName().GetIdentifierName();
}

string QualifyWatermarksTable(const string &catalog_name) {
	return KeywordHelper::WriteQuoted(catalog_name, '"') + ".agent_trace_state.file_watermarks";
}

int64_t GetMtimeNs(FileSystem &fs, FileHandle &handle) {
	int64_t mtime_ns = 0;
	const auto mtime = fs.GetLastModifiedTime(handle);
	if (!Timestamp::TryGetEpochNanoSeconds(mtime, mtime_ns)) {
		return 0;
	}
	return mtime_ns;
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

unordered_map<string, FileWatermarkState> LoadWatermarks(Connection &conn, const string &catalog_name) {
	const string sql = "SELECT file_key, harness, session_id, generation, acked_offset, "
	                   "last_chunk_name, "
	                   "carry_over_buf, prefix_4k_sha256, last_mtime_ns, last_size FROM " +
	                   QualifyWatermarksTable(catalog_name);
	auto result = conn.Query(sql);
	if (result->HasError()) {
		throw InvalidInputException("Failed to load file watermarks from catalog '%s' (run "
		                            "migrate_agent_trace_schema(scope := 'sync_state') first): %s",
		                            catalog_name, result->GetError());
	}

	unordered_map<string, FileWatermarkState> watermarks;
	while (auto chunk = result->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			FileWatermarkState wm;
			wm.file_key = chunk->GetValue(0, row).GetValue<string>();
			wm.harness = chunk->GetValue(1, row).GetValue<string>();
			wm.session_id = chunk->GetValue(2, row).GetValue<string>();
			wm.generation = chunk->GetValue(3, row).GetValue<int64_t>();
			wm.acked_offset = chunk->GetValue(4, row).GetValue<int64_t>();
			if (!chunk->GetValue(5, row).IsNull()) {
				wm.last_chunk_name = chunk->GetValue(5, row).GetValue<string>();
			}
			if (!chunk->GetValue(6, row).IsNull()) {
				wm.carry_over_buf = chunk->GetValue(6, row).GetValue<string>();
			}
			if (!chunk->GetValue(7, row).IsNull()) {
				wm.prefix_4k_sha256 = chunk->GetValue(7, row).GetValue<string>();
			}
			wm.last_mtime_ns = chunk->GetValue(8, row).GetValue<int64_t>();
			wm.last_size = chunk->GetValue(9, row).GetValue<int64_t>();
			watermarks[wm.file_key] = std::move(wm);
		}
	}
	return watermarks;
}

void UpsertWatermarks(Connection &conn, const string &catalog_name, const vector<FileWatermarkState> &watermarks) {
	if (watermarks.empty()) {
		return;
	}
	const string sql = "INSERT INTO " + QualifyWatermarksTable(catalog_name) +
	                   " (file_key, harness, session_id, generation, acked_offset, "
	                   "last_chunk_name, "
	                   "carry_over_buf, prefix_4k_sha256, last_mtime_ns, last_size, updated_at) "
	                   "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, now()) "
	                   "ON CONFLICT (file_key) DO UPDATE SET "
	                   "harness = excluded.harness, "
	                   "session_id = excluded.session_id, "
	                   "generation = excluded.generation, "
	                   "acked_offset = excluded.acked_offset, "
	                   "last_chunk_name = excluded.last_chunk_name, "
	                   "carry_over_buf = excluded.carry_over_buf, "
	                   "prefix_4k_sha256 = excluded.prefix_4k_sha256, "
	                   "last_mtime_ns = excluded.last_mtime_ns, "
	                   "last_size = excluded.last_size, "
	                   "updated_at = excluded.updated_at";

	auto stmt = conn.Prepare(sql);
	if (stmt->HasError()) {
		throw InvalidInputException("Failed to prepare file watermark upsert: %s", stmt->GetError());
	}

	for (const auto &wm : watermarks) {
		vector<Value> params;
		params.reserve(10);
		params.emplace_back(wm.file_key);
		params.emplace_back(wm.harness);
		params.emplace_back(wm.session_id);
		params.emplace_back(Value::BIGINT(wm.generation));
		params.emplace_back(Value::BIGINT(wm.acked_offset));
		params.emplace_back(wm.last_chunk_name.empty() ? Value(LogicalType::VARCHAR) : Value(wm.last_chunk_name));
		params.emplace_back(wm.carry_over_buf.empty() ? Value(LogicalType::VARCHAR) : Value(wm.carry_over_buf));
		params.emplace_back(wm.prefix_4k_sha256.empty() ? Value(LogicalType::VARCHAR) : Value(wm.prefix_4k_sha256));
		params.emplace_back(Value::BIGINT(wm.last_mtime_ns));
		params.emplace_back(Value::BIGINT(wm.last_size));

		auto res = stmt->Execute(params);
		if (res->HasError()) {
			throw InvalidInputException("Failed to upsert file watermark for '%s': %s", wm.file_key, res->GetError());
		}
	}
}

void ReadSingleFileDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
                         TraceDeltaBatch &batch) {
	auto handle = fs.OpenFile(stream.path, FileOpenFlags::FILE_FLAGS_READ);
	const int64_t file_size = fs.GetFileSize(*handle);
	const int64_t mtime_ns = GetMtimeNs(fs, *handle);

	if (existing && file_size == existing->last_size && mtime_ns == existing->last_mtime_ns &&
	    existing->acked_offset == file_size) {
		return;
	}

	const string prefix_buf = ReadFilePrefix(fs, *handle, TRACE_PREFIX_HASH_BYTES);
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
				if (prev_slice_hash != existing->prefix_4k_sha256) {
					rewritten = true;
				}
			}
		}
		if (rewritten) {
			generation = existing->generation + 1;
			start_offset = 0;
		} else {
			generation = existing->generation;
			start_offset = existing->acked_offset;
		}
	}

	const string delta_buf = ReadFileRange(fs, *handle, start_offset, file_size);
	size_t line_start = 0;
	for (size_t pos = 0; pos < delta_buf.size(); pos++) {
		if (delta_buf[pos] != '\n') {
			continue;
		}
		const size_t raw_len = pos - line_start + 1;
		size_t content_len = pos - line_start;
		if (content_len > 0 && delta_buf[line_start + content_len - 1] == '\r') {
			content_len--;
		}
		if (content_len > 0) {
			TraceDeltaLine delta;
			delta.file_key = stream.file_key;
			delta.harness = stream.harness;
			delta.session_id = stream.session_id;
			delta.generation = generation;
			delta.line_offset = start_offset + static_cast<int64_t>(line_start);
			delta.line_bytes = static_cast<int64_t>(raw_len);
			delta.line = delta_buf.substr(line_start, content_len);
			batch.lines.push_back(std::move(delta));
		}
		line_start = pos + 1;
	}

	FileWatermarkState next_wm;
	next_wm.file_key = stream.file_key;
	next_wm.harness = stream.harness;
	next_wm.session_id = stream.session_id;
	next_wm.generation = generation;
	next_wm.acked_offset = start_offset + static_cast<int64_t>(line_start);
	next_wm.prefix_4k_sha256 = current_prefix_hash;
	next_wm.last_mtime_ns = mtime_ns;
	next_wm.last_size = file_size;
	batch.updated_watermarks.push_back(std::move(next_wm));
}

void ReadChunkedStreamDelta(FileSystem &fs, const DiscoveredTraceStream &stream, const FileWatermarkState *existing,
                            TraceDeltaBatch &batch) {
	if (stream.chunk_files.empty()) {
		return;
	}

	const string first_chunk_path = fs.JoinPath(stream.path, stream.chunk_files.front());
	auto first_handle = fs.OpenFile(first_chunk_path, FileOpenFlags::FILE_FLAGS_READ);
	const string first_prefix_buf = ReadFilePrefix(fs, *first_handle, TRACE_PREFIX_HASH_BYTES);
	const string first_prefix_hash = ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(first_prefix_buf.data()),
	                                                  static_cast<idx_t>(first_prefix_buf.size()));

	int64_t generation = 1;
	size_t start_chunk_idx = 0;
	int64_t start_offset = 0;
	string carry_over;

	if (existing) {
		bool rewritten = false;
		auto it = std::find(stream.chunk_files.begin(), stream.chunk_files.end(), existing->last_chunk_name);
		if (it == stream.chunk_files.end()) {
			rewritten = true;
		} else {
			start_chunk_idx = static_cast<size_t>(it - stream.chunk_files.begin());
			const string resume_chunk_path = fs.JoinPath(stream.path, *it);
			auto resume_handle = fs.OpenFile(resume_chunk_path, FileOpenFlags::FILE_FLAGS_READ);
			const int64_t resume_size = fs.GetFileSize(*resume_handle);
			const int64_t resume_mtime_ns = GetMtimeNs(fs, *resume_handle);

			if (start_chunk_idx + 1 == stream.chunk_files.size() && resume_size == existing->last_size &&
			    resume_mtime_ns == existing->last_mtime_ns && existing->acked_offset == resume_size &&
			    existing->carry_over_buf.empty()) {
				return;
			}

			if (resume_size < existing->acked_offset) {
				rewritten = true;
			} else if (!existing->prefix_4k_sha256.empty()) {
				const idx_t check_len =
				    (start_chunk_idx == 0)
				        ? MinValue<idx_t>(static_cast<idx_t>(MaxValue<int64_t>(existing->last_size, 0)),
				                          TRACE_PREFIX_HASH_BYTES)
				        : static_cast<idx_t>(first_prefix_buf.size());
				if (first_prefix_buf.size() < check_len) {
					rewritten = true;
				} else {
					const string slice_hash =
					    ComputeSha256Hex(reinterpret_cast<const_data_ptr_t>(first_prefix_buf.data()), check_len);
					if (slice_hash != existing->prefix_4k_sha256) {
						rewritten = true;
					}
				}
			}
		}

		if (rewritten) {
			generation = existing->generation + 1;
			start_chunk_idx = 0;
			start_offset = 0;
			carry_over.clear();
		} else {
			generation = existing->generation;
			start_offset = existing->acked_offset;
			carry_over = existing->carry_over_buf;
		}
	}

	string final_chunk_name = stream.chunk_files[start_chunk_idx];
	int64_t final_acked_offset = start_offset;
	int64_t final_size = 0;
	int64_t final_mtime_ns = 0;

	for (size_t idx = start_chunk_idx; idx < stream.chunk_files.size(); idx++) {
		const string &chunk_name = stream.chunk_files[idx];
		const string chunk_path = fs.JoinPath(stream.path, chunk_name);
		auto handle = fs.OpenFile(chunk_path, FileOpenFlags::FILE_FLAGS_READ);
		const int64_t chunk_size = fs.GetFileSize(*handle);
		const int64_t chunk_mtime_ns = GetMtimeNs(fs, *handle);
		const int64_t read_from = (idx == start_chunk_idx) ? start_offset : 0;
		const bool has_next_chunk = (idx + 1 < stream.chunk_files.size());

		const string delta_buf = ReadFileRange(fs, *handle, read_from, chunk_size);
		size_t line_start = 0;
		for (size_t pos = 0; pos < delta_buf.size(); pos++) {
			if (delta_buf[pos] != '\n') {
				continue;
			}
			const size_t raw_chunk_len = pos - line_start + 1;
			string line_text;
			int64_t total_line_bytes = static_cast<int64_t>(raw_chunk_len);
			if (!carry_over.empty()) {
				total_line_bytes += static_cast<int64_t>(carry_over.size());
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
				delta.chunk_name = chunk_name;
				delta.line_offset = read_from + static_cast<int64_t>(line_start);
				delta.line_bytes = total_line_bytes;
				delta.line = std::move(line_text);
				batch.lines.push_back(std::move(delta));
			}
			line_start = pos + 1;
		}

		if (has_next_chunk) {
			if (line_start < delta_buf.size()) {
				carry_over.append(delta_buf.data() + line_start, delta_buf.size() - line_start);
			}
		} else {
			final_chunk_name = chunk_name;
			final_acked_offset = read_from + static_cast<int64_t>(line_start);
			final_size = chunk_size;
			final_mtime_ns = chunk_mtime_ns;
		}
	}

	FileWatermarkState next_wm;
	next_wm.file_key = stream.file_key;
	next_wm.harness = stream.harness;
	next_wm.session_id = stream.session_id;
	next_wm.generation = generation;
	next_wm.acked_offset = final_acked_offset;
	next_wm.last_chunk_name = std::move(final_chunk_name);
	next_wm.carry_over_buf = std::move(carry_over);
	next_wm.prefix_4k_sha256 = first_prefix_hash;
	next_wm.last_mtime_ns = final_mtime_ns;
	next_wm.last_size = final_size;
	batch.updated_watermarks.push_back(std::move(next_wm));
}

unique_ptr<FunctionData> BindReadDeltas(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<ReadDeltasBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "state_catalog") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("state_catalog must not be NULL");
			}
			auto catalog_name = StringValue::Get(parameter.second);
			if (IsBlank(catalog_name)) {
				throw InvalidInputException("state_catalog must not be empty");
			}
			data->state_catalog = Identifier(std::move(catalog_name));
		} else if (param_name == "root") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("root must not be NULL");
			}
			data->root = StringValue::Get(parameter.second);
			if (IsBlank(data->root)) {
				throw InvalidInputException("root must not be empty");
			}
		} else if (param_name == "harness") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("harness must not be NULL");
			}
			data->harness = StringValue::Get(parameter.second);
			if (IsBlank(data->harness)) {
				throw InvalidInputException("harness must not be empty");
			}
		} else if (param_name == "commit") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("commit must not be NULL");
			}
			data->commit_watermarks = BooleanValue::Get(parameter.second);
		}
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}

	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT,
	         LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::VARCHAR};
	names = {"file_key", "harness", "session_id", "generation", "chunk_name", "line_offset", "line_bytes", "line"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitReadDeltas(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ReadDeltasState>();
}

void ReadDeltasFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ReadDeltasState>();
	if (!state.initialized) {
		const auto &bind_data = input.bind_data->Cast<ReadDeltasBindData>();
		auto batch = ReadTraceDeltas(context, bind_data.state_catalog, bind_data.root, bind_data.harness,
		                             bind_data.commit_watermarks);
		state.lines = std::move(batch.lines);
		state.initialized = true;
	}
	if (state.offset >= state.lines.size()) {
		output.SetCardinality(0);
		return;
	}

	const idx_t count = MinValue<idx_t>(state.lines.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &delta = state.lines[state.offset + i];
		output.SetValue(0, i, Value(delta.file_key));
		output.SetValue(1, i, Value(delta.harness));
		output.SetValue(2, i, Value(delta.session_id));
		output.SetValue(3, i, Value::BIGINT(delta.generation));
		output.SetValue(4, i, delta.chunk_name.empty() ? Value(LogicalType::VARCHAR) : Value(delta.chunk_name));
		output.SetValue(5, i, Value::BIGINT(delta.line_offset));
		output.SetValue(6, i, Value::BIGINT(delta.line_bytes));
		output.SetValue(7, i, Value(delta.line));
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root,
                                const string &harness_filter, bool commit_watermarks) {
	if (commit_watermarks && !context.transaction.IsAutoCommit()) {
		throw InvalidInputException("read_agent_trace_deltas(commit := true) "
		                            "cannot run inside an explicit transaction");
	}
	const string resolved_catalog = ResolveCatalogName(context, state_catalog);
	const auto streams = DiscoverTraceStreams(context, root, harness_filter);
	auto &fs = FileSystem::GetFileSystem(context);

	auto conn = Connection::CreateInternal(context);
	if (commit_watermarks) {
		conn.BeginTransaction();
	}

	const auto existing_watermarks = LoadWatermarks(conn, resolved_catalog);
	TraceDeltaBatch batch;
	for (const auto &stream : streams) {
		const auto it = existing_watermarks.find(stream.file_key);
		const FileWatermarkState *existing = (it != existing_watermarks.end()) ? &it->second : nullptr;
		if (stream.is_chunked) {
			ReadChunkedStreamDelta(fs, stream, existing, batch);
		} else {
			ReadSingleFileDelta(fs, stream, existing, batch);
		}
	}

	if (commit_watermarks) {
		UpsertWatermarks(conn, resolved_catalog, batch.updated_watermarks);
		conn.Commit();
	}
	return batch;
}

void RegisterTraceDeltaReader(ExtensionLoader &loader) {
	TableFunction function("read_agent_trace_deltas", {}, ReadDeltasFunction, BindReadDeltas, InitReadDeltas);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("root", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
		options.Add("commit", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
