#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"

#include <string_view>

namespace duckdb {

class Connection;
class Value;

inline constexpr const char *DEFAULT_SUBSCRIPTION_NAME = "__default__";

// RAII transaction guard over an internal DuckDB Connection; rolls back automatically unless Commit() is called.
class ScopedTransaction {
public:
	explicit ScopedTransaction(Connection &conn_p);
	~ScopedTransaction();
	ScopedTransaction(const ScopedTransaction &) = delete;
	ScopedTransaction &operator=(const ScopedTransaction &) = delete;

	void Commit();

private:
	Connection &conn;
	bool committed = false;
};

// Substitutes `{{catalog}}` in an embedded SQL template with an optionally quoted catalog identifier.
string RenderCatalogSql(std::string_view sql_template, const Identifier &catalog);

// Returns true when `input` is empty or contains only whitespace.
bool IsBlankString(const string &input);

// Extracts a non-null, non-blank VARCHAR parameter or throws InvalidInputException.
string ParseNonBlankString(const Value &value, const char *param_name);

// Extracts an optional VARCHAR parameter: SQL NULL returns "", non-null blank strings throw InvalidInputException.
string ParseOptionalNonBlankString(const Value &value, const char *param_name);

} // namespace duckdb
