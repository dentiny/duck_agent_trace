#include "trace_subscription.hpp"

#include "agent_trace_embedded_queries.hpp"
#include "duckdb/common/exception.hpp"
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
#include "schema_migration.hpp"
#include "scoped_transaction.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

namespace {

LogicalType SourceStructType() {
	return LogicalType::STRUCT({
	    {Identifier("filepath"), LogicalType::VARCHAR},
	    {Identifier("harness"), LogicalType::VARCHAR},
	});
}

LogicalType LanceStructType() {
	return LogicalType::STRUCT({
	    {Identifier("uri"), LogicalType::VARCHAR},
	    {Identifier("max_steps_per_segment"), LogicalType::INTEGER},
	    {Identifier("compact_min_fragments"), LogicalType::INTEGER},
	});
}

Value NullableVarchar(const string &val) {
	return val.empty() ? Value(LogicalType::VARCHAR) : Value(val);
}

Value NullableInt32(std::optional<int32_t> val) {
	return val ? Value::INTEGER(*val) : Value(LogicalType::INTEGER);
}

Value ToSourceStruct(const TraceSourceConfig &src) {
	return Value::STRUCT(SourceStructType(), {NullableVarchar(src.filepath), NullableVarchar(src.harness)});
}

Value ToLanceStruct(const LanceSinkConfig &lance) {
	return Value::STRUCT(LanceStructType(), {Value(lance.uri), Value::INTEGER(lance.max_steps_per_segment),
	                                         NullableInt32(lance.compact_min_fragments)});
}

unique_ptr<QueryResult> RunQuery(Connection &conn, std::string_view sql_template, const Identifier &catalog,
                                 vector<Value> &params) {
	auto stmt = conn.Prepare(RenderCatalogSql(sql_template, catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	auto res = stmt->Execute(params);
	if (res->HasError()) {
		res->ThrowError();
	}
	return res;
}

struct SubscriptionPatch {
	std::optional<string> filepath;
	std::optional<string> harness;
	std::optional<string> lance_uri;
	std::optional<int32_t> max_steps_per_segment;
	std::optional<std::optional<int32_t>> compact_min_fragments;
	std::optional<string> user_id;
	std::optional<int64_t> poll_interval_ms;

	bool Empty() const {
		return !filepath && !harness && !lance_uri && !max_steps_per_segment && !compact_min_fragments && !user_id &&
		       !poll_interval_ms;
	}

	void ApplyTo(TraceSubscriptionConfig &cfg) const {
		if (filepath) {
			cfg.source.filepath = *filepath;
		}
		if (harness) {
			cfg.source.harness = *harness;
		}
		if (lance_uri) {
			cfg.lance.uri = *lance_uri;
		}
		if (max_steps_per_segment) {
			cfg.lance.max_steps_per_segment = *max_steps_per_segment;
		}
		if (compact_min_fragments) {
			cfg.lance.compact_min_fragments = *compact_min_fragments;
		}
		if (user_id) {
			cfg.user_id = *user_id;
		}
		if (poll_interval_ms) {
			cfg.poll_interval_ms = *poll_interval_ms;
		}
	}
};

void ParseSourceStruct(const Value &val, bool allow_null, SubscriptionPatch &patch) {
	if (val.IsNull()) {
		if (allow_null) {
			return;
		}
		throw InvalidInputException("source must not be NULL");
	}
	if (val.type().id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException("source must be a STRUCT(filepath VARCHAR, harness VARCHAR)");
	}
	const auto &children = StructValue::GetChildren(val);
	for (idx_t i = 0; i < children.size(); i++) {
		const auto key = StringUtil::Lower(StructType::GetChildName(val.type(), i).GetIdentifierName());
		const auto &child = children[i];
		if (key == "filepath" || key == "harness") {
			if (!child.IsNull() && child.type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("source.%s must be VARCHAR", key);
			}
			const string parsed = ParseOptionalNonBlankString(child, ("source." + key).c_str());
			(key == "filepath" ? patch.filepath : patch.harness) = parsed;
		} else {
			throw InvalidInputException("Unknown field '%s' in source struct (expected filepath, harness)", key);
		}
	}
}

void ParseLanceStruct(const Value &val, SubscriptionPatch &patch) {
	if (val.IsNull() || val.type().id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException("lance must be a non-null STRUCT(uri VARCHAR, max_steps_per_segment INTEGER, "
		                            "compact_min_fragments INTEGER)");
	}
	const auto &children = StructValue::GetChildren(val);
	for (idx_t i = 0; i < children.size(); i++) {
		const auto key = StringUtil::Lower(StructType::GetChildName(val.type(), i).GetIdentifierName());
		const auto &child = children[i];
		if (key == "uri") {
			if (child.IsNull() || child.type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("lance.uri must be a non-null VARCHAR");
			}
			patch.lance_uri = ParseNonBlankString(child, "lance.uri");
		} else if (key == "max_steps_per_segment") {
			if (child.IsNull()) {
				throw InvalidInputException("lance.max_steps_per_segment must not be NULL");
			}
			const auto parsed = IntegerValue::Get(child.DefaultCastAs(LogicalType::INTEGER));
			if (parsed <= 0) {
				throw InvalidInputException("lance.max_steps_per_segment must be > 0");
			}
			patch.max_steps_per_segment = parsed;
		} else if (key == "compact_min_fragments") {
			if (child.IsNull()) {
				patch.compact_min_fragments = std::optional<int32_t>(std::nullopt);
			} else {
				const auto parsed = IntegerValue::Get(child.DefaultCastAs(LogicalType::INTEGER));
				if (parsed < 2) {
					throw InvalidInputException("lance.compact_min_fragments must be >= 2");
				}
				patch.compact_min_fragments = std::optional<int32_t>(parsed);
			}
		} else {
			throw InvalidInputException(
			    "Unknown field '%s' in lance struct (expected uri, max_steps_per_segment, compact_min_fragments)", key);
		}
	}
}

void DefineSubscriptionColumns(vector<LogicalType> &types, vector<Identifier> &names) {
	types = {LogicalType::VARCHAR, SourceStructType(),        LanceStructType(),        LogicalType::VARCHAR,
	         LogicalType::BIGINT,  LogicalType::TIMESTAMP_TZ, LogicalType::TIMESTAMP_TZ};
	names = {"name", "source", "lance", "user_id", "poll_interval_ms", "created_at", "updated_at"};
}

void AppendSubscriptionRow(DataChunk &output, const TraceSubscriptionConfig &sub) {
	output.data[0].Append(Value(sub.name));
	output.data[1].Append(ToSourceStruct(sub.source));
	output.data[2].Append(ToLanceStruct(sub.lance));
	output.data[3].Append(NullableVarchar(sub.user_id));
	output.data[4].Append(Value::BIGINT(sub.poll_interval_ms));
	output.data[5].Append(sub.created_at);
	output.data[6].Append(sub.updated_at);
}

vector<TraceSubscriptionConfig> LoadSubscriptionsOnConnection(Connection &conn, const Identifier &state_catalog,
                                                              const string &name_filter) {
	vector<Value> params {NullableVarchar(name_filter)};
	auto res = RunQuery(conn, AGENT_TRACE_SQL_LIST_SUBSCRIPTIONS, state_catalog, params);
	vector<TraceSubscriptionConfig> rows;
	while (auto chunk = res->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			TraceSubscriptionConfig sub;
			sub.name = StringValue::Get(chunk->GetValue(0, row));
			const auto src_val = chunk->GetValue(1, row);
			const auto &src_children = StructValue::GetChildren(src_val);
			sub.source.filepath = src_children[0].IsNull() ? "" : StringValue::Get(src_children[0]);
			sub.source.harness = src_children[1].IsNull() ? "" : StringValue::Get(src_children[1]);

			const auto lance_val = chunk->GetValue(2, row);
			const auto &lance_children = StructValue::GetChildren(lance_val);
			sub.lance.uri = StringValue::Get(lance_children[0]);
			sub.lance.max_steps_per_segment = IntegerValue::Get(lance_children[1]);
			sub.lance.compact_min_fragments = lance_children[2].IsNull()
			                                      ? std::nullopt
			                                      : std::optional<int32_t>(IntegerValue::Get(lance_children[2]));

			const auto uid_val = chunk->GetValue(3, row);
			sub.user_id = uid_val.IsNull() ? "" : StringValue::Get(uid_val);
			sub.poll_interval_ms = BigIntValue::Get(chunk->GetValue(4, row));
			sub.created_at = chunk->GetValue(5, row);
			sub.updated_at = chunk->GetValue(6, row);
			rows.push_back(std::move(sub));
		}
	}
	return rows;
}

void ExecuteSubscriptionWrite(Connection &conn, std::string_view sql_template, const Identifier &catalog,
                              const TraceSubscriptionConfig &cfg) {
	vector<Value> params {
	    Value(cfg.name),
	    ToSourceStruct(cfg.source),
	    ToLanceStruct(cfg.lance),
	    NullableVarchar(cfg.user_id),
	    Value::BIGINT(cfg.poll_interval_ms),
	};
	RunQuery(conn, sql_template, catalog, params);
}

int64_t ExecuteDeleteCount(Connection &conn, std::string_view sql_template, const Identifier &catalog,
                           const string &name) {
	vector<Value> params {Value(name)};
	auto res = RunQuery(conn, sql_template, catalog, params);
	int64_t deleted = 0;
	while (auto chunk = res->Fetch()) {
		if (chunk->size() > 0 && chunk->ColumnCount() > 0) {
			deleted += BigIntValue::Get(chunk->GetValue(0, 0));
		}
	}
	return deleted;
}

struct OneShotState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<GlobalTableFunctionState> InitOneShot(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<OneShotState>();
}

// --- agent_trace_subscribe & agent_trace_update_subscription ---

struct SubscriptionMutationBindData : public TableFunctionData {
	Identifier state_catalog;
	string name;
	SubscriptionPatch patch;
	bool is_update = false;
};

unique_ptr<FunctionData> BindSubscriptionMutation(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &types, vector<Identifier> &names,
                                                  bool is_update) {
	const char *fn_name = is_update ? "agent_trace_update_subscription" : "agent_trace_subscribe";
	auto data = make_uniq<SubscriptionMutationBindData>();
	data->is_update = is_update;
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "name") {
			data->name = ParseNonBlankString(val, "name");
		} else if (param_name == "source") {
			ParseSourceStruct(val, !is_update, data->patch);
		} else if (param_name == "lance") {
			ParseLanceStruct(val, data->patch);
		} else if (param_name == "user_id") {
			data->patch.user_id = ParseOptionalNonBlankString(val, "user_id");
		} else if (param_name == "poll_interval_ms") {
			if (val.IsNull()) {
				throw InvalidInputException("poll_interval_ms must not be NULL");
			}
			const auto parsed = BigIntValue::Get(val);
			if (parsed < 100) {
				throw InvalidInputException("poll_interval_ms must be >= 100");
			}
			data->patch.poll_interval_ms = parsed;
		}
	}

