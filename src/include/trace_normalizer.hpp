#pragma once

#include "atif_types.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_harness.hpp"

namespace duckdb {

class ExtensionLoader;

//! Normalize raw JSONL delta lines into ATIF-v1.8 steps and session metadata updates by dispatching each line
//! to its corresponding `TraceHarness::NormalizeLine`.
NormalizedTraceBatch NormalizeTraceDeltas(const vector<TraceDeltaLine> &deltas);

//! Serialize tool calls to a compact ATIF-v1.8 JSON array, or empty string if `tool_calls` is empty.
string SerializeAtifToolCallsJson(const vector<AtifToolCall> &tool_calls);

//! Serialize observation results to a compact ATIF-v1.8 `{"results":[...]}` JSON object, or empty string if empty.
string SerializeAtifObservationJson(const vector<AtifObservationResult> &observations);

//! Serialize a single normalized step to an ATIF-v1.8 step JSON object with the given 1-based `step_id`.
string SerializeAtifStepJson(const NormalizedTraceStep &step, int64_t step_id);

//! Serialize a complete ATIF-v1.8 trajectory JSON document for a session or segment.
string SerializeAtifTrajectoryJson(const string &harness, const string &session_id, const SessionMetadataUpdate &meta,
                                   const vector<NormalizedTraceStep> &steps, int64_t first_step_id = 1);

void RegisterTraceNormalizer(ExtensionLoader &loader);

} // namespace duckdb
