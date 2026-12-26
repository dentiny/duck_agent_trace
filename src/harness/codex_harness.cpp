#include "harness/codex_harness.hpp"

#include "atif_types.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "json_utils.hpp"

#include <utility>

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT(google-build-using-namespace)

string CodexHarness::Name() const {
	return "codex";
}

string CodexHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".codex", "sessions");
}

void CodexHarness::NormalizeLine(const TraceDeltaLine &delta, NormalizedTraceBatch &out) const {
	auto doc = ParseJsonLine(delta.line);
	yyjson_val *root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
	if (!root || !yyjson_is_obj(root)) {
		out.skipped_malformed_lines++;
		return;
	}

	const string entry_type = GetJsonString(root, "type");
	yyjson_val *payload = yyjson_obj_get(root, "payload");
	if (!payload || !yyjson_is_obj(payload)) {
		JsonlTraceHarness::NormalizeLine(delta, out);
		return;
	}

	const string timestamp = GetJsonString(root, "timestamp");
	if (entry_type == "session_meta" || entry_type == "turn_context") {
		SessionMetadataUpdate meta;
		meta.harness = delta.harness;
		meta.session_id = delta.session_id;
		meta.workspace_uri = GetJsonString(payload, "cwd");
		meta.model_provider = GetJsonString(payload, "model_provider");
		meta.model_name = GetJsonString(payload, "model");
		meta.first_event_ts = timestamp;
		meta.last_event_ts = timestamp;
		if (yyjson_val *git = yyjson_obj_get(payload, "git")) {
			meta.git_repo = GetJsonString(git, "repository_url");
			meta.git_branch = GetJsonString(git, "branch");
		}
		out.RecordSessionMetadata(meta);
		return;
	}

	if (entry_type == "event_msg") {
		const string sub_type = GetJsonString(payload, "type");
		if (sub_type == "token_count") {
			yyjson_val *info = yyjson_obj_get(payload, "info");
			yyjson_val *usage = info ? yyjson_obj_get(info, "last_token_usage") : nullptr;
			if (!usage && info) {
				usage = yyjson_obj_get(info, "total_token_usage");
			}
			auto step = InitStepFromDelta(delta);
			step.timestamp = timestamp;
			step.source = "agent";
			ParseTokenMetrics(usage, step.metrics);
			if (!step.metrics.Empty()) {
				out.steps.push_back(std::move(step));
			}
		}
		return;
	}

	if (entry_type != "response_item") {
		JsonlTraceHarness::NormalizeLine(delta, out);
		return;
	}

	const string item_type = GetJsonString(payload, "type");
	auto step = InitStepFromDelta(delta);
	step.timestamp = timestamp;

	if (item_type == "message") {
		step.source = NormalizeAtifSource(GetJsonString(payload, "role"));
		ParseContentBlocks(yyjson_obj_get(payload, "content"), step);
	} else if (item_type == "reasoning") {
		step.source = "agent";
		ForEachJsonArrayItem(yyjson_obj_get(payload, "summary"), [&](yyjson_val *item) {
			AppendTextLine(step.reasoning_content, GetJsonString(item, "text"));
		});
		if (step.reasoning_content.empty()) {
			AppendTextLine(step.reasoning_content, ExtractJsonTextContent(yyjson_obj_get(payload, "content")));
		}
	} else if (item_type == "function_call" || item_type == "custom_tool_call") {
		step.source = "agent";
		AtifToolCall call;
		call.tool_call_id = GetJsonString(payload, "call_id");
		call.function_name = GetJsonString(payload, "name");
		yyjson_val *args = yyjson_obj_get(payload, "arguments");
		if (!args) {
			args = yyjson_obj_get(payload, "input");
		}
		call.arguments_json =
		    args ? (yyjson_is_str(args) ? string(yyjson_get_str(args), yyjson_get_len(args)) : WriteJsonValue(args))
		         : "{}";
		step.tool_calls.push_back(std::move(call));
	} else if (item_type == "function_call_output" || item_type == "custom_tool_call_output") {
		step.source = "agent";
		AtifObservationResult obs;
		obs.source_call_id = GetJsonString(payload, "call_id");
		obs.content = ExtractJsonTextContent(yyjson_obj_get(payload, "output"));
		step.observations.push_back(std::move(obs));
	} else {
		return;
	}

	if (!timestamp.empty()) {
		SessionMetadataUpdate meta;
		meta.harness = delta.harness;
		meta.session_id = delta.session_id;
		meta.first_event_ts = timestamp;
		meta.last_event_ts = timestamp;
		out.RecordSessionMetadata(meta);
	}
	out.steps.push_back(std::move(step));
}

string CodexHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	const string stem = JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
	if (stem.size() >= UUID::STRING_SIZE) {
		const string tail = stem.substr(stem.size() - UUID::STRING_SIZE);
		hugeint_t parsed_uuid;
		if (UUID::FromString(string_t(tail), parsed_uuid, true)) {
			return tail;
		}
	}
	return stem;
}

} // namespace duckdb
