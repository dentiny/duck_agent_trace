#include "trace_ui.hpp"

#include "agent_trace_ffi.h"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "rust_ffi.hpp"
#include "schema_migration.hpp"
#include "secret_resolver.hpp"
#include "trace_subscription.hpp"
#include "trace_utils.hpp"

#include <cstdint>
#include <utility>

namespace duckdb {

namespace {

constexpr const char *UI_CACHE_KEY = "agent_trace_ui_manager";
constexpr uint16_t DEFAULT_UI_PORT = 4215;

Value CurrentTimestampTz() {
	return Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
}

Value NullableVarchar(const string &val) {
	return val.empty() ? Value(LogicalType::VARCHAR) : Value(val);
}

string ExpandLocalPathIfNeeded(ClientContext &context, const string &uri) {
	if (uri.empty() || StringUtil::Contains(uri, "://")) {
		return uri;
	}
	return FileSystem::GetFileSystem(context).ExpandPath(uri);
}

string FormatUiUrl(const string &host, uint16_t port) {
	const string display_host = (host == "0.0.0.0" || host == "::") ? "127.0.0.1" : host;
	if (StringUtil::Contains(display_host, ":")) {
		return StringUtil::Format("http://[%s]:%u", display_host, port);
	}
	return StringUtil::Format("http://%s:%u", display_host, port);
}

struct UiDatasetInput {
	string name;
	string lance_uri;
	string harness;
	string filepath;
	vector<LanceStorageOption> storage_options;
};

struct UiStatusSnapshot {
	bool running = false;
	string url;
	string host;
	uint16_t port = 0;
	uint64_t dataset_count = 0;
	Value started_at = Value(LogicalType::TIMESTAMP_TZ);
};

struct UiStopSnapshot {
	bool was_running = false;
	string url;
};

class TraceUiManager : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "agent_trace_ui_manager";
	}

	string GetObjectType() override {
		return ObjectType();
	}

	optional_idx GetEstimatedCacheMemory() const override {
		// Non-evictable entry tied to the DatabaseInstance lifetime.
		return optional_idx();
	}

	~TraceUiManager() override {
		Stop();
	}

	UiStatusSnapshot Start(const string &bind_host, uint16_t requested_port, const vector<UiDatasetInput> &datasets)
	    DUCKDB_EXCLUDES(mu) {
		void *old_handle = nullptr;
		{
			annotated_lock_guard<annotated_mutex> lock(mu);
			if (server_handle) {
				old_handle = server_handle;
				server_handle = nullptr;
				running = false;
			}
		}
		if (old_handle) {
			agent_trace_ffi_ui_stop(old_handle);
		}

		// Build backing KV vectors first so raw pointers stay valid for the FFI call.
		vector<vector<AgentTraceKV>> kv_backing;
		kv_backing.reserve(datasets.size());
		vector<AgentTraceUiDatasetTarget> ffi_datasets;
		ffi_datasets.reserve(datasets.size());
		for (const auto &ds : datasets) {
			vector<AgentTraceKV> kvs;
			kvs.reserve(ds.storage_options.size());
			for (const auto &opt : ds.storage_options) {
				kvs.push_back(AgentTraceKV {ToFfiStr(opt.key), ToFfiStr(opt.value)});
			}
			kv_backing.push_back(std::move(kvs));
			const auto &stored_kvs = kv_backing.back();
			ffi_datasets.push_back(AgentTraceUiDatasetTarget {
			    ToFfiStr(ds.name),
			    ToFfiStr(ds.lance_uri),
			    ToFfiStr(ds.harness),
			    ToFfiStr(ds.filepath),
			    stored_kvs.empty() ? nullptr : stored_kvs.data(),
			    stored_kvs.size(),
			});
		}

		AgentTraceUiStartRequest req {};
		req.host = ToFfiStr(bind_host);
		req.port = requested_port;
		req.datasets = ffi_datasets.empty() ? nullptr : ffi_datasets.data();
		req.datasets_len = ffi_datasets.size();

		AgentTraceUiStartResult result {};
		char *err = nullptr;
		CheckFfiResult(agent_trace_ffi_ui_start(&req, &result, &err), err);

		const string bound_url = FormatUiUrl(bind_host, result.bound_port);
		const Value started = CurrentTimestampTz();

		annotated_lock_guard<annotated_mutex> lock(mu);
		server_handle = result.handle;
		running = true;
		host = bind_host;
		port = result.bound_port;
		url = bound_url;
		dataset_count = datasets.size();
		started_at = started;
		return UiStatusSnapshot {running, url, host, port, dataset_count, started_at};
	}

