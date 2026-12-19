/*
 * Harness (series1 1.138): uvm_fault_upper() and uvm_fault_lower() of
 * sys/uvm/uvm_fault.c, pmap_enter(PMAP_CANFAIL) failing, on a port that
 * has pmap_populate (arm64, riscv64: __HAVE_PMAP_POPULATE is defined
 * here before the kernel file is included; amd64 does not define it).
 *
 * When pmap_enter cannot allocate page-table memory the fault must drop
 * its locks, let pmap_populate allocate (blocking) and return ERESTART
 * so the fault is retried.  It must not report ENOMEM because swap is
 * full: uvm_swapisfull() is also true when there is no swap at all, and
 * page-table allocation does not depend on swap.  uvm_swapisfull is a
 * model returning an arbitrary value (full swap, no swap or swap free).
 *
 * Scenarios (arbitrary): upper = a read fault on an anon with one
 * reference (case 1A, no promotion), resident page; lower = a read fault
 * on a shared object page found by the lookup (no promotion, no amap).
 * uvmfault_anonget returns 0, uvm_fault_lower_lookup returns the page,
 * uvm_fault_wire_count returns 1 (not wired), pmap_enter returns an
 * arbitrary 0/1, uvmfault_unlockall records the unlock, rw_status
 * returns the lock type the fault holds.
 * Properties: if pmap_enter failed the fault returned ERESTART, after
 * unlocking, with pmap_populate called exactly once for the faulting
 * address, whatever uvm_swapisfull says;
 * if it succeeded the fault returned 0 and populated nothing.
 * Not covered: ports without pmap_populate (unchanged code: swap check
 * first, then uvm_wait), promotion/COW/wired faults, the I/O path
 * (uvm_fault_lower_io), neighbour pages, real map and amap locking.
 */
#define __HAVE_PMAP_POPULATE 1
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/atomic.h>
#include <uvm/uvm.h>
#include "cbmc_harness.h"

/* arm64/riscv64 pmap.h declares it; amd64's does not */
void pmap_populate(pmap_t, vaddr_t);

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

static struct vm_page *g_pg;
static int g_enter_failed, g_unlocked, g_populated, g_waited;
static vaddr_t g_populate_va;
static int g_lock_type;

int
model_anonget(struct uvm_faultinfo *ufi, struct vm_amap *amap,
    struct vm_anon *anon)
{
	return (0);
}

void
model_unlockall(struct uvm_faultinfo *ufi, struct vm_amap *amap,
    struct uvm_object *uobj)
{
	g_unlocked++;
}

int
model_wire_count(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_page *pg)
{
	return (1);
}

struct vm_page *
model_lower_lookup(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_page **pages)
{
	return (g_pg);
}

int
model_pmap_enter(pmap_t pm, vaddr_t va, paddr_t pa, vm_prot_t prot, int flags)
{
	g_enter_failed = nondet_int();
	return (g_enter_failed ? 1 : 0);
}

void
model_pmap_populate(pmap_t pm, vaddr_t va)
{
	g_populated++;
	g_populate_va = va;
}

int
model_swapisfull(void)
{
	return (nondet_int());
}

void
model_wait(const char *msg)
{
	g_waited++;
}

int
model_rw_status(struct rwlock *rwl)
{
	return (g_lock_type);
}

int
main(void)
{
	struct vm_map *map = CBMC_NEW(struct vm_map);
	struct vm_map_entry *ent = CBMC_NEW(struct vm_map_entry);
	struct uvm_faultinfo *ufi = CBMC_NEW(struct uvm_faultinfo);
	struct uvm_faultctx *flt = CBMC_NEW(struct uvm_faultctx);
	struct vm_amap *amap = CBMC_NEW(struct vm_amap);
	struct rwlock *lk = CBMC_NEW(struct rwlock);
	struct vm_anon *anon = CBMC_NEW(struct vm_anon);
	struct vm_anon *anons[1];
	struct vm_page *pages[1];
	struct uvm_object *uobj = CBMC_NEW(struct uvm_object);
	struct uvm_pagerops *ops = CBMC_NEW(struct uvm_pagerops);
	static struct proc p0;
	int upper = nondet_int(), r;

	g_pg = CBMC_NEW(struct vm_page);
	g_pg->pg_flags = PG_CLEAN;
	g_lock_type = RW_READ;
	map->pmap = CBMC_NEW(struct pmap);
	ufi->orig_map = map;
	ufi->map = map;
	ufi->orig_rvaddr = 2 * PAGE_SIZE;
	ufi->entry = ent;
	ent->start = PAGE_SIZE;
	ent->end = 4 * PAGE_SIZE;
	ent->protection = PROT_READ | PROT_WRITE;
	flt->access_type = PROT_READ;
	flt->enter_prot = PROT_READ;
	flt->upper_lock_type = RW_READ;
	flt->lower_lock_type = RW_READ;
	flt->wired = FALSE;
	flt->entry_wired = FALSE;
	flt->centeridx = 0;
	g_ci.ci_curproc = &p0;

	if (upper) {
		amap->am_lock = lk;
		anon->an_lock = lk;
		anon->an_ref = 1;
		anon->an_page = g_pg;
		ent->aref.ar_amap = amap;
		anons[0] = anon;
		r = uvm_fault_upper(ufi, flt, anons);
	} else {
		uobj->vmobjlock = lk;
		uobj->pgops = ops;
		ent->object.uvm_obj = uobj;
		ent->aref.ar_amap = NULL;
		ent->etype = 0;		/* shared, not copy-on-write */
		r = uvm_fault_lower(ufi, flt, pages);
	}

	if (g_enter_failed) {
		__CPROVER_assert(r == ERESTART,
		    "uvm_fault: pmap_enter failure is retried, not reported as ENOMEM");
		__CPROVER_assert(g_populated == 1 && g_populate_va == ufi->orig_rvaddr,
		    "uvm_fault: page tables populated for the faulting address");
		__CPROVER_assert(g_unlocked == 1,
		    "uvm_fault: locks dropped before populating");
	} else {
		__CPROVER_assert(r == 0 && g_populated == 0,
		    "uvm_fault: successful enter returns 0");
	}
	return (0);
}
