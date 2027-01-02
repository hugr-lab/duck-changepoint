// l1 cost: sum of absolute deviations from the segment median.
//
// There is no O(1) formula, so segments are answered in O(log n) with a wavelet matrix over
// the ranks of x (ties broken by position, so ranks are a permutation of 0..n-1). Each level
// keeps the zero-count prefix (rank0) and the prefix sums of x in that level's order, which
// gives, for any [a, b) and k, the k-th smallest value and the sum of the k smallest values.
//
// With len = b - a, k = (len - 1) / 2, median m = k-th smallest, below = sum of the k smallest:
//   C(a, b) = (m * k - below) + ((total - below - m) - m * (len - k - 1))
//
// Segments with a common end (PELT's candidates at step t, Binseg's right halves) or a common start
// (Binseg's left halves) are evaluated four at a time with their descents interleaved
// (cpt_cost_l1_eval_to, cpt_cost_l1_eval_from); each value is the one cpt_cost_l1_eval returns.
//
// The ranks come from an LSD radix sort of order-preserving 64-bit keys (one counting pass per byte,
// skipping bytes that are equal in every key), stable so that ties keep their positions.
//
// Memory: ceil(log2 n) levels of (uint32 + double) per element, about 240 MB at n = 1e6.

#include "cost.h"

#include "cpt_alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	int64_t n;
	int levels;
	double *sorted;   // sorted[r] = value with rank r
	double *total;    // total[i] = sum_{j<i} x_j (original order)
	uint32_t **rank0; // rank0[l][i] = zeros among the first i elements of level l
	uint32_t *zeros;  // zeros[l] = total zeros at level l
	double **psum;    // psum[l][i] = prefix sum of values in the order entering level l (l >= 1)
} l1_ctx;

void *cpt_cost_l1_alloc(void) {
	return cpt_calloc(1, sizeof(l1_ctx));
}

// Frees a fully or partly built index: unallocated levels are NULL (rank0/psum come from calloc).
void cpt_cost_l1_free(void *ctx) {
	l1_ctx *c = (l1_ctx *)ctx;
	if (!c) {
		return;
	}
	for (int l = 0; c->rank0 && l < c->levels; l++) {
		cpt_free(c->rank0[l]);
	}
	for (int l = 0; c->psum && l <= c->levels; l++) {
		cpt_free(c->psum[l]);
	}
	cpt_free(c->rank0);
	cpt_free(c->psum);
	cpt_free(c->zeros);
	cpt_free(c->sorted);
	cpt_free(c->total);
	cpt_free(c);
}

static int levels_for(int64_t n) {
	int levels = 1;
	while (((int64_t)1 << levels) < n) {
		levels++;
	}
	return levels;
}

static size_t at_least_one(int64_t n) {
	return (size_t)(n > 0 ? n : 1);
}

// The arrays outside the levels; whether all were allocated.
static int alloc_tables(l1_ctx *c, size_t n1) {
	c->sorted = (double *)cpt_malloc_array(at_least_one(c->n), sizeof(double));
	c->total = (double *)cpt_malloc_array(n1, sizeof(double));
	c->rank0 = (uint32_t **)cpt_calloc((size_t)c->levels, sizeof(uint32_t *));
	c->psum = (double **)cpt_calloc((size_t)c->levels + 1, sizeof(double *));
	c->zeros = (uint32_t *)cpt_calloc((size_t)c->levels, sizeof(uint32_t));
	return c->sorted && c->total && c->rank0 && c->psum && c->zeros;
}

// Each level's rank0 and psum, in order until one fails; whether all were allocated.
static int alloc_levels(l1_ctx *c, size_t n1) {
	int ok = 1;
	for (int l = 0; ok && l < c->levels; l++) {
		c->rank0[l] = (uint32_t *)cpt_malloc_array(n1, sizeof(uint32_t));
		c->psum[l + 1] = (double *)cpt_malloc_array(n1, sizeof(double));
		ok = c->rank0[l] && c->psum[l + 1];
	}
	return ok;
}

// Everything the index keeps. On failure the context holds whatever was allocated, for l1_free.
static int alloc_index(l1_ctx *c, char *err) {
	size_t n1 = (size_t)c->n + 1;
	int ok = alloc_tables(c, n1) && alloc_levels(c, n1);
	if (!ok) {
		snprintf(err, CPT_ERR_LEN, "out of memory building l1 index for n = %lld", (long long)c->n);
	}
	return !ok;
}

