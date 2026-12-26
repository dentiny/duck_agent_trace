#include "trace_delta_reader.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "trace_discovery.hpp"
#include "trace_harness_factory.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {
namespace {

struct ReadDeltasBindData : public TableFunctionData {
	Identifier state_catalog;
	string root_dir;
	string harness;
	bool commit = false;
};

struct ReadDeltasState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<TraceDeltaLine> lines;
	idx_t offset = 0;
};

string QualifiedWatermarksTable(const Identifier &state_catalog) {
	return KeywordHelper::WriteOptionallyQuoted(state_catalog.GetIdentifierName()) +
	       ".agent_trace_state.file_watermarks";
}

unordered_map<string, FileWatermarkState> LoadFileWatermarks(ClientContext &context, const Identifier &state_catalog) {
	auto conn = Connection::CreateInternal(context);
	const string sql = "SELECT file_key, harness, session_id, generation, acked_offset, "
	                   "COALESCE(cursor_token, ''), COALESCE(prefix_4k_sha256, ''), last_mtime_ns, last_size "
	                   "FROM " +
	                   QualifiedWatermarksTable(state_catalog);

	auto result = conn.Query(sql);
	if (result->HasError()) {
		result->ThrowError();
	}

	unordered_map<string, FileWatermarkState> watermarks;
	while (auto chunk = result->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			FileWatermarkState wm;
			wm.file_key = StringValue::Get(chunk->GetValue(0, row));
			wm.harness = StringValue::Get(chunk->GetValue(1, row));
			wm.session_id = StringValue::Get(chunk->GetValue(2, row));
			wm.generation = BigIntValue::Get(chunk->GetValue(3, row));
			wm.acked_offset = BigIntValue::Get(chunk->GetValue(4, row));
			wm.cursor_token = StringValue::Get(chunk->GetValue(5, row));
			wm.prefix_4k_sha256 = StringValue::Get(chunk->GetValue(6, row));
			wm.last_mtime_ns = BigIntValue::Get(chunk->GetValue(7, row));
			wm.last_size = BigIntValue::Get(chunk->GetValue(8, row));
			watermarks[wm.file_key] = std::move(wm);
		}
	}
	return watermarks;
}

unique_ptr<FunctionData> BindReadDeltas(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<ReadDeltasBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(parameter.second, "state_catalog"));
		} else if (param_name == "root_dir") {
			data->root_dir = ParseNonBlankString(parameter.second, "root_dir");
		} else if (param_name == "harness") {
			data->harness = ParseNonBlankString(parameter.second, "harness");
		} else if (param_name == "commit") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("commit must not be NULL");
			}
			data->commit = BooleanValue::Get(parameter.second);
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
		auto batch =
		    ReadTraceDeltas(context, bind_data.state_catalog, bind_data.root_dir, bind_data.harness, bind_data.commit);
		state.lines = std::move(batch.lines);
		state.initialized = true;
	}
	const idx_t count = MinValue<idx_t>(state.lines.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &line = state.lines[state.offset + i];
		output.SetValue(0, i, Value(line.file_key));
		output.SetValue(1, i, Value(line.harness));
		output.SetValue(2, i, Value(line.session_id));
		output.SetValue(3, i, Value::BIGINT(line.generation));
		output.SetValue(4, i, Value::BIGINT(line.line_offset));
		output.SetValue(5, i, Value::BIGINT(line.line_bytes));
		output.SetValue(6, i, Value(line.line));
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

void CommitFileWatermarks(ClientContext &context, const Identifier &state_catalog,
                          const vector<FileWatermarkState> &watermarks) {
	if (watermarks.empty()) {
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw InvalidInputException(
		    "Committing file watermarks is not supported inside an explicit transaction; run in autocommit mode");
	}

	auto conn = Connection::CreateInternal(context);
	auto begin_res = conn.Query("BEGIN TRANSACTION");
	if (begin_res->HasError()) {
		begin_res->ThrowError();
	}

	const string upsert_sql = "INSERT INTO " + QualifiedWatermarksTable(state_catalog) +
	                          " (file_key, harness, session_id, generation, acked_offset, cursor_token, "
	                          "prefix_4k_sha256, last_mtime_ns, last_size, updated_at) "
	                          "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, now()) "
	                          "ON CONFLICT (file_key) DO UPDATE SET "
	                          "harness = EXCLUDED.harness, "
	                          "session_id = EXCLUDED.session_id, "
	                          "generation = EXCLUDED.generation, "
	                          "acked_offset = EXCLUDED.acked_offset, "
	                          "cursor_token = EXCLUDED.cursor_token, "
	                          "prefix_4k_sha256 = EXCLUDED.prefix_4k_sha256, "
	                          "last_mtime_ns = EXCLUDED.last_mtime_ns, "
	                          "last_size = EXCLUDED.last_size, "
	                          "updated_at = now()";

	auto stmt = conn.Prepare(upsert_sql);
	if (stmt->HasError()) {
		conn.Query("ROLLBACK");
		stmt->GetErrorObject().Throw();
	}

	for (const auto &wm : watermarks) {
		vector<Value> params;
		params.reserve(9);
		params.push_back(Value(wm.file_key));
		params.push_back(Value(wm.harness));
		params.push_back(Value(wm.session_id));
		params.push_back(Value::BIGINT(wm.generation));
		params.push_back(Value::BIGINT(wm.acked_offset));
		params.push_back(wm.cursor_token.empty() ? Value(LogicalType::VARCHAR) : Value(wm.cursor_token));
		params.push_back(wm.prefix_4k_sha256.empty() ? Value(LogicalType::VARCHAR) : Value(wm.prefix_4k_sha256));
		params.push_back(Value::BIGINT(wm.last_mtime_ns));
		params.push_back(Value::BIGINT(wm.last_size));

		auto exec_res = stmt->Execute(params);
		if (exec_res->HasError()) {
			conn.Query("ROLLBACK");
			exec_res->ThrowError();
		}
	}

	auto commit_res = conn.Query("COMMIT");
	if (commit_res->HasError()) {
		conn.Query("ROLLBACK");
		commit_res->ThrowError();
	}
}

TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root_dir,
                                const string &harness_filter, bool commit_watermarks) {
	if (commit_watermarks && !context.transaction.IsAutoCommit()) {
		throw InvalidInputException(
		    "read_agent_trace_deltas(commit := true) cannot run inside an explicit transaction");
	}

	auto &fs = FileSystem::GetFileSystem(context);
	const auto streams = DiscoverTraceStreams(context, root_dir, harness_filter);
	const auto existing_watermarks = LoadFileWatermarks(context, state_catalog);

	unordered_map<string, unique_ptr<TraceHarness>> harnesses;
	TraceDeltaBatch batch;
	for (const auto &stream : streams) {
		auto &harness = harnesses[stream.harness];
		if (!harness) {
			harness = TraceHarnessFactory::Create(stream.harness);
		}
		const auto it = existing_watermarks.find(stream.file_key);
		const FileWatermarkState *existing = (it != existing_watermarks.end()) ? &it->second : nullptr;
		harness->ReadDelta(fs, stream, existing, batch);
	}

	if (commit_watermarks) {
		CommitFileWatermarks(context, state_catalog, batch.updated_watermarks);
	}
	return batch;
}

void RegisterTraceDeltaReader(ExtensionLoader &loader) {
	TableFunction function("read_agent_trace_deltas", {}, ReadDeltasFunction, BindReadDeltas, InitReadDeltas);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("root_dir", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
		options.Add("commit", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
