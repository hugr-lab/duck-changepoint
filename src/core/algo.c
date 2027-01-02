#include "algo.h"

#include "cpt_alloc.h"
#include "cpt_text.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

//===--------------------------------------------------------------------===//
// Helpers
//===--------------------------------------------------------------------===//

static int out_of_memory(char *err, const char *what) {
	snprintf(err, CPT_ERR_LEN, "out of memory allocating %s", what);
	return 1;
}

void cpt_bkps_free(cpt_bkps *b) {
	cpt_free(b->pos);
	b->pos = NULL;
	b->count = 0;
}

// A segmentation from count segment ends; pos may be NULL when count is 0.
static int bkps_alloc(cpt_bkps *out, int64_t count, char *err) {
	out->count = 0;
	out->pos = NULL;
	if (count == 0) {
		return 0;
	}
	out->pos = (int64_t *)cpt_malloc_array((size_t)count, sizeof(int64_t));
	if (!out->pos) {
		return out_of_memory(err, "the result");
	}
	out->count = count;
	return 0;
}

// The whole series as one segment ([] for an empty series).
static int bkps_single(int64_t n, cpt_bkps *out, char *err) {
	if (bkps_alloc(out, n > 0 ? 1 : 0, err)) {
		return 1;
	}
	if (n > 0) {
		out->pos[0] = n;
	}
	return 0;
}

// Walk prev[] back from n and store the ends in increasing order.
static int bkps_backtrack(const int64_t *prev, int64_t n, cpt_bkps *out, char *err) {
	int64_t count = 0;
	for (int64_t t = n; t > 0; t = prev[t]) {
		count++;
	}
	if (bkps_alloc(out, count, err)) {
		return 1;
	}
	int64_t i = count;
	for (int64_t t = n; t > 0; t = prev[t]) {
		out->pos[--i] = t;
	}
	return 0;
}

int cpt_budget_charge(cpt_budget *budget, int64_t units, char *err) {
	if (!budget) {
		return 0;
	}
	budget->n_evals += units;
	if (budget->interrupted && budget->interrupted(budget->interrupt_ctx)) {
		snprintf(err, CPT_ERR_LEN, "interrupted");
		return CPT_INTERRUPTED;
	}
	if (budget->max_evals > 0 && budget->n_evals > budget->max_evals) {
		snprintf(err, CPT_ERR_LEN, "work limit reached after %lld evaluation units (limit %lld)",
		         (long long)budget->n_evals, (long long)budget->max_evals);
		return CPT_BUDGET_EXCEEDED;
	}
	return 0;
}

// Charge `evals` cost evaluations, weighted by the cost's eval_weight. Called once per outer step, not
// per evaluation, to keep inner loops tight.
static int budget_charge(cpt_budget *budget, const cpt_cost *cost, int64_t evals, char *err) {
	return cpt_budget_charge(budget, evals * cost->eval_weight, err);
}

//===--------------------------------------------------------------------===//
// Penalties and shared definitions
//===--------------------------------------------------------------------===//

int cpt_penalty_parse(const char *name, size_t len) {
	static const struct {
		const char *name;
		cpt_penalty_kind kind;
	} names[] = {{"bic", CPT_PEN_BIC}, {"sic", CPT_PEN_BIC}, {"mbic", CPT_PEN_MBIC}, {"aic", CPT_PEN_AIC}};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (cpt_ascii_ieq(name, len, names[i].name)) {
			return (int)names[i].kind;
		}
	}
	return -1;
}

// Same values as R's changepoint (penalty_decision): the change location counts as one more
// parameter, so a change costs (p + 1) parameters for BIC/AIC. changepoint's MBIC is (p + 2) ln n
// per change plus ln(n_i) for every segment.
cpt_penalty cpt_penalty_named(cpt_penalty_kind kind, int64_t n, int p) {
	double ln_n = n > 1 ? log((double)n) : 0;
	switch (kind) {
	case CPT_PEN_MBIC:
		return (cpt_penalty) {(double)(p + 2) * ln_n, 1};
	case CPT_PEN_AIC:
		return (cpt_penalty) {2.0 * (double)(p + 1), 0};
	case CPT_PEN_BIC:
	default:
		return (cpt_penalty) {(double)(p + 1) * ln_n, 0};
	}
}

int64_t cpt_effective_min_size(const cpt_cost *cost, int64_t min_size) {
	int64_t m = min_size < 1 ? 1 : min_size;
	return m > cost->min_len ? m : cost->min_len;
}

double cpt_segmentation_cost(const cpt_cost *cost, const cpt_bkps *bkps) {
	double q = 0;
	int64_t a = 0;
	for (int64_t i = 0; i < bkps->count; i++) {
		q += cost->eval(cost->ctx, a, bkps->pos[i]);
		a = bkps->pos[i];
	}
	return q;
}

//===--------------------------------------------------------------------===//
// PELT
//===--------------------------------------------------------------------===//

// Most penalties run in one shared sweep (pelt_many). CROPS searches depth first: when it needs a result,
// the only intervals still without one are the two halves it has just pushed (every older interval on
// the stack was run in an earlier sweep, and the next ones depend on these two results), so two is all
// a sweep can hold. Each run needs about 40 bytes per point.
#define CPT_PELT_SHARED 2

// F[t]: optimal penalised cost of x[0..t). R: candidate last changes, with dead_from[j] the step from
// which R[j] is known to be dominated (INT64_MAX: not yet). vals[j]: F[R[j]] + C(R[j], t) at step t.
typedef struct {
	double *F;
	int64_t *prev;
	int64_t *R;
	int64_t *dead_from;
	double *vals;
	int64_t n_r;
} pelt_ws;

static void pelt_ws_free(pelt_ws *w) {
	cpt_free(w->F);
	cpt_free(w->prev);
	cpt_free(w->R);
	cpt_free(w->dead_from);
	cpt_free(w->vals);
}

// Inlined into both callers (cpt_pelt and pelt_many): inlined, the compiler sees five fresh allocations
// that cannot alias, which keeps cpt_pelt's loops as fast as when it was the only caller. As a plain call
// from two places, l2 PELT ran 10% slower.
#if defined(_MSC_VER)
#define CPT_ALWAYS_INLINE __forceinline
#else
#define CPT_ALWAYS_INLINE inline __attribute__((always_inline))
#endif

static CPT_ALWAYS_INLINE int pelt_ws_complete(const pelt_ws *w) {
	return w->F && w->prev && w->R && w->dead_from && w->vals;
}

// F[0] = -beta, the rest INFINITY until computed.
static CPT_ALWAYS_INLINE void pelt_ws_init_F(pelt_ws *w, int64_t n, double beta) {
	w->F[0] = -beta;
	for (int64_t t = 1; t <= n; t++) {
		w->F[t] = INFINITY;
	}
}

static CPT_ALWAYS_INLINE int pelt_ws_alloc(pelt_ws *w, int64_t n, double beta, char *err) {
	size_t n1 = (size_t)n + 1;
	w->F = (double *)cpt_malloc_array(n1, sizeof(double));
	w->prev = (int64_t *)cpt_calloc(n1, sizeof(int64_t));
	w->R = (int64_t *)cpt_malloc_array(n1, sizeof(int64_t));
	w->dead_from = (int64_t *)cpt_malloc_array(n1, sizeof(int64_t));
	w->vals = (double *)cpt_malloc_array(n1, sizeof(double));
	w->n_r = 0;
	if (!pelt_ws_complete(w)) {
		pelt_ws_free(w);
		return out_of_memory(err, "the PELT workspace");
	}
	pelt_ws_init_F(w, n, beta);
	return 0;
}