	UiStopSnapshot Stop() DUCKDB_EXCLUDES(mu) {
		void *handle_to_stop = nullptr;
		UiStopSnapshot snap;
		{
			annotated_lock_guard<annotated_mutex> lock(mu);
			snap.was_running = running;
			snap.url = url;
			handle_to_stop = server_handle;
			server_handle = nullptr;
			running = false;
			port = 0;
			dataset_count = 0;
			url.clear();
			host.clear();
			started_at = Value(LogicalType::TIMESTAMP_TZ);
		}
		if (handle_to_stop) {
			agent_trace_ffi_ui_stop(handle_to_stop);
		}
		return snap;
	}

	UiStatusSnapshot Status() DUCKDB_EXCLUDES(mu) {
		annotated_lock_guard<annotated_mutex> lock(mu);
		return UiStatusSnapshot {running, url, host, port, dataset_count, started_at};
	}

private:
	annotated_mutex mu;
	void *server_handle DUCKDB_GUARDED_BY(mu) = nullptr;
	bool running DUCKDB_GUARDED_BY(mu) = false;
	string host DUCKDB_GUARDED_BY(mu);
	uint16_t port DUCKDB_GUARDED_BY(mu) = 0;
	string url DUCKDB_GUARDED_BY(mu);
	uint64_t dataset_count DUCKDB_GUARDED_BY(mu) = 0;
	Value started_at DUCKDB_GUARDED_BY(mu) = Value(LogicalType::TIMESTAMP_TZ);
};

shared_ptr<TraceUiManager> GetUiManager(ClientContext &context) {
	auto &db = DatabaseInstance::GetDatabase(context);
	return db.GetObjectCache().GetOrCreate<TraceUiManager>(UI_CACHE_KEY);
}

struct OneShotState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<GlobalTableFunctionState> InitOneShot(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<OneShotState>();
}

void AppendStatusRow(DataChunk &output, const UiStatusSnapshot &snap) {
	output.data[0].Append(Value::BOOLEAN(snap.running));
	output.data[1].Append(NullableVarchar(snap.url));
	output.data[2].Append(NullableVarchar(snap.host));
	output.data[3].Append(snap.running ? Value::INTEGER(static_cast<int32_t>(snap.port)) : Value(LogicalType::INTEGER));
	output.data[4].Append(Value::BIGINT(static_cast<int64_t>(snap.dataset_count)));
	output.data[5].Append(snap.started_at);
	output.CheckCardinality(1);
}

// --- agent_trace_ui_start ---

struct UiStartBindData : public TableFunctionData {
	Identifier state_catalog;
	string subscription_filter;
	string lance_uri;
	string host = "127.0.0.1";
	uint16_t port = DEFAULT_UI_PORT;
};

unique_ptr<FunctionData> BindUiStart(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	auto data = make_uniq<UiStartBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "subscription") {
			data->subscription_filter = ParseOptionalNonBlankString(val, "subscription");
		} else if (param_name == "lance_uri") {
			data->lance_uri = ParseOptionalNonBlankString(val, "lance_uri");
		} else if (param_name == "host") {
			data->host = ParseNonBlankString(val, "host");
		} else if (param_name == "port") {
			if (val.IsNull()) {
				throw InvalidInputException("port must not be NULL");
			}
			const auto parsed = IntegerValue::Get(val);
			if (parsed < 0 || parsed > 65535) {
				throw InvalidInputException("port must be between 0 and 65535");
			}
			data->port = static_cast<uint16_t>(parsed);
		}
	}
	if (!data->lance_uri.empty() && !data->subscription_filter.empty()) {
		throw InvalidInputException("agent_trace_ui_start accepts either 'lance_uri' or 'subscription', not both");
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	types = {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::INTEGER, LogicalType::BIGINT,  LogicalType::TIMESTAMP_TZ};
	names = {"running", "url", "host", "port", "dataset_count", "started_at"};
	return std::move(data);
}

void UiStartFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto &bind_data = input.bind_data->Cast<UiStartBindData>();
	vector<UiDatasetInput> datasets;

	if (!bind_data.lance_uri.empty()) {
		UiDatasetInput ds;
		ds.lance_uri = ExpandLocalPathIfNeeded(context, bind_data.lance_uri);
		ds.name = ds.lance_uri;
		ds.storage_options = ResolveLanceStorageOptions(context, ds.lance_uri);
		datasets.push_back(std::move(ds));
	} else {
		MigrateAgentTraceSchema(context, bind_data.state_catalog, AgentTraceSchemaScope::SYNC_STATE);
		const auto subs = LoadSubscriptions(context, bind_data.state_catalog, bind_data.subscription_filter);
		if (subs.empty()) {
			if (!bind_data.subscription_filter.empty()) {
				throw InvalidInputException("Subscription '%s' does not exist", bind_data.subscription_filter);
			}
			throw InvalidInputException(
			    "No agent_trace subscriptions registered in catalog '%s'. Pass lance_uri := '...' or call "
			    "agent_trace_subscribe() first.",
			    bind_data.state_catalog.GetIdentifierName());
		}
		datasets.reserve(subs.size());
		for (const auto &sub : subs) {
			UiDatasetInput ds;
			ds.name = sub.name;
			ds.lance_uri = ExpandLocalPathIfNeeded(context, sub.lance.uri);
			ds.harness = sub.source.harness;
			ds.filepath = sub.source.filepath;
			ds.storage_options = ResolveLanceStorageOptions(context, ds.lance_uri);
			datasets.push_back(std::move(ds));
		}
	}

	const auto snap = GetUiManager(context)->Start(bind_data.host, bind_data.port, datasets);
	AppendStatusRow(output, snap);
	state.done = true;
}

// --- agent_trace_ui_stop ---

unique_ptr<FunctionData> BindUiStop(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	types = {LogicalType::BOOLEAN, LogicalType::VARCHAR};
	names = {"was_running", "url"};
	return nullptr;
}

void UiStopFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto snap = GetUiManager(context)->Stop();
	output.data[0].Append(Value::BOOLEAN(snap.was_running));
	output.data[1].Append(NullableVarchar(snap.url));
	output.CheckCardinality(1);
	state.done = true;
}

// --- agent_trace_ui_status ---

unique_ptr<FunctionData> BindUiStatus(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                      vector<Identifier> &names) {
	types = {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::INTEGER, LogicalType::BIGINT,  LogicalType::TIMESTAMP_TZ};
	names = {"running", "url", "host", "port", "dataset_count", "started_at"};
	return nullptr;
}

void UiStatusFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto snap = GetUiManager(context)->Status();
	AppendStatusRow(output, snap);
	state.done = true;
}

} // namespace

void RegisterTraceUi(ExtensionLoader &loader) {
	TableFunction start_fn("agent_trace_ui_start", {}, UiStartFunction, BindUiStart, InitOneShot);
	start_fn.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("subscription", LogicalType::VARCHAR);
		options.Add("lance_uri", LogicalType::VARCHAR);
		options.Add("host", LogicalType::VARCHAR);
		options.Add("port", LogicalType::INTEGER);
	});
	loader.RegisterFunction(start_fn);

	TableFunction stop_fn("agent_trace_ui_stop", {}, UiStopFunction, BindUiStop, InitOneShot);
	loader.RegisterFunction(stop_fn);

	TableFunction status_fn("agent_trace_ui_status", {}, UiStatusFunction, BindUiStatus, InitOneShot);
	loader.RegisterFunction(status_fn);
}

} // namespace duckdb
