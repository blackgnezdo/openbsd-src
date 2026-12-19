/*
 * Harness (series1 1.172): uvn_get() of sys/uvm/uvm_vnode.c, step 2
 * (page-in of a page that is not resident), when uvm_pagealloc fails.
 *
 * The pagedaemon only trylocks a page's owner, so a thread that sleeps
 * in uvm_wait() waiting for the pagedaemon to free memory must not hold
 * the object lock.  The object lock is modelled by a flag
 * (rw_enter/rw_exit models; entering a held lock or exiting a free one
 * is asserted).  uvm_wait is a model that asserts the lock is not held;
 * uvm_pagelookup and uvm_pagealloc assert it is held (the loop restarts
 * with the lock re-taken); uvm_pagealloc fails arbitrarily often, up to
 * 2 times, then succeeds.  uvn_io is a model returning arbitrary
 * OK/ERROR (called with the lock held, as the kernel does; the lock
 * stays held across it).  One page wanted (npages 1, centeridx 0,
 * not PGO_LOCKED, no resident page).
 * Not covered: PGO_LOCKED step 1, busy pages (uvm_pagewait), several
 * pages, the pagedaemon itself, the pages other threads may insert
 * while the lock is dropped (uvm_pagelookup always misses).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/rwlock.h>
#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include <sys/atomic.h>
#include "cbmc_harness.h"

#undef atomic_setbits_int
#undef atomic_clearbits_int
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))
#define atomic_clearbits_int(p, b)	((void)(*(p) &= ~(b)))

#include "uvm_vnode.c"

struct uvm uvm;
struct uvmexp uvmexp;
int rebooting;

static int g_held;		/* object lock held (write) */
static int g_fails;		/* uvm_pagealloc failures so far */
static int g_waits;
static struct vm_page *g_newpage;

int
model_rw_enter(struct rwlock *rwl, int flags)
{
	__CPROVER_assert(!g_held, "uvn_get: object lock not taken twice");
	g_held = 1;
	return (0);
}

void
model_rw_exit(struct rwlock *rwl)
{
	__CPROVER_assert(g_held, "uvn_get: object lock released only when held");
	g_held = 0;
}

int
model_rw_status(struct rwlock *rwl)
{
	return (g_held ? RW_WRITE : 0);
}

struct vm_page *
model_pagelookup(struct uvm_object *uobj, voff_t off)
{
	__CPROVER_assert(g_held, "uvn_get: lookup under the object lock");
	return (NULL);
}

struct vm_page *
model_pagealloc(struct uvm_object *uobj, voff_t off, struct vm_anon *anon,
    int flags)
{
	__CPROVER_assert(g_held, "uvn_get: allocation under the object lock");
	if (g_fails < 2 && nondet_int()) {
		g_fails++;
		return (NULL);
	}
	return (g_newpage);
}

void
model_wait(const char *wmsg)
{
	__CPROVER_assert(!g_held,
	    "uvn_get: object lock not held while waiting for memory");
	g_waits++;
}

int
model_uvn_io(struct uvm_vnode *uvn, vm_page_t *pps, int npages, int flags,
    int rw)
{
	__CPROVER_assert(g_held, "uvn_get: uvn_io under the object lock");
	return (nondet_int() ? VM_PAGER_OK : VM_PAGER_ERROR);
}

void
uvm_pagefree(struct vm_page *pg)
{
}

int
main(void)
{
	struct uvm_vnode *uvn = CBMC_NEW(struct uvm_vnode);
	struct uvm_object *uobj = &uvn->u_obj;
	struct vm_page *pps[1];
	int npages = 1, r;

	g_newpage = CBMC_NEW(struct vm_page);
	g_newpage->pg_flags = PG_BUSY | PG_FAKE | PG_CLEAN;
	pps[0] = NULL;
	g_held = 1;

	r = uvn_get(uobj, 0, pps, &npages, 0, PROT_READ, 0, 0);

	__CPROVER_assert(!g_held, "uvn_get: returns with the object unlocked");
	if (r == VM_PAGER_OK)
		__CPROVER_assert(pps[0] == g_newpage, "uvn_get: page returned");
	__CPROVER_assert(g_waits == g_fails, "uvn_get: waited once per failed allocation");
	return (0);
}
