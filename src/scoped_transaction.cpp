#include "scoped_transaction.hpp"

#include "duckdb/main/connection.hpp"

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

} // namespace duckdb