// x[0..s) must be segmentable (F[s] finite) for s to be a last change.
static void pelt_admit(pelt_ws *w, int64_t s) {
	if (isfinite(w->F[s])) {
		w->R[w->n_r] = s;
		w->dead_from[w->n_r] = INT64_MAX;
		w->n_r++;
	}
}

static double pelt_value(const pelt_ws *w, const cpt_cost *cost, cpt_penalty pen, int64_t s, int64_t t) {
	double v = w->F[s] + cost->eval(cost->ctx, s, t);
	return pen.mbic ? v + log((double)(t - s)) : v;
}

// F[t] and prev[t] from every live candidate (the first with the smallest value); vals[] keeps the
// values for pruning. One eval() per candidate, for the costs without a batch form.
static void pelt_evaluate_each(pelt_ws *w, const cpt_cost *cost, cpt_penalty pen, int64_t t) {
	double best = INFINITY;
	int64_t arg = 0;
	for (int64_t j = 0; j < w->n_r; j++) {
		w->vals[j] = t >= w->dead_from[j] ? INFINITY : pelt_value(w, cost, pen, w->R[j], t);
		if (w->vals[j] + pen.beta < best) {
			best = w->vals[j] + pen.beta;
			arg = w->R[j];
		}
	}
	w->F[t] = best;
	w->prev[t] = arg;
}

// The same through the cost's batch form (l1): every candidate is evaluated with eval_to, then F[s] and
// the MBIC term are added as pelt_value adds them, candidates dead at t are masked, and the first with
// the smallest value wins, so F[t], prev[t] and vals[] are those of pelt_evaluate_each.
static void pelt_evaluate_batch(pelt_ws *w, const cpt_cost *cost, cpt_penalty pen, int64_t t) {
	cost->eval_to(cost->ctx, w->R, w->n_r, t, w->vals);
	double best = INFINITY;
	int64_t arg = 0;
	for (int64_t j = 0; j < w->n_r; j++) {
		double v = w->F[w->R[j]] + w->vals[j];
		v = pen.mbic ? v + log((double)(t - w->R[j])) : v;
		w->vals[j] = t >= w->dead_from[j] ? INFINITY : v;
		if (w->vals[j] + pen.beta < best) {
			best = w->vals[j] + pen.beta;
			arg = w->R[j];
		}
	}
	w->F[t] = best;
	w->prev[t] = arg;
}

static void pelt_evaluate(pelt_ws *w, const cpt_cost *cost, cpt_penalty pen, int64_t t) {
	if (cost->eval_to) {
		pelt_evaluate_batch(w, cost, pen, t);
	} else {
		pelt_evaluate_each(w, cost, pen, t);
	}
}

// Pruning (Killick et al. 2012, Theorem 3.1): if F[s] + C(s,t) + K > F[t], then for every t' at
// which t can be the last change, F[t] + C(t,t') beats F[s] + C(s,t'). With a minimum segment length
// that holds only for t' >= t + m, so s stays a candidate until then. Pruning it immediately (as
// ruptures and changepoint do) can lose the optimum when m > 1. Returns whether R[j] is kept.
static int pelt_keep(pelt_ws *w, int64_t j, int64_t t, int64_t m, double K) {
	if (t >= w->dead_from[j]) {
		return 0;
	}
	if (w->dead_from[j] == INT64_MAX && w->vals[j] + K > w->F[t]) {
		w->dead_from[j] = t + m;
	}
	// with m == 1, t + 1 is the next step: a dominated candidate goes now
	return m > 1 || w->dead_from[j] == INT64_MAX;
}

static void pelt_prune(pelt_ws *w, int64_t t, int64_t m, double K) {
	int64_t keep = 0;
	for (int64_t j = 0; j < w->n_r; j++) {
		if (pelt_keep(w, j, t, m, K)) {
			w->R[keep] = w->R[j];
			w->dead_from[keep] = w->dead_from[j];
			keep++;
		}
	}
	w->n_r = keep;
}

static int pelt_run(pelt_ws *w, const cpt_cost *cost, cpt_penalty pen, int64_t n, int64_t m, cpt_budget *budget,
                    char *err) {
	// With MBIC every segment also pays ln(len). ln(x) + ln(y) - ln(x + y) <= ln(n), so
	// C'(a,s) + C'(s,b) - ln(n) <= C'(a,b): the Theorem 3.1 constant drops by ln(n).
	const double K = cost->K - (pen.mbic ? log((double)n) : 0);
	for (int64_t t = m; t <= n; t++) {
		pelt_admit(w, t - m); // the newest admissible last change; earlier ones are already in R
		pelt_evaluate(w, cost, pen, t);
		int rc = budget_charge(budget, cost, w->n_r, err);
		if (rc) {
			return rc;
		}
		pelt_prune(w, t, m, K);
	}
	return 0;
}

int cpt_pelt(const cpt_cost *cost, int64_t n, cpt_penalty pen, int64_t min_size, cpt_budget *budget,
             cpt_bkps *out, char *err) {
	out->pos = NULL;
	out->count = 0;
	int64_t m = cpt_effective_min_size(cost, min_size);
	// n / 2 < m is n < 2 * m without overflowing for a huge min_size.
	if (n / 2 < m) {
		return bkps_single(n, out, err);
	}
	pelt_ws w;
	if (pelt_ws_alloc(&w, n, pen.beta, err)) {
		return 1;
	}
	int rc = pelt_run(&w, cost, pen, n, m, budget, err);
	if (rc == 0) {
		rc = bkps_backtrack(w.prev, n, out, err);
	}
	pelt_ws_free(&w);
	return rc;
}

//===--------------------------------------------------------------------===//
// FPOP: functional pruning (Maidstone, Hocking, Rigaill & Fearnhead 2017)
//===--------------------------------------------------------------------===//

// Optimal partitioning with min_size 1, as cpt_pelt computes it: F[t] = min over live s of F[s] + C(s, t)
// + beta, the first smallest winning, so F and prev are PELT's whenever the winner is live. Only which
// candidates stay live differs. As a function of the last segment's parameter mu, candidate s at step t
// costs q_s(mu) = F[s] + beta + C_mu(s, t). Every q_s gains the same C_mu(t, t + 1) at the next step, so
// their order at each mu never changes; only the new candidate t, constant at F[t] + beta, enters. The
// line of mu is therefore split into pieces, each owned by the candidate that is smallest there. At step
// t a piece shrinks to where its owner stays at or below F[t] + beta (the cost's level set for slack
// F[t] - F[s] - C(s, t)), the rest goes to t, and a candidate that owns no piece can never be smallest
// again (its slack is also PELT's test, so FPOP keeps a subset of PELT's candidates). The winner at t is
// smallest at its own mean, so in exact arithmetic it keeps the piece holding that mean at every earlier
// step: it is live. On badly scaled series (values near 1e9 among values near 1) the prefix-sum costs keep
// few correct digits, the level sets computed from them can miss the winner, and FPOP drops it.
// When two candidates tie exactly at one mu, the piece holding it goes to one of them. At penalty 0 that
// happens inside constant runs, where every split is free and many segmentations are optimal: PELT's
// "first smallest" then falls to rounding noise in the costs, and FPOP may return another optimum.

