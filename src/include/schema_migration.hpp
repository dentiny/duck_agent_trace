#pragma once

#include <cstdint>

namespace duckdb {

class ClientContext;
class ExtensionLoader;
class Identifier;

enum class AgentTraceSchemaScope : uint8_t {
	SYNC_STATE,
	CATALOG,
};

//! Apply all pending embedded schema migrations for the given catalog and scope via duck_schema.
int64_t MigrateAgentTraceSchema(ClientContext &context, const Identifier &catalog, AgentTraceSchemaScope scope);

//! Register the migrate_agent_trace_schema() table function.
void RegisterSchemaMigration(ExtensionLoader &loader);

} // namespace duckdb
