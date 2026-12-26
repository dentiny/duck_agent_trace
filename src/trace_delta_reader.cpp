#include "trace_delta_reader.hpp"

#include "agent_trace_embedded_queries.hpp"
#include "agent_trace_ffi.h"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "rust_ffi.hpp"
#include "trace_utils.hpp"

#include <string_view>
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

class ScopedTransaction {
public:
	explicit ScopedTransaction(Connection &conn_p) : conn(conn_p) {
		conn.BeginTransaction();
	}
	~ScopedTransaction() {
		if (!committed && conn.HasActiveTransaction()) {
			conn.Rollback();
		}
	}
	ScopedTransaction(const ScopedTransaction &) = delete;
	ScopedTransaction &operator=(const ScopedTransaction &) = delete;

	void Commit() {
		conn.Commit();
		committed = true;
	}

private:
	Connection &conn;
	bool committed = false;
};

string RenderCatalogSql(std::string_view sql_template, const Identifier &catalog) {
	return StringUtil::Replace(string(sql_template), "{{catalog}}",
	                           KeywordHelper::WriteOptionallyQuoted(catalog.GetIdentifierName()));
}

vector<FileWatermarkState> LoadFileWatermarks(ClientContext &context, const Identifier &state_catalog) {
	auto conn = Connection::CreateInternal(context);
	auto result = conn.Query(RenderCatalogSql(AGENT_TRACE_SQL_LOAD_FILE_WATERMARKS, state_catalog));
	if (result->HasError()) {
		result->ThrowError();
	}

	vector<FileWatermarkState> watermarks;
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
			watermarks.push_back(std::move(wm));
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
	ScopedTransaction tx(conn);

	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_UPSERT_FILE_WATERMARK, state_catalog));
	if (stmt->HasError()) {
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
			exec_res->ThrowError();
		}
	}

	tx.Commit();
}

TraceDeltaBatch ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root_dir,
                                const string &harness_filter, bool commit_watermarks) {
	if (commit_watermarks && !context.transaction.IsAutoCommit()) {
		throw InvalidInputException(
		    "read_agent_trace_deltas(commit := true) cannot run inside an explicit transaction");
	}

	auto &fs = FileSystem::GetFileSystem(context);
	const string expanded_root = root_dir.empty() ? "" : fs.ExpandPath(root_dir);
	const string home_dir = fs.GetHomeDirectory();
	const auto existing_watermarks = LoadFileWatermarks(context, state_catalog);

	vector<AgentTraceWatermark> ffi_wms;
	ffi_wms.reserve(existing_watermarks.size());
	for (const auto &wm : existing_watermarks) {
		ffi_wms.push_back(AgentTraceWatermark {
		    ToFfiStr(wm.file_key),
		    ToFfiStr(wm.harness),
		    ToFfiStr(wm.session_id),
		    static_cast<uint64_t>(wm.generation),
		    static_cast<uint64_t>(wm.acked_offset),
		    ToFfiStr(wm.cursor_token),
		    ToFfiStr(wm.prefix_4k_sha256),
		    wm.last_mtime_ns,
		    static_cast<uint64_t>(wm.last_size),
		});
	}

	const AgentTraceReadDeltasRequest req {
	    ToFfiStr(expanded_root),
	    ToFfiStr(harness_filter),
	    ToFfiStr(home_dir),
	    ffi_wms.empty() ? nullptr : ffi_wms.data(),
	    ffi_wms.size(),
	    AgentTraceOptU64 {false, 0},
	    AgentTraceOptU64 {false, 0},
	};
	AgentTraceReadDeltasResult *raw_res = nullptr;
	char *err = nullptr;
	const int32_t rc = agent_trace_ffi_read_deltas(&req, &raw_res, &err);
	ReadDeltasResultPtr res(raw_res);
	CheckFfiResult(rc, err);

	TraceDeltaBatch batch;
	if (res && res->lines && res->lines_len > 0) {
		batch.lines.reserve(res->lines_len);
		for (size_t i = 0; i < res->lines_len; i++) {
			const auto &item = res->lines[i];
			TraceDeltaLine line;
			line.file_key = FromFfiStr(item.file_key);
			line.harness = FromFfiStr(item.harness);
			line.session_id = FromFfiStr(item.session_id);
			line.generation = static_cast<int64_t>(item.generation);
			line.line_offset = static_cast<int64_t>(item.line_offset);
			line.line_bytes = static_cast<int64_t>(item.line_bytes);
			line.line = FromFfiStr(item.line);
			batch.lines.push_back(std::move(line));
		}
	}

	if (res && res->updated_watermarks && res->updated_watermarks_len > 0) {
		batch.updated_watermarks.reserve(res->updated_watermarks_len);
		for (size_t i = 0; i < res->updated_watermarks_len; i++) {
			const auto &item = res->updated_watermarks[i];
			FileWatermarkState wm;
			wm.file_key = FromFfiStr(item.file_key);
			wm.harness = FromFfiStr(item.harness);
			wm.session_id = FromFfiStr(item.session_id);
			wm.generation = static_cast<int64_t>(item.generation);
			wm.acked_offset = static_cast<int64_t>(item.acked_offset);
			wm.cursor_token = FromFfiStr(item.cursor_token);
			wm.prefix_4k_sha256 = FromFfiStr(item.prefix_4k_sha256);
			wm.last_mtime_ns = item.last_mtime_ns;
			wm.last_size = static_cast<int64_t>(item.last_size);
			batch.updated_watermarks.push_back(std::move(wm));
		}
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
