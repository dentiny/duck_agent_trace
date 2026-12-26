#pragma once

namespace duckdb {

class Connection;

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

} // namespace duckdb
