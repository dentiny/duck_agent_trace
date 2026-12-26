#include "trace_discovery.hpp"

#include "agent_trace_ffi.h"
#include "duckdb/common/file_system.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "rust_ffi.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

namespace {

struct DiscoverBindData : public TableFunctionData {
	string root_dir;
	string harness;
};

struct DiscoverState : public GlobalTableFunctionState {
	bool initialized = false;
	DiscoverResultPtr result;
	idx_t offset = 0;
};

unique_ptr<FunctionData> BindDiscover(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                      vector<Identifier> &names) {
	auto data = make_uniq<DiscoverBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "root_dir") {
			data->root_dir = ParseNonBlankString(parameter.second, "root_dir");
		} else if (param_name == "harness") {
			data->harness = ParseNonBlankString(parameter.second, "harness");
		}
	}

	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::BIGINT};
	names = {"file_key", "harness", "session_id", "path", "size_bytes", "mtime_ns"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitDiscover(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<DiscoverState>();
}

void DiscoverFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<DiscoverState>();
	if (!state.initialized) {
		const auto &bind_data = input.bind_data->Cast<DiscoverBindData>();
		auto &fs = FileSystem::GetFileSystem(context);
		const string expanded_root = bind_data.root_dir.empty() ? "" : fs.ExpandPath(bind_data.root_dir);
		const string home_dir = fs.GetHomeDirectory();

		const AgentTraceDiscoverRequest req {ToFfiStr(expanded_root), ToFfiStr(bind_data.harness), ToFfiStr(home_dir)};
		AgentTraceDiscoverResult *raw_res = nullptr;
		char *err = nullptr;
		const int32_t rc = agent_trace_ffi_discover_streams(&req, &raw_res, &err);
		state.result.reset(raw_res);
		CheckFfiResult(rc, err);
		state.initialized = true;
	}

	const idx_t total = state.result ? state.result->len : 0;
	const idx_t count = MinValue<idx_t>(total - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &stream = state.result->items[state.offset + i];
		output.SetValue(0, i, FfiVarchar(stream.file_key));
		output.SetValue(1, i, FfiVarchar(stream.harness));
		output.SetValue(2, i, FfiVarchar(stream.session_id));
		output.SetValue(3, i, FfiVarchar(stream.path));
		output.SetValue(4, i, Value::BIGINT(static_cast<int64_t>(stream.size_bytes)));
		output.SetValue(5, i, Value::BIGINT(stream.mtime_ns));
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

void RegisterTraceDiscovery(ExtensionLoader &loader) {
	TableFunction function("discover_agent_trace_files", {}, DiscoverFunction, BindDiscover, InitDiscover);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("root_dir", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
