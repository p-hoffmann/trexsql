#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include <atomic>
#include <chrono>
#include <thread>

#ifdef __linux__
#include <sys/resource.h>
#endif

using namespace duckdb;

#ifdef __linux__
namespace {

constexpr auto SCAN_SLEEP = std::chrono::milliseconds(300);

//! The thread the last "slow_scan" ran its only task on
std::atomic<std::thread::id> scan_thread;

struct SlowScanState : public GlobalTableFunctionState {
	std::atomic<bool> done {false};
};

unique_ptr<FunctionData> SlowScanBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                      vector<Identifier> &names) {
	types.push_back(LogicalType::INTEGER);
	names.emplace_back("v");
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> SlowScanInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SlowScanState>();
}

void SlowScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SlowScanState>();
	if (state.done.exchange(true)) {
		output.SetChildCardinality(0);
		return;
	}
	scan_thread = std::this_thread::get_id();
	std::this_thread::sleep_for(SCAN_SLEEP);
	output.SetValue(0, 0, Value::INTEGER(1));
	output.SetChildCardinality(1);
}

std::chrono::microseconds ThreadCpuTime() {
	struct rusage usage;
	getrusage(RUSAGE_THREAD, &usage);
	return std::chrono::seconds(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
	       std::chrono::microseconds(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec);
}

} // namespace

TEST_CASE("The client thread waits instead of spinning while another thread runs the only task",
          "[api][scheduler]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads = 4"));
	{
		con.BeginTransaction();
		auto &context = *con.context;
		TableFunction function("slow_scan", {}, SlowScan, SlowScanBind, SlowScanInit);
		CreateTableFunctionInfo info(function);
		Catalog::GetSystemCatalog(context).CreateFunction(context, info);
		con.Commit();
	}

	// Which thread picks up the task is up to the scheduler; only a run where a worker took it shows whether the
	// client thread waited
	bool worker_ran_task = false;
	for (idx_t attempt = 0; attempt < 50 && !worker_ran_task; attempt++) {
		auto cpu_before = ThreadCpuTime();
		auto result = con.Query("SELECT v FROM slow_scan()");
		auto cpu_used = ThreadCpuTime() - cpu_before;
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
		if (scan_thread.load() == std::this_thread::get_id()) {
			continue;
		}
		worker_ran_task = true;
		INFO("client thread CPU while a worker ran the task: " << cpu_used.count() << "us");
		REQUIRE(cpu_used < std::chrono::duration_cast<std::chrono::microseconds>(SCAN_SLEEP) / 3);
	}
	if (!worker_ran_task) {
		WARN("no worker thread picked up the task; the wait was not exercised");
	}
}
#endif
