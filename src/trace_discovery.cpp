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
	vector<DiscoveredTraceStream> streams;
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
		state.streams = DiscoverTraceStreams(context, bind_data.root_dir, bind_data.harness);
		state.initialized = true;
	}
	const idx_t count = MinValue<idx_t>(state.streams.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &stream = state.streams[state.offset + i];
		output.SetValue(0, i, Value(stream.file_key));
		output.SetValue(1, i, Value(stream.harness));
		output.SetValue(2, i, Value(stream.session_id));
		output.SetValue(3, i, Value(stream.path));
		output.SetValue(4, i, Value::BIGINT(stream.size_bytes));
		output.SetValue(5, i, Value::BIGINT(stream.mtime_ns));
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

vector<DiscoveredTraceStream> DiscoverTraceStreams(ClientContext &context, const string &root_dir,
                                                   const string &harness_filter) {
	auto &fs = FileSystem::GetFileSystem(context);
	const string expanded_root = root_dir.empty() ? "" : fs.ExpandPath(root_dir);
	const string home_dir = fs.GetHomeDirectory();

	const AgentTraceDiscoverRequest req {ToFfiStr(expanded_root), ToFfiStr(harness_filter), ToFfiStr(home_dir)};
	AgentTraceDiscoverResult *raw_res = nullptr;
	char *err = nullptr;
	const int32_t rc = agent_trace_ffi_discover_streams(&req, &raw_res, &err);
	DiscoverResultPtr res(raw_res);
	CheckFfiResult(rc, err);

	vector<DiscoveredTraceStream> streams;
	if (res && res->items && res->len > 0) {
		streams.reserve(res->len);
		for (size_t i = 0; i < res->len; i++) {
			const auto &item = res->items[i];
			DiscoveredTraceStream stream;
			stream.file_key = FromFfiStr(item.file_key);
			stream.harness = FromFfiStr(item.harness);
			stream.session_id = FromFfiStr(item.session_id);
			stream.path = FromFfiStr(item.path);
			stream.size_bytes = static_cast<int64_t>(item.size_bytes);
			stream.mtime_ns = item.mtime_ns;
			streams.push_back(std::move(stream));
		}
	}
	return streams;
}

void RegisterTraceDiscovery(ExtensionLoader &loader) {
	TableFunction function("discover_agent_trace_files", {}, DiscoverFunction, BindDiscover, InitDiscover);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("root_dir", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
