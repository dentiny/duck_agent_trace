#include "trace_worker.hpp"

#include "duckdb/common/condition_variable.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "schema_migration.hpp"
#include "trace_subscription.hpp"
#include "trace_sync.hpp"
#include "trace_utils.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace duckdb {

namespace {

constexpr const char *WORKER_CACHE_KEY = "agent_trace_worker_manager";
constexpr auto MAX_IDLE_WAKE_INTERVAL = std::chrono::milliseconds(500);

Value CurrentTimestampTz() {
	return Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
}

Value NullableVarchar(const string &val) {
	return val.empty() ? Value(LogicalType::VARCHAR) : Value(val);
}

struct SubscriptionWorkerStats {
	uint64_t cycles_completed = 0;
	uint64_t total_lines_read = 0;
	uint64_t total_steps_normalized = 0;
	uint64_t total_segments_written = 0;
	uint64_t error_count = 0;
	Value last_sync_at = Value(LogicalType::TIMESTAMP_TZ);
	std::optional<uint64_t> last_lance_version;
	string last_error;
};

struct StartSummary {
	bool running = false;
	string state_catalog;
	string subscription_filter;
	Value started_at = Value(LogicalType::TIMESTAMP_TZ);
};

struct StopSummary {
	bool was_running = false;
	string state_catalog;
	uint64_t cycles_completed = 0;
	uint64_t total_segments_written = 0;
	uint64_t total_errors = 0;
};

struct StatusRow {
	bool running = false;
	string state_catalog;
	string subscription;
	SubscriptionWorkerStats stats;
};

class TraceWorkerManager : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "agent_trace_worker_manager";
	}

	string GetObjectType() override {
		return ObjectType();
	}

	optional_idx GetEstimatedCacheMemory() const override {
		// Non-evictable entry tied to the DatabaseInstance lifetime.
		return optional_idx();
	}

	~TraceWorkerManager() override {
		Stop();
	}

	StartSummary Start(DatabaseInstance &db, const Identifier &catalog, const string &sub_filter, bool initial_sync)
	    DUCKDB_EXCLUDES(mu) {
		std::thread old_thread;
		StartSummary summary;

		{
			annotated_unique_lock<annotated_mutex> lock(mu);
			if (running && state_catalog == catalog && subscription_filter == sub_filter) {
				summary = {true, state_catalog.GetIdentifierName(), subscription_filter, started_at};
				if (initial_sync) {
					while (running && !stop_requested && !initial_cycle_done) {
						cv.wait(lock);
					}
					summary.running = running;
				}
				return summary;
			}
			if (worker_thread.joinable()) {
				stop_requested = true;
				cv.notify_all();
				old_thread = std::move(worker_thread);
			}
		}

		JoinOrDetach(old_thread);

		{
			annotated_unique_lock<annotated_mutex> lock(mu);
			state_catalog = catalog;
			subscription_filter = sub_filter;
			running = true;
			stop_requested = false;
			initial_cycle_done = false;
			started_at = CurrentTimestampTz();
			cycles_completed = 0;
			worker_errors = 0;
			last_worker_error.clear();
			sub_stats.clear();

			const uint64_t run_id = ++generation;
			weak_ptr<DatabaseInstance> db_weak = db.shared_from_this();
			worker_thread = std::thread(
			    [this, db_weak, catalog, sub_filter, run_id]() { RunLoop(db_weak, catalog, sub_filter, run_id); });

			if (initial_sync) {
				while (generation == run_id && running && !stop_requested && !initial_cycle_done) {
					cv.wait(lock);
				}
			}
			summary = {running, state_catalog.GetIdentifierName(), subscription_filter, started_at};
		}
		return summary;
	}

	StopSummary Stop() DUCKDB_EXCLUDES(mu) {
		std::thread to_join;
		bool was_running = false;
		{
			annotated_lock_guard<annotated_mutex> lock(mu);
			was_running = running;
			stop_requested = true;
			cv.notify_all();
			if (worker_thread.joinable()) {
				to_join = std::move(worker_thread);
			}
		}

		JoinOrDetach(to_join);

		annotated_lock_guard<annotated_mutex> lock(mu);
		running = false;
		StopSummary summary;
		summary.was_running = was_running;
		summary.state_catalog = state_catalog.GetIdentifierName();
		summary.cycles_completed = cycles_completed;
		summary.total_errors = worker_errors;
		for (const auto &entry : sub_stats) {
			summary.total_segments_written += entry.second.total_segments_written;
			summary.total_errors += entry.second.error_count;
		}
		return summary;
	}

	vector<StatusRow> Snapshot() DUCKDB_EXCLUDES(mu) {
		annotated_lock_guard<annotated_mutex> lock(mu);
		vector<StatusRow> rows;
		if (sub_stats.empty()) {
			StatusRow row;
			row.running = running;
			row.state_catalog = state_catalog.GetIdentifierName();
			row.stats.cycles_completed = cycles_completed;
			row.stats.error_count = worker_errors;
			row.stats.last_error = last_worker_error;
			rows.push_back(std::move(row));
			return rows;
		}
		rows.reserve(sub_stats.size());
		for (const auto &entry : sub_stats) {
			rows.push_back(StatusRow {running, state_catalog.GetIdentifierName(), entry.first, entry.second});
		}
		return rows;
	}

