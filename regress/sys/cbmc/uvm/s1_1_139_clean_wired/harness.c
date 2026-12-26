/*
 * Harness (series1 1.139): uvm_map_clean() of sys/uvm/uvm_map.c, the
 * msync(MS_INVALIDATE) case (PGO_CLEANIT|PGO_FREE).
 *
 * Map of two adjacent writable shared-file entries (object pages, no
 * amap), [PAGE_SIZE, 2 PAGE_SIZE) and [2 PAGE_SIZE, 3 PAGE_SIZE); each
 * entry is wired or not (arbitrary wired_count 0..2).  The range is
 * [PAGE_SIZE, 3 PAGE_SIZE).  uvm_map_entrybyaddr and the tree walk
 * (_rb_next) are models over those two entries; the object's
 * pgo_flush is a model that records the call (it stands for PGO_FREE
 * freeing object pages and their wired translations).
 * flags: CLEANIT|FREE (msync MS_INVALIDATE), or one of CLEANIT,
 * CLEANIT|SYNCIO, FREE, DEACTIVATE (msync without invalidate, madvise).
 * Properties, for flags with CLEANIT|FREE:
 *  - if any entry in the range is wired, the call returns EBUSY and no
 *    pgo_flush was issued, for any entry (the whole range is checked
 *    before a page is touched);
 *  - if none is wired, the call returns 0 and flushes both entries;
 * for the other flags, wired or not, the call returns 0 and flushes both
 * entries (EBUSY is only for invalidation: catches an overcorrected test).
 * Not covered: amap entries, submaps, holes, immutable entries, map locking (lock functions have no body), the real
 * address tree.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include "cbmc_harness.h"
#include "uvm_map.c"

static struct vm_map_entry *g_e[2];
static int g_flushes;
static int g_flushed[2];

struct vm_map_entry *
model_entrybyaddr(struct uvm_map_addr *atree, vaddr_t addr)
{
	return (g_e[0]);
}

void *
model_next(const struct rb_type *t, void *elm)
{
	return (elm == (void *)g_e[0] ? (void *)g_e[1] : NULL);
}

boolean_t
model_flush(struct uvm_object *uobj, voff_t start, voff_t stop, int flags)
{
	g_flushes++;
	return (TRUE);
}

int
main(void)
{
	struct vm_map *map = CBMC_NEW(struct vm_map);
	struct uvm_pagerops *ops = CBMC_NEW(struct uvm_pagerops);
	struct uvm_object *uobj = CBMC_NEW(struct uvm_object);
	struct rwlock *lk = CBMC_NEW(struct rwlock);
	int i, wired[2], error, flags;

	ops->pgo_flush = model_flush;
	uobj->pgops = ops;
	uobj->vmobjlock = lk;
	map->min_offset = 0;
	map->max_offset = 8 * PAGE_SIZE;
	for (i = 0; i < 2; i++) {
		struct vm_map_entry *e = CBMC_NEW(struct vm_map_entry);

		e->start = (i + 1) * PAGE_SIZE;
		e->end = (i + 2) * PAGE_SIZE;
		e->etype = UVM_ET_OBJ;		/* shared file mapping, not COW */
		e->protection = PROT_READ | PROT_WRITE;
		e->max_protection = PROT_READ | PROT_WRITE;
		e->object.uvm_obj = uobj;
		e->aref.ar_amap = NULL;
		e->offset = 0;
		wired[i] = nondet_uint() % 3;
		e->wired_count = wired[i];
		/* uvm_map_clean's VMMAP_FREE_END(entry) == entry->end */
		e->fspace = 0;
		g_e[i] = e;
	}
	switch (nondet_uint() % 5) {
	case 0: flags = PGO_CLEANIT | PGO_FREE; break;
	case 1: flags = PGO_CLEANIT; break;
	case 2: flags = PGO_CLEANIT | PGO_SYNCIO; break;
	case 3: flags = PGO_FREE; break;
	default: flags = PGO_DEACTIVATE; break;
	}

	error = uvm_map_clean(map, PAGE_SIZE, 3 * PAGE_SIZE, flags);

	if (flags != (PGO_CLEANIT | PGO_FREE)) {
		__CPROVER_assert(error == 0 && g_flushes == 2,
		    "uvm_map_clean: no EBUSY without invalidation");
	} else if (wired[0] != 0 || wired[1] != 0) {
		__CPROVER_assert(error == EBUSY,
		    "uvm_map_clean: wired entry in range gives EBUSY");
		__CPROVER_assert(g_flushes == 0,
		    "uvm_map_clean: nothing invalidated when a wired entry is in the range");
	} else {
		__CPROVER_assert(error == 0 && g_flushes == 2,
		    "uvm_map_clean: unwired range is invalidated");
	}
	return (0);
}
