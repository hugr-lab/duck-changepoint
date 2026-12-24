// cpt_query.h. The C API gives a scalar function's callback no access to the query it runs in, and its init
// callback cannot run without a query (DuckDB then refuses the expression, as in CREATE INDEX). So each
// callback is wrapped in C++, where the ExpressionState has the executing query's ClientContext, and the
// wrapper hands it to the C code for the length of the call.

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"

extern "C" {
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

// Sets running_query for one call and restores the previous value, also when the call throws.
struct RunningQuery {
	explicit RunningQuery(duckdb::ClientContext *query) : outer(running_query) {
		running_query = query;
	}
	~RunningQuery() {
		running_query = outer;
	}
	duckdb::ClientContext *outer;
};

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

extern "C" int cpt_query_interrupted(void *query) {
	return query && static_cast<duckdb::ClientContext *>(query)->IsInterrupted();
}