	if (data->name.empty()) {
		throw InvalidInputException("%s requires a non-empty 'name' parameter", fn_name);
	}
	if (is_update && data->patch.Empty()) {
		throw InvalidInputException("agent_trace_update_subscription requires at least one field to update");
	}
	if (!is_update && (!data->patch.lance_uri || data->patch.lance_uri->empty())) {
		throw InvalidInputException("agent_trace_subscribe requires a 'lance' struct with a non-empty 'uri'");
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}

	DefineSubscriptionColumns(types, names);
	return std::move(data);
}

unique_ptr<FunctionData> BindSubscribe(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &types, vector<Identifier> &names) {
	return BindSubscriptionMutation(context, input, types, names, false);
}

unique_ptr<FunctionData> BindUpdateSubscription(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &types, vector<Identifier> &names) {
	return BindSubscriptionMutation(context, input, types, names, true);
}

void SubscriptionMutationFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto &bind_data = input.bind_data->Cast<SubscriptionMutationBindData>();
	const char *fn_name = bind_data.is_update ? "agent_trace_update_subscription" : "agent_trace_subscribe";
	if (!context.transaction.IsAutoCommit()) {
		throw InvalidInputException("%s cannot run inside an explicit transaction", fn_name);
	}

	if (!bind_data.is_update) {
		MigrateAgentTraceSchema(context, bind_data.state_catalog, AgentTraceSchemaScope::SYNC_STATE);
	}

	TraceSubscriptionConfig result_row;
	{
		auto conn = Connection::CreateInternal(context);
		ScopedTransaction tx(conn);
		TraceSubscriptionConfig cfg;
		if (bind_data.is_update) {
			auto existing = LoadSubscriptionsOnConnection(conn, bind_data.state_catalog, bind_data.name);
			if (existing.empty()) {
				throw InvalidInputException("Subscription '%s' does not exist", bind_data.name);
			}
			cfg = std::move(existing[0]);
		} else {
			cfg.name = bind_data.name;
		}
		bind_data.patch.ApplyTo(cfg);

		const auto sql =
		    bind_data.is_update ? AGENT_TRACE_SQL_UPDATE_SUBSCRIPTION : AGENT_TRACE_SQL_UPSERT_SUBSCRIPTION;
		ExecuteSubscriptionWrite(conn, sql, bind_data.state_catalog, cfg);

		auto reloaded = LoadSubscriptionsOnConnection(conn, bind_data.state_catalog, bind_data.name);
		if (reloaded.size() != 1) {
			throw InternalException("Failed to reload subscription '%s'", bind_data.name);
		}
		result_row = std::move(reloaded[0]);
		tx.Commit();
	}

	AppendSubscriptionRow(output, result_row);
	output.CheckCardinality(1);
	state.done = true;
}