typedef struct {
	double *lo;
	double *hi;
	int64_t *owner;
	int64_t count;
	int64_t cap;
} fpop_pieces;

// cand[0..n_cand) are the live candidates in increasing order, vals[j] = F[cand[j]] + C(cand[j], t).
// set_lo / set_hi: each candidate's level set at the current step; seen[s] = the last step s owned a piece.
typedef struct {
	double *F;
	int64_t *prev;
	int64_t *cand;
	double *vals;
	double *set_lo;
	double *set_hi;
	int64_t *seen;
	int64_t n_cand;
	fpop_pieces cur;
	fpop_pieces next;
} fpop_ws;

static void fpop_pieces_free(fpop_pieces *p) {
	cpt_free(p->lo);
	cpt_free(p->hi);
	cpt_free(p->owner);
}

// Room for cap pieces; whether all three arrays could grow.
static int fpop_pieces_reserve(fpop_pieces *p, int64_t cap) {
	if (cap <= p->cap) {
		return 1;
	}
	double *lo = (double *)cpt_realloc_array(p->lo, (size_t)cap, sizeof(double));
	if (lo) {
		p->lo = lo;
	}
	double *hi = (double *)cpt_realloc_array(p->hi, (size_t)cap, sizeof(double));
	if (hi) {
		p->hi = hi;
	}
	int64_t *owner = (int64_t *)cpt_realloc_array(p->owner, (size_t)cap, sizeof(int64_t));
	if (owner) {
		p->owner = owner;
	}
	if (!lo || !hi || !owner) {
		return 0;
	}
	p->cap = cap;
	return 1;
}

// Append [lo, hi] owned by owner, merging it into the last piece when that has the same owner.
static void fpop_pieces_push(fpop_pieces *p, double lo, double hi, int64_t owner) {
	if (p->count > 0 && p->owner[p->count - 1] == owner) {
		p->hi[p->count - 1] = hi;
		return;
	}
	p->lo[p->count] = lo;
	p->hi[p->count] = hi;
	p->owner[p->count] = owner;
	p->count++;
}

static void fpop_ws_free(fpop_ws *w) {
	cpt_free(w->F);
	cpt_free(w->prev);
	cpt_free(w->cand);
	cpt_free(w->vals);
	cpt_free(w->set_lo);
	cpt_free(w->set_hi);
	cpt_free(w->seen);
	fpop_pieces_free(&w->cur);
	fpop_pieces_free(&w->next);
}

static int fpop_ws_complete(const fpop_ws *w) {
	return w->F && w->prev && w->cand && w->vals && w->set_lo && w->set_hi && w->seen;
}

// Step 0: candidate 0, owning the whole line, with F[0] = -beta as in PELT.
static void fpop_ws_start(fpop_ws *w, int64_t n, double beta) {
	for (int64_t s = 0; s <= n; s++) {
		w->seen[s] = -1;
	}
	w->F[0] = -beta;
	w->cand[0] = 0;
	w->n_cand = 1;
	fpop_pieces_push(&w->cur, -INFINITY, INFINITY, 0);
}

static int fpop_ws_alloc(fpop_ws *w, int64_t n, double beta, char *err) {
	memset(w, 0, sizeof(*w));
	size_t n1 = (size_t)n + 1;
	w->F = (double *)cpt_malloc_array(n1, sizeof(double));
	w->prev = (int64_t *)cpt_calloc(n1, sizeof(int64_t));
	w->cand = (int64_t *)cpt_malloc_array(n1, sizeof(int64_t));
	w->vals = (double *)cpt_malloc_array(n1, sizeof(double));
	w->set_lo = (double *)cpt_malloc_array(n1, sizeof(double));
	w->set_hi = (double *)cpt_malloc_array(n1, sizeof(double));
	w->seen = (int64_t *)cpt_malloc_array(n1, sizeof(int64_t));
	if (!fpop_ws_complete(w) || !fpop_pieces_reserve(&w->cur, 16) || !fpop_pieces_reserve(&w->next, 16)) {
		fpop_ws_free(w);
		return out_of_memory(err, "the FPOP workspace");
	}
	fpop_ws_start(w, n, beta);
	return 0;
}

// F[t] and prev[t] over the live candidates, the first with the smallest value, as pelt_evaluate_each.
static void fpop_evaluate(fpop_ws *w, const cpt_cost *cost, double beta, int64_t t) {
	double best = INFINITY;
	int64_t arg = 0;
	for (int64_t j = 0; j < w->n_cand; j++) {
		w->vals[j] = w->F[w->cand[j]] + cost->eval(cost->ctx, w->cand[j], t);
		if (w->vals[j] + beta < best) {
			best = w->vals[j] + beta;
			arg = w->cand[j];
		}
	}
	w->F[t] = best;
	w->prev[t] = arg;
}

// Each candidate's level set at t; an empty one (lo > hi) where it is above F[t] + beta everywhere.
static void fpop_level_sets(fpop_ws *w, const cpt_cost *cost, int64_t t) {
	for (int64_t j = 0; j < w->n_cand; j++) {
		int64_t s = w->cand[j];
		double slack = w->F[t] - w->vals[j];
		w->set_lo[s] = INFINITY;
		w->set_hi[s] = -INFINITY;
		if (slack >= 0) {
			cost->level_set(cost->ctx, s, t, slack, &w->set_lo[s], &w->set_hi[s]);
		}
	}
}

// One piece of step t - 1 into next: its owner keeps the part inside its level set, t takes the rest.
static void fpop_split_piece(fpop_ws *w, int64_t i, int64_t t) {
	const fpop_pieces *p = &w->cur;
	int64_t s = p->owner[i];
	double a = p->lo[i] > w->set_lo[s] ? p->lo[i] : w->set_lo[s];
	double b = p->hi[i] < w->set_hi[s] ? p->hi[i] : w->set_hi[s];
	if (a > b) {
		fpop_pieces_push(&w->next, p->lo[i], p->hi[i], t);
		return;
	}
	if (p->lo[i] < a) {
		fpop_pieces_push(&w->next, p->lo[i], a, t);
	}
	fpop_pieces_push(&w->next, a, b, s);
	w->seen[s] = t;
	if (b < p->hi[i]) {
		fpop_pieces_push(&w->next, b, p->hi[i], t);
	}
}

// The pieces of step t; a piece splits into at most three.
static int fpop_split(fpop_ws *w, int64_t t, char *err) {
	if (!fpop_pieces_reserve(&w->next, 3 * w->cur.count + 1)) {
		return out_of_memory(err, "the FPOP pieces");
	}
	w->next.count = 0;
	for (int64_t i = 0; i < w->cur.count; i++) {
		fpop_split_piece(w, i, t);
	}
	fpop_pieces tmp = w->cur;
	w->cur = w->next;
	w->next = tmp;
	return 0;
}

// Keep the candidates that own a piece at t, in order, then admit t.
static void fpop_compact(fpop_ws *w, int64_t t) {
	int64_t keep = 0;
	for (int64_t j = 0; j < w->n_cand; j++) {
		if (w->seen[w->cand[j]] == t) {
			w->cand[keep++] = w->cand[j];
		}
	}
	w->cand[keep++] = t;
	w->n_cand = keep;
}

