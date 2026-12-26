#include "trace_normalizer.hpp"

#include "agent_trace_ffi.h"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "rust_ffi.hpp"
#include "trace_delta_reader.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

namespace {

struct NormalizeBindData : public TableFunctionData {
	Identifier state_catalog;
	string root_dir;
	string harness;
	bool commit = false;
};

struct NormalizeState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<NormalizedTraceStep> steps;
	idx_t offset = 0;
};

Value NullableVarchar(const string &val) {
	return val.empty() ? Value(LogicalType::VARCHAR) : Value(val);
}

unique_ptr<FunctionData> BindNormalizeDeltas(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<NormalizeBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(parameter.second, "state_catalog"));
		} else if (param_name == "root_dir") {
			data->root_dir = ParseNonBlankString(parameter.second, "root_dir");
		} else if (param_name == "harness") {
			data->harness = ParseNonBlankString(parameter.second, "harness");
		} else if (param_name == "commit") {
			if (parameter.second.IsNull()) {
				throw InvalidInputException("commit must not be NULL");
			}
			data->commit = BooleanValue::Get(parameter.second);
		}
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}

	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT,
	         LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,
	         LogicalType::DOUBLE,  LogicalType::VARCHAR};
	names = {"file_key",    "harness",      "session_id",    "generation",    "line_offset",       "step_id",
	         "timestamp",   "source",       "model_name",    "message",       "reasoning_content", "tool_calls",
	         "observation", "input_tokens", "cached_tokens", "output_tokens", "cost_usd",          "atif_step_json"};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> InitNormalizeDeltas(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<NormalizeState>();
}

void NormalizeDeltasFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<NormalizeState>();
	if (!state.initialized) {
		const auto &bind_data = input.bind_data->Cast<NormalizeBindData>();
		const auto delta_batch =
		    ReadTraceDeltas(context, bind_data.state_catalog, bind_data.root_dir, bind_data.harness, bind_data.commit);
		state.steps = NormalizeTraceDeltas(delta_batch.lines);
		state.initialized = true;
	}

	const idx_t count = MinValue<idx_t>(state.steps.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &step = state.steps[state.offset + i];
		output.SetValue(0, i, Value(step.file_key));
		output.SetValue(1, i, Value(step.harness));
		output.SetValue(2, i, Value(step.session_id));
		output.SetValue(3, i, Value::BIGINT(step.generation));
		output.SetValue(4, i, Value::BIGINT(step.line_offset));
		output.SetValue(5, i, Value::BIGINT(step.step_id));
		output.SetValue(6, i, NullableVarchar(step.timestamp));
		output.SetValue(7, i, Value(step.source));
		output.SetValue(8, i, NullableVarchar(step.model_name));
		output.SetValue(9, i, Value(step.message));
		output.SetValue(10, i, NullableVarchar(step.reasoning_content));
		output.SetValue(11, i, NullableVarchar(step.tool_calls_json));
		output.SetValue(12, i, NullableVarchar(step.observation_json));
		output.SetValue(13, i, step.has_input_tokens ? Value::BIGINT(step.input_tokens) : Value(LogicalType::BIGINT));
		output.SetValue(14, i,
		                step.has_cached_tokens ? Value::BIGINT(step.cached_tokens) : Value(LogicalType::BIGINT));
		output.SetValue(15, i,
		                step.has_output_tokens ? Value::BIGINT(step.output_tokens) : Value(LogicalType::BIGINT));
		output.SetValue(16, i, step.has_cost_usd ? Value::DOUBLE(step.cost_usd) : Value(LogicalType::DOUBLE));
		output.SetValue(17, i, Value(step.atif_step_json));
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

vector<NormalizedTraceStep> NormalizeTraceDeltas(const vector<TraceDeltaLine> &deltas) {
	if (deltas.empty()) {
		return {};
	}

	vector<AgentTraceDeltaLine> ffi_lines;
	ffi_lines.reserve(deltas.size());
	for (const auto &delta : deltas) {
		ffi_lines.push_back(AgentTraceDeltaLine {
		    ToFfiStr(delta.file_key),
		    ToFfiStr(delta.harness),
		    ToFfiStr(delta.session_id),
		    static_cast<uint64_t>(delta.generation),
		    static_cast<uint64_t>(delta.line_offset),
		    static_cast<uint64_t>(delta.line_bytes),
		    ToFfiStr(delta.line),
		});
	}

	const AgentTraceNormalizeRequest req {ffi_lines.data(), ffi_lines.size()};
	AgentTraceNormalizeResult *raw_res = nullptr;
	char *err = nullptr;
	const int32_t rc = agent_trace_ffi_normalize_deltas(&req, &raw_res, &err);
	NormalizeResultPtr res(raw_res);
	CheckFfiResult(rc, err);

	vector<NormalizedTraceStep> steps;
	if (res && res->steps && res->steps_len > 0) {
		steps.reserve(res->steps_len);
		for (size_t i = 0; i < res->steps_len; i++) {
			const auto &item = res->steps[i];
			NormalizedTraceStep step;
			step.file_key = FromFfiStr(item.file_key);
			step.harness = FromFfiStr(item.harness);
			step.session_id = FromFfiStr(item.session_id);
			step.generation = static_cast<int64_t>(item.generation);
			step.line_offset = static_cast<int64_t>(item.line_offset);
			step.step_id = item.step_id;
			step.timestamp = FromFfiStr(item.timestamp);
			step.source = FromFfiStr(item.source);
			step.model_name = FromFfiStr(item.model_name);
			step.message = FromFfiStr(item.message);
			step.reasoning_content = FromFfiStr(item.reasoning_content);
			step.tool_calls_json = FromFfiStr(item.tool_calls_json);
			step.observation_json = FromFfiStr(item.observation_json);
			step.has_input_tokens = item.input_tokens.is_some;
			step.input_tokens = item.input_tokens.value;
			step.has_cached_tokens = item.cached_tokens.is_some;
			step.cached_tokens = item.cached_tokens.value;
			step.has_output_tokens = item.output_tokens.is_some;
			step.output_tokens = item.output_tokens.value;
			step.has_cost_usd = item.cost_usd.is_some;
			step.cost_usd = item.cost_usd.value;
			step.atif_step_json = FromFfiStr(item.atif_step_json);
			steps.push_back(std::move(step));
		}
	}
	return steps;
}

void RegisterTraceNormalizer(ExtensionLoader &loader) {
	TableFunction function("normalize_agent_trace_deltas", {}, NormalizeDeltasFunction, BindNormalizeDeltas,
	                       InitNormalizeDeltas);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("root_dir", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
		options.Add("commit", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
