#pragma once

// The query a function runs in, so a running call stops when the query is interrupted (Ctrl-C in the CLI,
// con.interrupt() in Python): the ClientContext of the query executing the call (src/cpp/cpt_query.cpp).
// It is taken for each call, never kept from the bind: a bound expression can outlive the query and the
// connection that bound it (an index over a cpt_* expression), and a kept context would then be another
// query's, or freed.

#include "duckdb.h"

// Wrap the function's callback so that each call knows the query it runs in. Before adding the function
// to its set.
void cpt_wrap_running_query(duckdb_scalar_function function);

// The query of the call running on this thread, or NULL when it runs without one: DuckDB updates an index
// over a cpt_* expression (insert, update and delete at commit, uniqueness checks) without a query.
void *cpt_running_query(void);

// Whether the running query's buffer pool refused the running call memory (memory_limit), as opposed to an
// out of memory the limit does not explain (an allocation too large to address, or malloc failing).
int cpt_memory_refused(void);

// Whether the query has been interrupted: cpt_budget.interrupted, with the query as interrupt_ctx. NULL
// is never interrupted.
int cpt_query_interrupted(void *query);
