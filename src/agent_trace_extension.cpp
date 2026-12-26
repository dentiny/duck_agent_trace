#define DUCKDB_EXTENSION_MAIN

#include "agent_trace_extension.hpp"
#include "duck_schema_extension.hpp"
#include "duckdb/main/database.hpp"
#include "schema_migration.hpp"
#include "trace_delta_reader.hpp"
#include "trace_discovery.hpp"
#include "trace_normalizer.hpp"
#include "trace_subscription.hpp"
#include "trace_sync.hpp"

namespace duckdb {
namespace {

void LoadInternal(ExtensionLoader &loader) {
	DuckDB db(loader.GetDatabaseInstance());
	db.LoadStaticExtension<DuckSchemaExtension>();
	RegisterSchemaMigration(loader);
	RegisterTraceDiscovery(loader);
	RegisterTraceDeltaReader(loader);
	RegisterTraceNormalizer(loader);
	RegisterTraceSubscriptions(loader);
	RegisterTraceSync(loader);
	loader.SetDescription("Collect, normalize, and sync continuous coding-agent trajectories into Lance and DuckDB.");
}

} // namespace

void AgentTraceExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string AgentTraceExtension::Name() {
	return "agent_trace";
}

std::string AgentTraceExtension::Version() const {
#ifdef EXT_VERSION_AGENT_TRACE
	return EXT_VERSION_AGENT_TRACE;
#else
	return "0.1.0";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(agent_trace, loader) {
	duckdb::LoadInternal(loader);
}
}
