#include "trace_harness_factory.hpp"

#include "harness/antigravity_harness.hpp"
#include "harness/claude_code_harness.hpp"
#include "harness/codex_harness.hpp"
#include "harness/cursor_harness.hpp"
#include "harness/generic_jsonl_harness.hpp"

namespace duckdb {
namespace {

vector<unique_ptr<TraceHarness>> BuildBuiltinHarnesses() {
	vector<unique_ptr<TraceHarness>> harnesses;
	harnesses.push_back(make_uniq<CodexHarness>());
	harnesses.push_back(make_uniq<ClaudeCodeHarness>());
	harnesses.push_back(make_uniq<AntigravityHarness>());
	harnesses.push_back(make_uniq<CursorHarness>());
	return harnesses;
}

} // namespace

const vector<unique_ptr<TraceHarness>> &TraceHarnessFactory::GetBuiltinHarnesses() {
	static const auto harnesses = BuildBuiltinHarnesses();
	return harnesses;
}

unique_ptr<TraceHarness> TraceHarnessFactory::Create(const string &name) {
	if (name == "codex") {
		return make_uniq<CodexHarness>();
	}
	if (name == "claude-code") {
		return make_uniq<ClaudeCodeHarness>();
	}
	if (name == "antigravity") {
		return make_uniq<AntigravityHarness>();
	}
	if (name == "cursor") {
		return make_uniq<CursorHarness>();
	}
	return make_uniq<GenericJsonlHarness>(name);
}

} // namespace duckdb