// One unit per evaluation (weighted) and one per piece, for the level sets and the split.
static int fpop_run(fpop_ws *w, const cpt_cost *cost, double beta, int64_t n, cpt_budget *budget, char *err) {
	for (int64_t t = 1; t <= n; t++) {
		fpop_evaluate(w, cost, beta, t);
		int rc = cpt_budget_charge(budget, w->n_cand * cost->eval_weight + w->cur.count, err);
		if (rc) {
			return rc;
		}
		fpop_level_sets(w, cost, t);
		if (fpop_split(w, t, err)) {
			return 1;
		}
		fpop_compact(w, t);
	}
	return 0;
}

static int fpop_supported(const cpt_cost *cost, cpt_penalty pen, char *err) {
	if (!cost->level_set) {
		snprintf(err, CPT_ERR_LEN, "cost '%s' has no functional form here; cpt_fpop supports 'l2' and 'poisson'",
		         cost->name);
		return 0;
	}
	if (pen.mbic) {
		snprintf(err, CPT_ERR_LEN, "the 'mbic' penalty depends on segment lengths, which functional pruning cannot "
		                           "use; use cpt_pelt for mbic");
		return 0;
	}
	return 1;
}

int cpt_fpop(const cpt_cost *cost, int64_t n, cpt_penalty pen, cpt_budget *budget, cpt_bkps *out, char *err) {
	out->pos = NULL;
	out->count = 0;
	if (!fpop_supported(cost, pen, err)) {
		return 1;
	}
	if (n < 2) {
		return bkps_single(n, out, err);
	}
	fpop_ws w;
	if (fpop_ws_alloc(&w, n, pen.beta, err)) {
		return 1;
	}
	int rc = fpop_run(&w, cost, pen.beta, n, budget, err);
	if (rc == 0) {
		rc = bkps_backtrack(w.prev, n, out, err);
	}
	fpop_ws_free(&w);
	return rc;
}

// PELT on several penalty values in one sweep (CROPS). The cost of a segment does not depend on the
// penalty, and runs at nearby penalties keep nearly the same candidates, so at every step the union of
// their candidates is evaluated once and each run takes its values from it. Each run admits, evaluates,
// charges and prunes as pelt_run does, so its result is the one cpt_pelt returns. Only costs with a batch
// form (l1) share: an l2 evaluation is cheaper than building the union, and sharing made l2 CROPS 30%
// slower.
typedef struct {
	double *cval;  // cval[s] = C(s, t) for s in the union at step t
	int64_t *seen; // seen[s] == t: s is in the union of step t (0: never, as t >= 1)
	int64_t *uni;  // the union of the runs' candidates at step t
	double *buf;   // eval_to's output, then scattered into cval
} pelt_shared;

static void pelt_shared_free(pelt_shared *sh) {
	cpt_free(sh->cval);
	cpt_free(sh->seen);
	cpt_free(sh->uni);
	cpt_free(sh->buf);
}

static int pelt_shared_alloc(pelt_shared *sh, int64_t n, char *err) {
	size_t n1 = (size_t)n + 1;
	sh->cval = (double *)cpt_malloc_array(n1, sizeof(double));
	sh->seen = (int64_t *)cpt_calloc_array(n1, sizeof(int64_t));
	sh->uni = (int64_t *)cpt_malloc_array(n1, sizeof(int64_t));
	sh->buf = (double *)cpt_malloc_array(n1, sizeof(double));
	if (!sh->cval || !sh->seen || !sh->uni || !sh->buf) {
		pelt_shared_free(sh);
		return out_of_memory(err, "the shared PELT workspace");
	}
	return 0;
}

// The candidates of every run at step t, each once.
static int64_t pelt_union(const pelt_ws *runs, int k, pelt_shared *sh, int64_t t) {
	int64_t u = 0;
	for (int r = 0; r < k; r++) {
		for (int64_t j = 0; j < runs[r].n_r; j++) {
			int64_t s = runs[r].R[j];
			if (sh->seen[s] != t) {
				sh->seen[s] = t;
				sh->uni[u++] = s;
			}
		}
	}
	return u;
}

// Through eval_to: pelt_many shares a sweep only for costs with a batch form.
static void pelt_union_eval(const cpt_cost *cost, pelt_shared *sh, int64_t u, int64_t t) {
	cost->eval_to(cost->ctx, sh->uni, u, t, sh->buf);
	for (int64_t i = 0; i < u; i++) {
		sh->cval[sh->uni[i]] = sh->buf[i];
	}
}

// pelt_evaluate (no MBIC) with C(s, t) taken from the union: the same sums, masks and first smallest.
static void pelt_evaluate_shared(pelt_ws *w, const double *cval, double beta, int64_t t) {
	double best = INFINITY;
	int64_t arg = 0;
	for (int64_t j = 0; j < w->n_r; j++) {
		w->vals[j] = t >= w->dead_from[j] ? INFINITY : w->F[w->R[j]] + cval[w->R[j]];
		if (w->vals[j] + beta < best) {
			best = w->vals[j] + beta;
			arg = w->R[j];
		}
	}
	w->F[t] = best;
	w->prev[t] = arg;
}

// One step of every run: pelt_run's admit, evaluate, charge and prune, with the evaluations shared.
static int pelt_many_step(pelt_ws *runs, const double *betas, int k, pelt_shared *sh, const cpt_cost *cost, int64_t t,
                          int64_t m, cpt_budget *budget, char *err) {
	for (int r = 0; r < k; r++) {
		pelt_admit(&runs[r], t - m);
	}
	pelt_union_eval(cost, sh, pelt_union(runs, k, sh, t), t);
	for (int r = 0; r < k; r++) {
		pelt_evaluate_shared(&runs[r], sh->cval, betas[r], t);
		int rc = budget_charge(budget, cost, runs[r].n_r, err);
		if (rc) {
			return rc;
		}
		pelt_prune(&runs[r], t, m, cost->K);
	}
	return 0;
}

static void pelt_many_free(pelt_ws *runs, int k, pelt_shared *sh) {
	for (int r = 0; r < k; r++) {
		pelt_ws_free(&runs[r]);
	}
	pelt_shared_free(sh);
}

// The shared arrays and k workspaces. A failing alloc frees what it allocated itself, so on failure only
// the workspaces allocated before it (and the shared arrays) are freed here.
static int pelt_many_alloc(pelt_ws *runs, const double *betas, int k, pelt_shared *sh, int64_t n, char *err) {
	int rc = pelt_shared_alloc(sh, n, err);
	if (rc) {
		return rc;
	}
	int done = 0;
	while (rc == 0 && done < k) {
		rc = pelt_ws_alloc(&runs[done], n, betas[done], err);
		done += rc == 0;
	}
	if (rc) {
		pelt_many_free(runs, done, sh);
	}
	return rc;
}

// Frees out[0..k) and passes rc on.
static int bkps_discard(cpt_bkps *out, int k, int rc) {
	for (int r = 0; r < k; r++) {
		cpt_bkps_free(&out[r]);
	}
	return rc;
}

