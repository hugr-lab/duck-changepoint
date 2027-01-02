#pragma once

// Allocation in src/core goes through these wrappers: libc calls whose blocks are charged to the caller's
// memory account (cpt_memory_charge), and released through cpt_free. In the extension the account is the
// running query's DuckDB buffer pool (src/cpp/cpt_query.cpp), so the core's memory counts against
// memory_limit and shows in duckdb_memory() (tag EXTENSION); a block the pool refuses is an out-of-memory
// NULL. The core tests supply their own account (test/c). A block is charged at the size the allocator gave
// it (cpt_usable_size), so a free releases exactly what its allocation charged; blocks under
// CPT_CHARGE_FROM are not charged at all: a reservation per small block cost 8% on many short series, and a
// call holds few of them.
// Test builds define CPT_FAULT_INJECTION: the n-th allocation after cpt_fail_countdown = n then fails,
// so test/c/test_core.c can exercise every out-of-memory path and check (under ASan/LSan and macOS
// `leaks`) that each one reports an error and frees what it had allocated. The countdown is the only
// global mutable state, and it exists only in those single-threaded test builds.

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

// Charge bytes (> 0) to the account, or give bytes (< 0) back. Returns non-zero when a charge is refused;
// giving back never fails.
int cpt_memory_charge(int64_t bytes);

// The size of a block as the allocator holds it (at least what was asked).
static inline size_t cpt_usable_size(void *ptr) {
#if defined(__APPLE__)
	return malloc_size(ptr);
#elif defined(_WIN32)
	return _msize(ptr);
#else
	return malloc_usable_size(ptr);
#endif
}

// The test builds (CPT_FAULT_INJECTION) charge every block, so their short series exercise the account.
#ifdef CPT_FAULT_INJECTION
#define CPT_CHARGE_FROM ((size_t)0)
#else
#define CPT_CHARGE_FROM ((size_t)64 << 10)
#endif

// What a block of this usable size is charged: all of it, or nothing below CPT_CHARGE_FROM.
static inline int64_t cpt_charge_of(size_t usable) {
	return usable >= CPT_CHARGE_FROM ? (int64_t)usable : 0;
}

// A fresh block, charged; NULL (and freed) when the account refuses it.
static inline void *cpt_charged(void *ptr) {
	int64_t charge = ptr ? cpt_charge_of(cpt_usable_size(ptr)) : 0;
	if (charge > 0 && cpt_memory_charge(charge) != 0) {
		free(ptr);
		return NULL;
	}
	return ptr;
}

#ifdef CPT_FAULT_INJECTION
extern long cpt_fail_countdown;
static inline int cpt_alloc_fails(void) {
	return cpt_fail_countdown > 0 && --cpt_fail_countdown == 0;
}
#else
static inline int cpt_alloc_fails(void) {
	return 0;
}
#endif

static inline void *cpt_malloc(size_t size) {
	return cpt_alloc_fails() ? NULL : cpt_charged(malloc(size));
}

static inline void *cpt_calloc(size_t count, size_t size) {
	return cpt_alloc_fails() ? NULL : cpt_charged(calloc(count, size));
}

// The growth is charged before realloc, so a refusal leaves ptr as it was (NULL, as realloc fails);
// afterwards the charge is corrected to the size the new block really has (that correction is not refused).
static inline void *cpt_realloc(void *ptr, size_t size) {
	int64_t before = ptr ? cpt_charge_of(cpt_usable_size(ptr)) : 0;
	int64_t grow = cpt_charge_of(size) > before ? cpt_charge_of(size) - before : 0;
	if (cpt_alloc_fails() || (grow > 0 && cpt_memory_charge(grow) != 0)) {
		return NULL;
	}
	void *moved = realloc(ptr, size);
	if (!moved) {
		cpt_memory_charge(-grow);
		return NULL;
	}
	int64_t correction = cpt_charge_of(cpt_usable_size(moved)) - before - grow;
	if (correction != 0) {
		cpt_memory_charge(correction);
	}
	return moved;
}

// Free a block from these wrappers and give its charge back. NULL is a no-op, as for free.
static inline void cpt_free(void *ptr) {
	int64_t charge = ptr ? cpt_charge_of(cpt_usable_size(ptr)) : 0;
	if (charge > 0) {
		cpt_memory_charge(-charge);
	}
	free(ptr);
}

// a * b, or SIZE_MAX when the product does not fit in size_t (no real allocation is SIZE_MAX bytes).
// Sizes are computed in size_t, which is 32 bits on wasm: there 65536 elements of 65536 bytes wrap.
static inline size_t cpt_size_mul(size_t a, size_t b) {
	return b != 0 && a > SIZE_MAX / b ? SIZE_MAX : a * b;
}

// count elements of size bytes; NULL, as for out of memory, when count * size overflows.
static inline void *cpt_malloc_array(size_t count, size_t size) {
	size_t bytes = cpt_size_mul(count, size);
	return bytes == SIZE_MAX ? NULL : cpt_malloc(bytes);
}

static inline void *cpt_calloc_array(size_t count, size_t size) {
	return cpt_size_mul(count, size) == SIZE_MAX ? NULL : cpt_calloc(count, size);
}

static inline void *cpt_realloc_array(void *ptr, size_t count, size_t size) {
	size_t bytes = cpt_size_mul(count, size);
	return bytes == SIZE_MAX ? NULL : cpt_realloc(ptr, bytes);
}
