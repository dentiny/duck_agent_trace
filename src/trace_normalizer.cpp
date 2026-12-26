#include "trace_normalizer.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "json_utils.hpp"
#include "trace_delta_reader.hpp"
#include "trace_harness_factory.hpp"
#include "trace_utils.hpp"

#include <utility>

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT(google-build-using-namespace)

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
	vector<int64_t> step_ids;
	idx_t offset = 0;
};

void AddStringFieldIfNonEmpty(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, const string &val) {
	if (!val.empty()) {
		yyjson_mut_obj_add_strncpy(doc, obj, key, val.data(), val.size());
	}
}

yyjson_mut_val *BuildToolCallsArray(yyjson_mut_doc *doc, const vector<AtifToolCall> &tool_calls) {
	yyjson_mut_val *arr = yyjson_mut_arr(doc);
	for (const auto &call : tool_calls) {
		yyjson_mut_val *obj = yyjson_mut_obj(doc);
		AddStringFieldIfNonEmpty(doc, obj, "tool_call_id", call.tool_call_id);
		AddStringFieldIfNonEmpty(doc, obj, "function_name", call.function_name);
		if (!call.arguments_json.empty()) {
			auto parsed = ParseJsonLine(call.arguments_json);
			yyjson_val *parsed_root = parsed ? yyjson_doc_get_root(parsed.get()) : nullptr;
			if (parsed_root && yyjson_is_obj(parsed_root)) {
				yyjson_mut_obj_add_val(doc, obj, "arguments", yyjson_val_mut_copy(doc, parsed_root));
			} else {
				yyjson_mut_val *wrapped = yyjson_mut_obj(doc);
				yyjson_mut_obj_add_strncpy(doc, wrapped, "raw", call.arguments_json.data(), call.arguments_json.size());
				yyjson_mut_obj_add_val(doc, obj, "arguments", wrapped);
			}
		} else {
			yyjson_mut_obj_add_val(doc, obj, "arguments", yyjson_mut_obj(doc));
		}
		yyjson_mut_arr_append(arr, obj);
	}
	return arr;
}

yyjson_mut_val *BuildObservationObj(yyjson_mut_doc *doc, const vector<AtifObservationResult> &observations) {
	yyjson_mut_val *obs_obj = yyjson_mut_obj(doc);
	yyjson_mut_val *results = yyjson_mut_arr(doc);
	for (const auto &res : observations) {
		yyjson_mut_val *item = yyjson_mut_obj(doc);
		AddStringFieldIfNonEmpty(doc, item, "source_call_id", res.source_call_id);
		yyjson_mut_obj_add_strncpy(doc, item, "content", res.content.data(), res.content.size());
		yyjson_mut_arr_append(results, item);
	}
	yyjson_mut_obj_add_val(doc, obs_obj, "results", results);
	return obs_obj;
}

yyjson_mut_val *BuildMetricsObj(yyjson_mut_doc *doc, const AtifMetrics &metrics) {
	yyjson_mut_val *obj = yyjson_mut_obj(doc);
	if (metrics.has_input_tokens) {
		yyjson_mut_obj_add_sint(doc, obj, "prompt_tokens", metrics.input_tokens);
	}
	if (metrics.has_cached_tokens) {
		yyjson_mut_obj_add_sint(doc, obj, "cached_tokens", metrics.cached_tokens);
	}
	if (metrics.has_output_tokens) {
		yyjson_mut_obj_add_sint(doc, obj, "completion_tokens", metrics.output_tokens);
	}
	if (metrics.has_cost_usd) {
		yyjson_mut_obj_add_real(doc, obj, "cost_usd", metrics.cost_usd);
	}
	return obj;
}

