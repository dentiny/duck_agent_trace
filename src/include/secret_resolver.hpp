#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include <utility>

namespace duckdb {

class ClientContext;

// Resolves ephemeral object-store credentials for a Lance URI from DuckDB's SecretManager.
// Returns an empty vector for local filesystem paths or when no matching secret is registered.
// Credentials are never persisted to any SQL state table.
vector<std::pair<string, string>> ResolveLanceStorageOptions(ClientContext &context, const string &uri);

} // namespace duckdb