private:
	static void JoinOrDetach(std::thread &t) {
		if (!t.joinable()) {
			return;
		}
		if (t.get_id() == std::this_thread::get_id()) {
			t.detach();
		} else {
			t.join();
		}
	}

	void RunLoop(weak_ptr<DatabaseInstance> db_weak, Identifier catalog, string sub_filter, uint64_t run_id)
	    DUCKDB_EXCLUDES(mu) {
		using Clock = std::chrono::steady_clock;
		std::unordered_map<string, Clock::time_point> next_due;

		while (true) {
			{
				annotated_lock_guard<annotated_mutex> lock(mu);
				if (stop_requested || generation != run_id) {
					break;
				}
			}

			auto db = db_weak.lock();
			if (!db) {
				break;
			}

			Clock::time_point wake_at = Clock::now() + MAX_IDLE_WAKE_INTERVAL;
			try {
				auto conn = Connection::CreateInternal(*db);
				const auto subs = LoadSubscriptions(*conn.context, catalog, sub_filter);

				std::unordered_set<string> active_names;
				active_names.reserve(subs.size());
				for (const auto &sub : subs) {
					active_names.insert(sub.name);
				}
				for (auto it = next_due.begin(); it != next_due.end();) {
					if (active_names.find(it->first) == active_names.end()) {
						it = next_due.erase(it);
					} else {
						++it;
					}
				}

				bool synced_any = false;
				for (const auto &sub : subs) {
					{
						annotated_lock_guard<annotated_mutex> lock(mu);
						if (stop_requested || generation != run_id) {
							break;
						}
					}

					const auto now = Clock::now();
					auto due_it = next_due.find(sub.name);
					if (due_it != next_due.end() && now < due_it->second) {
						wake_at = std::min(wake_at, due_it->second);
						continue;
					}

					synced_any = true;
					try {
						const auto outcome = SyncSubscriptionOnce(*conn.context, catalog, sub);
						const auto synced_at = CurrentTimestampTz();
						annotated_lock_guard<annotated_mutex> lock(mu);
						auto &st = sub_stats[sub.name];
						st.cycles_completed++;
						st.total_lines_read += outcome.lines_read;
						st.total_steps_normalized += outcome.steps_normalized;
						st.total_segments_written += outcome.segments_written;
						st.last_sync_at = synced_at;
						if (outcome.lance_version) {
							st.last_lance_version = outcome.lance_version;
						}
						st.last_error.clear();
					} catch (const std::exception &ex) {
						const auto failed_at = CurrentTimestampTz();
						annotated_lock_guard<annotated_mutex> lock(mu);
						auto &st = sub_stats[sub.name];
						st.cycles_completed++;
						st.error_count++;
						st.last_sync_at = failed_at;
						st.last_error = ex.what();
					}

					const auto next_time = Clock::now() + std::chrono::milliseconds(sub.poll_interval_ms);
					next_due[sub.name] = next_time;
					wake_at = std::min(wake_at, next_time);
				}

				{
					annotated_lock_guard<annotated_mutex> lock(mu);
					initial_cycle_done = true;
					if (synced_any) {
						cycles_completed++;
					}
					last_worker_error.clear();
				}
				cv.notify_all();
			} catch (const std::exception &ex) {
				{
					annotated_lock_guard<annotated_mutex> lock(mu);
					initial_cycle_done = true;
					cycles_completed++;
					worker_errors++;
					last_worker_error = ex.what();
				}
				cv.notify_all();
			}

			// Release shared_ptr<DatabaseInstance> before sleeping so DB shutdown is never blocked.
			db.reset();

			annotated_unique_lock<annotated_mutex> lock(mu);
			if (stop_requested || generation != run_id) {
				break;
			}
			while (!stop_requested && generation == run_id) {
				if (cv.wait_until(lock, wake_at) == std::cv_status::timeout) {
					break;
				}
			}
		}

		{
			annotated_lock_guard<annotated_mutex> lock(mu);
			if (generation == run_id) {
				running = false;
			}
		}
		cv.notify_all();
	}

	annotated_mutex mu;
	condition_variable cv;
	std::thread worker_thread DUCKDB_GUARDED_BY(mu);
	bool running DUCKDB_GUARDED_BY(mu) = false;
	bool stop_requested DUCKDB_GUARDED_BY(mu) = false;
	bool initial_cycle_done DUCKDB_GUARDED_BY(mu) = false;
	uint64_t generation DUCKDB_GUARDED_BY(mu) = 0;
	Identifier state_catalog DUCKDB_GUARDED_BY(mu);
	string subscription_filter DUCKDB_GUARDED_BY(mu);
	Value started_at DUCKDB_GUARDED_BY(mu) = Value(LogicalType::TIMESTAMP_TZ);
	uint64_t cycles_completed DUCKDB_GUARDED_BY(mu) = 0;
	uint64_t worker_errors DUCKDB_GUARDED_BY(mu) = 0;
	string last_worker_error DUCKDB_GUARDED_BY(mu);
	std::map<string, SubscriptionWorkerStats> sub_stats DUCKDB_GUARDED_BY(mu);
};