// One sweep for k >= 2 penalties (k <= CPT_PELT_SHARED) on a series PELT can split.
static int pelt_many_sweep(const cpt_cost *cost, int64_t n, const double *betas, int k, int64_t m,
                           cpt_budget *budget, cpt_bkps *out, char *err) {
	pelt_ws runs[CPT_PELT_SHARED];
	pelt_shared sh;
	int rc = pelt_many_alloc(runs, betas, k, &sh, n, err);
	if (rc) {
		return rc;
	}
	for (int64_t t = m; rc == 0 && t <= n; t++) {
		rc = pelt_many_step(runs, betas, k, &sh, cost, t, m, budget, err);
	}
	for (int r = 0; rc == 0 && r < k; r++) {
		rc = bkps_backtrack(runs[r].prev, n, &out[r], err);
	}
	pelt_many_free(runs, k, &sh);
	return rc;
}

// Whether pelt_many runs one shared sweep: two or more runs, a series PELT can split, and a batch form.
static int pelt_many_shares(const cpt_cost *cost, int64_t n, int k, int64_t m) {
	return k > 1 && n / 2 >= m && cost->eval_to != NULL;
}

// One cpt_pelt per penalty, in order, until one fails.
static int pelt_many_each(const cpt_cost *cost, int64_t n, const double *betas, int k, int64_t min_size,
                          cpt_budget *budget, cpt_bkps *out, char *err) {
	int rc = 0;
	for (int r = 0; rc == 0 && r < k; r++) {
		rc = cpt_pelt(cost, n, (cpt_penalty) {betas[r], 0}, min_size, budget, &out[r], err);
	}
	return rc;
}

// out[r] = cpt_pelt with the value penalty betas[r], for 1 <= k <= CPT_PELT_SHARED. On failure every out[r]
// is empty.
static int pelt_many(const cpt_cost *cost, int64_t n, const double *betas, int k, int64_t min_size,
                     cpt_budget *budget, cpt_bkps *out, char *err) {
	memset(out, 0, sizeof(cpt_bkps) * (size_t)k);
	int64_t m = cpt_effective_min_size(cost, min_size);
	int rc = pelt_many_shares(cost, n, k, m) ? pelt_many_sweep(cost, n, betas, k, m, budget, out, err)
	                                         : pelt_many_each(cost, n, betas, k, min_size, budget, out, err);
	return rc ? bkps_discard(out, k, rc) : 0;
}

//===--------------------------------------------------------------------===//
// Binary segmentation
//===--------------------------------------------------------------------===//

typedef struct {
	int64_t a, b;
	int64_t split; // -1: no admissible split
	double gain;
} binseg_segment;

// Segments per batch call (Binseg, Dynp): the arrays live on the stack, so the loops allocate nothing.
#define BATCH_CHUNK 64

// Splits s in [lo, hi] (at most BATCH_CHUNK) through the cost's batch forms: both halves are evaluated
// as by eval() in binseg_scan's loop and summed in the same order, so best and split are the same.
static void binseg_scan_chunk(const cpt_cost *cost, binseg_segment *seg, int64_t lo, int64_t hi, double *best) {
	int64_t s[BATCH_CHUNK];
	double left[BATCH_CHUNK], right[BATCH_CHUNK];
	int64_t count = hi - lo + 1;
	for (int64_t j = 0; j < count; j++) {
		s[j] = lo + j;
	}
	cost->eval_from(cost->ctx, seg->a, s, count, left);
	cost->eval_to(cost->ctx, s, count, seg->b, right);
	for (int64_t j = 0; j < count; j++) {
		double v = left[j] + right[j];
		if (v < *best) {
			*best = v;
			seg->split = s[j];
		}
	}
}

// binseg_scan through the batch forms, BATCH_CHUNK split points at a time.
static double binseg_scan_batched(const cpt_cost *cost, int64_t m, binseg_segment *seg) {
	double best = INFINITY;
	int64_t last = seg->b - m;
	for (int64_t lo = seg->a + m; lo <= last; lo += BATCH_CHUNK) {
		binseg_scan_chunk(cost, seg, lo, last - lo < BATCH_CHUNK ? last : lo + BATCH_CHUNK - 1, &best);
	}
	return best;
}

// binseg_scan with one eval() per half.
static double binseg_scan_each(const cpt_cost *cost, int64_t m, binseg_segment *seg) {
	double best = INFINITY;
	for (int64_t s = seg->a + m; s <= seg->b - m; s++) {
		double v = cost->eval(cost->ctx, seg->a, s) + cost->eval(cost->ctx, s, seg->b);
		if (v < best) {
			best = v;
			seg->split = s;
		}
	}
	return best;
}

// The smallest C(a, s) + C(s, b) over the admissible s, the leftmost on ties, with seg->split set to it.
static double binseg_scan(const cpt_cost *cost, int64_t m, binseg_segment *seg) {
	return (cost->eval_to && cost->eval_from) ? binseg_scan_batched(cost, m, seg) : binseg_scan_each(cost, m, seg);
}

static int binseg_best_split(const cpt_cost *cost, int64_t m, binseg_segment *seg, cpt_budget *budget, char *err) {
	seg->split = -1;
	seg->gain = -INFINITY;
	if ((seg->b - seg->a) / 2 < m) {
		return 0;
	}
	double whole = cost->eval(cost->ctx, seg->a, seg->b);
	seg->gain = whole - binseg_scan(cost, m, seg);
	return budget_charge(budget, cost, 1 + 2 * (seg->b - seg->a - 2 * m + 1), err);
}

// The splittable segments, as a binary max-heap of their indices in segs. The top is the one with the
// largest gain, the leftmost (smallest start) on equal gains: the segment a scan in position order would
// pick. Segments never overlap, so their starts differ. A split pops one and pushes up to two, so picking
// costs O(log K) for K segments instead of a scan over all of them.
typedef struct {
	int64_t *idx;
	int64_t count;
} binseg_heap;

// Whether segment i comes before segment j: a larger gain, or the same gain further left.
static int binseg_before(const binseg_segment *segs, int64_t i, int64_t j) {
	return segs[i].gain > segs[j].gain || (segs[i].gain == segs[j].gain && segs[i].a < segs[j].a);
}

static void binseg_heap_swap(binseg_heap *h, int64_t x, int64_t y) {
	int64_t t = h->idx[x];
	h->idx[x] = h->idx[y];
	h->idx[y] = t;
}

static void binseg_heap_up(binseg_heap *h, const binseg_segment *segs, int64_t at) {
	while (at > 0 && binseg_before(segs, h->idx[at], h->idx[(at - 1) / 2])) {
		binseg_heap_swap(h, at, (at - 1) / 2);
		at = (at - 1) / 2;
	}
}

// The child of at that should be above it, or -1.
static int64_t binseg_heap_child(const binseg_heap *h, const binseg_segment *segs, int64_t at) {
	int64_t c = 2 * at + 1;
	if (c >= h->count) {
		return -1;
	}
	if (c + 1 < h->count && binseg_before(segs, h->idx[c + 1], h->idx[c])) {
		c++;
	}
	return binseg_before(segs, h->idx[c], h->idx[at]) ? c : -1;
}

static void binseg_heap_down(binseg_heap *h, const binseg_segment *segs, int64_t at) {
	int64_t c;
	while ((c = binseg_heap_child(h, segs, at)) >= 0) {
		binseg_heap_swap(h, at, c);
		at = c;
	}
}

