#include "trace_sync.hpp"

#include "agent_trace_ffi.h"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "rust_ffi.hpp"
#include "scoped_transaction.hpp"
#include "secret_resolver.hpp"
#include "trace_state_store.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

namespace {

string ExpandLocalPathIfNeeded(ClientContext &context, const string &uri) {
	if (uri.empty() || StringUtil::Contains(uri, "://")) {
		return uri;
	}
	return FileSystem::GetFileSystem(context).ExpandPath(uri);
}

vector<AgentTraceKV> ToFfiKVs(const vector<LanceStorageOption> &opts) {
	vector<AgentTraceKV> kvs;
	kvs.reserve(opts.size());
	for (const auto &entry : opts) {
		kvs.push_back(AgentTraceKV {ToFfiStr(entry.key), ToFfiStr(entry.value)});
	}
	return kvs;
}

struct LanceTargetBindData : public TableFunctionData {
	Identifier state_catalog;
	string lance_uri;
	string subscription;
	std::optional<uint64_t> target_rows_per_fragment;
};

struct OneShotState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<GlobalTableFunctionState> InitOneShot(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<OneShotState>();
}

unique_ptr<LanceTargetBindData> ParseLanceTargetBind(ClientContext &context, const TableFunctionBindInput &input,
                                                     const char *fn_name, bool allow_target_rows) {
	auto data = make_uniq<LanceTargetBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "lance_uri") {
			data->lance_uri = ParseOptionalNonBlankString(val, "lance_uri");
		} else if (param_name == "subscription") {
			data->subscription = ParseOptionalNonBlankString(val, "subscription");
		} else if (allow_target_rows && param_name == "target_rows_per_fragment" && !val.IsNull()) {
			const auto parsed = BigIntValue::Get(val);
			if (parsed <= 0) {
				throw InvalidInputException("target_rows_per_fragment must be > 0");
			}
			data->target_rows_per_fragment = static_cast<uint64_t>(parsed);
		}
	}
	if (data->lance_uri.empty() == data->subscription.empty()) {
		throw InvalidInputException("%s requires exactly one of 'lance_uri' or 'subscription'", fn_name);
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	return data;
}

string ResolveTargetUri(ClientContext &context, const LanceTargetBindData &bind_data) {
	if (!bind_data.lance_uri.empty()) {
		return ExpandLocalPathIfNeeded(context, bind_data.lance_uri);
	}
	const auto subs = LoadSubscriptions(context, bind_data.state_catalog, bind_data.subscription);
	if (subs.empty()) {
		throw InvalidInputException("Subscription '%s' does not exist", bind_data.subscription);
	}
	return ExpandLocalPathIfNeeded(context, subs[0].lance.uri);
}

// --- agent_trace_sync_once ---

struct SyncOnceBindData : public TableFunctionData {
	Identifier state_catalog;
	string subscription_filter;
};

struct SyncOnceState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<TraceSyncOutcome> outcomes;
	idx_t offset = 0;
};

unique_ptr<FunctionData> BindSyncOnce(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                      vector<Identifier> &names) {
	auto data = make_uniq<SyncOnceBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "subscription") {
			data->subscription_filter = ParseOptionalNonBlankString(val, "subscription");
		}
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}

	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::BIGINT,
	         LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BOOLEAN};
	names = {"subscription",    "lance_uri",        "lines_read",    "steps_normalized",
	         "malformed_lines", "segments_written", "lance_version", "compacted"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitSyncOnce(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SyncOnceState>();
}

void SyncOnceFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SyncOnceState>();
	if (!state.initialized) {
		if (!context.transaction.IsAutoCommit()) {
			throw InvalidInputException("agent_trace_sync_once cannot run inside an explicit transaction");
		}
		const auto &bind_data = input.bind_data->Cast<SyncOnceBindData>();
		const auto subs = LoadSubscriptions(context, bind_data.state_catalog, bind_data.subscription_filter);
		if (!bind_data.subscription_filter.empty() && subs.empty()) {
			throw InvalidInputException("Subscription '%s' does not exist", bind_data.subscription_filter);
		}
		state.outcomes.reserve(subs.size());
		for (const auto &sub : subs) {
			state.outcomes.push_back(SyncSubscriptionOnce(context, bind_data.state_catalog, sub));
		}
		state.initialized = true;
	}

	const idx_t count = MinValue<idx_t>(state.outcomes.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &o = state.outcomes[state.offset + i];
		output.data[0].Append(Value(o.subscription));
		output.data[1].Append(Value(o.lance_uri));
		output.data[2].Append(Value::BIGINT(static_cast<int64_t>(o.lines_read)));
		output.data[3].Append(Value::BIGINT(static_cast<int64_t>(o.steps_normalized)));
		output.data[4].Append(Value::BIGINT(static_cast<int64_t>(o.malformed_lines)));
		output.data[5].Append(Value::BIGINT(static_cast<int64_t>(o.segments_written)));
		output.data[6].Append(o.lance_version ? Value::BIGINT(static_cast<int64_t>(*o.lance_version))
		                                      : Value(LogicalType::BIGINT));
		output.data[7].Append(Value::BOOLEAN(o.compacted));
	}
	state.offset += count;
	output.CheckCardinality(count);
}

