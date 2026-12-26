#include "trace_delta_reader.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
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

unordered_map<string, FileWatermarkState> LoadWatermarks(Connection &conn, const string &catalog_name) {
	const string sql = "SELECT file_key, harness, session_id, generation, acked_offset, "
	                   "cursor_token, prefix_4k_sha256, last_mtime_ns, last_size FROM " +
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
				wm.cursor_token = chunk->GetValue(5, row).GetValue<string>();
			}
			if (!chunk->GetValue(6, row).IsNull()) {
				wm.prefix_4k_sha256 = chunk->GetValue(6, row).GetValue<string>();
			}
			wm.last_mtime_ns = chunk->GetValue(7, row).GetValue<int64_t>();
			wm.last_size = chunk->GetValue(8, row).GetValue<int64_t>();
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
	                   "cursor_token, prefix_4k_sha256, last_mtime_ns, last_size, updated_at) "
	                   "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, now()) "
	                   "ON CONFLICT (file_key) DO UPDATE SET "
	                   "harness = excluded.harness, "
	                   "session_id = excluded.session_id, "
	                   "generation = excluded.generation, "
	                   "acked_offset = excluded.acked_offset, "
	                   "cursor_token = excluded.cursor_token, "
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
		params.reserve(9);
		params.emplace_back(wm.file_key);
		params.emplace_back(wm.harness);
		params.emplace_back(wm.session_id);
		params.emplace_back(Value::BIGINT(wm.generation));
		params.emplace_back(Value::BIGINT(wm.acked_offset));
		params.emplace_back(wm.cursor_token.empty() ? Value(LogicalType::VARCHAR) : Value(wm.cursor_token));
		params.emplace_back(wm.prefix_4k_sha256.empty() ? Value(LogicalType::VARCHAR) : Value(wm.prefix_4k_sha256));
		params.emplace_back(Value::BIGINT(wm.last_mtime_ns));
		params.emplace_back(Value::BIGINT(wm.last_size));

		auto res = stmt->Execute(params);
		if (res->HasError()) {
			throw InvalidInputException("Failed to upsert file watermark for '%s': %s", wm.file_key, res->GetError());
		}
	}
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
	         LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::VARCHAR};
	names = {"file_key", "harness", "session_id", "generation", "line_offset", "line_bytes", "line"};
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
		output.SetValue(4, i, Value::BIGINT(delta.line_offset));
		output.SetValue(5, i, Value::BIGINT(delta.line_bytes));
		output.SetValue(6, i, Value(delta.line));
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
	unordered_map<string, unique_ptr<TraceHarness>> custom_harnesses;
	for (const auto &stream : streams) {
		const TraceHarness *harness = FindBuiltinTraceHarness(stream.harness);
		if (!harness) {
			auto &custom = custom_harnesses[stream.harness];
			if (!custom) {
				custom = MakeGenericTraceHarness(stream.harness);
			}
			harness = custom.get();
		}
		const auto it = existing_watermarks.find(stream.file_key);
		const FileWatermarkState *existing = (it != existing_watermarks.end()) ? &it->second : nullptr;
		harness->ReadDelta(fs, stream, existing, batch);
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