shared_ptr<TraceWorkerManager> GetWorkerManager(ClientContext &context) {
	auto &db = DatabaseInstance::GetDatabase(context);
	return db.GetObjectCache().GetOrCreate<TraceWorkerManager>(WORKER_CACHE_KEY);
}

struct OneShotState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<GlobalTableFunctionState> InitOneShot(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<OneShotState>();
}

// --- agent_trace_start ---

struct StartBindData : public TableFunctionData {
	Identifier state_catalog;
	string subscription_filter;
	bool initial_sync = false;
};

unique_ptr<FunctionData> BindStart(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                   vector<Identifier> &names) {
	auto data = make_uniq<StartBindData>();
	for (const auto &parameter : input.named_parameters) {
		const auto &param_name = parameter.first.GetIdentifierName();
		const auto &val = parameter.second;
		if (param_name == "state_catalog") {
			data->state_catalog = Identifier(ParseNonBlankString(val, "state_catalog"));
		} else if (param_name == "subscription") {
			data->subscription_filter = ParseOptionalNonBlankString(val, "subscription");
		} else if (param_name == "initial_sync") {
			if (val.IsNull()) {
				throw InvalidInputException("initial_sync must not be NULL");
			}
			data->initial_sync = BooleanValue::Get(val);
		}
	}
	if (data->state_catalog.empty()) {
		data->state_catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	types = {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::TIMESTAMP_TZ};
	names = {"running", "state_catalog", "subscription_filter", "started_at"};
	return std::move(data);
}

void StartFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	if (!context.transaction.IsAutoCommit()) {
		throw InvalidInputException("agent_trace_start cannot run inside an explicit transaction");
	}

	const auto &bind_data = input.bind_data->Cast<StartBindData>();
	MigrateAgentTraceSchema(context, bind_data.state_catalog, AgentTraceSchemaScope::SYNC_STATE);
	if (!bind_data.subscription_filter.empty()) {
		const auto subs = LoadSubscriptions(context, bind_data.state_catalog, bind_data.subscription_filter);
		if (subs.empty()) {
			throw InvalidInputException("Subscription '%s' does not exist", bind_data.subscription_filter);
		}
	}

	auto manager = GetWorkerManager(context);
	auto &db = DatabaseInstance::GetDatabase(context);
	const auto summary =
	    manager->Start(db, bind_data.state_catalog, bind_data.subscription_filter, bind_data.initial_sync);

	output.data[0].Append(Value::BOOLEAN(summary.running));
	output.data[1].Append(Value(summary.state_catalog));
	output.data[2].Append(NullableVarchar(summary.subscription_filter));
	output.data[3].Append(summary.started_at);
	output.CheckCardinality(1);
	state.done = true;
}

