// cpt_pelt(series LIST(DOUBLE)
//          [, cost VARCHAR [, penalty DOUBLE | penalty_name VARCHAR [, min_size BIGINT]]]) -> LIST(INTEGER)

#include "cpt_call.h"
#include "cpt_functions.h"
#include "list_io.h"

DUCKDB_EXTENSION_EXTERN

static int run_pelt(duckdb_data_chunk input, idx_t row, const cpt_cost *cost, const cpt_series_args *args,
                    cpt_budget *budget, cpt_bkps *out, char *err) {
	cpt_penalty pen;
	if (cpt_arg_penalty(input, 2, row, args->n, cost->n_params, &pen, err)) {
		return 1;
	}
	return cpt_pelt(cost, args->n, pen, args->min_size, budget, out, err);
}

static void PeltFunction(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
	cpt_execute_bkps(info, input, output, "cpt_pelt", (cpt_arg_layout) {1, 3}, run_pelt);
}

bool cpt_register_pelt(duckdb_connection connection) {
	duckdb_logical_type list_double = cpt_type_list_double();
	duckdb_logical_type list_int = cpt_type_list_integer();
	duckdb_logical_type varchar = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
	duckdb_logical_type dbl = duckdb_create_logical_type(DUCKDB_TYPE_DOUBLE);
	duckdb_logical_type bigint = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);

	duckdb_scalar_function_set set = duckdb_create_scalar_function_set("cpt_pelt");
	duckdb_logical_type with_value[] = {list_double, varchar, dbl, bigint};
	duckdb_logical_type with_name[] = {list_double, varchar, varchar, bigint};
	bool ok = true;
	for (idx_t k = 1; k <= 4; k++) {
		ok = ok && cpt_add_overload(set, "cpt_pelt", with_value, k, list_int, PeltFunction);
	}
	for (idx_t k = 3; k <= 4; k++) {
		ok = ok && cpt_add_overload(set, "cpt_pelt", with_name, k, list_int, PeltFunction);
	}
	ok = ok && duckdb_register_scalar_function_set(connection, set) == DuckDBSuccess;

	duckdb_destroy_scalar_function_set(&set);
	duckdb_destroy_logical_type(&list_double);
	duckdb_destroy_logical_type(&list_int);
	duckdb_destroy_logical_type(&varchar);
	duckdb_destroy_logical_type(&dbl);
	duckdb_destroy_logical_type(&bigint);
	return ok;
}
