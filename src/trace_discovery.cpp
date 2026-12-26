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

using namespace duckdb_yyjson; // NOLINT(google-build-using-namespace)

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

	YyJsonMutDoc req_doc(yyjson_mut_doc_new(nullptr));
	yyjson_mut_val *root = yyjson_mut_obj(req_doc.get());
	JsonAddOptString(req_doc.get(), root, "root_dir", expanded_root);
	JsonAddOptString(req_doc.get(), root, "harness", harness_filter);
	JsonAddOptString(req_doc.get(), root, "home_dir", home_dir);
	yyjson_mut_doc_set_root(req_doc.get(), root);

	yyjson_val *ok = nullptr;
	auto resp_doc = CallRustFfi(agent_trace_ffi_discover_streams, WriteJsonMutDoc(req_doc.get()), ok);

	vector<DiscoveredTraceStream> streams;
	yyjson_val *arr = yyjson_obj_get(ok, "streams");
	if (arr && yyjson_is_arr(arr)) {
		streams.reserve(yyjson_arr_size(arr));
		size_t idx = 0;
		size_t max = 0;
		yyjson_val *item = nullptr;
		yyjson_arr_foreach(arr, idx, max, item) {
			DiscoveredTraceStream stream;
			stream.file_key = JsonGetString(item, "file_key");
			stream.harness = JsonGetString(item, "harness");
			stream.session_id = JsonGetString(item, "session_id");
			stream.path = JsonGetString(item, "path");
			stream.size_bytes = JsonGetInt64(item, "size_bytes");
			stream.mtime_ns = JsonGetInt64(item, "mtime_ns");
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