// --- agent_trace_dataset_stats ---

unique_ptr<FunctionData> BindDatasetStats(ClientContext &context, TableFunctionBindInput &input,
                                          vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = ParseLanceTargetBind(context, input, "agent_trace_dataset_stats", false);
	types = {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
	names = {"lance_uri", "exists", "lance_version", "row_count", "fragment_count"};
	return std::move(data);
}

void DatasetStatsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto &bind_data = input.bind_data->Cast<LanceTargetBindData>();
	const string uri = ResolveTargetUri(context, bind_data);
	const auto storage_opts = ResolveLanceStorageOptions(context, uri);
	const auto ffi_kvs = ToFfiKVs(storage_opts);

	const AgentTraceLanceTargetRequest req {
	    ToFfiStr(uri),
	    ffi_kvs.empty() ? nullptr : ffi_kvs.data(),
	    ffi_kvs.size(),
	};
	AgentTraceDatasetStats stats {};
	char *err = nullptr;
	CheckFfiResult(agent_trace_ffi_dataset_stats(&req, &stats, &err), err);

	output.data[0].Append(Value(uri));
	output.data[1].Append(Value::BOOLEAN(stats.exists));
	output.data[2].Append(stats.exists ? Value::BIGINT(static_cast<int64_t>(stats.lance_version))
	                                   : Value(LogicalType::BIGINT));
	output.data[3].Append(Value::BIGINT(static_cast<int64_t>(stats.row_count)));
	output.data[4].Append(Value::BIGINT(static_cast<int64_t>(stats.fragment_count)));
	output.CheckCardinality(1);
	state.done = true;
}

// --- agent_trace_compact ---

unique_ptr<FunctionData> BindCompact(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	auto data = ParseLanceTargetBind(context, input, "agent_trace_compact", true);
	types = {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT,
	         LogicalType::BIGINT,  LogicalType::BIGINT, LogicalType::BIGINT};
	names = {"lance_uri", "fragments_removed", "fragments_added", "files_removed", "files_added", "lance_version"};
	return std::move(data);
}

void CompactFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto &bind_data = input.bind_data->Cast<LanceTargetBindData>();
	const string uri = ResolveTargetUri(context, bind_data);
	const auto storage_opts = ResolveLanceStorageOptions(context, uri);
	const auto ffi_kvs = ToFfiKVs(storage_opts);

	const AgentTraceCompactRequest req {
	    ToFfiStr(uri),
	    ffi_kvs.empty() ? nullptr : ffi_kvs.data(),
	    ffi_kvs.size(),
	    ToFfiOptU64(bind_data.target_rows_per_fragment),
	};
	AgentTraceCompactionReport report {};
	char *err = nullptr;
	CheckFfiResult(agent_trace_ffi_compact_dataset(&req, &report, &err), err);

	output.data[0].Append(Value(uri));
	output.data[1].Append(Value::BIGINT(static_cast<int64_t>(report.fragments_removed)));
	output.data[2].Append(Value::BIGINT(static_cast<int64_t>(report.fragments_added)));
	output.data[3].Append(Value::BIGINT(static_cast<int64_t>(report.files_removed)));
	output.data[4].Append(Value::BIGINT(static_cast<int64_t>(report.files_added)));
	output.data[5].Append(Value::BIGINT(static_cast<int64_t>(report.lance_version)));
	output.CheckCardinality(1);
	state.done = true;
}

} // namespace