// Add segment i if it can be split.
static void binseg_heap_push(binseg_heap *h, const binseg_segment *segs, int64_t i) {
	if (segs[i].split >= 0) {
		h->idx[h->count++] = i;
		binseg_heap_up(h, segs, h->count - 1);
	}
}

static void binseg_heap_pop(binseg_heap *h, const binseg_segment *segs) {
	h->idx[0] = h->idx[--h->count];
	binseg_heap_down(h, segs, 0);
}

// Stop after n_bkps splits (n_bkps >= 0), or once the best gain is not above the penalty.
static int binseg_done(const binseg_segment *best, int64_t n_segs, int64_t n_bkps, double pen) {
	return n_bkps >= 0 ? n_segs - 1 >= n_bkps : !(best->gain > pen);
}

// Split segment i at its best split: it keeps the left half, the right half is appended (segments are not
// in position order). Both are rescanned for their own best split and pushed if they can be split.
static int binseg_split(const cpt_cost *cost, int64_t m, binseg_segment *segs, int64_t *n_segs, int64_t i,
                        binseg_heap *h, cpt_budget *budget, char *err) {
	int64_t j = (*n_segs)++;
	int64_t s = segs[i].split;
	segs[j] = (binseg_segment) {s, segs[i].b, -1, -INFINITY};
	segs[i].b = s;
	int rc = binseg_best_split(cost, m, &segs[i], budget, err);
	rc = rc ? rc : binseg_best_split(cost, m, &segs[j], budget, err);
	if (rc == 0) {
		binseg_heap_push(h, segs, i);
		binseg_heap_push(h, segs, j);
	}
	return rc;
}

static int cmp_int64(const void *pa, const void *pb) {
	int64_t a = *(const int64_t *)pa, b = *(const int64_t *)pb;
	return (a > b) - (a < b);
}

// The segment ends in increasing order.
static int binseg_collect(const binseg_segment *segs, int64_t n_segs, cpt_bkps *out, char *err) {
	if (bkps_alloc(out, n_segs, err)) {
		return 1;
	}
	for (int64_t i = 0; i < n_segs; i++) {
		out->pos[i] = segs[i].b;
	}
	qsort(out->pos, (size_t)n_segs, sizeof(int64_t), cmp_int64);
	return 0;
}

// Split the segment at the top of the heap until binseg_done says to stop or nothing can be split. Besides
// its cost evaluations, each split charges one unit for its own bookkeeping (O(log K) heap work), which is
// also where a running call learns that its query was interrupted.
static int binseg_grow(const cpt_cost *cost, int64_t m, binseg_segment *segs, int64_t *n_segs, binseg_heap *h,
                       int64_t n_bkps, double pen, cpt_budget *budget, char *err) {
	int rc = 0;
	while (rc == 0 && h->count > 0 && !binseg_done(&segs[h->idx[0]], *n_segs, n_bkps, pen)) {
		int64_t best = h->idx[0];
		binseg_heap_pop(h, segs);
		rc = cpt_budget_charge(budget, 1, err);
		rc = rc ? rc : binseg_split(cost, m, segs, n_segs, best, h, budget, err);
	}
	return rc;
}

// The segments and the heap, both for at most n / m + 1 segments.
static int binseg_alloc(binseg_segment **segs, binseg_heap *h, int64_t n, int64_t m, char *err) {
	*segs = (binseg_segment *)cpt_malloc_array((size_t)(n / m + 1), sizeof(binseg_segment));
	h->idx = (int64_t *)cpt_malloc_array((size_t)(n / m + 1), sizeof(int64_t));
	h->count = 0;
	if (!*segs || !h->idx) {
		cpt_free(*segs);
		cpt_free(h->idx);
		return out_of_memory(err, "the segment list");
	}
	return 0;
}

int cpt_binseg(const cpt_cost *cost, int64_t n, int64_t n_bkps, double pen, int64_t min_size, cpt_budget *budget,
               cpt_bkps *out, char *err) {
	out->pos = NULL;
	out->count = 0;
	int64_t m = cpt_effective_min_size(cost, min_size);
	if (n / 2 < m || n_bkps == 0) {
		return bkps_single(n, out, err);
	}
	// At most n / m segments can exist.
	binseg_segment *segs;
	binseg_heap h;
	if (binseg_alloc(&segs, &h, n, m, err)) {
		return 1;
	}
	int64_t n_segs = 1;
	segs[0] = (binseg_segment) {0, n, -1, -INFINITY};
	int rc = binseg_best_split(cost, m, &segs[0], budget, err);
	if (rc == 0) {
		binseg_heap_push(&h, segs, 0);
		rc = binseg_grow(cost, m, segs, &n_segs, &h, n_bkps, pen, budget, err);
	}
	if (rc == 0) {
		rc = binseg_collect(segs, n_segs, out, err);
	}
	cpt_free(segs);
	cpt_free(h.idx);
	return rc;
}

//===--------------------------------------------------------------------===//
// Dynamic programming with a known number of change points
//===--------------------------------------------------------------------===//

// A negative n_bkps is rejected for every series; an empty series gives [] for any other n_bkps.
static int dynp_check(int64_t n, int64_t n_bkps, int64_t m, char *err) {
	if (n_bkps < 0) {
		snprintf(err, CPT_ERR_LEN, "n_bkps must be >= 0, got %lld", (long long)n_bkps);
		return 1;
	}
	// n_bkps + 1 > n / m, checked before the addition so that it cannot overflow.
	if (n > 0 && n_bkps >= n / m) {
		snprintf(err, CPT_ERR_LEN, "cannot split a series of length %lld into %llu segments of at least %lld elements",
		         (long long)n, (unsigned long long)n_bkps + 1, (long long)m);
		return 1;
	}
	return 0;
}

// prev_row/cur_row: best cost of [0, t) as k and k + 1 segments.
// arg[k * (n + 1) + t]: start of the last segment in the best (k + 1)-segment split of [0, t).
typedef struct {
	double *prev_row;
	double *cur_row;
	int64_t *arg;
	size_t n1;
} dynp_ws;

static void dynp_ws_free(dynp_ws *w) {
	cpt_free(w->prev_row);
	cpt_free(w->cur_row);
	cpt_free(w->arg);
}

static int dynp_ws_alloc(dynp_ws *w, int64_t n, int64_t n_seg, char *err) {
	w->n1 = (size_t)n + 1;
	w->prev_row = (double *)cpt_malloc_array(w->n1, sizeof(double));
	w->cur_row = (double *)cpt_malloc_array(w->n1, sizeof(double));
	// Where size_t is 32 bits, n1 * n_seg wraps for n = 65536, n_bkps = 65535 (65537 * 65536 = 2^32 + 65536),
	// which would leave a table of 65536 entries for dynp_row to write past; saturated, the allocation fails.
	w->arg = (int64_t *)cpt_calloc_array(cpt_size_mul(w->n1, (size_t)n_seg), sizeof(int64_t));
	if (!w->prev_row || !w->cur_row || !w->arg) {
		dynp_ws_free(w);
		return out_of_memory(err, "the DP table");
	}
	return 0;
}

