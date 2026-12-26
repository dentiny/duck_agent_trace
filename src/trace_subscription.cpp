#include "trace_subscription.hpp"

#include "agent_trace_embedded_queries.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "schema_migration.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

namespace {

Value NullableVarchar(const string &val) {
	return val.empty() ? Value(LogicalType::VARCHAR) : Value(val);
}

Value NullableInt32(bool has_val, int32_t val) {
	return has_val ? Value::INTEGER(val) : Value(LogicalType::INTEGER);
}

Value NullableInt64(bool has_val, int64_t val) {
	return has_val ? Value::BIGINT(val) : Value(LogicalType::BIGINT);
}

string ExtractOptString(const Value &val) {
	return val.IsNull() ? "" : StringValue::Get(val);
}

void DefineSubscriptionColumns(vector<LogicalType> &types, vector<Identifier> &names) {
	types = {LogicalType::VARCHAR,      LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR,      LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR,      LogicalType::BIGINT,  LogicalType::INTEGER, LogicalType::BIGINT,
	         LogicalType::VARCHAR,      LogicalType::BOOLEAN, LogicalType::INTEGER, LogicalType::INTEGER,
	         LogicalType::BIGINT,       LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::TIMESTAMP_TZ,
	         LogicalType::BOOLEAN};
	names = {"name",
	         "root_dir",
	         "harness",
	         "lance_uri",
	         "quack_uri",
	         "user_id",
	         "owner_email",
	         "host_id",
	         "cluster",
	         "poll_interval_ms",
	         "max_steps_per_segment",
	         "max_bytes_per_segment",
	         "redaction_version",
	         "opt_in_training",
	         "compact_every_flushes",
	         "compact_min_fragments",
	         "compact_interval_sec",
	         "compact_target_rows_per_fragment",
	         "flushes_since_compact",
	         "last_compact_at",
	         "enabled"};
}

void WriteSubscriptionRow(DataChunk &output, idx_t row_idx, const TraceSubscriptionConfig &sub) {
	output.SetValue(0, row_idx, Value(sub.name));
	output.SetValue(1, row_idx, NullableVarchar(sub.root_dir));
	output.SetValue(2, row_idx, NullableVarchar(sub.harness));
	output.SetValue(3, row_idx, Value(sub.lance_uri));
	output.SetValue(4, row_idx, NullableVarchar(sub.quack_uri));
	output.SetValue(5, row_idx, NullableVarchar(sub.user_id));
	output.SetValue(6, row_idx, NullableVarchar(sub.owner_email));
	output.SetValue(7, row_idx, NullableVarchar(sub.host_id));
	output.SetValue(8, row_idx, NullableVarchar(sub.cluster));
	output.SetValue(9, row_idx, Value::BIGINT(sub.poll_interval_ms));
	output.SetValue(10, row_idx, Value::INTEGER(sub.max_steps_per_segment));
	output.SetValue(11, row_idx, NullableInt64(sub.has_max_bytes_per_segment, sub.max_bytes_per_segment));
	output.SetValue(12, row_idx, Value(sub.redaction_version));
	output.SetValue(13, row_idx, Value::BOOLEAN(sub.opt_in_training));
	output.SetValue(14, row_idx, NullableInt32(sub.has_compact_every_flushes, sub.compact_every_flushes));
	output.SetValue(15, row_idx, NullableInt32(sub.has_compact_min_fragments, sub.compact_min_fragments));
	output.SetValue(16, row_idx, NullableInt64(sub.has_compact_interval_sec, sub.compact_interval_sec));
	output.SetValue(17, row_idx,
	                NullableInt32(sub.has_compact_target_rows_per_fragment, sub.compact_target_rows_per_fragment));
	output.SetValue(18, row_idx, Value::INTEGER(sub.flushes_since_compact));
	output.SetValue(19, row_idx, sub.last_compact_at);
	output.SetValue(20, row_idx, Value::BOOLEAN(sub.enabled));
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
		} else if (param_name == "root_dir") {
			data->config.root_dir = ParseOptionalNonBlankString(val, "root_dir");
		} else if (param_name == "harness") {
			data->config.harness = ParseOptionalNonBlankString(val, "harness");
		} else if (param_name == "lance_uri") {
			data->config.lance_uri = ParseNonBlankString(val, "lance_uri");
		} else if (param_name == "quack_uri") {
			data->config.quack_uri = ParseOptionalNonBlankString(val, "quack_uri");
		} else if (param_name == "user_id") {
			data->config.user_id = ParseOptionalNonBlankString(val, "user_id");
		} else if (param_name == "owner_email") {
			data->config.owner_email = ParseOptionalNonBlankString(val, "owner_email");
		} else if (param_name == "host_id") {
			data->config.host_id = ParseOptionalNonBlankString(val, "host_id");
		} else if (param_name == "cluster") {
			data->config.cluster = ParseOptionalNonBlankString(val, "cluster");
		} else if (param_name == "poll_interval_ms") {
			if (val.IsNull()) {
				throw InvalidInputException("poll_interval_ms must not be NULL");
			}
			data->config.poll_interval_ms = BigIntValue::Get(val);
			if (data->config.poll_interval_ms < 100) {
				throw InvalidInputException("poll_interval_ms must be >= 100");
			}
		} else if (param_name == "max_steps_per_segment") {
			if (val.IsNull()) {
				throw InvalidInputException("max_steps_per_segment must not be NULL");
			}
			data->config.max_steps_per_segment = IntegerValue::Get(val);
			if (data->config.max_steps_per_segment <= 0) {
				throw InvalidInputException("max_steps_per_segment must be > 0");
			}
		} else if (param_name == "max_bytes_per_segment") {
			if (!val.IsNull()) {
				data->config.has_max_bytes_per_segment = true;
				data->config.max_bytes_per_segment = BigIntValue::Get(val);
				if (data->config.max_bytes_per_segment <= 0) {
					throw InvalidInputException("max_bytes_per_segment must be > 0");
				}
			}
		} else if (param_name == "redaction_version") {
			data->config.redaction_version = ParseNonBlankString(val, "redaction_version");
		} else if (param_name == "opt_in_training") {
			if (val.IsNull()) {
				throw InvalidInputException("opt_in_training must not be NULL");
			}
			data->config.opt_in_training = BooleanValue::Get(val);
		} else if (param_name == "compact_every_flushes") {
			if (!val.IsNull()) {
				data->config.has_compact_every_flushes = true;
				data->config.compact_every_flushes = IntegerValue::Get(val);
				if (data->config.compact_every_flushes <= 0) {
					throw InvalidInputException("compact_every_flushes must be > 0");
				}
			}
		} else if (param_name == "compact_min_fragments") {
			if (!val.IsNull()) {
				data->config.has_compact_min_fragments = true;
				data->config.compact_min_fragments = IntegerValue::Get(val);
				if (data->config.compact_min_fragments < 2) {
					throw InvalidInputException("compact_min_fragments must be >= 2");
				}
			}
		} else if (param_name == "compact_interval_sec") {
			if (!val.IsNull()) {
				data->config.has_compact_interval_sec = true;
				data->config.compact_interval_sec = BigIntValue::Get(val);
				if (data->config.compact_interval_sec <= 0) {
					throw InvalidInputException("compact_interval_sec must be > 0");
				}
			}
		} else if (param_name == "compact_target_rows_per_fragment") {
			if (!val.IsNull()) {
				data->config.has_compact_target_rows_per_fragment = true;
				data->config.compact_target_rows_per_fragment = IntegerValue::Get(val);
				if (data->config.compact_target_rows_per_fragment <= 0) {
					throw InvalidInputException("compact_target_rows_per_fragment must be > 0");
				}
			}
		} else if (param_name == "enabled") {
			if (val.IsNull()) {
				throw InvalidInputException("enabled must not be NULL");
			}
			data->config.enabled = BooleanValue::Get(val);
		}
	}

	if (data->config.name.empty()) {
		throw InvalidInputException("agent_trace_subscribe requires a non-empty 'name' parameter");
	}
	if (data->config.lance_uri.empty()) {
		throw InvalidInputException("agent_trace_subscribe requires a non-empty 'lance_uri' parameter");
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
		    NullableVarchar(cfg.root_dir),
		    NullableVarchar(cfg.harness),
		    Value(cfg.lance_uri),
		    NullableVarchar(cfg.quack_uri),
		    NullableVarchar(cfg.user_id),
		    NullableVarchar(cfg.owner_email),
		    NullableVarchar(cfg.host_id),
		    NullableVarchar(cfg.cluster),
		    Value::BIGINT(cfg.poll_interval_ms),
		    Value::INTEGER(cfg.max_steps_per_segment),
		    NullableInt64(cfg.has_max_bytes_per_segment, cfg.max_bytes_per_segment),
		    Value(cfg.redaction_version),
		    Value::BOOLEAN(cfg.opt_in_training),
		    NullableInt32(cfg.has_compact_every_flushes, cfg.compact_every_flushes),
		    NullableInt32(cfg.has_compact_min_fragments, cfg.compact_min_fragments),
		    NullableInt64(cfg.has_compact_interval_sec, cfg.compact_interval_sec),
		    NullableInt32(cfg.has_compact_target_rows_per_fragment, cfg.compact_target_rows_per_fragment),
		    Value::BOOLEAN(cfg.enabled),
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
			sub.root_dir = ExtractOptString(chunk->GetValue(1, row));
			sub.harness = ExtractOptString(chunk->GetValue(2, row));
			sub.lance_uri = StringValue::Get(chunk->GetValue(3, row));
			sub.quack_uri = ExtractOptString(chunk->GetValue(4, row));
			sub.user_id = ExtractOptString(chunk->GetValue(5, row));
			sub.owner_email = ExtractOptString(chunk->GetValue(6, row));
			sub.host_id = ExtractOptString(chunk->GetValue(7, row));
			sub.cluster = ExtractOptString(chunk->GetValue(8, row));
			sub.poll_interval_ms = BigIntValue::Get(chunk->GetValue(9, row));
			sub.max_steps_per_segment = IntegerValue::Get(chunk->GetValue(10, row));
			if (const auto v = chunk->GetValue(11, row); !v.IsNull()) {
				sub.has_max_bytes_per_segment = true;
				sub.max_bytes_per_segment = BigIntValue::Get(v);
			}
			sub.redaction_version = StringValue::Get(chunk->GetValue(12, row));
			sub.opt_in_training = BooleanValue::Get(chunk->GetValue(13, row));
			if (const auto v = chunk->GetValue(14, row); !v.IsNull()) {
				sub.has_compact_every_flushes = true;
				sub.compact_every_flushes = IntegerValue::Get(v);
			}
			if (const auto v = chunk->GetValue(15, row); !v.IsNull()) {
				sub.has_compact_min_fragments = true;
				sub.compact_min_fragments = IntegerValue::Get(v);
			}
			if (const auto v = chunk->GetValue(16, row); !v.IsNull()) {
				sub.has_compact_interval_sec = true;
				sub.compact_interval_sec = BigIntValue::Get(v);
			}
			if (const auto v = chunk->GetValue(17, row); !v.IsNull()) {
				sub.has_compact_target_rows_per_fragment = true;
				sub.compact_target_rows_per_fragment = IntegerValue::Get(v);
			}
			sub.flushes_since_compact = IntegerValue::Get(chunk->GetValue(18, row));
			sub.last_compact_at = chunk->GetValue(19, row);
			sub.enabled = BooleanValue::Get(chunk->GetValue(20, row));
			rows.push_back(std::move(sub));
		}
	}
	return rows;
}

