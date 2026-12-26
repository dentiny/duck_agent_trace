#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class ClientContext;

// Single ephemeral object-store configuration key/value forwarded to Lance.
struct LanceStorageOption {
	string key;
	string value;
};

// Resolves ephemeral object-store credentials for a Lance URI from DuckDB's SecretManager.
// Returns an empty vector for local filesystem paths or when no matching secret is registered.
// Credentials are never persisted to any SQL state table.
vector<LanceStorageOption> ResolveLanceStorageOptions(ClientContext &context, const string &uri);

} // namespace duckdb