static void fill_total(l1_ctx *c, const double *x) {
	c->total[0] = 0;
	for (int64_t i = 0; i < c->n; i++) {
		c->total[i + 1] = c->total[i] + x[i];
	}
}

//===--------------------------------------------------------------------===//
// Ranks: LSD radix sort of (key, index) pairs
//===--------------------------------------------------------------------===//

// An unsigned key in the order of the doubles: non-negatives get the sign bit set, negatives have all
// bits flipped. -0.0 takes the key of +0.0, since the two compare equal and must tie by position.
static uint64_t order_key(double v) {
	uint64_t bits;
	memcpy(&bits, &v, sizeof(bits));
	bits = v == 0 ? 0 : bits;
	uint64_t sign = (uint64_t)1 << 63;
	return bits ^ ((bits & sign) ? ~(uint64_t)0 : sign);
}

#define RADIX_PASSES 8

typedef struct {
	uint64_t *key[2];
	uint32_t *idx[2];
	int64_t n;
	int cur; // the buffer holding the current order
} radix_ws;

static void radix_ws_free(radix_ws *w) {
	for (int i = 0; i < 2; i++) {
		cpt_free(w->key[i]);
		cpt_free(w->idx[i]);
	}
}

static int radix_ws_alloc(radix_ws *w, int64_t n) {
	w->n = n;
	w->cur = 0;
	int ok = 1;
	for (int i = 0; i < 2; i++) {
		w->key[i] = (uint64_t *)cpt_malloc_array(at_least_one(n), sizeof(uint64_t));
		w->idx[i] = (uint32_t *)cpt_malloc_array(at_least_one(n), sizeof(uint32_t));
		ok = ok && w->key[i] && w->idx[i];
	}
	return !ok;
}

// counts[d][v]: keys whose byte d is v, for every byte in one pass.
static void radix_count(const uint64_t *key, int64_t n, size_t counts[RADIX_PASSES][256]) {
	memset(counts, 0, sizeof(size_t) * RADIX_PASSES * 256);
	for (int64_t i = 0; i < n; i++) {
		for (int d = 0; d < RADIX_PASSES; d++) {
			counts[d][(key[i] >> (8 * d)) & 0xFF]++;
		}
	}
}

// Turns the counts of one byte into start offsets. Returns 0 when every key has the same byte there,
// so the pass would leave the order unchanged and can be skipped.
static int radix_offsets(size_t *count, int64_t n) {
	size_t sum = 0;
	int distinct = 0;
	for (int v = 0; v < 256; v++) {
		size_t c = count[v];
		distinct += c != 0;
		count[v] = sum;
		sum += c;
	}
	return n > 0 && distinct > 1;
}

// One stable counting pass on byte d, from buffer cur to the other one.
static void radix_pass(radix_ws *w, size_t *offset, int d) {
	const uint64_t *key = w->key[w->cur];
	const uint32_t *idx = w->idx[w->cur];
	uint64_t *key2 = w->key[1 - w->cur];
	uint32_t *idx2 = w->idx[1 - w->cur];
	for (int64_t i = 0; i < w->n; i++) {
		size_t to = offset[(key[i] >> (8 * d)) & 0xFF]++;
		key2[to] = key[i];
		idx2[to] = idx[i];
	}
	w->cur = 1 - w->cur;
}

// Sorts by key from the index order; stability breaks ties by position.
static void radix_sort(radix_ws *w, const double *x) {
	for (int64_t i = 0; i < w->n; i++) {
		w->key[0][i] = order_key(x[i]);
		w->idx[0][i] = (uint32_t)i;
	}
	size_t counts[RADIX_PASSES][256];
	radix_count(w->key[0], w->n, counts);
	for (int d = 0; d < RADIX_PASSES; d++) {
		if (radix_offsets(counts[d], w->n)) {
			radix_pass(w, counts[d], d);
		}
	}
}

int cpt_cost_l1_ranks(const double *x, int64_t n, double *sorted, uint32_t *rank, char *err) {
	radix_ws w;
	if (radix_ws_alloc(&w, n)) {
		radix_ws_free(&w);
		snprintf(err, CPT_ERR_LEN, "out of memory ranking %lld values", (long long)n);
		return 1;
	}
	radix_sort(&w, x);
	const uint32_t *order = w.idx[w.cur];
	for (int64_t r = 0; r < n; r++) {
		sorted[r] = x[order[r]];
		rank[order[r]] = (uint32_t)r;
	}
	radix_ws_free(&w);
	return 0;
}

