// Standalone tests for the numerical core (src/core), built with ASan/UBSan by `make test_core`.
// No DuckDB involved: costs and algorithms are exercised directly on random series.
//
// Checks:
//   - every cost's eval() against a naive O(len) evaluation
//   - PELT equals unpruned Optimal Partitioning (all costs, min_size 1..6, value penalty and MBIC)
//   - FPOP (l2, poisson) returns PELT's segmentation exactly, also on series full of ties, and rejects
//     other costs and MBIC
//   - Dynp equals an exhaustive search for small n
//   - every algorithm returns valid segmentations (increasing, ends at n, segments >= min_size)
//   - n_bkps and min_size at the int64 limit neither overflow nor crash
//   - every allocation failing in turn gives an "out of memory" error and no leak (needs
//     -DCPT_FAULT_INJECTION, see src/include/cpt_alloc.h; leaks are caught by ASan/LSan and `leaks`)
//   - work limits hit at every stage stop cleanly; invalid arguments are rejected
//   - array allocations whose size overflows size_t fail as out of memory instead of wrapping
//   - a cost's batch evaluations (eval_to, eval_from) equal eval() bit for bit, for every count and
//     remainder, and Binseg and Dynp through them give the segmentations they give with eval() alone
//   - CROPS (shared PELT sweeps) equals the plain sequential search, entry for entry and bit for bit
//   - the l1 ranks (radix sort) equal a qsort by (value, position), with ties, signed zeros and extremes
//   - the online detector: its statistic, alarms and change estimates equal a naive recomputation over
//     every candidate after every point; few candidates survive; the trained baseline is right; feeding in
//     any chunking with encode/decode in between gives identical results; corrupt states are rejected

#include "algo.h"
#include "cost.h"
#include "cpt_alloc.h"
#include "online.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int failures = 0;

#ifdef CPT_FAULT_INJECTION
long cpt_fail_countdown = 0;
#endif

// The memory account the core charges (cpt_alloc.h): the bytes it holds now, the most it held, and a limit
// (0 = none) past which a charge is refused, as DuckDB's buffer pool refuses past memory_limit.
static int64_t memory_held = 0, memory_peak = 0, memory_limit = 0;

int cpt_memory_charge(int64_t bytes) {
	if (bytes > 0 && memory_limit > 0 && memory_held + bytes > memory_limit) {
		return 1;
	}
	memory_held += bytes;
	memory_peak = memory_held > memory_peak ? memory_held : memory_peak;
	return 0;
}

#define CHECK(cond, ...)                                                                                               \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			failures++;                                                                                                \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                                       \
			fprintf(stderr, __VA_ARGS__);                                                                              \
			fprintf(stderr, "\n");                                                                                     \
		}                                                                                                              \
	} while (0)

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;

static double uniform(void) {
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return ((rng_state >> 11) + 0.5) / 9007199254740992.0;
}

static double normal(void) {
	return sqrt(-2 * log(uniform())) * cos(2 * M_PI * uniform());
}

static void make_series(double *x, int64_t n, cpt_cost_kind kind) {
	double level = 0, scale = 1;
	for (int64_t i = 0; i < n; i++) {
		if (uniform() < 0.05) {
			level = uniform() * 10 - 5;
			scale = 0.3 + uniform() * 2;
		}
		if (kind == CPT_COST_POISSON) {
			x[i] = floor(fabs(level) * uniform() * 3); // non-negative integers, with ties and zeros
		} else if (uniform() < 0.05) {
			x[i] = round(level); // repeated values exercise ties in l1 and the variance floor
		} else {
			x[i] = level + scale * normal();
		}
	}
}

