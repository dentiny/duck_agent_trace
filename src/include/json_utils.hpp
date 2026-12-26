#pragma once

#include "atif_types.hpp"
#include "duckdb/common/types.hpp"
#include "yyjson.hpp"

#include <memory>

namespace duckdb {

struct TraceDeltaLine;

struct YyJsonDocDeleter {
	void operator()(duckdb_yyjson::yyjson_doc *doc) const {
		if (doc) {
			duckdb_yyjson::yyjson_doc_free(doc);
		}
	}
};

struct YyJsonMutDocDeleter {
	void operator()(duckdb_yyjson::yyjson_mut_doc *doc) const {
		if (doc) {
			duckdb_yyjson::yyjson_mut_doc_free(doc);
		}
	}
};

using YyJsonDoc = std::unique_ptr<duckdb_yyjson::yyjson_doc, YyJsonDocDeleter>;
using YyJsonMutDoc = std::unique_ptr<duckdb_yyjson::yyjson_mut_doc, YyJsonMutDocDeleter>;

YyJsonDoc ParseJsonLine(const string &line);
string GetJsonString(duckdb_yyjson::yyjson_val *obj, const char *key);
bool TryGetJsonInt64(duckdb_yyjson::yyjson_val *obj, const char *key, int64_t &out);
bool TryGetJsonDouble(duckdb_yyjson::yyjson_val *obj, const char *key, double &out);
string WriteJsonValue(duckdb_yyjson::yyjson_val *val);
string WriteJsonMutDoc(duckdb_yyjson::yyjson_mut_doc *doc);
string WriteJsonMutVal(duckdb_yyjson::yyjson_mut_val *val);

template <typename Fn>
void ForEachJsonArrayItem(duckdb_yyjson::yyjson_val *arr, Fn &&fn) {
	if (!arr || !duckdb_yyjson::yyjson_is_arr(arr)) {
		return;
	}
	duckdb_yyjson::yyjson_arr_iter iter;
	duckdb_yyjson::yyjson_arr_iter_init(arr, &iter);
	while (auto *item = duckdb_yyjson::yyjson_arr_iter_next(&iter)) {
		fn(item);
	}
}

//! Map harness role/speaker strings to ATIF-v1.8 source values: "system", "user", or "agent".
string NormalizeAtifSource(const string &raw_role);

//! Extract plain text from a string value or an array of text content blocks.
string ExtractJsonTextContent(duckdb_yyjson::yyjson_val *val);

//! Parse Anthropic/Claude/Cursor-style content (string or array of text/thinking/tool_use/tool_result blocks).
void ParseContentBlocks(duckdb_yyjson::yyjson_val *content, NormalizedTraceStep &step);

//! Initialize a NormalizedTraceStep with provenance fields copied from `delta`.
NormalizedTraceStep InitStepFromDelta(const TraceDeltaLine &delta);

//! Append `text` onto `target`, separated by `\n` when `target` is non-empty.
void AppendTextLine(string &target, const string &text);

//! Populate `step.metrics` from common OpenAI/Anthropic/Gemini/ATIF token usage objects.
void ParseTokenMetrics(duckdb_yyjson::yyjson_val *usage_obj, AtifMetrics &metrics);

} // namespace duckdb