// --- agent_trace_stop ---

unique_ptr<FunctionData> BindStop(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                  vector<Identifier> &names) {
	types = {LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
	names = {"was_running", "state_catalog", "cycles_completed", "total_segments_written", "total_errors"};
	return nullptr;
}

void StopFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<OneShotState>();
	if (state.done) {
		output.CheckCardinality(0);
		return;
	}
	auto manager = GetWorkerManager(context);
	const auto summary = manager->Stop();

	output.data[0].Append(Value::BOOLEAN(summary.was_running));
	output.data[1].Append(NullableVarchar(summary.state_catalog));
	output.data[2].Append(Value::BIGINT(static_cast<int64_t>(summary.cycles_completed)));
	output.data[3].Append(Value::BIGINT(static_cast<int64_t>(summary.total_segments_written)));
	output.data[4].Append(Value::BIGINT(static_cast<int64_t>(summary.total_errors)));
	output.CheckCardinality(1);
	state.done = true;
}

// --- agent_trace_status ---

struct StatusState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<StatusRow> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> BindStatus(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	types = {LogicalType::BOOLEAN,      LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT,
	         LogicalType::BIGINT,       LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,
	         LogicalType::TIMESTAMP_TZ, LogicalType::BIGINT,  LogicalType::VARCHAR};
	names = {"running",
	         "state_catalog",
	         "subscription",
	         "cycles_completed",
	         "total_lines_read",
	         "total_steps_normalized",
	         "total_segments_written",
	         "error_count",
	         "last_sync_at",
	         "last_lance_version",
	         "last_error"};
	return nullptr;
}

unique_ptr<GlobalTableFunctionState> InitStatus(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<StatusState>();
}

void StatusFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<StatusState>();
	if (!state.initialized) {
		state.rows = GetWorkerManager(context)->Snapshot();
		state.initialized = true;
	}
	const idx_t count = MinValue<idx_t>(state.rows.size() - state.offset, STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < count; i++) {
		const auto &row = state.rows[state.offset + i];
		output.data[0].Append(Value::BOOLEAN(row.running));
		output.data[1].Append(NullableVarchar(row.state_catalog));
		output.data[2].Append(NullableVarchar(row.subscription));
		output.data[3].Append(Value::BIGINT(static_cast<int64_t>(row.stats.cycles_completed)));
		output.data[4].Append(Value::BIGINT(static_cast<int64_t>(row.stats.total_lines_read)));
		output.data[5].Append(Value::BIGINT(static_cast<int64_t>(row.stats.total_steps_normalized)));
		output.data[6].Append(Value::BIGINT(static_cast<int64_t>(row.stats.total_segments_written)));
		output.data[7].Append(Value::BIGINT(static_cast<int64_t>(row.stats.error_count)));
		output.data[8].Append(row.stats.last_sync_at);
		output.data[9].Append(row.stats.last_lance_version
		                          ? Value::BIGINT(static_cast<int64_t>(*row.stats.last_lance_version))
		                          : Value(LogicalType::BIGINT));
		output.data[10].Append(NullableVarchar(row.stats.last_error));
	}
	state.offset += count;
	output.CheckCardinality(count);
}

} // namespace

void RegisterTraceWorker(ExtensionLoader &loader) {
	TableFunction start_fn("agent_trace_start", {}, StartFunction, BindStart, InitOneShot);
	start_fn.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("state_catalog", LogicalType::VARCHAR);
		options.Add("subscription", LogicalType::VARCHAR);
		options.Add("initial_sync", LogicalType::BOOLEAN);
	});
	loader.RegisterFunction(start_fn);

	TableFunction stop_fn("agent_trace_stop", {}, StopFunction, BindStop, InitOneShot);
	loader.RegisterFunction(stop_fn);

	TableFunction status_fn("agent_trace_status", {}, StatusFunction, BindStatus, InitStatus);
	loader.RegisterFunction(status_fn);
}

} // namespace duckdb