static int cmp_double(const void *a, const void *b) {
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

static double naive_cost(cpt_cost_kind kind, const double *x, int64_t a, int64_t b) {
	int64_t len = b - a;
	double mean = 0;
	for (int64_t i = a; i < b; i++) {
		mean += x[i];
	}
	double sum = mean;
	mean /= (double)len;
	double ss = 0;
	for (int64_t i = a; i < b; i++) {
		ss += (x[i] - mean) * (x[i] - mean);
	}
	switch (kind) {
	case CPT_COST_L2:
		return ss;
	case CPT_COST_NORMAL: {
		double var = ss / (double)len;
		return (double)len * log(var < 1e-11 ? 1e-11 : var);
	}
	case CPT_COST_POISSON:
		return sum <= 0 ? 0 : -2.0 * (sum * log(sum / (double)len) - sum);
	case CPT_COST_L1: {
		double *tmp = malloc(sizeof(double) * (size_t)len);
		memcpy(tmp, x + a, sizeof(double) * (size_t)len);
		qsort(tmp, (size_t)len, sizeof(double), cmp_double);
		double med = tmp[(len - 1) / 2], c = 0;
		for (int64_t i = 0; i < len; i++) {
			c += fabs(tmp[i] - med);
		}
		free(tmp);
		return c;
	}
	}
	return NAN;
}

static int close_enough(double a, double b, double tol) {
	return fabs(a - b) <= tol * (1 + fabs(a) + fabs(b));
}

static double penalised(const cpt_cost *cost, const cpt_bkps *b, cpt_penalty pen) {
	double total = -pen.beta;
	int64_t a = 0;
	for (int64_t i = 0; i < b->count; i++) {
		total += cost->eval(cost->ctx, a, b->pos[i]) + pen.beta + (pen.mbic ? log((double)(b->pos[i] - a)) : 0);
		a = b->pos[i];
	}
	return total;
}

// Optimal Partitioning without pruning.
static double optimal_partitioning(const cpt_cost *cost, int64_t n, cpt_penalty pen, int64_t m) {
	double *F = malloc(sizeof(double) * (size_t)(n + 1));
	F[0] = -pen.beta;
	for (int64_t t = 1; t <= n; t++) {
		F[t] = INFINITY;
		for (int64_t s = 0; s + m <= t; s++) {
			if (!isfinite(F[s])) {
				continue;
			}
			double v = F[s] + cost->eval(cost->ctx, s, t) + pen.beta + (pen.mbic ? log((double)(t - s)) : 0);
			if (v < F[t]) {
				F[t] = v;
			}
		}
	}
	double r = F[n];
	free(F);
	return r;
}

static void check_valid(const cpt_bkps *b, int64_t n, int64_t m, const char *what) {
	CHECK(n == 0 ? b->count == 0 : (b->count >= 1 && b->pos[b->count - 1] == n), "%s: must end at n=%lld", what,
	      (long long)n);
	int64_t prev = 0;
	for (int64_t i = 0; i < b->count; i++) {
		CHECK(b->pos[i] - prev >= m || n < 2 * m, "%s: segment shorter than min_size %lld", what, (long long)m);
		prev = b->pos[i];
	}
}

// Exhaustive minimum cost over all placements of k change points (small n only).
static double exhaustive(const cpt_cost *cost, int64_t start, int64_t n, int64_t k, int64_t m) {
	if (k == 0) {
		return n - start >= m ? cost->eval(cost->ctx, start, n) : INFINITY;
	}
	double best = INFINITY;
	for (int64_t s = start + m; s + m * k <= n; s++) {
		double v = cost->eval(cost->ctx, start, s) + exhaustive(cost, s, n, k - 1, m);
		if (v < best) {
			best = v;
		}
	}
	return best;
}

// Arguments at the int64 limit must neither overflow nor crash.
static int test_extreme_arguments(void) {
	double x[8] = {0, 0, 0, 0, 9, 9, 9, 9};
	char err[CPT_ERR_LEN];
	int checks = 0;
	cpt_cost cost;
	if (cpt_cost_create(CPT_COST_L2, x, 8, &cost, err)) {
		CHECK(0, "extreme: create failed: %s", err);
		return checks;
	}
	cpt_bkps b;
	CHECK(cpt_dynp(&cost, 8, INT64_MAX, 1, NULL, &b, err) != 0, "dynp accepted n_bkps = INT64_MAX");
	checks++;
	cpt_penalty pen = {1.0, 0};
	CHECK(cpt_pelt(&cost, 8, pen, INT64_MAX, NULL, &b, err) == 0 && b.count == 1 && b.pos[0] == 8,
	      "pelt with min_size = INT64_MAX: %s", err);
	cpt_bkps_free(&b);
	checks++;
	CHECK(cpt_binseg(&cost, 8, -1, 1.0, INT64_MAX, NULL, &b, err) == 0 && b.count == 1 && b.pos[0] == 8,
	      "binseg with min_size = INT64_MAX: %s", err);
	cpt_bkps_free(&b);
	checks++;
	cpt_cost_destroy(&cost);
	return checks;
}

// FPOP returns exactly PELT's segmentation (min_size 1), whose penalised cost is OP's. With exact_ties,
// several segmentations are optimal (penalty 0 on constant runs) and FPOP need only return one of them.
static int fpop_matches(const cpt_cost *cost, int64_t n, cpt_penalty pen, const char *what, int exact_ties) {
	char err[CPT_ERR_LEN];
	cpt_bkps p = {NULL, 0}, f = {NULL, 0};
	int ok = cpt_pelt(cost, n, pen, 1, NULL, &p, err) == 0 && cpt_fpop(cost, n, pen, NULL, &f, err) == 0;
	CHECK(ok, "%s fpop: %s", what, err);
	int same = ok && p.count == f.count && memcmp(p.pos, f.pos, sizeof(int64_t) * (size_t)p.count) == 0;
	CHECK(same || exact_ties, "%s n=%lld beta=%g: FPOP %lld segments, PELT %lld", what, (long long)n, pen.beta, (long long)f.count,
	      (long long)p.count);
	if (ok && n >= 1) {
		check_valid(&f, n, 1, "fpop");
		double got = penalised(cost, &f, pen), best = optimal_partitioning(cost, n, pen, 1);
		CHECK(got <= best + 1e-9 * (1 + fabs(best)), "%s n=%lld: FPOP %.12g > OP %.12g", what, (long long)n, got, best);
	}
	cpt_bkps_free(&p);
	cpt_bkps_free(&f);
	return 1;
}

// Longer series, many of them made of ties: small integers (l2 and poisson), constant runs, all zeros.
// With a penalty > 0 FPOP must still give PELT's segmentation; at penalty 0 an optimal one.
static void make_tied(double *x, int64_t n, int variant, int64_t seg) {
	for (int64_t i = 0; i < n; i++) {
		double level = (double)(((i / seg) * 7) % 5);
		switch (variant) {
		case 0:
			x[i] = level + floor(uniform() * 3);
			break;
		case 1:
			x[i] = level;
			break;
		case 2:
			x[i] = 0;
			break;
		default:
			x[i] = floor(level * uniform() * 3);
		}
	}
}

// Functional pruning keeps few candidates inside long segments, where PELT keeps nearly all: FPOP must do
// under a twentieth of PELT's work on 20,000 points with 3 changes (l2, measured about 1/600) and on
// 20,000 poisson zeros, where every sum is 0.
static int fpop_prunes_on(cpt_cost_kind kind, const double *x, int64_t n, const char *what) {
	char err[CPT_ERR_LEN];
	cpt_cost cost;
	cpt_bkps b = {NULL, 0};
	cpt_budget pelt = {0, 0, NULL, NULL}, fpop = {0, 0, NULL, NULL};
	cpt_penalty bic = cpt_penalty_named(CPT_PEN_BIC, n, 1);
	int ok = cpt_cost_create(kind, x, n, &cost, err) == 0;
	if (ok) {
		ok = cpt_pelt(&cost, n, bic, 1, &pelt, &b, err) == 0;
		cpt_bkps_free(&b);
		ok = ok && cpt_fpop(&cost, n, bic, &fpop, &b, err) == 0;
		cpt_bkps_free(&b);
		cpt_cost_destroy(&cost);
	}
	CHECK(ok && fpop.n_evals * 20 < pelt.n_evals, "%s: fpop work %lld, pelt %lld: no functional pruning (%s)", what,
	      (long long)fpop.n_evals, (long long)pelt.n_evals, ok ? "" : err);
	return 1;
}

static int fpop_prunes(void) {
	int64_t n = 20000;
	double *x = malloc(sizeof(double) * (size_t)n);
	for (int64_t i = 0; i < n; i++) {
		x[i] = (double)(i / 5000 % 2) * 3 + normal();
	}
	int checks = fpop_prunes_on(CPT_COST_L2, x, n, "l2, 3 changes");
	memset(x, 0, sizeof(double) * (size_t)n);
	checks += fpop_prunes_on(CPT_COST_POISSON, x, n, "poisson zeros");
	free(x);
	return checks;
}

static int test_fpop(void) {
	int checks = fpop_prunes();
	char err[CPT_ERR_LEN];
	for (int iter = 0; iter < 160; iter++) {
		int64_t n = 2 + (int64_t)(uniform() * 600);
		double *x = malloc(sizeof(double) * (size_t)n);
		make_tied(x, n, iter % 4, 1 + (int64_t)(uniform() * 90));
		for (int kind = 0; kind < 3; kind += 2) {
			cpt_cost cost;
			if (cpt_cost_create((cpt_cost_kind)kind, x, n, &cost, err)) {
				CHECK(0, "fpop series: %s", err);
				continue;
			}
			double betas[] = {0, 0.5, 2 * log((double)n), 40};
			for (int b = 0; b < 4; b++) {
				checks += fpop_matches(&cost, n, (cpt_penalty) {betas[b], 0}, cost.name, betas[b] == 0);
			}
			cpt_cost_destroy(&cost);
		}
		free(x);
	}
	return checks;
}

// Every algorithm on one cost, stopping at the first error. Results are freed; returns the error code.
static int run_all(cpt_cost_kind kind, const double *x, int64_t n, cpt_budget *budget, char *err) {
	cpt_cost cost;
	int rc = cpt_cost_create(kind, x, n, &cost, err);
	if (rc) {
		return rc;
	}
	cpt_penalty bic = cpt_penalty_named(CPT_PEN_BIC, n, cost.n_params);
	cpt_penalty mbic = cpt_penalty_named(CPT_PEN_MBIC, n, cost.n_params);
	cpt_bkps b = {NULL, 0};
	rc = cpt_pelt(&cost, n, bic, 2, budget, &b, err);
	cpt_bkps_free(&b);
	if (rc == 0) {
		rc = cpt_pelt(&cost, n, mbic, 1, budget, &b, err);
		cpt_bkps_free(&b);
	}
	if (rc == 0 && cost.level_set) {
		rc = cpt_fpop(&cost, n, bic, budget, &b, err);
		cpt_bkps_free(&b);
	}
	if (rc == 0) {
		rc = cpt_binseg(&cost, n, 3, 0, 2, budget, &b, err);
		cpt_bkps_free(&b);
	}
	if (rc == 0) {
		rc = cpt_binseg(&cost, n, -1, bic.beta, 1, budget, &b, err);
		cpt_bkps_free(&b);
	}
	if (rc == 0) {
		rc = cpt_dynp(&cost, n, 2, 2, budget, &b, err);
		cpt_bkps_free(&b);
	}
	if (rc == 0) {
		cpt_crops_entry *entries = NULL;
		int64_t count = 0;
		rc = cpt_crops(&cost, n, 0.1, 500, 1, budget, &entries, &count, err);
		cpt_crops_free(entries, count);
	}
	cpt_cost_destroy(&cost);
	return rc;
}

static void make_counts(double *x, int64_t n) {
	for (int64_t i = 0; i < n; i++) {
		x[i] = floor(2.0 + (i / 15 % 3) * 4.0 + 2.0 * (1.0 + sin((double)i * 1.7)));
	}
}

#ifdef CPT_FAULT_INJECTION
// The k-th allocation fails, for every k until a run completes without hitting the failure.
static int test_out_of_memory(void) {
	double x[60];
	make_counts(x, 60);
	char err[CPT_ERR_LEN];
	int checks = 0;
	for (int kind = 0; kind < 4; kind++) {
		for (long k = 1;; k++) {
			cpt_fail_countdown = k;
			err[0] = 0;
			int rc = run_all((cpt_cost_kind)kind, x, 60, NULL, err);
			long left = cpt_fail_countdown;
			cpt_fail_countdown = 0;
			if (left > 0) {
				CHECK(rc == 0, "cost %d: run without injected failure failed: %s", kind, err);
				break; // every allocation of the run has been failed once
			}
			CHECK(rc == 1 && strstr(err, "out of memory"), "cost %d, allocation %ld: rc=%d err=%s", kind, k, rc,
			      err);
			checks++;
		}
	}
	return checks;
}
#endif

// Every algorithm and cost gives back all it charged: the account returns to zero after each run, which a
// block freed with free() instead of cpt_free would break. Under a limit below what a run needs, the run
// stops with "out of memory" and still gives everything back.
static int test_memory_account(void) {
	double x[200];
	make_counts(x, 200);
	char err[CPT_ERR_LEN];
	int checks = 0;
	for (int kind = 0; kind < 4; kind++) {
		memory_held = memory_peak = memory_limit = 0;
		int rc = run_all((cpt_cost_kind)kind, x, 200, NULL, err);
		CHECK(rc == 0 && memory_held == 0 && memory_peak > 0, "cost %d: rc=%d held %lld after the run, peak %lld",
		      kind, rc, (long long)memory_held, (long long)memory_peak);
		int64_t peak = memory_peak;
		for (int64_t limit = peak - 1; limit > 0; limit /= 2) {
			memory_held = 0;
			memory_limit = limit;
			err[0] = 0;
			rc = run_all((cpt_cost_kind)kind, x, 200, NULL, err);
			CHECK(rc == 1 && strstr(err, "out of memory") && memory_held == 0,
			      "cost %d, limit %lld of %lld: rc=%d held %lld err=%s", kind, (long long)limit, (long long)peak, rc,
			      (long long)memory_held, err);
			checks++;
		}
		memory_limit = 0;
		checks++;
	}
	return checks;
}

// Work limits of every size: each run either finishes or stops with CPT_BUDGET_EXCEEDED.
static int test_budgets(void) {
	double x[60];
	make_counts(x, 60);
	char err[CPT_ERR_LEN];
	int checks = 0;
	for (int kind = 0; kind < 4; kind++) {
		for (int64_t limit = 1; limit < 1000000; limit = limit * 3 + 1) {
			cpt_budget budget = {limit, 0, NULL, NULL};
			int rc = run_all((cpt_cost_kind)kind, x, 60, &budget, err);
			CHECK(rc == 0 || (rc == CPT_BUDGET_EXCEEDED && strstr(err, "work limit")), "cost %d, limit %lld: rc=%d %s",
			      kind, (long long)limit, rc, err);
			checks++;
		}
	}
	return checks;
}

// The caller's interrupted() stops every algorithm at its next charge: the run returns CPT_INTERRUPTED,
// and the callback is not asked again after it says yes. Counted calls make the stop land at every
// point of the run in turn, up to a run that finishes.
typedef struct {
	int calls;
	int stop_at;
} stop_counter;

static int stop_after(void *ctx) {
	stop_counter *c = ctx;
	return ++c->calls >= c->stop_at;
}

static int test_interrupts(void) {
	double x[60];
	make_counts(x, 60);
	char err[CPT_ERR_LEN];
	int checks = 0;
	for (int kind = 0; kind < 4; kind++) {
		for (int stop_at = 1;; stop_at++) {
			stop_counter c = {0, stop_at};
			cpt_budget budget = {0, 0, stop_after, &c};
			int rc = run_all((cpt_cost_kind)kind, x, 60, &budget, err);
			checks++;
			if (rc == 0) {
				CHECK(c.calls < stop_at, "cost %d: finished although asked to stop at call %d", kind, stop_at);
				break;
			}
			CHECK(rc == CPT_INTERRUPTED && strcmp(err, "interrupted") == 0 && c.calls == stop_at,
			      "cost %d, stop at %d: rc=%d calls=%d %s", kind, stop_at, rc, c.calls, err);
		}
	}
	return checks;
}

// The l1 ranks must order by value and break ties by position, as the qsort it replaced did; -0.0 and
// +0.0 compare equal, so they tie.
typedef struct {
	double v;
	int64_t i;
} value_index;

static int cmp_value_index(const void *pa, const void *pb) {
	const value_index *a = pa, *b = pb;
	if (a->v != b->v) {
		return a->v < b->v ? -1 : 1;
	}
	return (a->i > b->i) - (a->i < b->i);
}

static int ranks_match(const double *x, int64_t n) {
	value_index *vi = malloc(sizeof(value_index) * (size_t)(n + 1));
	double *sorted = malloc(sizeof(double) * (size_t)(n + 1));
	uint32_t *rank = malloc(sizeof(uint32_t) * (size_t)(n + 1));
	char err[CPT_ERR_LEN];
	int ok = cpt_cost_l1_ranks(x, n, sorted, rank, err) == 0;
	for (int64_t i = 0; i < n; i++) {
		vi[i] = (value_index) {x[i], i};
	}
	qsort(vi, (size_t)n, sizeof(value_index), cmp_value_index);
	for (int64_t r = 0; ok && r < n; r++) {
		// bitwise, so that -0.0 and +0.0 are told apart
		ok = rank[vi[r].i] == (uint32_t)r && memcmp(&sorted[r], &vi[r].v, sizeof(double)) == 0;
	}
	free(vi);
	free(sorted);
	free(rank);
	return ok;
}

static const double SPECIAL[] = {0.0, -0.0, DBL_MAX, -DBL_MAX, DBL_MIN, -DBL_MIN, 4.9e-324, -4.9e-324, 1.0, -1.0, 0.5};
#define N_SPECIAL ((int64_t)(sizeof(SPECIAL) / sizeof(SPECIAL[0])))

// kind 0: specials only (ties everywhere), 1: small integers (most key bytes equal: skipped passes),
// 2: specials mixed with normals, 3: one value repeated (every pass skipped).
static double rank_value(int kind) {
	switch (kind) {
	case 0:
		return SPECIAL[(int64_t)(uniform() * N_SPECIAL)];
	case 1:
		return round(uniform() * 6 - 3);
	case 2:
		return uniform() < 0.3 ? SPECIAL[(int64_t)(uniform() * N_SPECIAL)] : normal() * 1e3;
	default:
		return -0.0;
	}
}

static int test_l1_ranks(void) {
	int checks = 0;
	const int64_t sizes[] = {0, 1, 2, 3, 17, 256, 1000, 70000};
	for (int s = 0; s < (int)(sizeof(sizes) / sizeof(sizes[0])); s++) {
		double *x = malloc(sizeof(double) * (size_t)(sizes[s] + 1));
		for (int kind = 0; kind < 4; kind++) {
			for (int64_t i = 0; i < sizes[s]; i++) {
				x[i] = rank_value(kind);
			}
			CHECK(ranks_match(x, sizes[s]), "l1 ranks differ from qsort: n=%lld kind=%d", (long long)sizes[s], kind);
			checks++;
		}
		free(x);
	}
	return checks;
}

// Sizes that overflow size_t saturate, and the allocation fails instead of returning a short block.
static int test_size_overflow(void) {
	size_t half = SIZE_MAX / 2 + 1;
	CHECK(cpt_size_mul(half, 2) == SIZE_MAX && cpt_size_mul(2, half) == SIZE_MAX, "size product did not saturate");
	CHECK(cpt_size_mul(SIZE_MAX, 0) == 0 && cpt_size_mul(0, SIZE_MAX) == 0 && cpt_size_mul(6, 7) == 42,
	      "size product wrong");
	CHECK(cpt_size_mul(cpt_size_mul(half, 2), 8) == SIZE_MAX, "a saturated product did not stay saturated");
	CHECK(cpt_malloc_array(half, 2) == NULL && cpt_calloc_array(half, 2) == NULL &&
	          cpt_realloc_array(NULL, half, 2) == NULL,
	      "an overflowing array allocation succeeded");
	void *p = cpt_malloc_array(4, sizeof(double));
	void *q = cpt_calloc_array(4, sizeof(double));
	void *r = cpt_realloc_array(NULL, 4, sizeof(double));
	CHECK(p && q && r, "a small array allocation failed");
	free(p);
	free(q);
	free(r);
	return 5;
}

// eval_to must return exactly eval()'s values: PELT's results depend on it bit for bit.
static int eval_to_matches(const cpt_cost *cost, int64_t n) {
	int64_t a[23];
	double got[23];
	int ok = 1;
	for (int64_t count = 0; count <= 23; count++) {
		int64_t b = 1 + (int64_t)(uniform() * n);
		for (int64_t j = 0; j < count; j++) {
			a[j] = (int64_t)(uniform() * b); // unsorted, repeated starts allowed
		}
		cost->eval_to(cost->ctx, a, count, b, got);
		for (int64_t j = 0; j < count; j++) {
			double want = cost->eval(cost->ctx, a[j], b);
			ok = ok && memcmp(&got[j], &want, sizeof(double)) == 0;
		}
	}
	return ok;
}

static int eval_from_matches(const cpt_cost *cost, int64_t n) {
	int64_t b[23];
	double got[23];
	int ok = 1;
	for (int64_t count = 0; count <= 23; count++) {
		int64_t a = (int64_t)(uniform() * n);
		for (int64_t j = 0; j < count; j++) {
			b[j] = a + 1 + (int64_t)(uniform() * (n - a)); // unsorted, repeated ends allowed
		}
		cost->eval_from(cost->ctx, a, b, count, got);
		for (int64_t j = 0; j < count; j++) {
			double want = cost->eval(cost->ctx, a, b[j]);
			ok = ok && memcmp(&got[j], &want, sizeof(double)) == 0;
		}
	}
	return ok;
}

// Binseg with the batch forms against the same cost with them removed: the same splits, including
// segments longer than one batch chunk (64 split points) and ties between equal values.
static int binseg_batch_matches(const cpt_cost *cost, int64_t n) {
	cpt_cost each = *cost;
	each.eval_to = NULL;
	each.eval_from = NULL;
	char err[CPT_ERR_LEN];
	int ok = 1;
	for (int64_t min_size = 1; min_size <= 4; min_size++) {
		for (int64_t n_bkps = -1; n_bkps <= 3; n_bkps += 2) {
			cpt_bkps x = {0}, y = {0}; // freed below even when the calls are skipped or fail
			ok = ok && cpt_binseg(cost, n, n_bkps, 4.0, min_size, NULL, &x, err) == 0 &&
			     cpt_binseg(&each, n, n_bkps, 4.0, min_size, NULL, &y, err) == 0 && x.count == y.count &&
			     (x.count == 0 || memcmp(x.pos, y.pos, sizeof(int64_t) * (size_t)x.count) == 0);
			cpt_bkps_free(&x);
			cpt_bkps_free(&y);
		}
	}
	return ok;
}

// Dynp likewise, on the first n' = min(n, 300) points (Dynp is O(n_bkps n^2)), which still spans
// several batch chunks.
static int dynp_batch_matches(const cpt_cost *cost, int64_t n) {
	cpt_cost each = *cost;
	each.eval_to = NULL;
	each.eval_from = NULL;
	int64_t np = n < 300 ? n : 300;
	char err[CPT_ERR_LEN];
	int ok = 1;
	for (int64_t min_size = 1; min_size <= 3; min_size++) {
		for (int64_t n_bkps = 0; n_bkps <= 3 && (n_bkps + 1) * min_size <= np; n_bkps++) {
			cpt_bkps x = {0}, y = {0}; // freed below even when the calls are skipped or fail
			ok = ok && cpt_dynp(cost, np, n_bkps, min_size, NULL, &x, err) == 0 &&
			     cpt_dynp(&each, np, n_bkps, min_size, NULL, &y, err) == 0 && x.count == y.count &&
			     memcmp(x.pos, y.pos, sizeof(int64_t) * (size_t)x.count) == 0;
			cpt_bkps_free(&x);
			cpt_bkps_free(&y);
		}
	}
	return ok;
}

static int test_eval_to(void) {
	int checks = 0;
	for (int iter = 0; iter < 80; iter++) {
		cpt_cost_kind kind = (cpt_cost_kind)(iter % 4);
		int64_t n = 1 + (int64_t)(uniform() * (iter < 40 ? 20 : 3000));
		double *x = malloc(sizeof(double) * (size_t)n);
		make_series(x, n, kind);
		cpt_cost cost;
		char err[CPT_ERR_LEN];
		int created = cpt_cost_create(kind, x, n, &cost, err) == 0;
		CHECK(created, "cost %d n=%lld: create failed: %s", kind, (long long)n, err);
		if (created) {
			CHECK(!cost.eval_to || eval_to_matches(&cost, n), "cost %d n=%lld: eval_to differs from eval", kind,
			      (long long)n);
			CHECK(!cost.eval_from || eval_from_matches(&cost, n), "cost %d n=%lld: eval_from differs from eval", kind,
			      (long long)n);
			CHECK(!cost.eval_from || binseg_batch_matches(&cost, n),
			      "cost %d n=%lld: Binseg differs with the batch forms", kind, (long long)n);
			CHECK(!cost.eval_to || dynp_batch_matches(&cost, n), "cost %d n=%lld: Dynp differs with the batch forms",
			      kind, (long long)n);
			CHECK(kind != CPT_COST_L1 || (cost.eval_to && cost.eval_from), "l1 has no batch forms");
			cpt_cost_destroy(&cost);
			checks++;
		}
		free(x);
	}
	return checks;
}

// The CROPS search as it was before shared sweeps: one cpt_pelt per penalty, depth first, entries merged by
// change point count. The reference for cpt_crops.
typedef struct {
	double b0, b1;
	int64_t i0, i1;
} ref_interval;

static int64_t ref_add(cpt_crops_entry *e, int64_t *count, const cpt_cost *cost, cpt_bkps b, double beta) {
	for (int64_t i = 0; i < *count; i++) {
		if (e[i].bkps.count == b.count) {
			e[i].penalty = fmin(e[i].penalty, beta);
			cpt_bkps_free(&b);
			return i;
		}
	}
	e[*count] = (cpt_crops_entry) {beta, cpt_segmentation_cost(cost, &b), b};
	return (*count)++;
}

static int64_t ref_run(cpt_crops_entry *e, int64_t *count, const cpt_cost *cost, int64_t n, double beta,
                       int64_t min_size) {
	cpt_bkps b;
	char err[CPT_ERR_LEN];
	CHECK(cpt_pelt(cost, n, (cpt_penalty) {beta, 0}, min_size, NULL, &b, err) == 0, "reference pelt: %s", err);
	return ref_add(e, count, cost, b, beta);
}

static int ref_cmp(const void *pa, const void *pb) {
	const cpt_crops_entry *a = pa, *b = pb;
	if (a->penalty != b->penalty) {
		return a->penalty < b->penalty ? -1 : 1;
	}
	return (a->bkps.count < b->bkps.count) - (a->bkps.count > b->bkps.count);
}

static int64_t ref_crops(const cpt_cost *cost, int64_t n, double lo, double hi, int64_t min_size,
                         cpt_crops_entry *e) {
	int64_t count = 0, top = 0;
	ref_interval *st = malloc(sizeof(ref_interval) * (size_t)(2 * n + 4));
	int64_t i_lo = ref_run(e, &count, cost, n, lo, min_size);
	if (hi > lo) {
		st[top++] = (ref_interval) {lo, hi, i_lo, ref_run(e, &count, cost, n, hi, min_size)};
	}
	while (top > 0) {
		ref_interval iv = st[--top];
		int64_t m0 = e[iv.i0].bkps.count - 1, m1 = e[iv.i1].bkps.count - 1;
		double b = m0 > m1 + 1 ? (e[iv.i1].cost - e[iv.i0].cost) / (double)(m0 - m1) : NAN;
		if (!(b > iv.b0 && b < iv.b1)) {
			continue;
		}
		int64_t i = ref_run(e, &count, cost, n, b, min_size), m = e[i].bkps.count - 1;
		if (m != m0 && m != m1) {
			st[top++] = (ref_interval) {iv.b0, b, iv.i0, i};
			st[top++] = (ref_interval) {b, iv.b1, i, iv.i1};
		}
	}
	free(st);
	qsort(e, (size_t)count, sizeof(cpt_crops_entry), ref_cmp);
	return count;
}

static int same_entry(const cpt_crops_entry *a, const cpt_crops_entry *b) {
	return memcmp(&a->penalty, &b->penalty, sizeof(double)) == 0 && memcmp(&a->cost, &b->cost, sizeof(double)) == 0 &&
	       a->bkps.count == b->bkps.count &&
	       memcmp(a->bkps.pos, b->bkps.pos, sizeof(int64_t) * (size_t)a->bkps.count) == 0;
}

static int crops_matches(const cpt_cost *cost, int64_t n, double lo, double hi, int64_t min_size) {
	cpt_crops_entry *want = malloc(sizeof(cpt_crops_entry) * (size_t)(n + 2)), *got = NULL;
	int64_t n_want = ref_crops(cost, n, lo, hi, min_size, want), n_got = 0;
	char err[CPT_ERR_LEN];
	int ok = cpt_crops(cost, n, lo, hi, min_size, NULL, &got, &n_got, err) == 0 && n_got == n_want;
	for (int64_t i = 0; ok && i < n_got; i++) {
		ok = same_entry(&got[i], &want[i]);
	}
	cpt_crops_free(got, n_got);
	cpt_crops_free(want, n_want);
	return ok;
}

// Every cost, penalty ranges from narrow to wide (many shared sweeps of two runs for l1), min_size 1 and 3.
static int test_crops_shared(void) {
	int checks = 0;
	for (int iter = 0; iter < 48; iter++) {
		cpt_cost_kind kind = (cpt_cost_kind)(iter % 4);
		int64_t n = 50 + (int64_t)(uniform() * 1500);
		double *x = malloc(sizeof(double) * (size_t)n);
		make_series(x, n, kind);
		cpt_cost cost;
		char err[CPT_ERR_LEN];
		int created = cpt_cost_create(kind, x, n, &cost, err) == 0;
		CHECK(created, "cost %d n=%lld: create failed: %s", kind, (long long)n, err);
		if (created) {
			double lo = 0.2 + uniform() * 5, hi = lo * (1 + uniform() * 60);
			CHECK(crops_matches(&cost, n, lo, hi, 1 + 2 * (iter / 4 % 2)), "cost %d n=%lld [%g, %g]: CROPS differs",
			      kind, (long long)n, lo, hi);
			CHECK(crops_matches(&cost, n, lo, lo, 1), "cost %d n=%lld: CROPS with pen_min = pen_max differs", kind,
			      (long long)n);
			cpt_cost_destroy(&cost);
			checks += 2;
		}
		free(x);
	}
	return checks;
}

// Binseg as it was before the split heap: segments kept in position order, the best split found by a
// scan over all of them (largest gain, the first on ties), one eval() per half. The reference for
// cpt_binseg, which must return the same segment ends.
typedef struct {
	int64_t a, b, split;
	double gain;
} ref_seg;

static void ref_best_split(const cpt_cost *cost, int64_t m, ref_seg *g) {
	g->split = -1;
	g->gain = -INFINITY;
	if ((g->b - g->a) / 2 < m) {
		return;
	}
	double best = INFINITY;
	for (int64_t s = g->a + m; s <= g->b - m; s++) {
		double v = cost->eval(cost->ctx, g->a, s) + cost->eval(cost->ctx, s, g->b);
		if (v < best) {
			best = v;
			g->split = s;
		}
	}
	g->gain = cost->eval(cost->ctx, g->a, g->b) - best;
}

static int64_t ref_binseg(const cpt_cost *cost, int64_t n, int64_t n_bkps, double pen, int64_t m, int64_t *ends) {
	ref_seg *g = malloc(sizeof(ref_seg) * (size_t)(n / m + 2));
	int64_t k = 1;
	g[0] = (ref_seg) {0, n, -1, -INFINITY};
	ref_best_split(cost, m, &g[0]);
	for (;;) {
		int64_t best = -1;
		for (int64_t i = 0; i < k; i++) {
			if (g[i].split >= 0 && (best < 0 || g[i].gain > g[best].gain)) {
				best = i;
			}
		}
		if (best < 0 || (n_bkps >= 0 ? k - 1 >= n_bkps : !(g[best].gain > pen))) {
			break;
		}
		memmove(&g[best + 2], &g[best + 1], sizeof(ref_seg) * (size_t)(k - best - 1));
		g[best + 1] = (ref_seg) {g[best].split, g[best].b, -1, -INFINITY};
		g[best].b = g[best].split;
		k++;
		ref_best_split(cost, m, &g[best]);
		ref_best_split(cost, m, &g[best + 1]);
	}
	for (int64_t i = 0; i < k; i++) {
		ends[i] = g[i].b;
	}
	free(g);
	return k;
}

static int binseg_matches(const cpt_cost *cost, int64_t n, int64_t n_bkps, double pen, int64_t min_size) {
	int64_t m = cpt_effective_min_size(cost, min_size);
	int64_t *want = malloc(sizeof(int64_t) * (size_t)(n + 1));
	int64_t n_want = n / 2 < m || n_bkps == 0 ? 1 : ref_binseg(cost, n, n_bkps, pen, m, want);
	if (n / 2 < m || n_bkps == 0) {
		want[0] = n;
	}
	cpt_bkps got;
	char err[CPT_ERR_LEN];
	int ok = cpt_binseg(cost, n, n_bkps, pen, min_size, NULL, &got, err) == 0 && got.count == n_want &&
	         memcmp(got.pos, want, sizeof(int64_t) * (size_t)n_want) == 0;
	cpt_bkps_free(&got);
	free(want);
	return ok;
}

// Every cost, random series with repeated values and periodic ones whose splits tie on gain (the
// leftmost must win), stopping by penalty (low ones make many segments) and by n_bkps, min_size 1 to 3.
static int test_binseg_heap(void) {
	int checks = 0;
	for (int iter = 0; iter < 40; iter++) {
		cpt_cost_kind kind = (cpt_cost_kind)(iter % 4);
		int64_t n = 20 + (int64_t)(uniform() * 600);
		double *x = malloc(sizeof(double) * (size_t)n);
		make_series(x, n, kind);
		for (int64_t i = 0; iter >= 20 && i < n; i++) {
			x[i] = (double)((i / 4) % 2) * 9; // blocks of 0 and 9: many splits with exactly the same gain
		}
		cpt_cost cost;
		char err[CPT_ERR_LEN];
		int created = cpt_cost_create(kind, x, n, &cost, err) == 0;
		CHECK(created, "cost %d n=%lld: create failed: %s", kind, (long long)n, err);
		for (int64_t min_size = 1; created && min_size <= 3; min_size++) {
			const double pens[] = {0.0, 0.5, 3.0, 30.0};
			for (int p = 0; p < 4; p++) {
				CHECK(binseg_matches(&cost, n, -1, pens[p], min_size), "cost %d n=%lld min_size=%lld pen=%g: Binseg differs",
				      kind, (long long)n, (long long)min_size, pens[p]);
				checks++;
			}
			for (int64_t k = 1; k <= 40; k += 13) {
				CHECK(binseg_matches(&cost, n, k, 0.0, min_size), "cost %d n=%lld min_size=%lld n_bkps=%lld: Binseg differs",
				      kind, (long long)n, (long long)min_size, (long long)k);
				checks++;
			}
		}
		if (created) {
			cpt_cost_destroy(&cost);
		}
		free(x);
	}
	return checks;
}

// The work limit bounds Binseg however many segments form: each split charges one unit besides its cost
// evaluations, and those are at least one per segment rescanned. Splitting 600 points into 600 segments (a
// negative penalty) therefore charges at least 599 split units plus 599 * 2 evaluations. The budget must
// not change the segmentation.
static int test_binseg_budget(void) {
	int64_t n = 600;
	double x[600];
	make_series(x, n, CPT_COST_L2);
	cpt_cost cost;
	char err[CPT_ERR_LEN];
	int checks = 0;
	if (cpt_cost_create(CPT_COST_L2, x, n, &cost, err) == 0) {
		cpt_budget budget = {0, 0, NULL, NULL};
		cpt_bkps with, without;
		CHECK(cpt_binseg(&cost, n, -1, -1.0, 1, &budget, &with, err) == 0, "binseg: %s", err);
		CHECK(cpt_binseg(&cost, n, -1, -1.0, 1, NULL, &without, err) == 0, "binseg: %s", err);
		CHECK(with.count == n, "binseg with a negative penalty: %lld segments, wanted %lld", (long long)with.count,
		      (long long)n);
		CHECK(budget.n_evals >= 3 * (n - 1), "binseg charged %lld units for %lld splits", (long long)budget.n_evals,
		      (long long)n - 1);
		CHECK(with.count == without.count &&
		          memcmp(with.pos, without.pos, sizeof(int64_t) * (size_t)with.count) == 0,
		      "the budget changed Binseg's segmentation");
		cpt_bkps_free(&with);
		cpt_bkps_free(&without);
		cpt_cost_destroy(&cost);
		checks += 3;
	}
	return checks;
}

static int test_invalid_arguments(void) {
	char err[CPT_ERR_LEN];
	cpt_cost cost;
	int checks = 0;
	CHECK(cpt_cost_create((cpt_cost_kind)99, NULL, 0, &cost, err) == 1 && strstr(err, "unknown cost"),
	      "unknown cost kind accepted");
	checks++;
	// rejected before the series is read, so no data is needed
	CHECK(cpt_cost_create(CPT_COST_L1, NULL, (int64_t)UINT32_MAX, &cost, err) == 1 && strstr(err, "at most"),
	      "l1 accepted a series longer than its index supports");
	checks++;
	double x[8] = {0, 0, 0, 0, 9, 9, 9, 9};
	cpt_bkps b;
	if (cpt_cost_create(CPT_COST_L2, x, 8, &cost, err) == 0) {
		CHECK(cpt_dynp(&cost, 8, -1, 1, NULL, &b, err) == 1 && strstr(err, "n_bkps must be >= 0"),
		      "dynp accepted n_bkps = -1");
		checks++;
		cpt_cost_destroy(&cost);
	}
	for (int kind = 0; kind < 4; kind++) {
		if (cpt_cost_create((cpt_cost_kind)kind, x, 8, &cost, err) == 0) {
			int has = kind == CPT_COST_L2 || kind == CPT_COST_POISSON;
			cpt_penalty mbic = cpt_penalty_named(CPT_PEN_MBIC, 8, 1), bic = cpt_penalty_named(CPT_PEN_BIC, 8, 1);
			CHECK(has ? (cpt_fpop(&cost, 8, mbic, NULL, &b, err) == 1 && strstr(err, "mbic"))
			          : (cpt_fpop(&cost, 8, bic, NULL, &b, err) == 1 && strstr(err, "supports 'l2' and 'poisson'")),
			      "fpop: cost %d accepted %s", kind, has ? "mbic" : "without a level set");
			CHECK(b.pos == NULL && b.count == 0, "fpop: output not cleared on error");
			checks++;
			cpt_cost_destroy(&cost);
		}
	}
	CHECK(cpt_penalty_parse("SIC", 3) == CPT_PEN_BIC && cpt_penalty_parse("hqc", 3) == -1, "penalty names");
	checks++;
	return checks;
}

//===--------------------------------------------------------------------===//
// Online detector
//===--------------------------------------------------------------------===//

// Points with level changes every ~60 steps; ramp > 0 adds a drift that makes the sums convex.
static void make_stream(double *x, int64_t n, double ramp) {
	double level = 0;
	for (int64_t i = 0; i < n; i++) {
		if (uniform() < 1.0 / 60) {
			level = uniform() * 6 - 3;
		}
		x[i] = level + normal() + ramp * (double)i;
	}
}

// The statistic recomputed over every candidate tau < k: max of (S_k - S_tau)^2 / (2 (k - tau)) over
// both signs, with the first best tau; *up tells the sign, *slope the estimated shift in sd units.
static double naive_statistic(const double *S, int64_t k, int64_t *tau, double *slope) {
	double best = 0;
	*tau = k;
	*slope = 0;
	for (int64_t t = 0; t < k; t++) {
		double rise = S[k] - S[t];
		double stat = rise * rise / (2.0 * (double)(k - t));
		if (stat > best) {
			best = stat;
			*tau = t;
			*slope = rise / (double)(k - t);
		}
	}
	return best;
}

static int test_online_exact(void) {
	char err[CPT_ERR_LEN];
	int checks = 0;
	int64_t total_alarms = 0;
	for (int iter = 0; iter < 80; iter++) {
		int64_t n = 50 + (int64_t)(uniform() * 400);
		double threshold = 4 + uniform() * 30, mean = uniform() * 4 - 2, sd = 0.5 + uniform() * 2;
		double *x = malloc(sizeof(double) * (size_t)n), *S = malloc(sizeof(double) * (size_t)(n + 1));
		make_stream(x, n, 0);
		cpt_online d;
		cpt_online_alarms alarms = {NULL, 0, 0};
		CHECK(cpt_online_init(&d, threshold, 0, mean, sd, err) == 0, "online init: %s", err);
		int64_t k = 0, t0 = 0;
		S[0] = 0;
		for (int64_t i = 0; i < n; i++) {
			int64_t before = alarms.count;
			CHECK(cpt_online_feed(&d, &x[i], 1, NULL, &alarms, err) == 0, "online feed: %s", err);
			k++;
			S[k] = S[k - 1] + (x[i] - mean) / sd;
			int64_t tau;
			double slope, stat = naive_statistic(S, k, &tau, &slope);
			if (alarms.count > before) {
				cpt_online_alarm a = alarms.items[before];
				CHECK(stat >= threshold && close_enough(a.statistic, stat, 1e-9) && a.change_at == t0 + tau &&
				          a.detected_at == i + 1 && close_enough(a.shift, slope * sd, 1e-9),
				      "alarm at %lld: got (%lld, %g, %g) want (%lld, %g, %g)", (long long)i + 1,
				      (long long)a.change_at, a.statistic, a.shift, (long long)(t0 + tau), stat, slope * sd);
				k = 0;
				t0 = i + 1;
				total_alarms++;
			} else {
				CHECK(stat < threshold && close_enough(d.statistic, stat, 1e-9), "statistic at %lld: %.12g vs %.12g",
				      (long long)i + 1, d.statistic, stat);
			}
			checks++;
		}
		cpt_online_alarms_free(&alarms);
		cpt_online_free(&d);
		free(x);
		free(S);
	}
	CHECK(total_alarms > 50, "the exactness test raised only %lld alarms", (long long)total_alarms);
	printf("online exactness: %d points, %lld alarms\n", checks, (long long)total_alarms);
	return checks;
}

// Functional pruning keeps about log(n) candidates of each sign on noise.
static int test_online_pruning(void) {
	char err[CPT_ERR_LEN];
	cpt_online d;
	cpt_online_alarms alarms = {NULL, 0, 0};
	cpt_online_init(&d, 1e12, 0, 0, 1, err);
	int64_t most = 0;
	for (int64_t i = 0; i < 200000; i++) {
		double x = normal();
		cpt_online_feed(&d, &x, 1, NULL, &alarms, err);
		most = d.up.len > most ? d.up.len : most;
		most = d.down.len > most ? d.down.len : most;
	}
	CHECK(most < 60, "online detector kept up to %lld candidates over 200000 points", (long long)most);
	cpt_online_alarms_free(&alarms);
	cpt_online_free(&d);
	return 1;
}

static int test_online_training(void) {
	char err[CPT_ERR_LEN];
	double x[50], sum = 0, ss = 0;
	for (int i = 0; i < 50; i++) {
		x[i] = 100 + 7 * normal();
		sum += x[i];
	}
	for (int i = 0; i < 50; i++) {
		ss += (x[i] - sum / 50) * (x[i] - sum / 50);
	}
	cpt_online d;
	cpt_online_alarms alarms = {NULL, 0, 0};
	cpt_online_init(&d, 20, 50, 0, 0, err);
	cpt_online_feed(&d, x, 49, NULL, &alarms, err);
	CHECK(d.training == 1, "online detector stopped training early");
	cpt_online_feed(&d, &x[49], 1, NULL, &alarms, err);
	CHECK(d.training == 0 && close_enough(d.mean, sum / 50, 1e-12) && close_enough(d.sd, sqrt(ss / 49), 1e-9),
	      "trained baseline %g, %g vs %g, %g", d.mean, d.sd, sum / 50, sqrt(ss / 49));
	cpt_online_free(&d);
	return 2;
}

static int same_alarms(const cpt_online_alarms *a, const cpt_online_alarms *b) {
	// empty lists have NULL items, and memcmp(NULL, NULL, 0) is undefined
	return a->count == b->count &&
	       (a->count == 0 || memcmp(a->items, b->items, sizeof(cpt_online_alarm) * (size_t)a->count) == 0);
}

// The state after encode/decode continues exactly where it left off, in any chunking.
static int test_online_split(void) {
	char err[CPT_ERR_LEN];
	int checks = 0;
	for (int iter = 0; iter < 40; iter++) {
		int64_t n = 200 + (int64_t)(uniform() * 800);
		double *x = malloc(sizeof(double) * (size_t)n);
		make_stream(x, n, iter % 4 == 0 ? 0.01 : 0);
		cpt_online whole, part;
		cpt_online_alarms a1 = {NULL, 0, 0}, a2 = {NULL, 0, 0};
		cpt_online_init(&whole, 8 + uniform() * 10, 2 + iter % 40, 0, 0, err);
		cpt_online_feed(&whole, x, n, NULL, &a1, err);
		cpt_online_init(&part, whole.threshold, whole.train, 0, 0, err);
		for (int64_t i = 0; i < n;) {
			int64_t chunk = 1 + (int64_t)(uniform() * 60);
			chunk = i + chunk > n ? n - i : chunk;
			cpt_online_feed(&part, x + i, chunk, NULL, &a2, err);
			uint8_t *buf;
			size_t len;
			CHECK(cpt_online_encode(&part, &buf, &len, err) == 0, "encode: %s", err);
			cpt_online_free(&part);
			CHECK(cpt_online_decode(buf, len, &part, err) == 0, "decode: %s", err);
			free(buf);
			i += chunk;
		}
		CHECK(same_alarms(&a1, &a2) && whole.statistic == part.statistic && whole.n == part.n,
		      "chunked feeding differs: %lld vs %lld alarms", (long long)a1.count, (long long)a2.count);
		checks++;
		cpt_online_alarms_free(&a1);
		cpt_online_alarms_free(&a2);
		cpt_online_free(&whole);
		cpt_online_free(&part);
		free(x);
	}
	return checks;
}

// Truncated states are rejected; corrupted ones are rejected or, if accepted, safe to run on.
static int test_online_decode(void) {
	char err[CPT_ERR_LEN];
	double x[300];
	make_stream(x, 300, 0.02);
	cpt_online d;
	cpt_online_alarms alarms = {NULL, 0, 0};
	cpt_online_init(&d, 1e9, 20, 0, 0, err);
	cpt_online_feed(&d, x, 300, NULL, &alarms, err);
	uint8_t *buf;
	size_t len;
	cpt_online_encode(&d, &buf, &len, err);
	cpt_online_free(&d);
	int checks = 0;
	for (size_t cut = 0; cut < len; cut++) {
		CHECK(cpt_online_decode(buf, cut, &d, err) == 1, "decode accepted a state cut to %zu of %zu bytes", cut, len);
		checks++;
	}
	for (int trial = 0; trial < 3000; trial++) {
		uint8_t *bad = malloc(len);
		memcpy(bad, buf, len);
		bad[(size_t)(uniform() * (double)len)] ^= (uint8_t)(1 + uniform() * 255);
		if (cpt_online_decode(bad, len, &d, err) == 0) {
			cpt_online_feed(&d, x, 100, NULL, &alarms, err); // must not crash (ASan/UBSan)
			cpt_online_free(&d);
		}
		free(bad);
		checks++;
	}
	CHECK(cpt_online_decode((const uint8_t *)"not a detector", 14, &d, err) == 1 && strstr(err, "cpt_online_new"),
	      "decode accepted garbage");
	// Positions that overflow when added (review of #7): n, t0 and k sit at bytes 32, 40 and 48 of the header.
	struct {
		int64_t n, t0, k;
	} crafted[] = {{INT64_MAX, INT64_MAX, INT64_MAX}, {1000, INT64_MAX, INT64_MAX}, {1000, 600, 401}};
	for (size_t i = 0; i < sizeof(crafted) / sizeof(crafted[0]); i++) {
		uint8_t *bad = malloc(len);
		memcpy(bad, buf, len);
		memcpy(bad + 32, &crafted[i].n, 8);
		memcpy(bad + 40, &crafted[i].t0, 8);
		memcpy(bad + 48, &crafted[i].k, 8);
		CHECK(cpt_online_decode(bad, len, &d, err) == 1, "decode accepted crafted positions, case %zu", i);
		free(bad);
		checks++;
	}
	free(buf);
	cpt_online_alarms_free(&alarms);
	return checks + 1;
}

static int test_online_params(void) {
	char err[CPT_ERR_LEN];
	cpt_online d;
	struct {
		double threshold;
		int64_t train;
		double mean, sd;
		const char *msg;
	} bad[] = {{0, 10, 0, 0, "threshold"},  {NAN, 10, 0, 0, "threshold"}, {10, 1, 0, 0, "train"},
	           {10, -3, 0, 0, "train"},     {10, 0, 0, 0, "baseline"},    {10, 0, INFINITY, 1, "baseline"}};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		CHECK(cpt_online_init(&d, bad[i].threshold, bad[i].train, bad[i].mean, bad[i].sd, err) == 1 &&
		          strstr(err, bad[i].msg),
		      "online init accepted case %zu", i);
	}
	// a drift keeps every candidate, so the work per point grows; the budget stops it
	double x[2000];
	make_stream(x, 2000, 0.05);
	cpt_online_alarms alarms = {NULL, 0, 0};
	cpt_budget budget = {20000, 0, NULL, NULL};
	cpt_online_init(&d, 1e12, 0, 0, 1, err);
	CHECK(cpt_online_feed(&d, x, 2000, &budget, &alarms, err) == CPT_BUDGET_EXCEEDED && strstr(err, "work limit"),
	      "online feed ignored the work limit");
	cpt_online_free(&d);
	cpt_online_alarms_free(&alarms);
	return (int)(sizeof(bad) / sizeof(bad[0])) + 1;
}

