/*
 * upc/read_finish_wanted: KASAN finding U2.  Completion of a read-ahead
 * job, uvm_pc_read_finish() (uvm_pc_read.c), frees the pages of a
 * cancelled or failed job, and pages marked PG_RELEASED, with
 *	if (pg->pg_flags & PG_WANTED) wakeup(pg);
 *	uvm_pagefree(pg);
 * uvm_pageclean() clears PG_BUSY but not PG_WANTED, so a page someone
 * was waiting for reaches the allocator with PG_WANTED set, and
 * uvm_pmr_freepages() panics on DIAGNOSTIC kernels ("Flags: 0x2").
 *
 * Real code: uvm_pc_read_finish, uvm_pagefree, uvm_pageclean,
 * uvm_pageremove, uvm_page_ref_drop, uvm_page_physfree, uvm_pageunclaim,
 * uvm_page_unbusy, uvm_page_busy_leave.
 *
 * State: one job of NPG pages, each in the state the read worker hands
 * to uvm_pc_read_finish (KASSERTed there): PG_BUSY|PG_FAKE, on no page
 * queue, in the object (PG_TABLED) or not, and any of
 *   PG_WANTED	   a thread sleeps in uvm_pagewait() on it (it set the
 *		   flag under the object lock, which the worker now holds);
 *   PG_RELEASED   someone asked for it to be freed when unbusied;
 *   PG_FILECACHE  with its cache reference, plus 0 or 1 frame claims of
 *		   a lockless reader (uvm_pageclaim), which drops its claim
 *		   after the free with uvm_pageunclaim (accessed or not);
 *   PG_CLEAN, PG_CLEANCHK, PG_ZERO, PG_INITINMEM, PG_PMAP0.
 * The job's I/O failed or not; the object is still valid or blocked,
 * and the file still covers the range or was truncated, so that
 * uvm_pc_read_valid() passes or cancels the job (ECANCELED).
 *
 * Properties:
 *   F1 the kernel's own check where the frame goes back to the
 *      allocator (uvm_pmemrange.c:1321, uvm_pmr_freepages):
 *      (pg_flags & PQ_FREE) == 0 && VALID_FLAGS(pg_flags)
 *      checked here in the uvm_pmr_cache_put model;
 *   F2 a page that was PG_WANTED had wakeup(pg) called;
 *   F3 a page kept in the cache leaves neither PG_BUSY nor PG_WANTED set.
 *
 * Expected: VIOLATED on the UPC tree (F1, a page with PG_WANTED);
 * VERIFIED with the fix (CBMC_OVERRIDE_DIR=fix).
 *
 * Not covered: the other uvm_pagefree callers (uvm_pc_free, which has
 * the same sequence, has its own target); the waiter itself (it is not
 * run after the wakeup); the page queues and pmap (no bodies).
 */
#define UPC 1

#include "uvm_pc_read.c"
#include "uvm_page.c"
#include "cbmc_harness.h"

/* uvm_pmemrange.c:74, private to that file. */
#define VALID_FLAGS(pg_flags)						\
	(((pg_flags) & ~(PQ_FREE|PG_ZERO|PG_PMAPMASK)) == 0x0)

#define NPG	2

static struct vm_page PGS[NPG];
static struct uvm_vnode U;
static struct vnode V;
static struct upc_read_job J;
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
	struct vm_page *pg;
	u_int f, wanted[NPG];
	int i, error;

	U.u_obj.uo_npages = NPG;
	U.u_nio = 1;
	/* Still valid (the read completes) or invalidated (ECANCELED). */
	U.u_flags = nondet_bool() ? UVM_VNODE_VALID | UVM_VNODE_PC |
	    UVM_VNODE_CANPERSIST : UVM_VNODE_VALID | UVM_VNODE_PC |
	    UVM_VNODE_CANPERSIST | UVM_VNODE_BLOCKED;
	U.u_size = nondet_bool() ? NPG * PAGE_SIZE : 0;
	U.u_vnode = &V;
	J.ur_uobj = &U.u_obj;
	J.ur_vp = &V;
	J.ur_kva = 0;
	J.ur_off = 0;
	J.ur_len = NPG * PAGE_SIZE;
	J.ur_npages = NPG;
	J.ur_busy = 1;

	for (i = 0; i < NPG; i++) {
		pg = &PGS[i];
		J.ur_pages[i] = pg;
		f = PG_BUSY | PG_FAKE;
		if (nondet_bool())
			f |= PG_WANTED;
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
		pg->uobject = &U.u_obj;
		if (nondet_bool()) {
			f |= PG_TABLED;
			if (nondet_bool()) {
				f |= PG_FILECACHE;
				claims[i] = nondet_bool();
				pg->pg_cache_refs = 1 + claims[i];
			}
		}
		pg->pg_flags = f;
		wanted[i] = f & PG_WANTED;
	}

	error = nondet_bool() ? 0 : EIO;
	uvm_pc_read_finish(&J, error);

	/* A lockless reader drops its frame claim after the free. */
	for (i = 0; i < NPG; i++)
		if (claims[i] && J.ur_pages[i] == NULL &&
		    (PGS[i].pg_flags & PG_TABLED) == 0)
			uvm_pageunclaim(&PGS[i], nondet_bool());

	for (i = 0; i < NPG; i++) {
		pg = &PGS[i];
		__CPROVER_assert(!wanted[i] || woken[i],
		    "F2: a waiter on the page is not woken");
		if (pg->pg_flags & PG_TABLED)
			__CPROVER_assert(
			    (pg->pg_flags & (PG_BUSY | PG_WANTED)) == 0,
			    "F3: a cached page is left busy or wanted");
	}
	return 0;
}