yyjson_mut_val *BuildAtifStepObj(yyjson_mut_doc *doc, const NormalizedTraceStep &step, int64_t step_id) {
	yyjson_mut_val *obj = yyjson_mut_obj(doc);
	yyjson_mut_obj_add_sint(doc, obj, "step_id", step_id);
	AddStringFieldIfNonEmpty(doc, obj, "timestamp", step.timestamp);
	yyjson_mut_obj_add_strncpy(doc, obj, "source", step.source.data(), step.source.size());
	AddStringFieldIfNonEmpty(doc, obj, "model_name", step.model_name);
	yyjson_mut_obj_add_strncpy(doc, obj, "message", step.message.data(), step.message.size());
	AddStringFieldIfNonEmpty(doc, obj, "reasoning_content", step.reasoning_content);
	if (!step.tool_calls.empty()) {
		yyjson_mut_obj_add_val(doc, obj, "tool_calls", BuildToolCallsArray(doc, step.tool_calls));
	}
	if (!step.observations.empty()) {
		yyjson_mut_obj_add_val(doc, obj, "observation", BuildObservationObj(doc, step.observations));
	}
	if (!step.metrics.Empty()) {
		yyjson_mut_obj_add_val(doc, obj, "metrics", BuildMetricsObj(doc, step.metrics));
	}
	if (!step.extra_json.empty()) {
		auto parsed = ParseJsonLine(step.extra_json);
		yyjson_val *parsed_root = parsed ? yyjson_doc_get_root(parsed.get()) : nullptr;
		if (parsed_root && yyjson_is_obj(parsed_root)) {
			yyjson_mut_obj_add_val(doc, obj, "extra", yyjson_val_mut_copy(doc, parsed_root));
		}
	}
	return obj;
}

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
		auto normalized = NormalizeTraceDeltas(delta_batch.lines);
		state.steps = std::move(normalized.steps);
		state.step_ids.reserve(state.steps.size());
		unordered_map<string, int64_t> per_session_seq;
		for (const auto &step : state.steps) {
			const string key = step.harness + ":" + step.session_id;
			state.step_ids.push_back(++per_session_seq[key]);
		}
		state.initialized = true;
	}

	const idx_t count = MinValue<idx_t>(state.steps.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &step = state.steps[state.offset + i];
		const int64_t step_id = state.step_ids[state.offset + i];
		output.SetValue(0, i, Value(step.file_key));
		output.SetValue(1, i, Value(step.harness));
		output.SetValue(2, i, Value(step.session_id));
		output.SetValue(3, i, Value::BIGINT(step.generation));
		output.SetValue(4, i, Value::BIGINT(step.line_offset));
		output.SetValue(5, i, Value::BIGINT(step_id));
		output.SetValue(6, i, NullableVarchar(step.timestamp));
		output.SetValue(7, i, Value(step.source));
		output.SetValue(8, i, NullableVarchar(step.model_name));
		output.SetValue(9, i, Value(step.message));
		output.SetValue(10, i, NullableVarchar(step.reasoning_content));
		output.SetValue(11, i, NullableVarchar(SerializeAtifToolCallsJson(step.tool_calls)));
		output.SetValue(12, i, NullableVarchar(SerializeAtifObservationJson(step.observations)));
		output.SetValue(13, i,
		                step.metrics.has_input_tokens ? Value::BIGINT(step.metrics.input_tokens)
		                                              : Value(LogicalType::BIGINT));
		output.SetValue(14, i,
		                step.metrics.has_cached_tokens ? Value::BIGINT(step.metrics.cached_tokens)
		                                               : Value(LogicalType::BIGINT));
		output.SetValue(15, i,
		                step.metrics.has_output_tokens ? Value::BIGINT(step.metrics.output_tokens)
		                                               : Value(LogicalType::BIGINT));
		output.SetValue(16, i,
		                step.metrics.has_cost_usd ? Value::DOUBLE(step.metrics.cost_usd) : Value(LogicalType::DOUBLE));
		output.SetValue(17, i, Value(SerializeAtifStepJson(step, step_id)));
	}
	state.offset += count;
	output.SetCardinality(count);
}

} // namespace

NormalizedTraceBatch NormalizeTraceDeltas(const vector<TraceDeltaLine> &deltas) {
	unordered_map<string, unique_ptr<TraceHarness>> harnesses;
	NormalizedTraceBatch batch;
	for (const auto &delta : deltas) {
		auto &harness = harnesses[delta.harness];
		if (!harness) {
			harness = TraceHarnessFactory::Create(delta.harness);
		}
		harness->NormalizeLine(delta, batch);
	}
	return batch;
}

