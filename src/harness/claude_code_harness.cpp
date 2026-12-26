#include "harness/claude_code_harness.hpp"

#include "atif_types.hpp"
#include "duckdb/common/file_system.hpp"
#include "json_utils.hpp"

#include <utility>

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT(google-build-using-namespace)

string ClaudeCodeHarness::Name() const {
	return "claude-code";
}

string ClaudeCodeHarness::DefaultRoot(FileSystem &fs, const string &home_dir) const {
	return fs.JoinPath(home_dir, ".claude", "projects");
}

void ClaudeCodeHarness::NormalizeLine(const TraceDeltaLine &delta, NormalizedTraceBatch &out) const {
	auto doc = ParseJsonLine(delta.line);
	yyjson_val *root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
	if (!root || !yyjson_is_obj(root)) {
		out.skipped_malformed_lines++;
		return;
	}

	const string entry_type = GetJsonString(root, "type");
	if (entry_type == "progress" || entry_type == "file-history-snapshot") {
		return;
	}

	const string timestamp = GetJsonString(root, "timestamp");
	if (entry_type == "summary") {
		SessionMetadataUpdate meta;
		meta.harness = delta.harness;
		meta.session_id = delta.session_id;
		meta.title = GetJsonString(root, "summary");
		meta.first_event_ts = timestamp;
		meta.last_event_ts = timestamp;
		out.RecordSessionMetadata(meta);
		return;
	}

	yyjson_val *msg = yyjson_obj_get(root, "message");
	if (!msg || !yyjson_is_obj(msg)) {
		JsonlTraceHarness::NormalizeLine(delta, out);
		return;
	}

	auto step = InitStepFromDelta(delta);
	step.timestamp = timestamp;
	string role = GetJsonString(msg, "role");
	if (role.empty()) {
		role = entry_type;
	}
	step.source = NormalizeAtifSource(role);
	step.model_name = GetJsonString(msg, "model");
	ParseContentBlocks(yyjson_obj_get(msg, "content"), step);
	ParseTokenMetrics(yyjson_obj_get(msg, "usage"), step.metrics);
	double cost_usd = 0.0;
	if (TryGetJsonDouble(root, "costUSD", cost_usd)) {
		step.metrics.has_cost_usd = true;
		step.metrics.cost_usd = cost_usd;
	}

	SessionMetadataUpdate meta;
	meta.harness = delta.harness;
	meta.session_id = delta.session_id;
	meta.workspace_uri = GetJsonString(root, "cwd");
	meta.git_branch = GetJsonString(root, "gitBranch");
	meta.model_name = step.model_name;
	meta.first_event_ts = timestamp;
	meta.last_event_ts = timestamp;
	out.RecordSessionMetadata(meta);

	out.steps.push_back(std::move(step));
}

string ClaudeCodeHarness::ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const {
	if (rel_parts.size() >= 3 && rel_parts[rel_parts.size() - 2] == "subagents") {
		return rel_parts[rel_parts.size() - 3];
	}
	return JsonlTraceHarness::ExtractSessionId(file_path, rel_parts);
}

} // namespace duckdb