void RegisterTraceSubscriptions(ExtensionLoader &loader) {
	TableFunction subscribe("agent_trace_subscribe", {}, SubscribeFunction, BindSubscribe, InitSubscribe);
	subscribe.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("name", LogicalType::VARCHAR);
		options.Add("root_dir", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
		options.Add("lance_uri", LogicalType::VARCHAR);
		options.Add("quack_uri", LogicalType::VARCHAR);
		options.Add("user_id", LogicalType::VARCHAR);
		options.Add("owner_email", LogicalType::VARCHAR);
		options.Add("host_id", LogicalType::VARCHAR);
		options.Add("cluster", LogicalType::VARCHAR);
		options.Add("poll_interval_ms", LogicalType::BIGINT);
		options.Add("max_steps_per_segment", LogicalType::INTEGER);
		options.Add("max_bytes_per_segment", LogicalType::BIGINT);
		options.Add("redaction_version", LogicalType::VARCHAR);
		options.Add("opt_in_training", LogicalType::BOOLEAN);
		options.Add("compact_every_flushes", LogicalType::INTEGER);
		options.Add("compact_min_fragments", LogicalType::INTEGER);
		options.Add("compact_interval_sec", LogicalType::BIGINT);
		options.Add("compact_target_rows_per_fragment", LogicalType::INTEGER);
		options.Add("enabled", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(subscribe);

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