// --- agent_trace_unsubscribe ---

struct UnsubscribeBindData : public TableFunctionData {
	Identifier state_catalog;
	string name;
	bool purge_state = false;
};

unique_ptr<FunctionData> BindUnsubscribe(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<UnsubscribeBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(parameter.second, "state_catalog"));
		} else if (param_name == "name") {
			data->name = ParseNonBlankString(parameter.second, "name");
		} else if (param_name == "purge_state") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("purge_state must not be NULL");
			}
			data->purge_state = BooleanValue::Get(parameter.second);
		}
	}
	if (data->name.empty()) {
		throw InvalidInputException("agent_trace_unsubscribe requires a non-empty 'name' parameter");
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	types = {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BIGINT, LogicalType::BIGINT};
	names = {"name", "removed", "watermarks_purged", "cursors_purged"};
	return std::move(data);
}

void UnsubscribeFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw InvalidInputException("agent_trace_unsubscribe cannot run inside an explicit transaction");
	}

	const auto &bind_data = input.bind_data->Cast<UnsubscribeBindData>();
	auto conn = Connection::CreateInternal(context);
	ScopedTransaction tx(conn);
	const int64_t removed_rows =
	    ExecuteDeleteCount(conn, AGENT_TRACE_SQL_DELETE_SUBSCRIPTION, bind_data.state_catalog, bind_data.name);
	int64_t wms_purged = 0;
	int64_t cursors_purged = 0;
	if (bind_data.purge_state) {
		wms_purged = ExecuteDeleteCount(conn, AGENT_TRACE_SQL_PURGE_SUBSCRIPTION_WATERMARKS, bind_data.state_catalog,
		                                bind_data.name);
		cursors_purged = ExecuteDeleteCount(conn, AGENT_TRACE_SQL_PURGE_SUBSCRIPTION_CURSORS, bind_data.state_catalog,
		                                    bind_data.name);
	}
	tx.Commit();

	output.data[0].Append(Value(bind_data.name));
	output.data[1].Append(Value::BOOLEAN(removed_rows > 0));
	output.data[2].Append(Value::BIGINT(wms_purged));
	output.data[3].Append(Value::BIGINT(cursors_purged));
	output.CheckCardinality(1);
	state.done = true;
}

