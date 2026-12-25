#define DUCKDB_EXTENSION_MAIN

#include "agent_trace_extension.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>

// OpenSSL linked through vcpkg
#include <openssl/opensslv.h>

namespace duckdb {

inline void AgentTraceScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &name_vector = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(name_vector, result, args.size(), [&](string_t name) {
		return StringVector::AddString(result, "AgentTrace " + name.GetString() + " 🐥");
	});
}

inline void AgentTraceOpenSSLVersionScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &name_vector = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(name_vector, result, args.size(), [&](string_t name) {
		return StringVector::AddString(result, "AgentTrace " + name.GetString() + ", my linked OpenSSL version is " +
		                                           OPENSSL_VERSION_TEXT);
	});
}

static void LoadInternal(ExtensionLoader &loader) {
	// Register a scalar function
	auto agent_trace_scalar_function =
	    ScalarFunction("agent_trace", {LogicalType::VARCHAR}, LogicalType::VARCHAR, AgentTraceScalarFun);

	loader.RegisterFunction(agent_trace_scalar_function);

	// Register another scalar function
	auto agent_trace_openssl_version_scalar_function = ScalarFunction(
	    "agent_trace_openssl_version", {LogicalType::VARCHAR}, LogicalType::VARCHAR, AgentTraceOpenSSLVersionScalarFun);
	loader.RegisterFunction(agent_trace_openssl_version_scalar_function);

	loader.SetDescription("Collect, normalize, and sync continuous coding-agent trajectories into Lance and DuckDB.");
}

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
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(agent_trace, loader) {
	duckdb::LoadInternal(loader);
}
}
