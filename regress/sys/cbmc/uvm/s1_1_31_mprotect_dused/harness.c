/*
 * Harness (series1 1.31): uvm_map_protect() of sys/uvm/uvm_map.c, the
 * RLIMIT_DATA charge (vm_dused) of mprotect(2).
 *
 * User map (VM_MAP_ISVMSPACE) of two adjacent entries, [P, 2P) and
 * [2P, 4P) (P = PAGE_SIZE), each anonymous (no object) or backed by a
 * uvm object (file mapping), with arbitrary current protection 0..7 and
 * max_protection rwx, not wired.  uvm_map_protect(P, 4P, new_prot) with
 * arbitrary new_prot 0..7.  vm_dused starts at 100 pages; the data limit
 * is arbitrary (model of lim_cur).  uvm_map_entrybyaddr and the tree walk
 * (_rb_next) are models over the two entries; map locking and pmap calls
 * have no body.  uvmspace_dused is the real function (stack range empty).
 * Properties: only anonymous entries are charged: vm_dused after the call
 * equals the start value plus the pages of anonymous entries going from
 * PROT_NONE to accessible, minus those going to PROT_NONE from accessible,
 * and file-backed entries change nothing; ENOMEM only when an anonymous
 * entry would be charged, and then vm_dused is unchanged.
 * Not covered: clipping (the range covers whole entries), set_max,
 * immutable and submap entries, VM_MAP_WIREFUTURE, stack ranges in
 * uvmspace_dused, kernel map, more than two entries.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <uvm/uvm.h>
#include "cbmc_harness.h"
#include "uvm_map.c"

/* defined in uvm_kern.c; the map under test is a user map */
struct vm_map *kernel_map;

static struct vm_map_entry *g_e[2];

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

rlim_t
model_lim_cur(int which)
{
	return (nondet_ulong());
}

static vm_prot_t
prot(void)
{
	return (nondet_uint() % 8);
}

int
main(void)
{
	struct vmspace *vm = CBMC_NEW(struct vmspace);
	struct uvm_object *uobj = CBMC_NEW(struct uvm_object);
	struct vm_map *map = &vm->vm_map;
	vm_prot_t old[2], new_prot;
	int i, error, charged = 0, expect;
	long npg[2] = { 1, 2 }, before = 100;

	map->flags = VM_MAP_ISVMSPACE;
	map->min_offset = 0;
	map->max_offset = 16 * PAGE_SIZE;
	vm->vm_dused = before;
	for (i = 0; i < 2; i++) {
		struct vm_map_entry *e = CBMC_NEW(struct vm_map_entry);

		e->start = (i == 0 ? 1 : 2) * PAGE_SIZE;
		e->end = e->start + npg[i] * PAGE_SIZE;
		old[i] = prot();
		e->protection = old[i];
		e->max_protection = PROT_MASK;
		if (nondet_int()) {
			e->object.uvm_obj = uobj;
			e->etype = UVM_ET_OBJ;
		}
		g_e[i] = e;
	}
	new_prot = prot();

	expect = before;
	for (i = 0; i < 2; i++) {
		if (g_e[i]->object.uvm_obj != NULL || old[i] == new_prot)
			continue;
		if (old[i] == PROT_NONE) {
			expect += npg[i];
			charged = 1;
		}
		if (new_prot == PROT_NONE)
			expect -= npg[i];
	}

	error = uvm_map_protect(map, PAGE_SIZE, 4 * PAGE_SIZE, new_prot, 0,
	    FALSE, FALSE);

	if (error == 0) {
		__CPROVER_assert(vm->vm_dused == expect,
		    "uvm_map_protect: only anonymous entries change vm_dused");
	} else {
		__CPROVER_assert(error == ENOMEM && charged &&
		    vm->vm_dused == before,
		    "uvm_map_protect: ENOMEM only for an anonymous charge, state kept");
	}
	return (0);
}
