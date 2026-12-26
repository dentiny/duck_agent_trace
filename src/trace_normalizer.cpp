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
	string subscription = DEFAULT_SUBSCRIPTION_NAME;
	string root_dir;
	string harness;
	bool commit = false;
};

struct NormalizeState : public GlobalTableFunctionState {
	bool initialized = false;
	NormalizeResultPtr result;
	idx_t offset = 0;
};

unique_ptr<FunctionData> BindNormalizeDeltas(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &types, vector<Identifier> &names) {
	auto data = make_uniq<NormalizeBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(parameter.second, "state_catalog"));
		} else if (param_name == "subscription") {
			data->subscription = ParseNonBlankString(parameter.second, "subscription");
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
		auto deltas = ReadTraceDeltas(context, bind_data.state_catalog, bind_data.root_dir, bind_data.harness,
		                              bind_data.commit, bind_data.subscription);
		if (deltas && deltas->lines && deltas->lines_len > 0) {
			const AgentTraceNormalizeRequest req {deltas->lines, deltas->lines_len};
			AgentTraceNormalizeResult *raw_res = nullptr;
			char *err = nullptr;
			const int32_t rc = agent_trace_ffi_normalize_deltas(&req, &raw_res, &err);
			state.result.reset(raw_res);
			CheckFfiResult(rc, err);
		}
		state.initialized = true;
	}

	const idx_t total = state.result ? state.result->steps_len : 0;
	const idx_t count = MinValue<idx_t>(total - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &step = state.result->steps[state.offset + i];
		output.SetValue(0, i, FfiVarchar(step.file_key));
		output.SetValue(1, i, FfiVarchar(step.harness));
		output.SetValue(2, i, FfiVarchar(step.session_id));
		output.SetValue(3, i, Value::BIGINT(static_cast<int64_t>(step.generation)));
		output.SetValue(4, i, Value::BIGINT(static_cast<int64_t>(step.line_offset)));
		output.SetValue(5, i, Value::BIGINT(step.step_id));
		output.SetValue(6, i, FfiNullableVarchar(step.timestamp));
		output.SetValue(7, i, FfiVarchar(step.source));
		output.SetValue(8, i, FfiNullableVarchar(step.model_name));
		output.SetValue(9, i, FfiVarchar(step.message));
		output.SetValue(10, i, FfiNullableVarchar(step.reasoning_content));
		output.SetValue(11, i, FfiNullableVarchar(step.tool_calls_json));
		output.SetValue(12, i, FfiNullableVarchar(step.observation_json));
		output.SetValue(13, i, FfiOptBigInt(step.input_tokens));
		output.SetValue(14, i, FfiOptBigInt(step.cached_tokens));
		output.SetValue(15, i, FfiOptBigInt(step.output_tokens));
		output.SetValue(16, i, FfiOptDouble(step.cost_usd));
		output.SetValue(17, i, FfiVarchar(step.atif_step_json));
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

void RegisterTraceNormalizer(ExtensionLoader &loader) {
	TableFunction function("normalize_agent_trace_deltas", {}, NormalizeDeltasFunction, BindNormalizeDeltas,
	                       InitNormalizeDeltas);
	function.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("subscription", LogicalType::VARCHAR);
		options.Add("root_dir", LogicalType::VARCHAR);
		options.Add("harness", LogicalType::VARCHAR);
		options.Add("commit", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(function);
}

} // namespace duckdb