static void dynp_first_row(dynp_ws *w, const cpt_cost *cost, int64_t n, int64_t m) {
	for (int64_t t = 0; t <= n; t++) {
		w->prev_row[t] = t >= m ? cost->eval(cost->ctx, 0, t) : INFINITY;
	}
}

// Starts s in [lo, hi] (at most BATCH_CHUNK) of the last segment [s, t) through the cost's eval_to: the
// same sums as in dynp_best_start's loop, and the first smallest wins there too.
static void dynp_scan_chunk(const dynp_ws *w, const cpt_cost *cost, int64_t lo, int64_t hi, int64_t t, double *best,
                            int64_t *best_s) {
	int64_t s[BATCH_CHUNK];
	double c[BATCH_CHUNK];
	int64_t count = hi - lo + 1;
	for (int64_t j = 0; j < count; j++) {
		s[j] = lo + j;
	}
	cost->eval_to(cost->ctx, s, count, t, c);
	for (int64_t j = 0; j < count; j++) {
		double v = w->prev_row[s[j]] + c[j];
		if (v < *best) {
			*best = v;
			*best_s = s[j];
		}
	}
}

// Best start s of the last segment [s, t) of a (k + 1)-segment split, written to cur_row/arg.
static void dynp_best_start(dynp_ws *w, const cpt_cost *cost, int64_t k, int64_t m, int64_t t) {
	double best = INFINITY;
	int64_t best_s = 0;
	int64_t last = t - m;
	if (cost->eval_to) {
		for (int64_t lo = k * m; lo <= last; lo += BATCH_CHUNK) {
			dynp_scan_chunk(w, cost, lo, last - lo < BATCH_CHUNK ? last : lo + BATCH_CHUNK - 1, t, &best, &best_s);
		}
	} else {
		for (int64_t s = k * m; s <= last; s++) {
			double v = w->prev_row[s] + cost->eval(cost->ctx, s, t);
			if (v < best) {
				best = v;
				best_s = s;
			}
		}
	}
	w->cur_row[t] = best;
	w->arg[(size_t)k * w->n1 + (size_t)t] = best_s;
}

// Row k: [0, t) as k + 1 segments. t needs (k + 1) * m points and the remaining segments theirs.
static int dynp_row(dynp_ws *w, const cpt_cost *cost, int64_t n, int64_t n_seg, int64_t k, int64_t m,
                    cpt_budget *budget, char *err) {
	for (int64_t t = 0; t <= n; t++) {
		w->cur_row[t] = INFINITY;
	}
	for (int64_t t = (k + 1) * m; t <= n - (n_seg - k - 1) * m; t++) {
		dynp_best_start(w, cost, k, m, t);
		int rc = budget_charge(budget, cost, t - m - k * m + 1, err);
		if (rc) {
			return rc;
		}
	}
	double *tmp = w->prev_row;
	w->prev_row = w->cur_row;
	w->cur_row = tmp;
	return 0;
}

static int dynp_backtrack(const dynp_ws *w, int64_t n, int64_t n_seg, cpt_bkps *out, char *err) {
	if (bkps_alloc(out, n_seg, err)) {
		return 1;
	}
	int64_t t = n;
	for (int64_t k = n_seg - 1; k >= 0; k--) {
		out->pos[k] = t;
		t = w->arg[(size_t)k * w->n1 + (size_t)t];
	}
	return 0;
}

// Every row of the table: one segment, then k + 1 segments for k = 1 .. n_seg - 1.
static int dynp_rows(dynp_ws *w, const cpt_cost *cost, int64_t n, int64_t n_seg, int64_t m, cpt_budget *budget,
                     char *err) {
	dynp_first_row(w, cost, n, m);
	int rc = budget_charge(budget, cost, n, err);
	for (int64_t k = 1; k < n_seg && rc == 0; k++) {
		rc = dynp_row(w, cost, n, n_seg, k, m, budget, err);
	}
	return rc;
}

int cpt_dynp(const cpt_cost *cost, int64_t n, int64_t n_bkps, int64_t min_size, cpt_budget *budget,
             cpt_bkps *out, char *err) {
	out->pos = NULL;
	out->count = 0;
	int64_t m = cpt_effective_min_size(cost, min_size);
	if (dynp_check(n, n_bkps, m, err)) {
		return 1;
	}
	if (n == 0) {
		return 0;
	}
	int64_t n_seg = n_bkps + 1;
	dynp_ws w;
	if (dynp_ws_alloc(&w, n, n_seg, err)) {
		return 1;
	}
	int rc = dynp_rows(&w, cost, n, n_seg, m, budget, err);
	if (rc == 0) {
		rc = dynp_backtrack(&w, n, n_seg, out, err);
	}
	dynp_ws_free(&w);
	return rc;
}

//===--------------------------------------------------------------------===//
// CROPS
//===--------------------------------------------------------------------===//

// Grow *items to hold at least need elements of size elem, doubling from 4.
static int grow(void **items, int64_t *cap, int64_t need, size_t elem, char *err) {
	if (need <= *cap) {
		return 0;
	}
	int64_t cap2 = *cap ? *cap * 2 : 4;
	while (cap2 < need) {
		cap2 *= 2;
	}
	void *p = cpt_realloc_array(*items, (size_t)cap2, elem);
	if (!p) {
		return out_of_memory(err, "the CROPS state");
	}
	*items = p;
	*cap = cap2;
	return 0;
}

typedef struct {
	cpt_crops_entry *items;
	int64_t count, cap;
} crops_set;

typedef struct {
	double b0, b1;
	int64_t i0, i1;
	int ready;       // result holds the PELT run for this interval, computed ahead (crops_prefetch)
	cpt_bkps result; // owned until crops_step hands it to the set
} crops_interval;

typedef struct {
	crops_interval *items;
	int64_t count, cap;
} crops_stack;

static int stack_push(crops_stack *st, crops_interval iv, char *err) {
	if (grow((void **)&st->items, &st->cap, st->count + 1, sizeof(crops_interval), err)) {
		return 1;
	}
	st->items[st->count++] = iv;
	return 0;
}

// Optimal segmentations with the same number of change points have the same cost, so the number of
// change points identifies a point on the lower envelope.
static int64_t crops_find(const crops_set *set, int64_t count) {
	for (int64_t i = 0; i < set->count; i++) {
		if (set->items[i].bkps.count == count) {
			return i;
		}
	}
	return -1;
}

// Add b (taking ownership) at beta, or merge it into the entry with the same count.
static int crops_add(crops_set *set, const cpt_cost *cost, cpt_bkps b, double beta, int64_t *idx, char *err) {
	int64_t i = crops_find(set, b.count);
	if (i >= 0) {
		set->items[i].penalty = fmin(set->items[i].penalty, beta);
		cpt_bkps_free(&b);
		*idx = i;
		return 0;
	}
	if (grow((void **)&set->items, &set->cap, set->count + 1, sizeof(cpt_crops_entry), err)) {
		cpt_bkps_free(&b);
		return 1;
	}
	set->items[set->count] = (cpt_crops_entry) {beta, cpt_segmentation_cost(cost, &b), b};
	*idx = set->count++;
	return 0;
}

static int64_t n_changes(const crops_set *set, int64_t i) {
	return set->items[i].bkps.count - 1;
}

