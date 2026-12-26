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
	    {Identifier("root_dir"), LogicalType::VARCHAR},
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

string ExtractOptString(const Value &val) {
	return val.IsNull() ? "" : StringValue::Get(val);
}

std::optional<int32_t> ExtractOptInt32(const Value &val) {
	return val.IsNull() ? std::nullopt : std::optional<int32_t>(IntegerValue::Get(val));
}

Value ToSourceStructValue(const TraceSourceConfig &src) {
	return Value::STRUCT(SourceStructType(), {NullableVarchar(src.root_dir), NullableVarchar(src.harness)});
}

Value ToLanceStructValue(const LanceSinkConfig &lance) {
	return Value::STRUCT(LanceStructType(),
	                     {Value(lance.uri), Value::INTEGER(lance.max_steps_per_segment),
	                      NullableInt32(lance.compact_min_fragments)});
}

struct SourcePatch {
	std::optional<string> root_dir;
	std::optional<string> harness;

	bool Empty() const {
		return !root_dir.has_value() && !harness.has_value();
	}

	void ApplyTo(TraceSourceConfig &target) const {
		if (root_dir.has_value()) {
			target.root_dir = *root_dir;
		}
		if (harness.has_value()) {
			target.harness = *harness;
		}
	}
};

struct LancePatch {
	std::optional<string> uri;
	std::optional<int32_t> max_steps_per_segment;
	std::optional<std::optional<int32_t>> compact_min_fragments;

	bool Empty() const {
		return !uri.has_value() && !max_steps_per_segment.has_value() && !compact_min_fragments.has_value();
	}

	void ApplyTo(LanceSinkConfig &target) const {
		if (uri.has_value()) {
			target.uri = *uri;
		}
		if (max_steps_per_segment.has_value()) {
			target.max_steps_per_segment = *max_steps_per_segment;
		}
		if (compact_min_fragments.has_value()) {
			target.compact_min_fragments = *compact_min_fragments;
		}
	}
};

SourcePatch ParseSourcePatch(const Value &val, bool allow_null_struct) {
	SourcePatch patch;
	if (val.IsNull()) {
		if (allow_null_struct) {
			return patch;
		}
		throw InvalidInputException("source must not be NULL");
	}
	if (val.type().id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException("source must be a STRUCT(root_dir VARCHAR, harness VARCHAR)");
	}
	const auto &children = StructValue::GetChildren(val);
	for (idx_t i = 0; i < children.size(); i++) {
		const auto key = StringUtil::Lower(StructType::GetChildName(val.type(), i).GetIdentifierName());
		const auto &child = children[i];
		if (key == "root_dir") {
			if (!child.IsNull() && child.type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("source.root_dir must be VARCHAR");
			}
			patch.root_dir = ParseOptionalNonBlankString(child, "source.root_dir");
		} else if (key == "harness") {
			if (!child.IsNull() && child.type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("source.harness must be VARCHAR");
			}
			patch.harness = ParseOptionalNonBlankString(child, "source.harness");
		} else {
			throw InvalidInputException("Unknown field '%s' in source struct (expected root_dir, harness)", key);
		}
	}
	return patch;
}

