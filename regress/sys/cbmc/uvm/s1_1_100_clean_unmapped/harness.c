/*
 * Harness (series1 1.100): uvm_map_clean() of sys/uvm/uvm_map.c
 * (msync, madvise), the check of the first address.
 *
 * Map of two adjacent writable shared-file entries covering
 * [PAGE_SIZE, 3 PAGE_SIZE), unwired, the second followed by free space to
 * the end of the map (8 PAGE_SIZE).  uvm_map_entrybyaddr is a model of the
 * real function: NULL below the first entry, the entry containing the
 * address, and the last entry for an address in its trailing free space.
 * The range [start, end) is arbitrary in whole pages 0..5 (start <= end),
 * flags arbitrary CLEANIT, CLEANIT|FREE or DEACTIVATE; pgo_flush is a
 * model that counts its calls.
 * Properties: an empty range returns 0; a range whose
 * start is not inside a mapping (below every entry: first == NULL, the
 * stock bug; or in the free space after the last entry) returns EFAULT
 * and flushes nothing; a range that lies within the mapping returns 0 and
 * flushes; a range that runs past the mapping into free space returns
 * EFAULT.
 * Not covered: amap entries, submaps, holes, immutable entries, start
 * inside a free gap between two entries (the model has none), the real
 * address tree, map locking (lock functions have no body).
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
static vaddr_t g_start;

struct vm_map_entry *
model_entrybyaddr(struct uvm_map_addr *atree, vaddr_t addr)
{
	if (addr < PAGE_SIZE)
		return (NULL);
	if (addr < 2 * PAGE_SIZE)
		return (g_e[0]);
	return (g_e[1]);	/* inside it, or in its trailing free space */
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
	vaddr_t start, end;
	int i, error, flags, expect;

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
		e->wired_count = 0;
		/* the second entry is followed by free space up to 8 pages */
		e->fspace = i == 0 ? 0 : 5 * PAGE_SIZE;
		g_e[i] = e;
	}
	start = (vaddr_t)(nondet_uint() % 6) * PAGE_SIZE;
	end = (vaddr_t)(nondet_uint() % 6) * PAGE_SIZE;
	if (start > end)
		end = start;		/* the caller rejects start > end with EINVAL */
	switch (nondet_uint() % 3) {
	case 0:
		flags = PGO_CLEANIT;
		break;
	case 1:
		flags = PGO_CLEANIT | PGO_FREE;
		break;
	default:
		flags = PGO_DEACTIVATE;
		break;
	}

	if (start == end)
		expect = 0;
	else if (start >= PAGE_SIZE && start < 3 * PAGE_SIZE &&
	    end <= 3 * PAGE_SIZE)
		expect = 1;			/* wholly inside the mapping */
	else
		expect = 2;			/* EFAULT */

	error = uvm_map_clean(map, start, end, flags);

	if (expect == 0) {
		/* (stock may issue an empty pgo_flush; only 0 is required) */
		__CPROVER_assert(error == 0,
		    "uvm_map_clean: empty range returns 0");
	} else if (expect == 1) {
		__CPROVER_assert(error == 0 && g_flushes >= 1,
		    "uvm_map_clean: range inside the mapping is cleaned");
	} else {
		if (start < PAGE_SIZE)
			__CPROVER_assert(error == EFAULT,
			    "uvm_map_clean: start below every mapping (first == NULL) gives EFAULT");
		__CPROVER_assert(error == EFAULT,
		    "uvm_map_clean: range not wholly mapped gives EFAULT");
		__CPROVER_assert(g_flushes == 0,
		    "uvm_map_clean: nothing cleaned for an unmapped start");
	}
	return (0);
}