// Level l splits on bit (levels - 1 - l): zeros first, ones after, both stable. Writes the order
// entering level l + 1 to next and its value prefix sums to psum[l + 1].
static void build_level(l1_ctx *c, int l, const uint32_t *cur, uint32_t *next) {
	int bit = c->levels - 1 - l;
	uint32_t *r0 = c->rank0[l];
	r0[0] = 0;
	for (int64_t i = 0; i < c->n; i++) {
		r0[i + 1] = r0[i] + (((cur[i] >> bit) & 1u) == 0);
	}
	c->zeros[l] = r0[c->n];
	int64_t iz = 0, io = c->zeros[l];
	for (int64_t i = 0; i < c->n; i++) {
		next[((cur[i] >> bit) & 1u) ? io++ : iz++] = cur[i];
	}
	double *ps = c->psum[l + 1];
	ps[0] = 0;
	for (int64_t i = 0; i < c->n; i++) {
		ps[i + 1] = ps[i] + c->sorted[next[i]];
	}
}

// Every level in turn; cur holds the ranks on entry, and the two buffers swap after each level.
static void build_all_levels(l1_ctx *c, uint32_t *cur, uint32_t *next) {
	for (int l = 0; l < c->levels; l++) {
		build_level(c, l, cur, next);
		uint32_t *tmp = cur;
		cur = next;
		next = tmp;
	}
}

static int build_levels(l1_ctx *c, const double *x, char *err) {
	uint32_t *cur = (uint32_t *)cpt_malloc_array(at_least_one(c->n), sizeof(uint32_t));
	uint32_t *next = (uint32_t *)cpt_malloc_array(at_least_one(c->n), sizeof(uint32_t));
	int rc = (!cur || !next) ? 1 : cpt_cost_l1_ranks(x, c->n, c->sorted, cur, err);
	if (!cur || !next) {
		snprintf(err, CPT_ERR_LEN, "out of memory building l1 index for n = %lld", (long long)c->n);
	}
	if (rc == 0) {
		build_all_levels(c, cur, next);
	}
	cpt_free(cur);
	cpt_free(next);
	return rc;
}

// Bytes per element for the index: per level a uint32 zero count and a double prefix sum.
#define L1_LEVEL_BYTES (sizeof(uint32_t) + sizeof(double))

// The whole index, levels * (n + 1) * 12 bytes, must be addressable: where size_t is 32 bits it is not
// beyond about 1.5e7 points, and failing here saves allocating most levels first.
static int index_fits(const l1_ctx *c, char *err) {
	size_t bytes = cpt_size_mul(cpt_size_mul((size_t)c->levels, (size_t)c->n + 1), L1_LEVEL_BYTES);
	if (bytes == SIZE_MAX) {
		snprintf(err, CPT_ERR_LEN, "out of memory: the l1 index for n = %lld does not fit in the address space",
		         (long long)c->n);
		return 0;
	}
	return 1;
}

int cpt_cost_l1_init(void *ctx, const double *x, int64_t n, char *err) {
	l1_ctx *c = (l1_ctx *)ctx;
	if (n > (int64_t)UINT32_MAX - 1) {
		snprintf(err, CPT_ERR_LEN, "cost 'l1' supports at most %u elements", UINT32_MAX - 1);
		return 1;
	}
	c->n = n;
	c->levels = levels_for(n);
	if (!index_fits(c, err) || alloc_index(c, err)) {
		return 1;
	}
	fill_total(c, x);
	return build_levels(c, x, err);
}

// One descent of the index for [a, b): the k-th smallest value's rank and the sum of the values below it.
typedef struct {
	uint32_t lo, hi, rank;
	int64_t kk;
	double below;
} l1_descent;

static inline l1_descent descent_start(int64_t a, int64_t b) {
	l1_descent d = {(uint32_t)a, (uint32_t)b, 0, (b - a - 1) / 2, 0};
	return d;
}

