/*
 * Harness (series1 1.88): uvm_fault() of sys/uvm/uvm_fault.c, the wire
 * references a fault takes on the page it maps (lower layer, shared
 * object page, no promotion).
 *
 * The unwire side drops one reference per page that the PTE maps
 * (uvm_fault_unwire_range follows the translation), so a fault must take
 * a new reference only when it creates something that unwire will
 * release: one for a temporary wire (VM_FAULT_WIRE or WIRE_ENTRY) and one
 * for the entry wire when the entry is wired and the PTE does not
 * already map this page (an ordinary refault of an already-wired page
 * adds nothing).  The harness computes that expected count independently:
 *   expect = wire_page + (entry wired && fault_type != WIRE_ENTRY
 *                         && !PTE maps this page)
 * and asserts the number of uvm_pagewire() calls (the page's wire_count
 * delta) equals it.
 * Arbitrary: fault_type of INVALID/PROTECT/WIRE/WIRE_ENTRY, the entry
 * wired (wired_count 1) or not, the PTE absent / mapping this page /
 * mapping another page.  pmap_extract is a model of that state,
 * pmap_enter succeeds, uvm_pagewire counts, the lower lookup returns the
 * resident object page.  Read fault, shared mapping, one page.
 * pgo_reference/pgo_detach count references: one is held during the
 * lower fault and none remains at return.
 * Not covered: COW/promotion (uvm_fault_unwire_cow), the upper (anon)
 * layer, pmap_enter failure retry, the unwire side
 * (uvm_fault_unwire_range) and its pgo_fault skip, the map busy wait and
 * EBUSY, uvm_fault_wire_range rollback, multi-page ranges, the
 * residual leaks listed in the commit message.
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
static struct vm_page *g_pg;
static struct uvm_faultctx *g_flt;
static int g_pte;			/* 0 absent, 1 maps g_pg, 2 other page */
static int g_wires;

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

void
model_unlockall(struct uvm_faultinfo *ufi, struct vm_amap *amap,
    struct uvm_object *uobj)
{
}

boolean_t
model_upper_lookup(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_anon **anons, struct vm_page **pages)
{
	return (FALSE);
}

struct vm_page *
model_lower_lookup(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_page **pages)
{
	__CPROVER_assert(g_refs == 1, "lower lookup: object reference held");
	g_flt = flt;
	return (g_pg);
}

int
model_pmap_enter(pmap_t pm, vaddr_t va, paddr_t pa, vm_prot_t prot, int flags)
{
	return (0);
}

boolean_t
model_pmap_extract(pmap_t pm, vaddr_t va, paddr_t *pap)
{
	if (g_pte == 0)
		return (FALSE);
	*pap = g_pte == 1 ? VM_PAGE_TO_PHYS(g_pg) : VM_PAGE_TO_PHYS(g_pg) + PAGE_SIZE;
	return (TRUE);
}

void
model_pagewire(struct vm_page *pg)
{
	g_wires++;
	pg->wire_count++;
}

int
model_rw_status(struct rwlock *rwl)
{
	return (g_flt->lower_lock_type);
}

int
main(void)
{
	struct vm_map *map = CBMC_NEW(struct vm_map);
	struct vm_map_entry *ent = CBMC_NEW(struct vm_map_entry);
	struct uvm_object *uobj = CBMC_NEW(struct uvm_object);
	struct uvm_pagerops *ops = CBMC_NEW(struct uvm_pagerops);
	struct rwlock *lk = CBMC_NEW(struct rwlock);
	static struct proc p0;
	int r, ft, entry_wired, expect, wire_page, ewired;

	g_ci.ci_curproc = &p0;
	map->flags = VM_MAP_PAGEABLE;
	map->pmap = CBMC_NEW(struct pmap);
	ent->start = PAGE_SIZE;
	ent->end = 4 * PAGE_SIZE;
	ent->protection = PROT_READ | PROT_WRITE;
	ent->max_protection = PROT_READ | PROT_WRITE;
	ent->etype = UVM_ET_OBJ;		/* shared, not COW */
	ops->pgo_reference = model_reference;
	ops->pgo_detach = model_detach;
	uobj->pgops = ops;
	g_uobj = uobj;
	uobj->vmobjlock = lk;
	ent->object.uvm_obj = uobj;
	ent->aref.ar_amap = NULL;
	entry_wired = nondet_int();
	ent->wired_count = entry_wired ? 1 : 0;
	g_entry = ent;
	g_pg = CBMC_NEW(struct vm_page);
	g_pg->phys_addr = 8 * PAGE_SIZE;
	g_pte = nondet_uint() % 3;
	switch (nondet_uint() % 4) {
	case 0: ft = VM_FAULT_INVALID; break;
	case 1: ft = VM_FAULT_PROTECT; break;
	case 2: ft = VM_FAULT_WIRE; break;
	default: ft = VM_FAULT_WIRE_ENTRY; break;
	}
	wire_page = (ft == VM_FAULT_WIRE || ft == VM_FAULT_WIRE_ENTRY);
	ewired = entry_wired && ft != VM_FAULT_WIRE_ENTRY;
	expect = wire_page + (ewired && g_pte != 1);

	r = uvm_fault(map, 2 * PAGE_SIZE, ft, PROT_READ);

	__CPROVER_assert(r == 0, "uvm_fault: succeeds");
	__CPROVER_assert(g_wires == expect,
	    "uvm_fault: wire references taken match what unwire will release");
	__CPROVER_assert(g_pg->wire_count == (unsigned)expect,
	    "uvm_fault: page wire_count delta");
	__CPROVER_assert(g_refs == 0, "uvm_fault: object references balance");
	return (0);
}
