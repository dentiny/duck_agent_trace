#include "trace_sync.hpp"

#include "agent_trace_embedded_queries.hpp"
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
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "rust_ffi.hpp"
#include "scoped_transaction.hpp"
#include "secret_resolver.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

namespace {

struct StoredWatermark {
	string file_key;
	string harness;
	string session_id;
	int64_t generation = 1;
	int64_t acked_offset = 0;
	string cursor_token;
	string prefix_4k_sha256;
	int64_t last_mtime_ns = 0;
	int64_t last_size = 0;
};

struct StoredCursor {
	string harness;
	string session_id;
	int64_t flushed_step_idx = -1;
	uint32_t next_segment_idx = 0;
};

string ExpandLocalPathIfNeeded(ClientContext &context, const string &uri) {
	if (uri.empty() || StringUtil::Contains(uri, "://")) {
		return uri;
	}
	return FileSystem::GetFileSystem(context).ExpandPath(uri);
}

vector<AgentTraceKV> ToFfiKVs(const vector<std::pair<string, string>> &opts) {
	vector<AgentTraceKV> kvs;
	kvs.reserve(opts.size());
	for (const auto &entry : opts) {
		kvs.push_back(AgentTraceKV {ToFfiStr(entry.first), ToFfiStr(entry.second)});
	}
	return kvs;
}

vector<StoredWatermark> LoadWatermarks(Connection &conn, const Identifier &state_catalog, const string &subscription) {
	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_LOAD_FILE_WATERMARKS, state_catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	vector<Value> params {Value(subscription)};
	auto res = stmt->Execute(params);
	if (res->HasError()) {
		res->ThrowError();
	}
	vector<StoredWatermark> rows;
	while (auto chunk = res->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			StoredWatermark wm;
			wm.file_key = StringValue::Get(chunk->GetValue(0, row));
			wm.harness = StringValue::Get(chunk->GetValue(1, row));
			wm.session_id = StringValue::Get(chunk->GetValue(2, row));
			wm.generation = BigIntValue::Get(chunk->GetValue(3, row));
			wm.acked_offset = BigIntValue::Get(chunk->GetValue(4, row));
			wm.cursor_token = StringValue::Get(chunk->GetValue(5, row));
			wm.prefix_4k_sha256 = StringValue::Get(chunk->GetValue(6, row));
			wm.last_mtime_ns = BigIntValue::Get(chunk->GetValue(7, row));
			wm.last_size = BigIntValue::Get(chunk->GetValue(8, row));
			rows.push_back(std::move(wm));
		}
	}
	return rows;
}

vector<StoredCursor> LoadCursors(Connection &conn, const Identifier &state_catalog, const string &subscription) {
	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_LOAD_SESSION_CURSORS, state_catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	vector<Value> params {Value(subscription)};
	auto res = stmt->Execute(params);
	if (res->HasError()) {
		res->ThrowError();
	}
	vector<StoredCursor> rows;
	while (auto chunk = res->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			StoredCursor cur;
			cur.harness = StringValue::Get(chunk->GetValue(0, row));
			cur.session_id = StringValue::Get(chunk->GetValue(1, row));
			cur.flushed_step_idx = BigIntValue::Get(chunk->GetValue(2, row));
			cur.next_segment_idx = static_cast<uint32_t>(IntegerValue::Get(chunk->GetValue(3, row)));
			rows.push_back(std::move(cur));
		}
	}
	return rows;
}

