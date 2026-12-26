#pragma once

#include "duckdb/common/types.hpp"
#include "yyjson.hpp"

#include <cstddef>
#include <memory>

namespace duckdb {

struct YyJsonDocDeleter {
	void operator()(duckdb_yyjson::yyjson_doc *doc) const noexcept {
		if (doc) {
			duckdb_yyjson::yyjson_doc_free(doc);
		}
	}
};

struct YyJsonMutDocDeleter {
	void operator()(duckdb_yyjson::yyjson_mut_doc *doc) const noexcept {
		if (doc) {
			duckdb_yyjson::yyjson_mut_doc_free(doc);
		}
	}
};

using YyJsonDoc = std::unique_ptr<duckdb_yyjson::yyjson_doc, YyJsonDocDeleter>;
using YyJsonMutDoc = std::unique_ptr<duckdb_yyjson::yyjson_mut_doc, YyJsonMutDocDeleter>;

using RustFfiFn = char *(*)(const char *, size_t);

//! Invoke a Rust FFI JSON entry point, unwrap its `{"ok": ...}` / `{"error": "..."}` envelope,
//! throw a DuckDB exception on error, and return the parsed document owning `out_ok`.
YyJsonDoc CallRustFfi(RustFfiFn fn, const string &request_json, duckdb_yyjson::yyjson_val *&out_ok);

string WriteJsonMutDoc(duckdb_yyjson::yyjson_mut_doc *doc);
void JsonAddString(duckdb_yyjson::yyjson_mut_doc *doc, duckdb_yyjson::yyjson_mut_val *obj, const char *key,
                   const string &val);
void JsonAddOptString(duckdb_yyjson::yyjson_mut_doc *doc, duckdb_yyjson::yyjson_mut_val *obj, const char *key,
                      const string &val);

string JsonGetString(duckdb_yyjson::yyjson_val *obj, const char *key);
int64_t JsonGetInt64(duckdb_yyjson::yyjson_val *obj, const char *key, int64_t default_val = 0);
bool JsonGetOptInt64(duckdb_yyjson::yyjson_val *obj, const char *key, int64_t &out);
bool JsonGetOptDouble(duckdb_yyjson::yyjson_val *obj, const char *key, double &out);

} // namespace duckdb
