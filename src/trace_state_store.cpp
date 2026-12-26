#include "trace_state_store.hpp"

#include "agent_trace_embedded_queries.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "rust_ffi.hpp"
#include "trace_utils.hpp"

namespace duckdb {

vector<StoredWatermark> LoadFileWatermarks(Connection &conn, const Identifier &state_catalog,
                                           const string &subscription) {
	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_LOAD_FILE_WATERMARKS, state_catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	vector<Value> params {Value(subscription)};
	auto res = stmt->Execute(params);
	if (res->HasError()) {
		res->ThrowError();
	}
	vector<StoredWatermark> rows;
	while (auto chunk = res->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			StoredWatermark wm;
			wm.file_key = StringValue::Get(chunk->GetValue(0, row));
			wm.harness = StringValue::Get(chunk->GetValue(1, row));
			wm.session_id = StringValue::Get(chunk->GetValue(2, row));
			wm.generation = BigIntValue::Get(chunk->GetValue(3, row));
			wm.acked_offset = BigIntValue::Get(chunk->GetValue(4, row));
			wm.cursor_token = StringValue::Get(chunk->GetValue(5, row));
			wm.prefix_4k_sha256 = StringValue::Get(chunk->GetValue(6, row));
			wm.last_mtime_ns = BigIntValue::Get(chunk->GetValue(7, row));
			wm.last_size = BigIntValue::Get(chunk->GetValue(8, row));
			rows.push_back(std::move(wm));
		}
	}
	return rows;
}

void UpsertFileWatermarks(Connection &conn, const Identifier &state_catalog, const string &subscription,
                          const AgentTraceWatermark *watermarks, size_t len) {
	if (!watermarks || len == 0) {
		return;
	}
	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_UPSERT_FILE_WATERMARK, state_catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	for (size_t i = 0; i < len; i++) {
		const auto &wm = watermarks[i];
		vector<Value> params {
		    Value(subscription),
		    FfiVarchar(wm.file_key),
		    FfiVarchar(wm.harness),
		    FfiVarchar(wm.session_id),
		    Value::BIGINT(static_cast<int64_t>(wm.generation)),
		    Value::BIGINT(static_cast<int64_t>(wm.acked_offset)),
		    FfiNullableVarchar(wm.cursor_token),
		    FfiNullableVarchar(wm.prefix_4k_sha256),
		    Value::BIGINT(wm.last_mtime_ns),
		    Value::BIGINT(static_cast<int64_t>(wm.last_size)),
		};
		auto exec_res = stmt->Execute(params);
		if (exec_res->HasError()) {
			exec_res->ThrowError();
		}
	}
}

vector<AgentTraceWatermark> ToFfiWatermarks(const vector<StoredWatermark> &watermarks) {
	vector<AgentTraceWatermark> out;
	out.reserve(watermarks.size());
	for (const auto &wm : watermarks) {
		out.push_back(AgentTraceWatermark {
		    ToFfiStr(wm.file_key),
		    ToFfiStr(wm.harness),
		    ToFfiStr(wm.session_id),
		    static_cast<uint64_t>(wm.generation),
		    static_cast<uint64_t>(wm.acked_offset),
		    ToFfiStr(wm.cursor_token),
		    ToFfiStr(wm.prefix_4k_sha256),
		    wm.last_mtime_ns,
		    static_cast<uint64_t>(wm.last_size),
		});
	}
	return out;
}

vector<StoredCursor> LoadSessionCursors(Connection &conn, const Identifier &state_catalog, const string &subscription) {
	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_LOAD_SESSION_CURSORS, state_catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	vector<Value> params {Value(subscription)};
	auto res = stmt->Execute(params);
	if (res->HasError()) {
		res->ThrowError();
	}
	vector<StoredCursor> rows;
	while (auto chunk = res->Fetch()) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			StoredCursor cur;
			cur.harness = StringValue::Get(chunk->GetValue(0, row));
			cur.session_id = StringValue::Get(chunk->GetValue(1, row));
			cur.flushed_step_idx = BigIntValue::Get(chunk->GetValue(2, row));
			cur.next_segment_idx = static_cast<uint32_t>(IntegerValue::Get(chunk->GetValue(3, row)));
			rows.push_back(std::move(cur));
		}
	}
	return rows;
}

void UpsertSessionCursors(Connection &conn, const Identifier &state_catalog, const string &subscription,
                          const AgentTraceSessionCursor *cursors, size_t len) {
	if (!cursors || len == 0) {
		return;
	}
	auto stmt = conn.Prepare(RenderCatalogSql(AGENT_TRACE_SQL_UPSERT_SESSION_CURSOR, state_catalog));
	if (stmt->HasError()) {
		stmt->GetErrorObject().Throw();
	}
	for (size_t i = 0; i < len; i++) {
		const auto &cur = cursors[i];
		vector<Value> params {
		    Value(subscription),
		    FfiVarchar(cur.harness),
		    FfiVarchar(cur.session_id),
		    Value::BIGINT(cur.flushed_step_idx),
		    Value::INTEGER(static_cast<int32_t>(cur.next_segment_idx)),
		};
		auto exec_res = stmt->Execute(params);
		if (exec_res->HasError()) {
			exec_res->ThrowError();
		}
	}
}

vector<AgentTraceSessionCursor> ToFfiCursors(const vector<StoredCursor> &cursors) {
	vector<AgentTraceSessionCursor> out;
	out.reserve(cursors.size());
	for (const auto &cur : cursors) {
		out.push_back(AgentTraceSessionCursor {
		    ToFfiStr(cur.harness),
		    ToFfiStr(cur.session_id),
		    cur.flushed_step_idx,
		    cur.next_segment_idx,
		});
	}
	return out;
}

} // namespace duckdb