#ifdef CPT_FAULT_INJECTION
// init, feed (hull growth, alarms), encode and decode with the k-th allocation failing.
static int run_online(const double *x, int64_t n, char *err) {
	cpt_online d;
	cpt_online_alarms alarms = {NULL, 0, 0};
	int rc = cpt_online_init(&d, 6, 10, 0, 0, err);
	if (rc == 0) {
		rc = cpt_online_feed(&d, x, n, NULL, &alarms, err);
	}
	uint8_t *buf = NULL;
	size_t len = 0;
	if (rc == 0) {
		rc = cpt_online_encode(&d, &buf, &len, err);
	}
	cpt_online_free(&d);
	if (rc == 0) {
		rc = cpt_online_decode(buf, len, &d, err);
		cpt_online_free(&d);
	}
	free(buf);
	cpt_online_alarms_free(&alarms);
	return rc;
}

static int test_online_out_of_memory(void) {
	double x[400];
	make_stream(x, 200, 0);
	make_stream(x + 200, 200, 0.05); // a drift: long candidate lists, so the hull grows
	char err[CPT_ERR_LEN];
	int checks = 0;
	for (long k = 1;; k++) {
		cpt_fail_countdown = k;
		err[0] = 0;
		int rc = run_online(x, 400, err);
		long left = cpt_fail_countdown;
		cpt_fail_countdown = 0;
		if (left > 0) {
			CHECK(rc == 0, "online run without injected failure failed: %s", err);
			break;
		}
		CHECK(rc == 1 && strstr(err, "out of memory"), "online, allocation %ld: rc=%d err=%s", k, rc, err);
		checks++;
	}
	return checks;
}
#endif