TraceSyncOutcome SyncSubscriptionOnce(ClientContext &context, const Identifier &state_catalog,
                                      const TraceSubscriptionConfig &sub) {
	auto &fs = FileSystem::GetFileSystem(context);
	const string expanded_root = sub.source.root_dir.empty() ? "" : fs.ExpandPath(sub.source.root_dir);
	const string home_dir = fs.GetHomeDirectory();
	const string resolved_uri = ExpandLocalPathIfNeeded(context, sub.lance.uri);

	vector<StoredWatermark> stored_wms;
	vector<StoredCursor> stored_cursors;
	{
		auto conn = Connection::CreateInternal(context);
		stored_wms = LoadFileWatermarks(conn, state_catalog, sub.name);
		stored_cursors = LoadSessionCursors(conn, state_catalog, sub.name);
	}

	const auto ffi_wms = ToFfiWatermarks(stored_wms);
	const auto ffi_cursors = ToFfiCursors(stored_cursors);
	const auto storage_opts = ResolveLanceStorageOptions(context, resolved_uri);
	const auto ffi_kvs = ToFfiKVs(storage_opts);
	const std::optional<uint64_t> min_frags =
	    sub.lance.compact_min_fragments ? std::optional<uint64_t>(static_cast<uint64_t>(*sub.lance.compact_min_fragments))
	                                    : std::nullopt;

	const AgentTraceSyncLanceRequest req {
	    ToFfiStr(expanded_root),
	    ToFfiStr(sub.source.harness),
	    ToFfiStr(home_dir),
	    ToFfiStr(resolved_uri),
	    ffi_kvs.empty() ? nullptr : ffi_kvs.data(),
	    ffi_kvs.size(),
	    ToFfiStr(sub.user_id),
	    static_cast<uint32_t>(sub.lance.max_steps_per_segment),
	    ToFfiOptU64(min_frags),
	    ffi_wms.empty() ? nullptr : ffi_wms.data(),
	    ffi_wms.size(),
	    ffi_cursors.empty() ? nullptr : ffi_cursors.data(),
	    ffi_cursors.size(),
	};

	AgentTraceSyncLanceResult *raw_res = nullptr;
	char *err = nullptr;
	const int32_t rc = agent_trace_ffi_sync_lance(&req, &raw_res, &err);
	SyncLanceResultPtr res(raw_res);
	CheckFfiResult(rc, err);

	// Only persist updated watermarks & session cursors AFTER Lance append succeeded.
	if (res->updated_watermarks_len > 0 || res->updated_cursors_len > 0) {
		auto conn = Connection::CreateInternal(context);
		ScopedTransaction tx(conn);
		UpsertFileWatermarks(conn, state_catalog, sub.name, res->updated_watermarks, res->updated_watermarks_len);
		UpsertSessionCursors(conn, state_catalog, sub.name, res->updated_cursors, res->updated_cursors_len);
		tx.Commit();
	}

	TraceSyncOutcome outcome;
	outcome.subscription = sub.name;
	outcome.lance_uri = resolved_uri;
	outcome.lines_read = res->lines_read;
	outcome.steps_normalized = res->steps_normalized;
	outcome.malformed_lines = res->malformed_lines;
	outcome.segments_written = res->segments_written;
	if (res->lance_version.is_some) {
		outcome.lance_version = res->lance_version.value;
	}
	outcome.compacted = res->compacted;
	return outcome;
}

void RegisterTraceSync(ExtensionLoader &loader) {
	TableFunction sync_once("agent_trace_sync_once", {}, SyncOnceFunction, BindSyncOnce, InitSyncOnce);
	sync_once.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("subscription", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(sync_once);

	TableFunction stats("agent_trace_dataset_stats", {}, DatasetStatsFunction, BindDatasetStats, InitOneShot);
	stats.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("lance_uri", LogicalType::VARCHAR);
		options.Add("subscription", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(stats);

	TableFunction compact("agent_trace_compact", {}, CompactFunction, BindCompact, InitOneShot);
	compact.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("lance_uri", LogicalType::VARCHAR);
		options.Add("subscription", LogicalType::VARCHAR);
		options.Add("target_rows_per_fragment", LogicalType::BIGINT);
	});
	loader.RegisterFunction(compact);
}

} // namespace duckdb