LancePatch ParseLancePatch(const Value &val) {
	if (val.IsNull() || val.type().id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException(
		    "lance must be a non-null STRUCT(uri VARCHAR, max_steps_per_segment INTEGER, compact_min_fragments INTEGER)");
	}
	LancePatch patch;
	const auto &children = StructValue::GetChildren(val);
	for (idx_t i = 0; i < children.size(); i++) {
		const auto key = StringUtil::Lower(StructType::GetChildName(val.type(), i).GetIdentifierName());
		const auto &child = children[i];
		if (key == "uri") {
			if (child.IsNull() || child.type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("lance.uri must be a non-null VARCHAR");
			}
			patch.uri = ParseNonBlankString(child, "lance.uri");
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
	return patch;
}

void DefineSubscriptionColumns(vector<LogicalType> &types, vector<Identifier> &names) {
	types = {LogicalType::VARCHAR, SourceStructType(),  LanceStructType(),
	         LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::TIMESTAMP_TZ, LogicalType::TIMESTAMP_TZ};
	names = {"name", "source", "lance", "user_id", "poll_interval_ms", "created_at", "updated_at"};
}

void WriteSubscriptionRow(DataChunk &output, idx_t row_idx, const TraceSubscriptionConfig &sub) {
	output.SetValue(0, row_idx, Value(sub.name));
	output.SetValue(1, row_idx, ToSourceStructValue(sub.source));
	output.SetValue(2, row_idx, ToLanceStructValue(sub.lance));
	output.SetValue(3, row_idx, NullableVarchar(sub.user_id));
	output.SetValue(4, row_idx, Value::BIGINT(sub.poll_interval_ms));
	output.SetValue(5, row_idx, sub.created_at);
	output.SetValue(6, row_idx, sub.updated_at);
}

vector<TraceSubscriptionConfig> LoadSubscriptionsOnConnection(Connection &conn, const Identifier &state_catalog,
                                                              const string &name_filter) {
	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_LIST_SUBSCRIPTIONS, state_catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	vector<Value> params {NullableVarchar(name_filter)};
	auto res = stmt->Execute(params);
	if (res->HasError()) {
		res->ThrowError();
	}

	vector<TraceSubscriptionConfig> rows;
	while (auto chunk = res->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			TraceSubscriptionConfig sub;
			sub.name = StringValue::Get(chunk->GetValue(0, row));

			const auto source_val = chunk->GetValue(1, row);
			const auto &source_children = StructValue::GetChildren(source_val);
			sub.source.root_dir = ExtractOptString(source_children[0]);
			sub.source.harness = ExtractOptString(source_children[1]);

			const auto lance_val = chunk->GetValue(2, row);
			const auto &lance_children = StructValue::GetChildren(lance_val);
			sub.lance.uri = StringValue::Get(lance_children[0]);
			sub.lance.max_steps_per_segment = IntegerValue::Get(lance_children[1]);
			sub.lance.compact_min_fragments = ExtractOptInt32(lance_children[2]);

			sub.user_id = ExtractOptString(chunk->GetValue(3, row));
			sub.poll_interval_ms = BigIntValue::Get(chunk->GetValue(4, row));
			sub.created_at = chunk->GetValue(5, row);
			sub.updated_at = chunk->GetValue(6, row);
			rows.push_back(std::move(sub));
		}
	}
	return rows;
}

int64_t ExecuteDeleteCount(Connection &conn, std::string_view sql_template, const Identifier &catalog,
                           const string &name) {
	auto stmt = conn.Prepare(RenderCatalogSql(sql_template, catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	vector<Value> params {Value(name)};
	auto res = stmt->Execute(params);
	if (res->HasError()) {
		res->ThrowError();
	}
	int64_t deleted = 0;
	while (auto chunk = res->Fetch()) {
		if (chunk->size() > 0 && chunk->ColumnCount() > 0) {
			deleted += BigIntValue::Get(chunk->GetValue(0, 0));
		}
	}
	return deleted;
}

// --- agent_trace_subscribe ---

struct SubscribeBindData : public TableFunctionData {
	Identifier state_catalog;
	TraceSubscriptionConfig config;
};

struct SubscribeState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> BindSubscribe(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<SubscribeBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "name") {
			data->config.name = ParseNonBlankString(val, "name");
		} else if (param_name == "source") {
			ParseSourcePatch(val, true).ApplyTo(data->config.source);
		} else if (param_name == "lance") {
			ParseLancePatch(val).ApplyTo(data->config.lance);
		} else if (param_name == "user_id") {
			data->config.user_id = ParseOptionalNonBlankString(val, "user_id");
		} else if (param_name == "poll_interval_ms") {
			if (val.IsNull()) {
				throw InvalidInputException("poll_interval_ms must not be NULL");
			}
			data->config.poll_interval_ms = BigIntValue::Get(val);
			if (data->config.poll_interval_ms < 100) {
				throw InvalidInputException("poll_interval_ms must be >= 100");
			}
		}
	}

	if (data->config.name.empty()) {
		throw InvalidInputException("agent_trace_subscribe requires a non-empty 'name' parameter");
	}
	if (data->config.lance.uri.empty()) {
		throw InvalidInputException("agent_trace_subscribe requires a 'lance' struct with a non-empty 'uri'");
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}

	DefineSubscriptionColumns(types, names);
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitSubscribe(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SubscribeState>();
}

void SubscribeFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SubscribeState>();
	if (state.done) {
		output.SetCardinality(0);
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw InvalidInputException("agent_trace_subscribe cannot run inside an explicit transaction");
	}

	const auto &bind_data = input.bind_data->Cast<SubscribeBindData>();
	MigrateAgentTraceSchema(context, bind_data.state_catalog, AgentTraceSchemaScope::SYNC_STATE);

	const auto &cfg = bind_data.config;
	{
		auto conn = Connection::CreateInternal(context);
		ScopedTransaction tx(conn);
		auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_UPSERT_SUBSCRIPTION, bind_data.state_catalog));
		if (stmt->HasError()) {
			stmt->GetErrorObject().Throw();
		}
		vector<Value> params {
		    Value(cfg.name),
		    ToSourceStructValue(cfg.source),
		    ToLanceStructValue(cfg.lance),
		    NullableVarchar(cfg.user_id),
		    Value::BIGINT(cfg.poll_interval_ms),
		};
		auto res = stmt->Execute(params);
		if (res->HasError()) {
			res->ThrowError();
		}
		tx.Commit();
	}

	const auto rows = LoadSubscriptions(context, bind_data.state_catalog, cfg.name);
	if (rows.size() != 1) {
		throw InternalException("Failed to reload subscription '%s' after upsert", cfg.name);
	}
	WriteSubscriptionRow(output, 0, rows[0]);
	output.SetCardinality(1);
	state.done = true;
}

