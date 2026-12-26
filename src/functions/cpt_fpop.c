// cpt_fpop(series LIST(DOUBLE) [, cost VARCHAR [, penalty DOUBLE | penalty_name VARCHAR]]) -> LIST(INTEGER)
//
// Usually cpt_pelt's segmentation with min_size 1, pruned functionally (cpt_fpop in algo.h); costs 'l2' and
// 'poisson', penalties 'bic', 'aic' or a value.

#include "cpt_call.h"
#include "cpt_functions.h"
#include "list_io.h"

DUCKDB_EXTENSION_EXTERN

static int run_fpop(duckdb_data_chunk input, idx_t row, const cpt_cost *cost, const cpt_series_args *args,
                    cpt_budget *budget, cpt_bkps *out, char *err) {
	cpt_penalty pen;
	if (cpt_arg_penalty(input, 2, row, args->n, cost->n_params, &pen, err)) {
		return 1;
	}
	return cpt_fpop(cost, args->n, pen, budget, out, err);
}

// No min_size argument: column 3 is never present.
static void FpopFunction(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
	cpt_execute_bkps(info, input, output, "cpt_fpop", (cpt_arg_layout) {1, 3}, run_fpop);
}

bool cpt_register_fpop(duckdb_connection connection) {
	duckdb_logical_type list_double = cpt_type_list_double();
	duckdb_logical_type list_int = cpt_type_list_integer();
	duckdb_logical_type varchar = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
	duckdb_logical_type dbl = duckdb_create_logical_type(DUCKDB_TYPE_DOUBLE);

	duckdb_scalar_function_set set = duckdb_create_scalar_function_set("cpt_fpop");
	duckdb_logical_type with_value[] = {list_double, varchar, dbl};
	duckdb_logical_type with_name[] = {list_double, varchar, varchar};
	bool ok = true;
	for (idx_t k = 1; k <= 3; k++) {
		ok = ok && cpt_add_overload(set, "cpt_fpop", with_value, k, list_int, FpopFunction);
	}
	ok = ok && cpt_add_overload(set, "cpt_fpop", with_name, 3, list_int, FpopFunction);
	ok = ok && duckdb_register_scalar_function_set(connection, set) == DuckDBSuccess;

	duckdb_destroy_scalar_function_set(&set);
	duckdb_destroy_logical_type(&list_double);
	duckdb_destroy_logical_type(&list_int);
	duckdb_destroy_logical_type(&varchar);
	duckdb_destroy_logical_type(&dbl);
	return ok;
}
