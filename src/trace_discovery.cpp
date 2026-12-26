#include "trace_discovery.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <algorithm>
#include <cctype>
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

bool IsBlank(const string &input) {
	return std::all_of(input.begin(), input.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

unique_ptr<FunctionData> BindDiscover(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                      vector<Identifier> &names) {
	auto data = make_uniq<DiscoverBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "root_dir") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("root_dir must not be NULL");
			}
			data->root_dir = StringValue::Get(parameter.second);
			if (IsBlank(data->root_dir)) {
				throw InvalidInputException("root_dir must not be empty");
			}
		} else if (param_name == "harness") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("harness must not be NULL");
			}
			data->harness = StringValue::Get(parameter.second);
			if (IsBlank(data->harness)) {
				throw InvalidInputException("harness must not be empty");
			}
		}
	}

	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::VARCHAR};
	names = {"file_key", "harness", "session_id", "path", "size_bytes", "mtime_ns", "prefix_4k_sha256"};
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
	if (state.offset >= state.streams.size()) {
		output.SetCardinality(0);
		return;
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
		output.SetValue(6, i, Value(stream.prefix_4k_sha256));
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
		const TraceHarness *builtin = FindBuiltinTraceHarness(harness_filter);
		unique_ptr<TraceHarness> custom_harness;
		const TraceHarness *harness = builtin;
		if (!harness) {
			custom_harness = MakeGenericTraceHarness(harness_filter);
			harness = custom_harness.get();
		}

		string target_dir;
		bool default_layout = false;
		if (!root_dir.empty()) {
			target_dir = fs.CanonicalizePath(fs.ExpandPath(root_dir));
			if (!fs.DirectoryExists(target_dir)) {
				throw InvalidInputException("Trace root_dir '%s' does not exist", target_dir);
			}
		} else {
			target_dir = harness->DefaultRoot(fs, fs.GetHomeDirectory());
			if (target_dir.empty()) {
				throw InvalidInputException("root_dir parameter is required for custom harness '%s'", harness_filter);
			}
			if (!fs.DirectoryExists(target_dir)) {
				return streams;
			}
			default_layout = true;
		}
		harness->Discover(fs, target_dir, default_layout, streams);
	} else {
		string home_root;
		if (!root_dir.empty()) {
			home_root = fs.CanonicalizePath(fs.ExpandPath(root_dir));
			if (!fs.DirectoryExists(home_root)) {
				throw InvalidInputException("Trace root_dir '%s' does not exist", home_root);
			}
		} else {
			home_root = fs.GetHomeDirectory();
		}

		for (const auto &harness : GetBuiltinTraceHarnesses()) {
			const string subdir = harness->DefaultRoot(fs, home_root);
			if (subdir.empty() || !fs.DirectoryExists(subdir)) {
				continue;
			}
			harness->Discover(fs, subdir, true, streams);
		}
	}

	std::sort(streams.begin(), streams.end(), [](const DiscoveredTraceStream &a, const DiscoveredTraceStream &b) {
		if (a.harness != b.harness) {
			return a.harness < b.harness;
		}
		if (a.session_id != b.session_id) {
			return a.session_id < b.session_id;
		}
		return a.file_key < b.file_key;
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
