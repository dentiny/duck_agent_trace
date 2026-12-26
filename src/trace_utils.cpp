#include "trace_utils.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/parser/keyword_helper.hpp"

namespace duckdb {

ScopedTransaction::ScopedTransaction(Connection &conn_p) : conn(conn_p) {
	conn.BeginTransaction();
}

ScopedTransaction::~ScopedTransaction() {
	if (!committed && conn.HasActiveTransaction()) {
		conn.Rollback();
	}
}

void ScopedTransaction::Commit() {
	conn.Commit();
	committed = true;
}

string RenderCatalogSql(std::string_view sql_template, const Identifier &catalog) {
	return StringUtil::Replace(string(sql_template), "{{catalog}}",
	                           KeywordHelper::WriteOptionallyQuoted(catalog.GetIdentifierName()));
}

bool IsBlankString(const string &input) {
	string trimmed = input;
	StringUtil::Trim(trimmed);
	return trimmed.empty();
}

string ParseNonBlankString(const Value &value, const char *param_name) {
	if (value.IsNull()) {
		throw InvalidInputException("%s must not be NULL", param_name);
	}
	auto result = StringValue::Get(value);
	if (IsBlankString(result)) {
		throw InvalidInputException("%s must not be empty", param_name);
	}
	return result;
}

string ParseOptionalNonBlankString(const Value &value, const char *param_name) {
	if (value.IsNull()) {
		return "";
	}
	return ParseNonBlankString(value, param_name);
}

} // namespace duckdb
