#include "schema_migration.hpp"

#include "agent_trace_embedded_migrations.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "schema_manager.hpp"

#include <cstddef>
#include <utility>

namespace duckdb {
namespace {

struct MigrationSet {
	const char *scope_name;
	const char *schema_name;
	const char *table_name;
	const EmbeddedSchemaMigration *entries;
	size_t count;
};

struct MigrateSchemaBindData : public TableFunctionData {
	Identifier catalog;
	AgentTraceSchemaScope scope = AgentTraceSchemaScope::CATALOG;
};

struct MigrateSchemaState : public GlobalTableFunctionState {
	bool done = false;
};

MigrationSet GetMigrationSet(AgentTraceSchemaScope scope) {
	switch (scope) {
	case AgentTraceSchemaScope::SYNC_STATE:
		return {"sync_state", "agent_trace_state", "sync_state", AGENT_TRACE_SYNC_STATE_MIGRATIONS,
		        sizeof(AGENT_TRACE_SYNC_STATE_MIGRATIONS) / sizeof(AGENT_TRACE_SYNC_STATE_MIGRATIONS[0])};
	case AgentTraceSchemaScope::CATALOG:
		return {"catalog", "agent_sessions", "catalog", AGENT_TRACE_CATALOG_MIGRATIONS,
		        sizeof(AGENT_TRACE_CATALOG_MIGRATIONS) / sizeof(AGENT_TRACE_CATALOG_MIGRATIONS[0])};
	}
	throw InternalException("Unsupported AgentTraceSchemaScope");
}

AgentTraceSchemaScope ParseScope(const string &raw_scope) {
	auto lowered = StringUtil::Lower(raw_scope);
	if (lowered == "sync_state") {
		return AgentTraceSchemaScope::SYNC_STATE;
	}
	if (lowered == "catalog") {
		return AgentTraceSchemaScope::CATALOG;
	}
	throw InvalidInputException("Invalid scope '%s': expected 'sync_state' or 'catalog'", raw_scope);
}

unique_ptr<FunctionData> BindMigrateSchema(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<MigrateSchemaBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "catalog") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("catalog must not be NULL");
			}
			auto catalog_name = StringValue::Get(parameter.second);
			if (catalog_name.empty()) {
				throw InvalidInputException("catalog must not be empty");
			}
			data->catalog = Identifier(std::move(catalog_name));
		} else if (param_name == "scope") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("scope must not be NULL");
			}
			data->scope = ParseScope(StringValue::Get(parameter.second));
		}
	}
	if (data->catalog.empty()) {
		data->catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT};
	names = {"catalog", "scope", "schema_version"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitMigrateSchema(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<MigrateSchemaState>();
}

void MigrateSchemaFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<MigrateSchemaState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	const auto &bind_data = input.bind_data->Cast<MigrateSchemaBindData>();
	const auto version = MigrateAgentTraceSchema(context, bind_data.catalog, bind_data.scope);
	const auto migration_set = GetMigrationSet(bind_data.scope);
	output.data[0].Append(Value(bind_data.catalog.GetIdentifierName()));
	output.data[1].Append(Value(migration_set.scope_name));
	output.data[2].Append(Value::BIGINT(version));
	output.CheckCardinality(1);
	state.done = true;
}

} // namespace

int64_t MigrateAgentTraceSchema(ClientContext &context, const Identifier &catalog, AgentTraceSchemaScope scope) {
	const auto migration_set = GetMigrationSet(scope);
	const auto latest = migration_set.entries[migration_set.count - 1].version;

	TableIdentifier target;
	target.catalog = catalog.GetIdentifierName();
	target.schema = migration_set.schema_name;
	target.table = migration_set.table_name;

	const auto version_info = SchemaManager::GetTableVersion(context, target);
	if (version_info.current_version > latest) {
		throw InvalidInputException("Catalog '%s' %s schema version %lld is newer than supported version %lld",
		                            target.catalog, migration_set.scope_name, version_info.current_version, latest);
	}

	int64_t current = version_info.current_version;
	for (size_t i = 0; i < migration_set.count; i++) {
		const auto &entry = migration_set.entries[i];
		if (entry.version <= current) {
			continue;
		}
		if (entry.version != current + 1) {
			throw InternalException("Non-contiguous migration version %lld (expected %lld) in scope '%s'",
			                        entry.version, current + 1, migration_set.scope_name);
		}
		EvolveRequest request;
		request.target = target;
		request.roll_forward_sql = string(entry.roll_forward_sql);
		request.rollback_sql = string(entry.rollback_sql);
		request.description = Value(string(entry.description));
		const auto evolved = SchemaManager::EvolveForwardOne(context, request);
		current = evolved.new_version;
	}
	return current;
}

void RegisterSchemaMigration(ExtensionLoader &loader) {
	TableFunction function("migrate_agent_trace_schema", {}, MigrateSchemaFunction, BindMigrateSchema,
	                       InitMigrateSchema);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("catalog", LogicalType::VARCHAR);
		options.Add("scope", LogicalType::VARCHAR);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