// Whether interval iv needs a PELT run, and at which penalty: where the lines of its two segmentations
// meet, if a segmentation can lie strictly between them. Depends only on the interval and the costs of
// its two entries, which never change, so it can be computed before the interval is popped.
static int crops_beta(const crops_set *set, const crops_interval *iv, double *b_int) {
	int64_t m0 = n_changes(set, iv->i0), m1 = n_changes(set, iv->i1);
	if (m0 <= m1 + 1) {
		return 0; // no segmentation with a change point count strictly between them
	}
	*b_int = (set->items[iv->i1].cost - set->items[iv->i0].cost) / (double)(m0 - m1);
	return *b_int > iv->b0 && *b_int < iv->b1; // else rounding put the intersection outside the interval
}

static crops_interval crops_pending(double b0, double b1, int64_t i0, int64_t i1) {
	crops_interval iv = {b0, b1, i0, i1, 0, {NULL, 0}};
	return iv;
}

// Whether interval iv still needs its PELT run.
static int crops_needs_run(const crops_set *set, const crops_interval *iv, double *b_int) {
	return !iv->ready && crops_beta(set, iv, b_int);
}

// The intervals the search pops next that need a run, from the top of the stack, at most CPT_PELT_SHARED:
// their stack positions in which[] and penalties in betas[]. Returns how many.
static int crops_next_runs(const crops_set *set, const crops_stack *st, double *betas, int64_t *which) {
	int k = 0;
	for (int64_t i = st->count - 1; i >= 0 && k < CPT_PELT_SHARED; i--) {
		if (crops_needs_run(set, &st->items[i], &betas[k])) {
			which[k++] = i;
		}
	}
	return k;
}

// Hand out[r] to the interval at stack position which[r].
static void crops_store(crops_stack *st, const int64_t *which, const cpt_bkps *out, int k) {
	for (int r = 0; r < k; r++) {
		st->items[which[r]].result = out[r];
		st->items[which[r]].ready = 1;
	}
}

// The PELT runs of the intervals the search pops next (from the top of the stack, up to CPT_PELT_SHARED
// that need one), through pelt_many. Every interval on the stack is popped eventually, so no run is
// wasted, and the search then uses these results in its own order.
static int crops_prefetch(const cpt_cost *cost, int64_t n, int64_t min_size, cpt_budget *budget,
                          const crops_set *set, crops_stack *st, char *err) {
	double betas[CPT_PELT_SHARED];
	int64_t which[CPT_PELT_SHARED];
	int k = crops_next_runs(set, st, betas, which);
	cpt_bkps out[CPT_PELT_SHARED];
	int rc = pelt_many(cost, n, betas, k, min_size, budget, out, err);
	if (rc == 0) {
		crops_store(st, which, out, k);
	}
	return rc;
}

// One interval, its PELT result computed ahead: if that segmentation lies strictly between the
// interval's two, both halves are pushed for further search.
static int crops_step(const cpt_cost *cost, crops_set *set, crops_stack *st, crops_interval iv, char *err) {
	double b_int;
	if (!crops_beta(set, &iv, &b_int)) {
		return 0;
	}
	int64_t m0 = n_changes(set, iv.i0), m1 = n_changes(set, iv.i1);
	int64_t i_int;
	int rc = crops_add(set, cost, iv.result, b_int, &i_int, err);
	if (rc || n_changes(set, i_int) == m0 || n_changes(set, i_int) == m1) {
		return rc; // on error, or the two lines meet on the envelope: nothing in between
	}
	rc = stack_push(st, crops_pending(iv.b0, b_int, iv.i0, i_int), err);
	return rc ? rc : stack_push(st, crops_pending(b_int, iv.b1, i_int, iv.i1), err);
}

// The segmentations at pen_min and pen_max (one sweep), added in that order; idx gets their indices.
static int crops_ends(const cpt_cost *cost, int64_t n, double pen_min, double pen_max, int64_t min_size,
                      cpt_budget *budget, crops_set *set, int64_t *idx, char *err) {
	double betas[2] = {pen_min, pen_max};
	int k = pen_max > pen_min ? 2 : 1;
	cpt_bkps b[2];
	int rc = pelt_many(cost, n, betas, k, min_size, budget, b, err);
	for (int r = 0; r < k; r++) {
		rc = rc ? bkps_discard(&b[r], 1, rc) : crops_add(set, cost, b[r], betas[r], &idx[r], err);
	}
	return rc;
}

// Frees the stack and the results computed ahead that were not used (after an error).
static void crops_stack_free(crops_stack *st) {
	for (int64_t i = 0; i < st->count; i++) {
		cpt_bkps_free(&st->items[i].result);
	}
	cpt_free(st->items);
}

// Pop and process intervals until the stack is empty, running ahead whenever the top one needs a result.
static int crops_drain(const cpt_cost *cost, int64_t n, int64_t min_size, cpt_budget *budget, crops_set *set,
                       crops_stack *st, char *err) {
	int rc = 0;
	while (rc == 0 && st->count > 0) {
		double b_int;
		if (crops_needs_run(set, &st->items[st->count - 1], &b_int)) {
			rc = crops_prefetch(cost, n, min_size, budget, set, st, err);
		}
		if (rc == 0) {
			crops_interval iv = st->items[--st->count];
			rc = crops_step(cost, set, st, iv, err);
		}
	}
	return rc;
}

static int crops_search(const cpt_cost *cost, int64_t n, double pen_min, double pen_max, int64_t min_size,
                        cpt_budget *budget, crops_set *set, char *err) {
	int64_t idx[2];
	int rc = crops_ends(cost, n, pen_min, pen_max, min_size, budget, set, idx, err);
	if (rc || !(pen_max > pen_min)) {
		return rc;
	}
	crops_stack st = {NULL, 0, 0};
	rc = stack_push(&st, crops_pending(pen_min, pen_max, idx[0], idx[1]), err);
	if (rc == 0) {
		rc = crops_drain(cost, n, min_size, budget, set, &st, err);
	}
	crops_stack_free(&st);
	return rc;
}

static int cmp_entry_penalty(const void *pa, const void *pb) {
	const cpt_crops_entry *a = (const cpt_crops_entry *)pa;
	const cpt_crops_entry *b = (const cpt_crops_entry *)pb;
	if (a->penalty != b->penalty) {
		return a->penalty < b->penalty ? -1 : 1;
	}
	return (a->bkps.count < b->bkps.count) - (a->bkps.count > b->bkps.count);
}

void cpt_crops_free(cpt_crops_entry *entries, int64_t count) {
	if (!entries) {
		return;
	}
	for (int64_t i = 0; i < count; i++) {
		cpt_bkps_free(&entries[i].bkps);
	}
	cpt_free(entries);
}

int cpt_crops(const cpt_cost *cost, int64_t n, double pen_min, double pen_max, int64_t min_size,
              cpt_budget *budget, cpt_crops_entry **out, int64_t *out_count, char *err) {
	crops_set set = {NULL, 0, 0};
	int rc = crops_search(cost, n, pen_min, pen_max, min_size, budget, &set, err);
	if (rc) {
		cpt_crops_free(set.items, set.count);
		*out = NULL;
		*out_count = 0;
		return rc;
	}
	qsort(set.items, (size_t)set.count, sizeof(cpt_crops_entry), cmp_entry_penalty);
	*out = set.items;
	*out_count = set.count;
	return 0;
}
