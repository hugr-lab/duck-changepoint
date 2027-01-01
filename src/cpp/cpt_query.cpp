// cpt_query.h. The C API gives a scalar function's callback no access to the query it runs in, and its init
// callback cannot run without a query (DuckDB then refuses the expression, as in CREATE INDEX). So each
// callback is wrapped in C++, where the ExpressionState has the executing query's ClientContext, and the
// wrapper hands it to the C code for the length of the call. The memory the C code allocates during the
// call is reserved in that query's buffer pool (cpt_memory_charge, cpt_alloc.h): it counts against
// memory_limit, shows in duckdb_memory() as EXTENSION, and a block the pool cannot make room for is refused.

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/storage/buffer_manager.hpp"

extern "C" {
#include "cpt_alloc.h"
#include "cpt_query.h"
}

namespace {

// The query of the cpt_* call running on this thread. Set by the wrapper for exactly one call, on the
// thread that makes it, and restored after it: not shared between threads, and never kept past the call.
thread_local duckdb::ClientContext *running_query = nullptr;

// The executing query, or nullptr when the expression runs without one (DuckDB updating an index over a
// cpt_* expression). Tested, not caught: GetContext throws then, and the Wasm side modules are built
// without exception support. HasContext is not DUCKDB_API, but loadable extensions link duckdb_static on
// every platform (EXTENSION_STATIC_BUILD, forced on Windows).
duckdb::ClientContext *query_of(duckdb::ExpressionState &state) {
	return state.HasContext() ? &state.GetContext() : nullptr;
}

// The buffer pool of running_query, and what the call has reserved in it: as running_query, for one call
// on one thread. Without a query (an index update) nothing is reserved.
thread_local duckdb::BufferManager *running_pool = nullptr;
thread_local duckdb::idx_t running_reserved = 0;

// Sets running_query for one call and restores the previous values, also when the call throws. What the
// call still has reserved at its end is given back (the C code frees everything it allocated by then; a
// block it did not free through cpt_free would otherwise stay reserved).
struct RunningQuery {
	explicit RunningQuery(duckdb::ClientContext *query)
	    : outer(running_query), outer_pool(running_pool), outer_reserved(running_reserved) {
		running_query = query;
		running_pool = query ? &duckdb::BufferManager::GetBufferManager(*query) : nullptr;
		running_reserved = 0;
	}
	~RunningQuery() {
		if (running_pool && running_reserved > 0) {
			running_pool->FreeReservedMemory(running_reserved);
		}
		running_query = outer;
		running_pool = outer_pool;
		running_reserved = outer_reserved;
	}
	duckdb::ClientContext *outer;
	duckdb::BufferManager *outer_pool;
	duckdb::idx_t outer_reserved;
};

// Reserve bytes in the running pool; false when it cannot make room (ReserveMemory evicts what it can
// first, then throws OutOfMemoryException).
bool reserve(duckdb::idx_t bytes) {
	try {
		running_pool->ReserveMemory(bytes);
	} catch (...) { // NOLINT: refused, reported by the C code as out of memory
		return false;
	}
	running_reserved += bytes;
	return true;
}

// Give back bytes, never more than the call has reserved (a refused correction was never reserved).
void give_back(duckdb::idx_t bytes) {
	auto given = bytes < running_reserved ? bytes : running_reserved;
	if (given > 0) {
		running_pool->FreeReservedMemory(given);
		running_reserved -= given;
	}
}

} // namespace

extern "C" void cpt_wrap_running_query(duckdb_scalar_function function) {
	auto &scalar = *reinterpret_cast<duckdb::ScalarFunction *>(function);
	auto call = scalar.GetFunctionCallback();
	scalar.SetFunctionCallback([call](duckdb::DataChunk &args, duckdb::ExpressionState &state, duckdb::Vector &result) {
		RunningQuery scope(query_of(state));
		call(args, state, result);
	});
}

extern "C" void *cpt_running_query(void) {
	return running_query;
}

extern "C" int cpt_memory_charge(int64_t bytes) {
	if (!running_pool || bytes == 0) {
		return 0;
	}
	if (bytes < 0) {
		give_back(duckdb::idx_t(-bytes));
		return 0;
	}
	return reserve(duckdb::idx_t(bytes)) ? 0 : 1;
}

extern "C" int cpt_query_interrupted(void *query) {
	return query && static_cast<duckdb::ClientContext *>(query)->IsInterrupted();
}
