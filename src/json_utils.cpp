#include "json_utils.hpp"

#include "duckdb/common/string_util.hpp"
#include "trace_harness.hpp"

#include <cstdlib>
#include <utility>

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT(google-build-using-namespace)

YyJsonDoc ParseJsonLine(const string &line) {
	return YyJsonDoc(yyjson_read(line.data(), line.size(), 0));
}

string GetJsonString(yyjson_val *obj, const char *key) {
	if (!obj || !yyjson_is_obj(obj)) {
		return "";
	}
	yyjson_val *val = yyjson_obj_get(obj, key);
	if (!val || !yyjson_is_str(val)) {
		return "";
	}
	return string(yyjson_get_str(val), yyjson_get_len(val));
}

bool TryGetJsonInt64(yyjson_val *obj, const char *key, int64_t &out) {
	if (!obj || !yyjson_is_obj(obj)) {
		return false;
	}
	yyjson_val *val = yyjson_obj_get(obj, key);
	if (!val || !yyjson_is_int(val)) {
		return false;
	}
	out = yyjson_get_sint(val);
	return true;
}

bool TryGetJsonDouble(yyjson_val *obj, const char *key, double &out) {
	if (!obj || !yyjson_is_obj(obj)) {
		return false;
	}
	yyjson_val *val = yyjson_obj_get(obj, key);
	if (!val || !yyjson_is_num(val)) {
		return false;
	}
	out = yyjson_get_num(val);
	return true;
}

string WriteJsonValue(yyjson_val *val) {
	if (!val) {
		return "";
	}
	size_t len = 0;
	char *raw = yyjson_val_write(val, 0, &len);
	if (!raw) {
		return "";
	}
	string out(raw, len);
	std::free(raw);
	return out;
}

string WriteJsonMutDoc(yyjson_mut_doc *doc) {
	if (!doc) {
		return "";
	}
	size_t len = 0;
	char *raw = yyjson_mut_write(doc, 0, &len);
	if (!raw) {
		return "";
	}
	string out(raw, len);
	std::free(raw);
	return out;
}

string WriteJsonMutVal(yyjson_mut_val *val) {
	if (!val) {
		return "";
	}
	size_t len = 0;
	char *raw = yyjson_mut_val_write(val, 0, &len);
	if (!raw) {
		return "";
	}
	string out(raw, len);
	std::free(raw);
	return out;
}

string NormalizeAtifSource(const string &raw_role) {
	const string lowered = StringUtil::Lower(raw_role);
	if (lowered == "user" || lowered == "human") {
		return "user";
	}
	if (lowered == "system" || lowered == "developer") {
		return "system";
	}
	return "agent";
}

void AppendTextLine(string &target, const string &text) {
	if (text.empty()) {
		return;
	}
	if (!target.empty()) {
		target.push_back('\n');
	}
	target.append(text);
}

string ExtractJsonTextContent(yyjson_val *val) {
	if (!val) {
		return "";
	}
	if (yyjson_is_str(val)) {
		return string(yyjson_get_str(val), yyjson_get_len(val));
	}
	if (yyjson_is_arr(val)) {
		string combined;
		ForEachJsonArrayItem(val, [&](yyjson_val *item) {
			if (yyjson_is_str(item)) {
				AppendTextLine(combined, string(yyjson_get_str(item), yyjson_get_len(item)));
			} else if (yyjson_is_obj(item)) {
				const string text = GetJsonString(item, "text");
				if (!text.empty()) {
					AppendTextLine(combined, text);
				}
			}
		});
		return combined;
	}
	if (yyjson_is_obj(val)) {
		const string text = GetJsonString(val, "text");
		return text.empty() ? WriteJsonValue(val) : text;
	}
	return WriteJsonValue(val);
}

void ParseContentBlocks(yyjson_val *content, NormalizedTraceStep &step) {
	if (!content) {
		return;
	}
	if (yyjson_is_str(content)) {
		AppendTextLine(step.message, string(yyjson_get_str(content), yyjson_get_len(content)));
		return;
	}
	if (!yyjson_is_arr(content)) {
		return;
	}

	ForEachJsonArrayItem(content, [&](yyjson_val *block) {
		if (yyjson_is_str(block)) {
			AppendTextLine(step.message, string(yyjson_get_str(block), yyjson_get_len(block)));
			return;
		}
		if (!yyjson_is_obj(block)) {
			return;
		}
		const string block_type = GetJsonString(block, "type");
		if (block_type == "text" || block_type == "input_text" || block_type == "output_text" || block_type.empty()) {
			AppendTextLine(step.message, GetJsonString(block, "text"));
		} else if (block_type == "thinking" || block_type == "reasoning") {
			string thinking = GetJsonString(block, "thinking");
			if (thinking.empty()) {
				thinking = GetJsonString(block, "text");
			}
			AppendTextLine(step.reasoning_content, thinking);
		} else if (block_type == "tool_use") {
			AtifToolCall call;
			call.tool_call_id = GetJsonString(block, "id");
			call.function_name = GetJsonString(block, "name");
			call.arguments_json = WriteJsonValue(yyjson_obj_get(block, "input"));
			if (call.arguments_json.empty()) {
				call.arguments_json = "{}";
			}
			step.tool_calls.push_back(std::move(call));
		} else if (block_type == "tool_result") {
			AtifObservationResult obs;
			obs.source_call_id = GetJsonString(block, "tool_use_id");
			obs.content = ExtractJsonTextContent(yyjson_obj_get(block, "content"));
			step.observations.push_back(std::move(obs));
		}
	});
}

NormalizedTraceStep InitStepFromDelta(const TraceDeltaLine &delta) {
	NormalizedTraceStep step;
	step.file_key = delta.file_key;
	step.harness = delta.harness;
	step.session_id = delta.session_id;
	step.generation = delta.generation;
	step.line_offset = delta.line_offset;
	return step;
}

void ParseTokenMetrics(yyjson_val *usage_obj, AtifMetrics &metrics) {
	if (!usage_obj || !yyjson_is_obj(usage_obj)) {
		return;
	}
	int64_t val = 0;
	if (TryGetJsonInt64(usage_obj, "prompt_tokens", val) || TryGetJsonInt64(usage_obj, "input_tokens", val) ||
	    TryGetJsonInt64(usage_obj, "promptTokenCount", val)) {
		metrics.has_input_tokens = true;
		metrics.input_tokens = val;
	}
	if (TryGetJsonInt64(usage_obj, "cached_tokens", val) || TryGetJsonInt64(usage_obj, "cached_input_tokens", val) ||
	    TryGetJsonInt64(usage_obj, "cache_read_input_tokens", val) ||
	    TryGetJsonInt64(usage_obj, "cachedContentTokenCount", val)) {
		metrics.has_cached_tokens = true;
		metrics.cached_tokens = val;
	}
	if (TryGetJsonInt64(usage_obj, "completion_tokens", val) || TryGetJsonInt64(usage_obj, "output_tokens", val) ||
	    TryGetJsonInt64(usage_obj, "candidatesTokenCount", val)) {
		metrics.has_output_tokens = true;
		metrics.output_tokens = val;
	}
	double cost = 0.0;
	if (TryGetJsonDouble(usage_obj, "cost_usd", cost)) {
		metrics.has_cost_usd = true;
		metrics.cost_usd = cost;
	}
}

} // namespace duckdb