int main(void) {
	const char *names[] = {"l2", "normal", "poisson", "l1"};
	char err[CPT_ERR_LEN];
	int checks = 0;
	for (int iter = 0; iter < 400; iter++) {
		cpt_cost_kind kind = (cpt_cost_kind)(iter % 4);
		int64_t n = 1 + (int64_t)(uniform() * (iter < 40 ? 12 : 180));
		double *x = malloc(sizeof(double) * (size_t)n);
		make_series(x, n, kind);
		cpt_cost cost;
		if (cpt_cost_create(kind, x, n, &cost, err)) {
			CHECK(0, "%s: create failed: %s", names[kind], err);
			free(x);
			continue;
		}
		for (int k = 0; k < 50; k++) {
			int64_t a = (int64_t)(uniform() * n), b = (int64_t)(uniform() * n);
			if (a > b) {
				int64_t t = a;
				a = b;
				b = t;
			}
			b++;
			double fast = cost.eval(cost.ctx, a, b), slow = naive_cost(kind, x, a, b);
			CHECK(close_enough(fast, slow, 1e-8), "%s: eval(%lld,%lld)=%.12g naive=%.12g", names[kind], (long long)a,
			      (long long)b, fast, slow);
			checks++;
		}
		for (int64_t min_size = 1; min_size <= 6; min_size++) {
			int64_t m = cpt_effective_min_size(&cost, min_size);
			cpt_penalty pens[2] = {{uniform() * 3 * log((double)n + 1), 0}, cpt_penalty_named(CPT_PEN_MBIC, n, 1)};
			for (int p = 0; p < 2; p++) {
				cpt_bkps b;
				CHECK(cpt_pelt(&cost, n, pens[p], min_size, NULL, &b, err) == 0, "pelt: %s", err);
				check_valid(&b, n, m, "pelt");
				if (n >= 2 * m) {
					double got = penalised(&cost, &b, pens[p]), best = optimal_partitioning(&cost, n, pens[p], m);
					CHECK(got <= best + 1e-9 * (1 + fabs(best)),
					      "%s n=%lld min_size=%lld beta=%g mbic=%d: PELT %.12g > OP %.12g", names[kind], (long long)n,
					      (long long)min_size, pens[p].beta, pens[p].mbic, got, best);
				}
				cpt_bkps_free(&b);
				checks++;
			}
			if (min_size == 1 && cost.level_set) {
				checks += fpop_matches(&cost, n, pens[0], names[kind], 0);
			}
			cpt_bkps b;
			CHECK(cpt_binseg(&cost, n, -1, pens[0].beta, min_size, NULL, &b, err) == 0, "binseg: %s", err);
			check_valid(&b, n, m, "binseg");
			cpt_bkps_free(&b);
			if (n > 0 && n <= 40) {
				for (int64_t k = 0; (k + 1) * m <= n && k <= 3; k++) {
					CHECK(cpt_dynp(&cost, n, k, min_size, NULL, &b, err) == 0, "dynp: %s", err);
					check_valid(&b, n, m, "dynp");
					CHECK(b.count == k + 1, "dynp: %lld segments, wanted %lld", (long long)b.count, (long long)k + 1);
					double got = cpt_segmentation_cost(&cost, &b), best = exhaustive(&cost, 0, n, k, m);
					CHECK(close_enough(got, best, 1e-9), "%s dynp k=%lld: %.12g vs exhaustive %.12g", names[kind],
					      (long long)k, got, best);
					cpt_bkps_free(&b);
					checks++;
				}
			}
			cpt_crops_entry *entries;
			int64_t count;
			CHECK(cpt_crops(&cost, n, 0.5, 50, min_size, NULL, &entries, &count, err) == 0, "crops: %s", err);
			for (int64_t i = 0; i < count; i++) {
				check_valid(&entries[i].bkps, n, m, "crops");
			}
			cpt_crops_free(entries, count);
		}
		cpt_cost_destroy(&cost);
		free(x);
	}
	checks += test_extreme_arguments();
	checks += test_fpop();
	checks += test_memory_account();
	checks += test_budgets();
	checks += test_binseg_budget();
	checks += test_binseg_heap();
	checks += test_interrupts();
	checks += test_invalid_arguments();
	checks += test_l1_ranks();
	checks += test_eval_to();
	checks += test_crops_shared();
	checks += test_size_overflow();
	checks += test_online_exact();
	checks += test_online_pruning();
	checks += test_online_training();
	checks += test_online_split();
	checks += test_online_decode();
	checks += test_online_params();
#ifdef CPT_FAULT_INJECTION
	checks += test_out_of_memory();
	checks += test_online_out_of_memory();
#endif
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