string SerializeAtifToolCallsJson(const vector<AtifToolCall> &tool_calls) {
	if (tool_calls.empty()) {
		return "";
	}
	YyJsonMutDoc doc(yyjson_mut_doc_new(nullptr));
	yyjson_mut_val *arr = BuildToolCallsArray(doc.get(), tool_calls);
	return WriteJsonMutVal(arr);
}

string SerializeAtifObservationJson(const vector<AtifObservationResult> &observations) {
	if (observations.empty()) {
		return "";
	}
	YyJsonMutDoc doc(yyjson_mut_doc_new(nullptr));
	yyjson_mut_val *obj = BuildObservationObj(doc.get(), observations);
	return WriteJsonMutVal(obj);
}

string SerializeAtifStepJson(const NormalizedTraceStep &step, int64_t step_id) {
	YyJsonMutDoc doc(yyjson_mut_doc_new(nullptr));
	yyjson_mut_val *root = BuildAtifStepObj(doc.get(), step, step_id);
	yyjson_mut_doc_set_root(doc.get(), root);
	return WriteJsonMutDoc(doc.get());
}

string SerializeAtifTrajectoryJson(const string &harness, const string &session_id, const SessionMetadataUpdate &meta,
                                   const vector<NormalizedTraceStep> &steps, int64_t first_step_id) {
	YyJsonMutDoc doc(yyjson_mut_doc_new(nullptr));
	yyjson_mut_val *root = yyjson_mut_obj(doc.get());
	yyjson_mut_obj_add_str(doc.get(), root, "schema_version", ATIF_SCHEMA_VERSION);
	yyjson_mut_obj_add_strncpy(doc.get(), root, "session_id", session_id.data(), session_id.size());

	yyjson_mut_val *agent = yyjson_mut_obj(doc.get());
	yyjson_mut_obj_add_strncpy(doc.get(), agent, "name", harness.data(), harness.size());
	AddStringFieldIfNonEmpty(doc.get(), agent, "model_name", meta.model_name);
	yyjson_mut_obj_add_val(doc.get(), root, "agent", agent);

	yyjson_mut_val *steps_arr = yyjson_mut_arr(doc.get());
	int64_t step_id = first_step_id;
	AtifMetrics total_metrics;
	for (const auto &step : steps) {
		yyjson_mut_arr_append(steps_arr, BuildAtifStepObj(doc.get(), step, step_id++));
		if (step.metrics.has_input_tokens) {
			total_metrics.has_input_tokens = true;
			total_metrics.input_tokens += step.metrics.input_tokens;
		}
		if (step.metrics.has_cached_tokens) {
			total_metrics.has_cached_tokens = true;
			total_metrics.cached_tokens += step.metrics.cached_tokens;
		}
		if (step.metrics.has_output_tokens) {
			total_metrics.has_output_tokens = true;
			total_metrics.output_tokens += step.metrics.output_tokens;
		}
		if (step.metrics.has_cost_usd) {
			total_metrics.has_cost_usd = true;
			total_metrics.cost_usd += step.metrics.cost_usd;
		}
	}
	yyjson_mut_obj_add_val(doc.get(), root, "steps", steps_arr);

	if (!total_metrics.Empty()) {
		yyjson_mut_val *final_metrics = yyjson_mut_obj(doc.get());
		if (total_metrics.has_input_tokens) {
			yyjson_mut_obj_add_sint(doc.get(), final_metrics, "total_prompt_tokens", total_metrics.input_tokens);
		}
		if (total_metrics.has_cached_tokens) {
			yyjson_mut_obj_add_sint(doc.get(), final_metrics, "total_cached_tokens", total_metrics.cached_tokens);
		}
		if (total_metrics.has_output_tokens) {
			yyjson_mut_obj_add_sint(doc.get(), final_metrics, "total_completion_tokens", total_metrics.output_tokens);
		}
		if (total_metrics.has_cost_usd) {
			yyjson_mut_obj_add_real(doc.get(), final_metrics, "total_cost_usd", total_metrics.cost_usd);
		}
		yyjson_mut_obj_add_sint(doc.get(), final_metrics, "total_steps", static_cast<int64_t>(steps.size()));
		yyjson_mut_obj_add_val(doc.get(), root, "final_metrics", final_metrics);
	}

	yyjson_mut_doc_set_root(doc.get(), root);
	return WriteJsonMutDoc(doc.get());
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
