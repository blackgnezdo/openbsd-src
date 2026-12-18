/*
 * Harness: uvn_flush() and uvm_vnp_sync() of sys/uvm/uvm_vnode.c
 * (patch 1.174).
 *
 * One uvm_vnode of two pages (offsets 0 and PAGE_SIZE), both dirty at
 * entry.  uvm_pager_put (the pager) is a model: it builds a cluster of
 * the page asked for and, when it is not busy and exists, the other
 * page (marked busy as the cluster builder does), and returns an
 * arbitrary VM_PAGER_OK, PEND, ERROR or (without PGO_SYNCIO) AGAIN; on
 * ERROR it drops the cluster as uvm_pager_dropcluster does (busy
 * cleared, pages handed back).  uvm_pagelookup, uvm_pagefree
 * (frees the heap page), uvn_detach (drops the reference),
 * uvm_pagewait (the busy page's I/O finishes), rw_write_held are models.
 * Scenario 1: uvn_flush(CLEANIT|ALLPAGES|DOACTCLUST) with arbitrary
 * PGO_SYNCIO and PGO_FREE.  Scenario 2: uvm_vnp_sync() twice, the uvn a
 * persisting writeable uvn (uo_refs 0, so the sync's reference is the
 * only one) on uvn_wlist.
 * Properties:
 *  - a page whose last pageout failed (ERROR) and that was not freed is
 *    not marked PG_CLEAN (kept dirty); a page whose last pageout was OK
 *    is clean;
 *  - uvn_flush returns FALSE if any pageout failed;
 *  - with PGO_FREE the error diagnostic and disposal use pages that are
 *    still allocated (no use of the freed cluster centre: CBMC pointer
 *    check);
 *  - uvm_vnp_sync leaves the uvn on uvn_wlist and WRITEABLE when a page
 *    is still dirty after a failed pageout, so a second sync retries
 *    it; the second call issues a put for every page still dirty.
 * The retry concern of the review (a permanently failing write is
 * retried on every sync): a flush makes at most 2 puts per page (one
 * retry after AGAIN) and returns, no loop inside; the model of a pager
 * that fails every time is the ERROR result in both syncs.  The uvn then
 * stays on the writable list for as long as it fails; that is the
 * intended behaviour, not a hang of one call.
 * Not covered: real uvm_pager_put clustering of more than two pages,
 * uvn_detach/vrele finishing, async completion (PEND leaves the pages
 * busy), uvn_terminate, other flags (DEACTIVATE, non-ALLPAGES),
 * locking, pmap attributes (pmap_is_modified is arbitrary).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/rwlock.h>
#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include <sys/atomic.h>
#include "cbmc_harness.h"

/*
 * amd64's atomic operations are inline asm, which CBMC ignores (flags
 * were never set or cleared); each section is atomic in this model, so
 * plain C does (as common/procsched.h).
 */
#undef atomic_setbits_int
#undef atomic_clearbits_int
#undef atomic_inc_int_nv
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))
#define atomic_clearbits_int(p, b)	((void)(*(p) &= ~(b)))
#define atomic_inc_int_nv(p)		(++*(p))

#include "uvm_vnode.c"

struct uvm uvm;
struct uvmexp uvmexp;

static struct vm_page *g_pg[2];
static int g_last[2], g_puts[2], g_anyerr;
static int g_freed[2];
static struct uvm_vnode g_uvn;

static void
pcluster_dummy(void)
{
}

static struct vm_page **
model_mk_pcluster(struct uvm_object *uobj, struct vm_page **pps, int *npages,
    struct vm_page *center, int flags, voff_t start, voff_t stop)
{
	return (pps);
}

static struct uvm_pagerops g_ops = { .pgo_mk_pcluster = model_mk_pcluster };

int
model_rw_write_held(const struct rwlock *rwl)
{
	return (1);
}

struct vm_page *
model_pagelookup(struct uvm_object *obj, voff_t off)
{
	int i = off / PAGE_SIZE;

	__CPROVER_assert(off % PAGE_SIZE == 0 && i >= 0 && i < 2,
	    "pagelookup: offset in the object");
	return (g_freed[i] ? NULL : g_pg[i]);
}

void
model_pagefree(struct vm_page *pg)
{
	int i = pg->offset / PAGE_SIZE;

	g_freed[i] = 1;
	free(pg, M_TEMP, sizeof(*pg));
}

void
model_pagewait(struct vm_page *pg, struct rwlock *lock, const char *wmesg)
{
	/* the other I/O on the page finishes while we sleep */
	atomic_clearbits_int(&pg->pg_flags, PG_BUSY | PG_WANTED);
}

void
model_detach(struct uvm_object *uobj)
{
	uobj->uo_refs--;
}

