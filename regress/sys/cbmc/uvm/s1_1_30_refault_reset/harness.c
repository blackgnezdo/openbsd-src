/*
 * Harness (series1 1.30): uvm_fault() / uvm_fault_check() of
 * sys/uvm/uvm_fault.c, a fault that restarts (ERESTART) after the map
 * entry changed.
 *
 * Pass 1 sees a wired entry (wired_count 1, protection RW), so the fault
 * runs with wired = TRUE and access_type = the entry protection.  The
 * lower-layer step (uvm_fault_lower, a model) then returns ERESTART after
 * a concurrent munlock/replace made the entry unwired with protection
 * p2 (R or RW).  Pass 2 must start from the requested access and
 * recompute wiring from the current entry and fault type:
 *   wired    = fault_type is WIRE or WIRE_ENTRY (the entry is unwired now)
 *   access   = wired ? p2 : the requested access_type
 *   result   = EACCES iff the requested access is not within p2 (the
 *              check comes before the wired upgrade to full access)
 * fault_type arbitrary of the four, access_type R or RW.
 * Models: uvmfault_lookup returns the (changing) entry, upper lookup says
 * "not shadowed", uvm_fault_lower records the context and returns
 * ERESTART once, then 0.  The entry has an object but no amap and no
 * pgo_fault; no needs-copy.  pgo_reference/pgo_detach count references:
 * one is held during each lower fault and none remains at return.
 * Not covered: needs-copy/amap paths, the upper/lower bodies, map busy
 * wait (busy NULL), a retry from the goto lookup (vm_map_upgrade) inside
 * uvm_fault_check, real map locking.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/atomic.h>
#include <uvm/uvm.h>
#include "cbmc_harness.h"

/* curproc is curcpu()->ci_curproc; cpu_info_primary is not compiled */
static struct cpu_info g_ci;
#undef curcpu
#define curcpu() (&g_ci)

#undef atomic_setbits_int
#undef atomic_clearbits_int
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))
#define atomic_clearbits_int(p, b)	((void)(*(p) &= ~(b)))

#include "uvm_fault.c"

struct uvm uvm;
struct uvmexp uvmexp;

static struct vm_map_entry *g_entry;
static int g_pass, g_p2, g_ft, g_access;
static int g_wired2, g_access2, g_seen2;

/* object references held by the fault path across calls that may sleep */
static struct uvm_object *g_uobj;
static int g_refs;

static void
model_reference(struct uvm_object *uobj)
{
	__CPROVER_assert(uobj == g_uobj, "pgo_reference: the entry's object");
	g_refs++;
}

static void
model_detach(struct uvm_object *uobj)
{
	__CPROVER_assert(uobj == g_uobj, "pgo_detach: the entry's object");
	__CPROVER_assert(g_refs > 0, "pgo_detach: a reference is held");
	g_refs--;
}

boolean_t
model_lookup(struct uvm_faultinfo *ufi, boolean_t write_lock)
{
	ufi->map = ufi->orig_map;
	ufi->entry = g_entry;
	return (TRUE);
}

void
model_unlockmaps(struct uvm_faultinfo *ufi, boolean_t write_locked)
{
}

boolean_t
model_upper_lookup(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_anon **anons, struct vm_page **pages)
{
	return (FALSE);
}

int
model_lower(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_page **pages)
{
	g_pass++;
	__CPROVER_assert(g_refs == 1, "lower fault: object reference held");
	if (g_pass == 1) {
		/* the fault ran on the wired entry */
		__CPROVER_assert(flt->wired, "pass 1: wired entry gives a wired fault");
		/* munlock / replace by another thread meanwhile */
		g_entry->wired_count = 0;
		g_entry->protection = g_p2;
		g_entry->max_protection = PROT_READ | PROT_WRITE;
		return (ERESTART);
	}
	g_seen2 = 1;
	__CPROVER_assert((flt->wired != 0) == (g_wired2 != 0),
	    "uvm_fault: wiring recomputed from the current entry and fault type");
	__CPROVER_assert(flt->access_type == g_access2,
	    "uvm_fault: access type restarts from the requested access");
	__CPROVER_assert(flt->enter_prot == g_p2, "uvm_fault: enter_prot from current entry");
	return (0);
}

int
main(void)
{
	struct vm_map *map = CBMC_NEW(struct vm_map);
	struct vm_map_entry *ent = CBMC_NEW(struct vm_map_entry);
	struct uvm_object *uobj = CBMC_NEW(struct uvm_object);
	struct uvm_pagerops *ops = CBMC_NEW(struct uvm_pagerops);
	static struct proc p0;
	int r, expect;

	g_ci.ci_curproc = &p0;
	map->flags = VM_MAP_PAGEABLE;
	ent->start = PAGE_SIZE;
	ent->end = 4 * PAGE_SIZE;
	ent->protection = PROT_READ | PROT_WRITE;
	ent->max_protection = PROT_READ | PROT_WRITE;
	ent->wired_count = 1;
	ent->etype = UVM_ET_OBJ;
	ops->pgo_reference = model_reference;
	ops->pgo_detach = model_detach;
	uobj->pgops = ops;
	g_uobj = uobj;
	ent->object.uvm_obj = uobj;
	ent->aref.ar_amap = NULL;
	g_entry = ent;
	g_p2 = nondet_int() ? PROT_READ : (PROT_READ | PROT_WRITE);
	g_access = nondet_int() ? PROT_READ : (PROT_READ | PROT_WRITE);
	switch (nondet_uint() % 4) {
	case 0: g_ft = VM_FAULT_INVALID; break;
	case 1: g_ft = VM_FAULT_PROTECT; break;
	case 2: g_ft = VM_FAULT_WIRE; break;
	default: g_ft = VM_FAULT_WIRE_ENTRY; break;
	}
	g_wired2 = (g_ft == VM_FAULT_WIRE || g_ft == VM_FAULT_WIRE_ENTRY);
	g_access2 = g_wired2 ? g_p2 : g_access;
	expect = ((g_p2 & g_access) == g_access) ? 0 : EACCES;

	r = uvm_fault(map, 2 * PAGE_SIZE, g_ft, g_access);

	__CPROVER_assert(r == expect,
	    "uvm_fault: restart gives the result for the current entry");
	__CPROVER_assert(g_seen2 == (expect == 0), "uvm_fault: second pass reached iff allowed");
	__CPROVER_assert(g_refs == 0, "uvm_fault: object references balance");
	return (0);
}