// --- agent_trace_subscriptions ---

struct ListSubscriptionsBindData : public TableFunctionData {
	Identifier state_catalog;
	string name_filter;
};

struct ListSubscriptionsState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<TraceSubscriptionConfig> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> BindListSubscriptions(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<ListSubscriptionsBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(parameter.second, "state_catalog"));
		} else if (param_name == "name") {
			data->name_filter = ParseOptionalNonBlankString(parameter.second, "name");
		}
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	DefineSubscriptionColumns(types, names);
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitListSubscriptions(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ListSubscriptionsState>();
}

void ListSubscriptionsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ListSubscriptionsState>();
	if (!state.initialized) {
		const auto &bind_data = input.bind_data->Cast<ListSubscriptionsBindData>();
		state.rows = LoadSubscriptions(context, bind_data.state_catalog, bind_data.name_filter);
		state.initialized = true;
	}
	const idx_t count = MinValue<idx_t>(state.rows.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		AppendSubscriptionRow(output, state.rows[state.offset + i]);
	}
	state.offset += count;
	output.CheckCardinality(count);
}

void AddSubscriptionMutationKwargs(TypedKwargs &options) {
	options.Add("state_catalog", LogicalType::VARCHAR);
	options.Add("name", LogicalType::VARCHAR);
	options.Add("source", LogicalType::ANY);
	options.Add("lance", LogicalType::ANY);
	options.Add("user_id", LogicalType::VARCHAR);
	options.Add("poll_interval_ms", LogicalType::BIGINT);
}

} // namespace

vector<TraceSubscriptionConfig> LoadSubscriptions(ClientContext &context, const Identifier &state_catalog,
                                                  const string &name_filter) {
	auto conn = Connection::CreateInternal(context);
	return LoadSubscriptionsOnConnection(conn, state_catalog, name_filter);
}

void RegisterTraceSubscriptions(ExtensionLoader &loader) {
	TableFunction subscribe("agent_trace_subscribe", {}, SubscriptionMutationFunction, BindSubscribe, InitOneShot);
	subscribe.GetSignature().WithTypedKwargs("options", AddSubscriptionMutationKwargs);
	loader.RegisterFunction(subscribe);

	TableFunction update_sub("agent_trace_update_subscription", {}, SubscriptionMutationFunction,
	                         BindUpdateSubscription, InitOneShot);
	update_sub.GetSignature().WithTypedKwargs("options", AddSubscriptionMutationKwargs);
	loader.RegisterFunction(update_sub);

	TableFunction unsubscribe("agent_trace_unsubscribe", {}, UnsubscribeFunction, BindUnsubscribe, InitOneShot);
	unsubscribe.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("name", LogicalType::VARCHAR);
		options.Add("purge_state", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(unsubscribe);

	TableFunction list_subs("agent_trace_subscriptions", {}, ListSubscriptionsFunction, BindListSubscriptions,
	                        InitListSubscriptions);
	list_subs.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("name", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(list_subs);
}

} // namespace duckdb
