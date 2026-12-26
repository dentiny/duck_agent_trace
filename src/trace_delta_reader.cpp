#include "trace_delta_reader.hpp"

#include "agent_trace_ffi.h"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "scoped_transaction.hpp"
#include "trace_state_store.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

namespace {

struct ReadDeltasBindData : public TableFunctionData {
	Identifier state_catalog;
	string subscription = DEFAULT_SUBSCRIPTION_NAME;
	string root_dir;
	string harness;
	bool commit = false;
};

struct ReadDeltasState : public GlobalTableFunctionState {
	bool initialized = false;
	ReadDeltasResultPtr result;
	idx_t offset = 0;
};

unique_ptr<FunctionData> BindReadDeltas(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<ReadDeltasBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(parameter.second, "state_catalog"));
		} else if (param_name == "subscription") {
			data->subscription = ParseNonBlankString(parameter.second, "subscription");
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
		state.result = ReadTraceDeltas(context, bind_data.state_catalog, bind_data.root_dir, bind_data.harness,
		                               bind_data.commit, bind_data.subscription);
		state.initialized = true;
	}
	const idx_t total = state.result ? state.result->lines_len : 0;
	const idx_t count = MinValue<idx_t>(total - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &line = state.result->lines[state.offset + i];
		output.data[0].Append(FfiVarchar(line.file_key));
		output.data[1].Append(FfiVarchar(line.harness));
		output.data[2].Append(FfiVarchar(line.session_id));
		output.data[3].Append(Value::BIGINT(static_cast<int64_t>(line.generation)));
		output.data[4].Append(Value::BIGINT(static_cast<int64_t>(line.line_offset)));
		output.data[5].Append(Value::BIGINT(static_cast<int64_t>(line.line_bytes)));
		output.data[6].Append(FfiVarchar(line.line));
	}
	state.offset += count;
	output.CheckCardinality(count);
}

} // namespace

ReadDeltasResultPtr ReadTraceDeltas(ClientContext &context, const Identifier &state_catalog, const string &root_dir,
                                    const string &harness_filter, bool commit_watermarks,
                                    const string &subscription_name) {
	if (commit_watermarks && !context.transaction.IsAutoCommit()) {
		throw InvalidInputException(
		    "read_agent_trace_deltas(commit := true) cannot run inside an explicit transaction");
	}

	auto &fs = FileSystem::GetFileSystem(context);
	const string expanded_root = root_dir.empty() ? "" : fs.ExpandPath(root_dir);
	const string home_dir = fs.GetHomeDirectory();

	vector<StoredWatermark> existing;
	{
		auto conn = Connection::CreateInternal(context);
		existing = LoadFileWatermarks(conn, state_catalog, subscription_name);
	}
	const auto ffi_wms = ToFfiWatermarks(existing);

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

	if (commit_watermarks && res && res->updated_watermarks_len > 0) {
		auto conn = Connection::CreateInternal(context);
		ScopedTransaction tx(conn);
		UpsertFileWatermarks(conn, state_catalog, subscription_name, res->updated_watermarks,
		                     res->updated_watermarks_len);
		tx.Commit();
	}
	return res;
}

void RegisterTraceDeltaReader(ExtensionLoader &loader) {
	TableFunction function("read_agent_trace_deltas", {}, ReadDeltasFunction, BindReadDeltas, InitReadDeltas);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("subscription", LogicalType::VARCHAR);
		options.Add("root_dir", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
		options.Add("commit", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
