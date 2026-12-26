#include "trace_discovery.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "trace_harness_factory.hpp"
#include "trace_utils.hpp"

#include <algorithm>
#include <tuple>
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

string ParseNonBlankString(const Value &value, const char *name) {
	if (value.IsNull()) {
		throw InvalidInputException("%s must not be NULL", name);
	}
	auto result = StringValue::Get(value);
	if (IsBlankString(result)) {
		throw InvalidInputException("%s must not be empty", name);
	}
	return result;
}

string ResolveExistingDir(FileSystem &fs, const string &dir) {
	const string resolved = fs.CanonicalizePath(fs.ExpandPath(dir));
	if (!fs.DirectoryExists(resolved)) {
		throw InvalidInputException("Trace root_dir '%s' does not exist", resolved);
	}
	return resolved;
}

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
	vector<DiscoveredTraceStream> streams;

	if (!harness_filter.empty()) {
		auto harness = TraceHarnessFactory::Create(harness_filter);
		if (!root_dir.empty()) {
			harness->Discover(fs, ResolveExistingDir(fs, root_dir), false, streams);
		} else {
			const string target_dir = harness->DefaultRoot(fs, fs.GetHomeDirectory());
			if (target_dir.empty()) {
				throw InvalidInputException("root_dir parameter is required for custom harness '%s'", harness_filter);
			}
			if (fs.DirectoryExists(target_dir)) {
				harness->Discover(fs, target_dir, true, streams);
			}
		}
	} else {
		const string home_root = root_dir.empty() ? fs.GetHomeDirectory() : ResolveExistingDir(fs, root_dir);
		for (const auto &harness : TraceHarnessFactory::GetBuiltinHarnesses()) {
			const string subdir = harness->DefaultRoot(fs, home_root);
			if (!subdir.empty() && fs.DirectoryExists(subdir)) {
				harness->Discover(fs, subdir, true, streams);
			}
		}
	}

	std::sort(streams.begin(), streams.end(), [](const DiscoveredTraceStream &a, const DiscoveredTraceStream &b) {
		return std::tie(a.harness, a.session_id, a.file_key) < std::tie(b.harness, b.session_id, b.file_key);
	});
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