// --- agent_trace_update_subscription ---

struct UpdateSubscriptionBindData : public TableFunctionData {
	Identifier state_catalog;
	string name;
	SourcePatch source_patch;
	LancePatch lance_patch;
	std::optional<string> user_id_patch;
	std::optional<int64_t> poll_interval_ms_patch;
};

struct UpdateSubscriptionState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> BindUpdateSubscription(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<UpdateSubscriptionBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "name") {
			data->name = ParseNonBlankString(val, "name");
		} else if (param_name == "source") {
			data->source_patch = ParseSourcePatch(val, false);
		} else if (param_name == "lance") {
			data->lance_patch = ParseLancePatch(val);
		} else if (param_name == "user_id") {
			data->user_id_patch = ParseOptionalNonBlankString(val, "user_id");
		} else if (param_name == "poll_interval_ms") {
			if (val.IsNull()) {
				throw InvalidInputException("poll_interval_ms must not be NULL");
			}
			const auto parsed = BigIntValue::Get(val);
			if (parsed < 100) {
				throw InvalidInputException("poll_interval_ms must be >= 100");
			}
			data->poll_interval_ms_patch = parsed;
		}
	}

	if (data->name.empty()) {
		throw InvalidInputException("agent_trace_update_subscription requires a non-empty 'name' parameter");
	}
	if (data->source_patch.Empty() && data->lance_patch.Empty() && !data->user_id_patch.has_value() &&
	    !data->poll_interval_ms_patch.has_value()) {
		throw InvalidInputException("agent_trace_update_subscription requires at least one field to update");
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}

	DefineSubscriptionColumns(types, names);
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitUpdateSubscription(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<UpdateSubscriptionState>();
}

void UpdateSubscriptionFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<UpdateSubscriptionState>();
	if (state.done) {
		output.SetCardinality(0);
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw InvalidInputException("agent_trace_update_subscription cannot run inside an explicit transaction");
	}

	const auto &bind_data = input.bind_data->Cast<UpdateSubscriptionBindData>();
	TraceSubscriptionConfig updated;
	{
		auto conn = Connection::CreateInternal(context);
		ScopedTransaction tx(conn);
		auto existing = LoadSubscriptionsOnConnection(conn, bind_data.state_catalog, bind_data.name);
		if (existing.empty()) {
			throw InvalidInputException("Subscription '%s' does not exist", bind_data.name);
		}

		auto cfg = std::move(existing[0]);
		bind_data.source_patch.ApplyTo(cfg.source);
		bind_data.lance_patch.ApplyTo(cfg.lance);
		if (bind_data.user_id_patch.has_value()) {
			cfg.user_id = *bind_data.user_id_patch;
		}
		if (bind_data.poll_interval_ms_patch.has_value()) {
			cfg.poll_interval_ms = *bind_data.poll_interval_ms_patch;
		}

		auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_UPDATE_SUBSCRIPTION, bind_data.state_catalog));
		if (stmt->HasError()) {
			stmt->GetErrorObject().Throw();
		}
		vector<Value> params {
		    Value(cfg.name),
		    ToSourceStructValue(cfg.source),
		    ToLanceStructValue(cfg.lance),
		    NullableVarchar(cfg.user_id),
		    Value::BIGINT(cfg.poll_interval_ms),
		};
		auto res = stmt->Execute(params);
		if (res->HasError()) {
			res->ThrowError();
		}

		auto reloaded = LoadSubscriptionsOnConnection(conn, bind_data.state_catalog, bind_data.name);
		if (reloaded.size() != 1) {
			throw InternalException("Failed to reload subscription '%s' after update", bind_data.name);
		}
		updated = std::move(reloaded[0]);
		tx.Commit();
	}

	WriteSubscriptionRow(output, 0, updated);
	output.SetCardinality(1);
	state.done = true;
}

// --- agent_trace_unsubscribe ---

struct UnsubscribeBindData : public TableFunctionData {
	Identifier state_catalog;
	string name;
	bool purge_state = false;
};

struct UnsubscribeState : public GlobalTableFunctionState {
	bool done = false;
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

unique_ptr<GlobalTableFunctionState> InitUnsubscribe(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<UnsubscribeState>();
}

void UnsubscribeFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<UnsubscribeState>();
	if (state.done) {
		output.SetCardinality(0);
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

	output.SetValue(0, 0, Value(bind_data.name));
	output.SetValue(1, 0, Value::BOOLEAN(removed_rows > 0));
	output.SetValue(2, 0, Value::BIGINT(wms_purged));
	output.SetValue(3, 0, Value::BIGINT(cursors_purged));
	output.SetCardinality(1);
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
		WriteSubscriptionRow(output, i, state.rows[state.offset + i]);
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

vector<TraceSubscriptionConfig> LoadSubscriptions(ClientContext &context, const Identifier &state_catalog,
                                                  const string &name_filter) {
	auto conn = Connection::CreateInternal(context);
	return LoadSubscriptionsOnConnection(conn, state_catalog, name_filter);
}

void RegisterTraceSubscriptions(ExtensionLoader &loader) {
	TableFunction subscribe("agent_trace_subscribe", {}, SubscribeFunction, BindSubscribe, InitSubscribe);
	subscribe.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("name", LogicalType::VARCHAR);
		options.Add("source", LogicalType::ANY);
		options.Add("lance", LogicalType::ANY);
		options.Add("user_id", LogicalType::VARCHAR);
		options.Add("poll_interval_ms", LogicalType::BIGINT);
	});
	loader.RegisterFunction(subscribe);

	TableFunction update_sub("agent_trace_update_subscription", {}, UpdateSubscriptionFunction, BindUpdateSubscription,
	                         InitUpdateSubscription);
	update_sub.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("name", LogicalType::VARCHAR);
		options.Add("source", LogicalType::ANY);
		options.Add("lance", LogicalType::ANY);
		options.Add("user_id", LogicalType::VARCHAR);
		options.Add("poll_interval_ms", LogicalType::BIGINT);
	});
	loader.RegisterFunction(update_sub);

	TableFunction unsubscribe("agent_trace_unsubscribe", {}, UnsubscribeFunction, BindUnsubscribe, InitUnsubscribe);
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