void CommitSyncState(ClientContext &context, const Identifier &state_catalog, const string &subscription,
                     const AgentTraceSyncLanceResult &res) {
	if (res.updated_watermarks_len == 0 && res.updated_cursors_len == 0) {
		return;
	}
	auto conn = Connection::CreateInternal(context);
	ScopedTransaction tx(conn);

	if (res.updated_watermarks_len > 0) {
		auto wm_stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_UPSERT_FILE_WATERMARK, state_catalog));
		if (wm_stmt->HasError()) {
			wm_stmt->GetErrorObject().Throw();
		}
		for (size_t i = 0; i < res.updated_watermarks_len; i++) {
			const auto &wm = res.updated_watermarks[i];
			vector<Value> params {
			    Value(subscription),
			    FfiVarchar(wm.file_key),
			    FfiVarchar(wm.harness),
			    FfiVarchar(wm.session_id),
			    Value::BIGINT(static_cast<int64_t>(wm.generation)),
			    Value::BIGINT(static_cast<int64_t>(wm.acked_offset)),
			    FfiNullableVarchar(wm.cursor_token),
			    FfiNullableVarchar(wm.prefix_4k_sha256),
			    Value::BIGINT(wm.last_mtime_ns),
			    Value::BIGINT(static_cast<int64_t>(wm.last_size)),
			};
			auto exec_res = wm_stmt->Execute(params);
			if (exec_res->HasError()) {
				exec_res->ThrowError();
			}
		}
	}

	if (res.updated_cursors_len > 0) {
		auto cur_stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_UPSERT_SESSION_CURSOR, state_catalog));
		if (cur_stmt->HasError()) {
			cur_stmt->GetErrorObject().Throw();
		}
		for (size_t i = 0; i < res.updated_cursors_len; i++) {
			const auto &cur = res.updated_cursors[i];
			vector<Value> params {
			    Value(subscription),
			    FfiVarchar(cur.harness),
			    FfiVarchar(cur.session_id),
			    Value::BIGINT(cur.flushed_step_idx),
			    Value::INTEGER(static_cast<int32_t>(cur.next_segment_idx)),
			};
			auto exec_res = cur_stmt->Execute(params);
			if (exec_res->HasError()) {
				exec_res->ThrowError();
			}
		}
	}

	tx.Commit();
}

string ResolveTargetUri(ClientContext &context, const Identifier &state_catalog, const string &lance_uri,
                        const string &subscription) {
	if (!lance_uri.empty()) {
		return ExpandLocalPathIfNeeded(context, lance_uri);
	}
	const auto subs = LoadSubscriptions(context, state_catalog, subscription);
	if (subs.empty()) {
		throw InvalidInputException("Subscription '%s' does not exist", subscription);
	}
	return ExpandLocalPathIfNeeded(context, subs[0].lance.uri);
}

// --- agent_trace_sync_once ---

struct SyncOnceBindData : public TableFunctionData {
	Identifier state_catalog;
	string subscription_filter;
	std::optional<uint64_t> max_bytes_per_stream;
	std::optional<uint64_t> max_total_bytes;
};

struct SyncOnceState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<TraceSyncOutcome> outcomes;
	idx_t offset = 0;
};

std::optional<uint64_t> ParsePositiveOptU64(const Value &val, const char *param_name) {
	if (val.IsNull()) {
		return std::nullopt;
	}
	const auto parsed = BigIntValue::Get(val);
	if (parsed <= 0) {
		throw InvalidInputException("%s must be > 0", param_name);
	}
	return static_cast<uint64_t>(parsed);
}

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
		} else if (param_name == "max_bytes_per_stream") {
			data->max_bytes_per_stream = ParsePositiveOptU64(val, "max_bytes_per_stream");
		} else if (param_name == "max_total_bytes") {
			data->max_total_bytes = ParsePositiveOptU64(val, "max_total_bytes");
		}
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}

	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::BIGINT,
	         LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BOOLEAN};
	names = {"subscription",     "lance_uri",     "lines_read",    "steps_normalized",
	         "malformed_lines",  "segments_written", "lance_version", "compacted"};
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
			state.outcomes.push_back(SyncSubscriptionOnce(context, bind_data.state_catalog, sub,
			                                              bind_data.max_bytes_per_stream, bind_data.max_total_bytes));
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

struct DatasetStatsBindData : public TableFunctionData {
	Identifier state_catalog;
	string lance_uri;
	string subscription;
};