// Level l of a descent. r0 = rank0[l], ps = psum[l + 1], z = zeros[l].
static inline void descent_step(const uint32_t *r0, const double *ps, uint32_t z, l1_descent *d) {
	uint32_t za = r0[d->lo];
	uint32_t zb = r0[d->hi];
	uint32_t zeros = zb - za;
	d->rank <<= 1;
	if ((uint32_t)d->kk < zeros) {
		d->lo = za;
		d->hi = zb;
	} else {
		// Every element of [lo, hi) with a 0 at this bit is smaller than the target.
		d->below += ps[zb] - ps[za];
		d->kk -= zeros;
		d->lo = z + (d->lo - za);
		d->hi = z + (d->hi - zb);
		d->rank |= 1u;
	}
}

static inline double descent_cost(const l1_ctx *c, const l1_descent *d, int64_t a, int64_t b) {
	int64_t len = b - a;
	int64_t k = (len - 1) / 2;
	double m = c->sorted[d->rank];
	double total = c->total[b] - c->total[a];
	double above = total - d->below - m;
	double cost = (m * (double)k - d->below) + (above - m * (double)(len - k - 1));
	return cost > 0 ? cost : 0;
}

double cpt_cost_l1_eval(void *ctx, int64_t a, int64_t b) {
	const l1_ctx *c = (const l1_ctx *)ctx;
	l1_descent d = descent_start(a, b);
	for (int l = 0; l < c->levels; l++) {
		descent_step(c->rank0[l], c->psum[l + 1], c->zeros[l], &d);
	}
	return descent_cost(c, &d, a, b);
}

// Four descents level by level, [a[i], b) each exactly as in cpt_cost_l1_eval. One descent is a chain of
// dependent loads; four independent chains keep the core busy while each waits. Four named locals stay in
// registers: more lanes spill and are slower, and an array of lanes goes through memory. A per-lane end
// also spills (PELT 4-6% slower), hence eval_4_to and eval_4_from with the loop written out in each.
static void eval_4_to(const l1_ctx *c, const int64_t *a, int64_t b, double *out) {
	l1_descent d0 = descent_start(a[0], b), d1 = descent_start(a[1], b);
	l1_descent d2 = descent_start(a[2], b), d3 = descent_start(a[3], b);
	for (int l = 0; l < c->levels; l++) {
		const uint32_t *r0 = c->rank0[l];
		const double *ps = c->psum[l + 1];
		uint32_t z = c->zeros[l];
		descent_step(r0, ps, z, &d0);
		descent_step(r0, ps, z, &d1);
		descent_step(r0, ps, z, &d2);
		descent_step(r0, ps, z, &d3);
	}
	out[0] = descent_cost(c, &d0, a[0], b);
	out[1] = descent_cost(c, &d1, a[1], b);
	out[2] = descent_cost(c, &d2, a[2], b);
	out[3] = descent_cost(c, &d3, a[3], b);
}

// The same for [a, b[i]).
static void eval_4_from(const l1_ctx *c, int64_t a, const int64_t *b, double *out) {
	l1_descent d0 = descent_start(a, b[0]), d1 = descent_start(a, b[1]);
	l1_descent d2 = descent_start(a, b[2]), d3 = descent_start(a, b[3]);
	for (int l = 0; l < c->levels; l++) {
		const uint32_t *r0 = c->rank0[l];
		const double *ps = c->psum[l + 1];
		uint32_t z = c->zeros[l];
		descent_step(r0, ps, z, &d0);
		descent_step(r0, ps, z, &d1);
		descent_step(r0, ps, z, &d2);
		descent_step(r0, ps, z, &d3);
	}
	out[0] = descent_cost(c, &d0, a, b[0]);
	out[1] = descent_cost(c, &d1, a, b[1]);
	out[2] = descent_cost(c, &d2, a, b[2]);
	out[3] = descent_cost(c, &d3, a, b[3]);
}

void cpt_cost_l1_eval_to(void *ctx, const int64_t *a, int64_t count, int64_t b, double *out) {
	int64_t j = 0;
	for (; j + 4 <= count; j += 4) {
		eval_4_to((const l1_ctx *)ctx, a + j, b, out + j);
	}
	for (; j < count; j++) {
		out[j] = cpt_cost_l1_eval(ctx, a[j], b);
	}
}

void cpt_cost_l1_eval_from(void *ctx, int64_t a, const int64_t *b, int64_t count, double *out) {
	int64_t j = 0;
	for (; j + 4 <= count; j += 4) {
		eval_4_from((const l1_ctx *)ctx, a, b + j, out + j);
	}
	for (; j < count; j++) {
		out[j] = cpt_cost_l1_eval(ctx, a, b[j]);
	}
}