int
model_pager_put(struct uvm_object *uobj, struct vm_page *pg,
    struct vm_page ***ppsp_ptr, int *npages, int flags, voff_t start,
    voff_t stop)
{
	struct vm_page **ppsp = *ppsp_ptr;
	int i = pg->offset / PAGE_SIZE, o = 1 - i, n = 1, r, k;

	__CPROVER_assert(pg->pg_flags & PG_BUSY, "put: page busy");
	ppsp[0] = pg;
	if (!g_freed[o] && !(g_pg[o]->pg_flags & PG_BUSY) &&
	    !(g_pg[o]->pg_flags & PG_CLEAN) && nondet_int()) {
		atomic_setbits_int(&g_pg[o]->pg_flags, PG_BUSY);
		ppsp[1] = g_pg[o];
		n = 2;
	}
	*npages = n;
	switch (nondet_uint() % 4) {
	case 0: r = VM_PAGER_OK; break;
	case 1: r = VM_PAGER_PEND; break;
	case 2: r = VM_PAGER_ERROR; break;
	default: r = (flags & PGO_SYNCIO) ? VM_PAGER_ERROR : VM_PAGER_AGAIN;
	}
	if (r == VM_PAGER_AGAIN) {
		/* nothing was written; the caller retries synchronously */
		for (k = 0; k < n; k++)
			atomic_clearbits_int(&ppsp[k]->pg_flags, PG_BUSY);
		ppsp[0]->pg_flags |= PG_BUSY;	/* caller sets it again */
		return (r);
	}
	for (k = 0; k < n; k++) {
		int j = ppsp[k]->offset / PAGE_SIZE;

		g_puts[j]++;
		g_last[j] = r;
		if (r == VM_PAGER_ERROR) {
			g_anyerr = 1;
			/* uvm_pager_dropcluster */
			atomic_clearbits_int(&ppsp[k]->pg_flags,
			    PG_BUSY | PG_WANTED | PG_FAKE | PG_RELEASED);
		}
	}
	return (r);
}

static void
check_pages(int wasfree)
{
	int i;

	for (i = 0; i < 2; i++) {
		if (g_freed[i])
			continue;
		if (g_last[i] == VM_PAGER_ERROR)
			__CPROVER_assert(!(g_pg[i]->pg_flags & PG_CLEAN),
			    "uvn_flush: page of a failed pageout stays dirty");
		if (g_last[i] == VM_PAGER_OK)
			__CPROVER_assert(g_pg[i]->pg_flags & PG_CLEAN,
			    "uvn_flush: page of a successful pageout is clean");
	}
}

int
main(void)
{
	static struct vnode vn;
	static struct mount mnt;
	int i, flags, r, before[2], dirty;

	vn.v_mount = &mnt;
	g_uvn.u_vnode = &vn;
	g_uvn.u_size = 2 * PAGE_SIZE;
	g_uvn.u_obj.pgops = &g_ops;
	g_uvn.u_obj.uo_refs = 0;
	g_uvn.u_flags = UVM_VNODE_VALID | UVM_VNODE_CANPERSIST |
	    UVM_VNODE_WRITEABLE;
	for (i = 0; i < 2; i++) {
		g_pg[i] = malloc(sizeof(struct vm_page), M_TEMP,
		    M_WAITOK | M_ZERO);
		g_pg[i]->offset = (voff_t)i * PAGE_SIZE;
		g_pg[i]->uobject = &g_uvn.u_obj;
		g_pg[i]->pg_flags = 0;		/* dirty, not busy */
		g_last[i] = -1;
	}

	if (nondet_int()) {
		flags = PGO_CLEANIT | PGO_ALLPAGES | PGO_DOACTCLUST;
		if (nondet_int())
			flags |= PGO_SYNCIO;
		if (nondet_int())
			flags |= PGO_FREE;
		r = uvn_flush(&g_uvn.u_obj, 0, 0, flags);
		__CPROVER_assert(!g_anyerr || r == FALSE,
		    "uvn_flush: returns FALSE when a pageout failed");
		check_pages(0);
	} else {
		LIST_INSERT_HEAD(&uvn_wlist, &g_uvn, u_wlist);
		uvm_vnp_sync(NULL);
		check_pages(0);
		dirty = 0;
		for (i = 0; i < 2; i++) {
			before[i] = g_puts[i];
			if (!g_freed[i] && !(g_pg[i]->pg_flags & PG_CLEAN) &&
			    !(g_pg[i]->pg_flags & PG_BUSY))
				dirty = 1;
		}
		if (dirty) {
			__CPROVER_assert(LIST_FIRST(&uvn_wlist) == &g_uvn &&
			    (g_uvn.u_flags & UVM_VNODE_WRITEABLE),
			    "uvm_vnp_sync: uvn with dirty pages stays on the writable list");
			uvm_vnp_sync(NULL);
			check_pages(0);
			for (i = 0; i < 2; i++)
				if (!g_freed[i] && !(g_pg[i]->pg_flags & PG_CLEAN) &&
				    !(g_pg[i]->pg_flags & PG_BUSY) &&
				    g_last[i] == VM_PAGER_ERROR)
					__CPROVER_assert(g_puts[i] > before[i],
					    "uvm_vnp_sync: second sync retries the dirty page");
		}
	}
	return (0);
}