struct OneShotState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> BindDatasetStats(ClientContext &context, TableFunctionBindInput &input,
                                          vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<DatasetStatsBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "lance_uri") {
			data->lance_uri = ParseOptionalNonBlankString(val, "lance_uri");
		} else if (param_name == "subscription") {
			data->subscription = ParseOptionalNonBlankString(val, "subscription");
		}
	}
	if (data->lance_uri.empty() == data->subscription.empty()) {
		throw InvalidInputException("agent_trace_dataset_stats requires exactly one of 'lance_uri' or 'subscription'");
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	types = {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
	names = {"lance_uri", "exists", "lance_version", "row_count", "fragment_count"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitOneShot(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<OneShotState>();
}

void DatasetStatsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto &bind_data = input.bind_data->Cast<DatasetStatsBindData>();
	const string uri = ResolveTargetUri(context, bind_data.state_catalog, bind_data.lance_uri, bind_data.subscription);
	const auto storage_opts = ResolveLanceStorageOptions(context, uri);
	const auto ffi_kvs = ToFfiKVs(storage_opts);

	const AgentTraceLanceTargetRequest req {
	    ToFfiStr(uri),
	    ffi_kvs.empty() ? nullptr : ffi_kvs.data(),
	    ffi_kvs.size(),
	};
	AgentTraceDatasetStats stats {};
	char *err = nullptr;
	const int32_t rc = agent_trace_ffi_dataset_stats(&req, &stats, &err);
	CheckFfiResult(rc, err);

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

struct CompactBindData : public TableFunctionData {
	Identifier state_catalog;
	string lance_uri;
	string subscription;
	std::optional<uint64_t> target_rows_per_fragment;
};

unique_ptr<FunctionData> BindCompact(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	auto data = make_uniq<CompactBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "lance_uri") {
			data->lance_uri = ParseOptionalNonBlankString(val, "lance_uri");
		} else if (param_name == "subscription") {
			data->subscription = ParseOptionalNonBlankString(val, "subscription");
		} else if (param_name == "target_rows_per_fragment") {
			data->target_rows_per_fragment = ParsePositiveOptU64(val, "target_rows_per_fragment");
		}
	}
	if (data->lance_uri.empty() == data->subscription.empty()) {
		throw InvalidInputException("agent_trace_compact requires exactly one of 'lance_uri' or 'subscription'");
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}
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
	const auto &bind_data = input.bind_data->Cast<CompactBindData>();
	const string uri = ResolveTargetUri(context, bind_data.state_catalog, bind_data.lance_uri, bind_data.subscription);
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
	const int32_t rc = agent_trace_ffi_compact_dataset(&req, &report, &err);
	CheckFfiResult(rc, err);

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
                                      const TraceSubscriptionConfig &sub, std::optional<uint64_t> max_bytes_per_stream,
                                      std::optional<uint64_t> max_total_bytes) {
	auto &fs = FileSystem::GetFileSystem(context);
	const string expanded_root = sub.source.root_dir.empty() ? "" : fs.ExpandPath(sub.source.root_dir);
	const string home_dir = fs.GetHomeDirectory();
	const string resolved_uri = ExpandLocalPathIfNeeded(context, sub.lance.uri);

	vector<StoredWatermark> stored_wms;
	vector<StoredCursor> stored_cursors;
	{
		auto conn = Connection::CreateInternal(context);
		stored_wms = LoadWatermarks(conn, state_catalog, sub.name);
		stored_cursors = LoadCursors(conn, state_catalog, sub.name);
	}

	vector<AgentTraceWatermark> ffi_wms;
	ffi_wms.reserve(stored_wms.size());
	for (const auto &wm : stored_wms) {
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

	vector<AgentTraceSessionCursor> ffi_cursors;
	ffi_cursors.reserve(stored_cursors.size());
	for (const auto &cur : stored_cursors) {
		ffi_cursors.push_back(AgentTraceSessionCursor {
		    ToFfiStr(cur.harness),
		    ToFfiStr(cur.session_id),
		    cur.flushed_step_idx,
		    cur.next_segment_idx,
		});
	}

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
	    ToFfiOptU64(max_bytes_per_stream),
	    ToFfiOptU64(max_total_bytes),
	};

	AgentTraceSyncLanceResult *raw_res = nullptr;
	char *err = nullptr;
	const int32_t rc = agent_trace_ffi_sync_lance(&req, &raw_res, &err);
	SyncLanceResultPtr res(raw_res);
	CheckFfiResult(rc, err);

	// Only persist updated watermarks & session cursors AFTER Lance append succeeded.
	CommitSyncState(context, state_catalog, sub.name, *res);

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
		options.Add("max_bytes_per_stream", LogicalType::BIGINT);
		options.Add("max_total_bytes", LogicalType::BIGINT);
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
