/*
 * Harness (series1 1.137): uvm_pageclean() of sys/uvm/uvm_page.c.
 *
 * The pagedaemon (uvm_pdaemon.c uvmpd_trylockowner) finds a queued page's
 * lock through pg->uobject, else pg->uanon, and asserts one of them is
 * set.  A page that is still on the active/inactive queue must therefore
 * never be seen with neither.  The model of uvm_pagedequeue stands for
 * "the page leaves the queue": at that moment (the last instant the
 * pagedaemon can still find the page) it asserts that the page still has
 * an owner.  uvm_pageremove is a model with the real effect on the fields
 * (clear PG_TABLED, uobject = NULL) and asserts the page is TABLED.
 *
 * Page: arbitrary one of object page (TABLED, uobject set, uanon NULL) or
 * anon page (uanon set, uobject NULL), each queued active, queued
 * inactive or not queued, unwired (uvm_pagedequeue's KASSERT).
 * Afterwards: the page is on no queue and has no object.
 * Not covered: the RB tree behind uvm_pageremove, the real queue lists,
 * wired pages (wire_count only affects the later wire accounting), DEBUG
 * poisoning, the concurrent pagedaemon itself (modelled as the owner check
 * at the dequeue instant), uvm_pmr_cache_put.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <uvm/uvm.h>
#include <sys/atomic.h>
#include "cbmc_harness.h"

/* amd64 atomics are inline asm, which CBMC ignores: plain C instead */
#undef atomic_setbits_int
#undef atomic_clearbits_int
#undef atomic_dec_int
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))
#define atomic_clearbits_int(p, b)	((void)(*(p) &= ~(b)))
#define atomic_dec_int(p)		((void)(--*(p)))
#include "uvm_page.c"

static int g_dequeued;
static int g_removed;

void
model_pagedequeue(struct vm_page *pg)
{
	__CPROVER_assert(pg->uobject != NULL || pg->uanon != NULL,
	    "uvm_pageclean: queued page keeps an owner until it is dequeued");
	g_dequeued++;
	atomic_clearbits_int(&pg->pg_flags, PQ_ACTIVE | PQ_INACTIVE);
}

void
model_pageremove(struct vm_page *pg)
{
	__CPROVER_assert(pg->pg_flags & PG_TABLED, "uvm_pageremove: tabled");
	atomic_clearbits_int(&pg->pg_flags, PG_TABLED);
	pg->uobject->uo_npages--;
	pg->uobject = NULL;
	pg->pg_version++;
	g_removed++;
}

int
model_rw_write_held(struct rwlock *rwl)
{
	return (1);
}

int
main(void)
{
	struct vm_page *pg = CBMC_NEW(struct vm_page);
	int obj = nondet_int();
	int q = nondet_uint() % 3;
	int queued;

	if (obj) {
		struct uvm_object *uo = CBMC_NEW(struct uvm_object);
		uo->uo_npages = 1;
		pg->uobject = uo;
		pg->pg_flags |= PG_TABLED;
	} else {
		struct vm_anon *an = CBMC_NEW(struct vm_anon);
		an->an_page = pg;
		pg->uanon = an;
	}
	queued = q != 0;
	if (q == 1)
		pg->pg_flags |= PQ_ACTIVE;
	else if (q == 2)
		pg->pg_flags |= PQ_INACTIVE;

	uvm_pageclean(pg);

	__CPROVER_assert(!(pg->pg_flags & (PQ_ACTIVE | PQ_INACTIVE)),
	    "uvm_pageclean: page is off the queues");
	__CPROVER_assert(g_dequeued == queued, "uvm_pageclean: dequeued once if queued");
	__CPROVER_assert(!obj || g_removed == 1,
	    "uvm_pageclean: object page removed from its object");
	return (0);
}
