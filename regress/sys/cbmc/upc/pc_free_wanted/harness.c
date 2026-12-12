/*
 * upc/pc_free_wanted: KASAN finding U2, second site.  uvm_pc_free()
 * (uvm_pc.c) disposes of a cached page: it busies an idle page, removes
 * its mappings, wakes waiters (if PG_WANTED) and calls uvm_pagefree().
 * uvm_pageclean() clears PG_BUSY but not PG_WANTED, so a page that was
 * already busy with a waiter reaches the allocator with PG_WANTED set.
 *
 * Real code: uvm_pc_free, uvm_pagefree, uvm_pageclean, uvm_pageremove,
 * uvm_page_ref_drop, uvm_page_physfree, uvm_pageunclaim,
 * uvm_page_busy_enter.
 *
 * State: one page of a vnode object, tabled, in the page cache
 * (PG_FILECACHE with its reference) or not, plus 0 or 1 frame claims of
 * a lockless reader that drops its claim after the free; idle, or busy
 * (the caller's window or I/O) with or without a waiter (PG_WANTED is
 * only set on a busy page: uvm_pagewait); any of PG_FAKE, PG_RELEASED,
 * PG_CLEAN, PG_CLEANCHK, PG_ZERO, PG_INITINMEM, PG_PMAP0.
 *
 * Properties: F1 and F2 of upc/read_finish_wanted.
 * Expected: VIOLATED with mutant_prefix_u2 (the tree before the fix),
 * VERIFIED on the tree.
 *
 * Not covered: the 15 callers of uvm_pc_free and the states they pass
 * (any of the above is allowed); page queues and pmap (no bodies).
 */
#define UPC 1

#include "uvm_pc.c"
#include "uvm_page.c"
#include "cbmc_harness.h"

/* uvm_pmemrange.c:74, private to that file. */
#define VALID_FLAGS(pg_flags)						\
	(((pg_flags) & ~(PQ_FREE|PG_ZERO|PG_PMAPMASK)) == 0x0)

#define NPG	1

static struct vm_page PGS[NPG];
static struct uvm_vnode U;
static struct vnode V;
static int woken[NPG];
static int freed[NPG];
static int claims[NPG];

unsigned int
h_atomic_cas_uint(volatile unsigned int *p, unsigned int e, unsigned int n)
{
	unsigned int o = *p;

	if (o == e)
		*p = n;
	return o;
}

void
h_atomic_dec_int(volatile unsigned int *p)
{
	(*p)--;
}

void
h_atomic_setbits_u32(volatile u_int32_t *p, u_int32_t bits)
{
	*p |= bits;
}

void
h_atomic_clearbits_u32(volatile u_int32_t *p, u_int32_t bits)
{
	*p &= ~bits;
}

/* The worker holds the object lock throughout. */
int
h_rw_held(struct rwlock *rwl)
{
	return 1;
}

static int
pgidx(const void *p)
{
	int i;

	for (i = 0; i < NPG; i++)
		if (p == &PGS[i])
			return i;
	return -1;
}

void
h_wakeup(const volatile void *chan)
{
	int i = pgidx((const void *)chan);

	if (i >= 0)
		woken[i] = 1;
}

/* uvm_pmr_freepages() checks this of every page it is given. */
void
h_pmr_cache_put(struct vm_page *pg)
{
	int i = pgidx(pg);

	__CPROVER_assert(i >= 0, "harness: freed page is a job page");
	__CPROVER_assert((pg->pg_flags & PQ_FREE) == 0 &&
	    VALID_FLAGS(pg->pg_flags),
	    "F1: (pg_flags & PQ_FREE) == 0 && VALID_FLAGS(pg_flags) "
	    "(uvm_pmemrange.c:1321)");
	__CPROVER_assert(!freed[i], "harness: page freed twice");
	freed[i] = 1;
}

int
main(void)
{
	struct vm_page *pg = &PGS[0];
	u_int f = PG_TABLED;
	int wanted;

	U.u_obj.uo_npages = 1;
	U.u_vnode = &V;
	pg->uobject = &U.u_obj;
	if (nondet_bool()) {
		f |= PG_BUSY;
		if (nondet_bool())
			f |= PG_WANTED;
	}
	if (nondet_bool())
		f |= PG_FAKE;
	if (nondet_bool())
		f |= PG_RELEASED;
	if (nondet_bool())
		f |= PG_CLEAN | PG_CLEANCHK;
	if (nondet_bool())
		f |= PG_ZERO;
	if (nondet_bool())
		f |= PG_INITINMEM;
	if (nondet_bool())
		f |= PG_PMAP0;
	if (nondet_bool()) {
		f |= PG_FILECACHE;
		claims[0] = nondet_bool();
		pg->pg_cache_refs = 1 + claims[0];
	}
	pg->pg_flags = f;
	wanted = f & PG_WANTED;

	uvm_pc_free(pg);
	if (claims[0])
		uvm_pageunclaim(pg, nondet_bool());

	__CPROVER_assert(!wanted || woken[0],
	    "F2: a waiter on the page is not woken");
	__CPROVER_assert(freed[0] || claims[0] == 0 ||
	    (f & PG_FILECACHE) == 0, "harness: page not freed");
	return 0;
}
