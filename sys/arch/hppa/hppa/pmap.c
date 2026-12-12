/*	$OpenBSD: pmap.c,v 1.182 2026/08/06 01:53:57 daniel Exp $	*/

/*
 * Copyright (c) 1998-2004 Michael Shalayeff
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR OR HIS RELATIVES BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF MIND, USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */
/*
 * References:
 * 1. PA7100LC ERS, Hewlett-Packard, March 30 1999, Public version 1.0
 * 2. PA7300LC ERS, Hewlett-Packard, March 18 1996, Version 1.0
 *
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/proc.h>
#include <sys/user.h>
#include <sys/pool.h>
#include <sys/extent.h>

#include <uvm/uvm_extern.h>

#include <machine/cpufunc.h>
#include <machine/iomod.h>

#ifdef PMAPDEBUG
#define	DPRINTF(l,s)	do {		\
	if ((pmapdebug & (l)) == (l))	\
		printf s;		\
} while(0)
#define	PDB_FOLLOW	0x00000001
#define	PDB_INIT	0x00000002
#define	PDB_ENTER	0x00000004
#define	PDB_REMOVE	0x00000008
#define	PDB_CREATE	0x00000010
#define	PDB_PTPAGE	0x00000020
#define	PDB_CACHE	0x00000040
#define	PDB_BITS	0x00000080
#define	PDB_COLLECT	0x00000100
#define	PDB_PROTECT	0x00000200
#define	PDB_EXTRACT	0x00000400
#define	PDB_VP		0x00000800
#define	PDB_PV		0x00001000
#define	PDB_PARANOIA	0x00002000
#define	PDB_WIRING	0x00004000
#define	PDB_PMAP	0x00008000
#define	PDB_STEAL	0x00010000
#define	PDB_PHYS	0x00020000
#define	PDB_POOL	0x00040000
int pmapdebug = 0
/*	| PDB_INIT */
/*	| PDB_FOLLOW */
/*	| PDB_VP */
/*	| PDB_PV */
/*	| PDB_ENTER */
/*	| PDB_REMOVE */
/*	| PDB_STEAL */
/*	| PDB_PROTECT */
/*	| PDB_PHYS */
	;
#else
#define	DPRINTF(l,s)	/* */
#endif

paddr_t physical_steal, physical_end;

int		pmap_hptsize = 16 * PAGE_SIZE;	/* patchable */
vaddr_t		pmap_hpt;

struct pmap	kernel_pmap_store;
int		hppa_sid_max = HPPA_SID_MAX;
struct pool	pmap_pmap_pool;
struct pool	pmap_pv_pool;
int		pmap_pvlowat = 252;
int 		pmap_initialized;

/* Protect page tables, reverse mappings and cache colors together. */
struct mutex pmap_mtx = MUTEX_INITIALIZER(IPL_VM);
struct pglist pmap_free_pages = TAILQ_HEAD_INITIALIZER(pmap_free_pages);
struct pv_entry *pmap_free_pvs;

struct pmap_copy_cpu {
	vaddr_t pc_va;
	volatile pt_entry_t *pc_pde;
	int pc_busy;
};
struct pmap_copy_cpu pmap_copy_cpu[MAXCPUS];
vaddr_t pmap_copy_end;

register_t pmap_tlb_enter(void);
void pmap_tlb_leave(register_t);
void pmap_page_remove_locked(struct vm_page *);
void pmap_remove_mapping(struct pmap *, volatile pt_entry_t *, vaddr_t);

u_int	hppa_prot[8];

#define	pmap_sid(pmap, va) \
	(((va & 0xc0000000) != 0xc0000000)? pmap->pmap_space : HPPA_SID_KERNEL)

static inline int
pmap_pvh_attrs(pt_entry_t pte)
{
	int attrs = 0;
	if (pte & PTE_PROT(TLB_DIRTY))
		attrs |= PG_PMAP_MOD;
	if ((pte & PTE_PROT(TLB_REFTRAP)) == 0)
		attrs |= PG_PMAP_REF;
	return attrs;
}

struct vm_page	*pmap_pagealloc(struct uvm_object *obj, voff_t off);

#ifdef DDB
void		 pmap_dump_table(pa_space_t space, vaddr_t sva);
void		 pmap_dump_pv(paddr_t pa);
#endif
int		 pmap_check_alias(struct vm_page *pg, vaddr_t va,
		    pt_entry_t pte);

#define	IS_IOPAGE(pa)	((pa) >= HPPA_IOBEGIN)

static inline void
pmap_lock(void)
{
	if (pmap_initialized)
		mtx_enter(&pmap_mtx);
}

static void
pmap_unlock(void)
{
	struct pglist pages;
	struct vm_page *pg;
	struct pv_entry *pv, *next;

	if (!pmap_initialized)
		return;
	TAILQ_INIT(&pages);
	TAILQ_CONCAT(&pages, &pmap_free_pages, pageq);
	pv = pmap_free_pvs;
	pmap_free_pvs = NULL;
	mtx_leave(&pmap_mtx);
	while ((pg = TAILQ_FIRST(&pages)) != NULL) {
		TAILQ_REMOVE(&pages, pg, pageq);
		uvm_pagefree(pg);
	}
	while (pv != NULL) {
		next = pv->pv_next;
		pool_put(&pmap_pv_pool, pv);
		pv = next;
	}
}

struct vm_page *
pmap_pagealloc(struct uvm_object *obj, voff_t off)
{
	struct vm_page *pg;

	if ((pg = uvm_pagealloc(obj, off, NULL,
	    UVM_PGA_USERESERVE | UVM_PGA_ZERO)) == NULL)
		printf("pmap_pagealloc fail\n");

	return (pg);
}

#if defined(USE_HPT) && !defined(MULTIPROCESSOR)
/*
 * This hash function is the one used by the hardware TLB walker on the 7100LC.
 */
static __inline struct vp_entry *
pmap_hash(struct pmap *pmap, vaddr_t va)
{
	return (struct vp_entry *)(pmap_hpt +
	    (((va >> 8) ^ (pmap->pm_space << 9)) & (pmap_hptsize - 1)));
}

static __inline u_int32_t
pmap_vtag(struct pmap *pmap, vaddr_t va)
{
	return (0x80000000 | (pmap->pm_space & 0xffff) |
	    ((va >> 1) & 0x7fff0000));
}
#endif

static __inline void
pmap_sdir_set(pa_space_t space, volatile u_int32_t *pd)
{
	volatile u_int32_t *vtop;
	register_t eiem;

	mfctl(CR_VTOP, vtop);
#ifdef PMAPDEBUG
	if (!vtop)
		panic("pmap_sdir_set: zero vtop");
#endif
	eiem = pmap_tlb_enter();
	vtop[space] = (u_int32_t)pd;
	pmap_tlb_leave(eiem);
}

static __inline u_int32_t *
pmap_sdir_get(pa_space_t space)
{
	u_int32_t *vtop;

	mfctl(CR_VTOP, vtop);
	return ((u_int32_t *)vtop[space]);
}

static __inline volatile pt_entry_t *
pmap_pde_get(volatile u_int32_t *pd, vaddr_t va)
{
	return ((pt_entry_t *)pd[va >> 22]);
}

static __inline void
pmap_pde_set(struct pmap *pm, vaddr_t va, paddr_t ptp)
{
	register_t eiem;

#ifdef PMAPDEBUG
	if (ptp & PGOFSET)
		panic("pmap_pde_set, unaligned ptp 0x%lx", ptp);
#endif
	DPRINTF(PDB_FOLLOW|PDB_VP,
	    ("pmap_pde_set(%p, 0x%lx, 0x%lx)\n", pm, va, ptp));

	eiem = pmap_tlb_enter();
	pm->pm_pdir[va >> 22] = ptp;
	pmap_tlb_leave(eiem);
}

static __inline pt_entry_t *
pmap_pde_alloc(struct pmap *pm, vaddr_t va, struct vm_page **pdep)
{
	struct vm_page *pg;
	volatile pt_entry_t *pde;
	paddr_t pa;

	DPRINTF(PDB_FOLLOW|PDB_VP,
	    ("pmap_pde_alloc(%p, 0x%lx, %p)\n", pm, va, pdep));

	pmap_unlock();
	pg = pmap_pagealloc(NULL, 0);
	pmap_lock();
	if (pg == NULL)
		return (NULL);
	pde = pmap_pde_get(pm->pm_pdir, va);
	if (pde) {
		TAILQ_INSERT_TAIL(&pmap_free_pages, pg, pageq);
		return (pt_entry_t *)pde;
	}

	uvm_pagerealloc(pg, &pm->pm_obj, va);
	pa = VM_PAGE_TO_PHYS(pg);

	DPRINTF(PDB_FOLLOW|PDB_VP, ("pmap_pde_alloc: pde %lx\n", pa));

	atomic_clearbits_int(&pg->pg_flags, PG_BUSY);
	pg->wire_count = 1;		/* no mappings yet */
	pmap_pde_set(pm, va, pa);
	pm->pm_stats.resident_count++;	/* count PTP as resident */
	pm->pm_ptphint = pg;
	if (pdep)
		*pdep = pg;
	return ((pt_entry_t *)pa);
}

static __inline struct vm_page *
pmap_pde_ptp(struct pmap *pm, volatile pt_entry_t *pde)
{
	paddr_t pa = (paddr_t)pde;

	DPRINTF(PDB_FOLLOW|PDB_PV, ("pmap_pde_ptp(%p, %p)\n", pm, pde));

	if (pm->pm_ptphint && VM_PAGE_TO_PHYS(pm->pm_ptphint) == pa)
		return (pm->pm_ptphint);

	DPRINTF(PDB_FOLLOW|PDB_PV, ("pmap_pde_ptp: lookup 0x%lx\n", pa));

	return (PHYS_TO_VM_PAGE(pa));
}

static __inline void
pmap_pde_release(struct pmap *pmap, vaddr_t va, struct vm_page *ptp)
{
	paddr_t pa;
	register_t eiem;

	DPRINTF(PDB_FOLLOW|PDB_PV,
	    ("pmap_pde_release(%p, 0x%lx, %p)\n", pmap, va, ptp));

	if (pmap != pmap_kernel() && --ptp->wire_count <= 1) {
		DPRINTF(PDB_FOLLOW|PDB_PV,
		    ("pmap_pde_release: disposing ptp %p\n", ptp));
		
		pmap_pde_set(pmap, va, 0);
		pmap->pm_stats.resident_count--;
		if (pmap->pm_ptphint == ptp)
			pmap->pm_ptphint = NULL;
		ptp->wire_count = 0;
#ifdef DIAGNOSTIC
		if (ptp->pg_flags & PG_BUSY)
			panic("pmap_pde_release: busy page table page");
#endif
		pa = VM_PAGE_TO_PHYS(ptp);
		pdcache(HPPA_SID_KERNEL, pa, PAGE_SIZE);
		eiem = pmap_tlb_enter();
		pdtlb(HPPA_SID_KERNEL, pa);
		pmap_tlb_leave(eiem);
		uvm_pagerealloc(ptp, NULL, 0);
		TAILQ_INSERT_TAIL(&pmap_free_pages, ptp, pageq);
	}
}

static __inline pt_entry_t
pmap_pte_get(volatile pt_entry_t *pde, vaddr_t va)
{
	return (pde[(va >> 12) & 0x3ff]);
}

/* Serialize PTE changes and TLB purges with the miss handlers. */
static pt_entry_t
pmap_pte_update(struct pmap *pm, volatile pt_entry_t *pde, vaddr_t va,
    pt_entry_t set, pt_entry_t clear)
{
	pt_entry_t old;
	register_t eiem;

	eiem = pmap_tlb_enter();
	old = pmap_pte_get(pde, va);
	pde[(va >> PAGE_SHIFT) & 0x3ff] = (old & ~clear) | set;
#if defined(USE_HPT) && !defined(MULTIPROCESSOR)
	if (pmap_hpt) {
		struct vp_entry *hpt = pmap_hash(pm, va);

		if (hpt->vp_tag == pmap_vtag(pm, va))
			hpt->vp_tag = 0xffff;
	}
#endif
	sync_caches();
	pdtlb(pm->pm_space, va);
	pitlb(pm->pm_space, va);
	pmap_tlb_leave(eiem);
	return old;
}

static pt_entry_t
pmap_pte_set(struct pmap *pm, volatile pt_entry_t *pde, vaddr_t va,
    pt_entry_t pte)
{
	return pmap_pte_update(pm, pde, va, pte, (pt_entry_t)-1);
}

/* Stop stores before flushing the old mapping's cache lines. */
static pt_entry_t
pmap_pte_flush(struct pmap *pm, volatile pt_entry_t *pde, vaddr_t va)
{
	pt_entry_t pte, clear;

	pte = pmap_pte_get(pde, va);
	clear = PTE_PROT(TLB_DIRTY);
	if (!(pte & PTE_PROT(TLB_GATEWAY)))
		clear |= PTE_PROT(TLB_WRITE);
	pte = pmap_pte_update(pm, pde, va, 0, clear);
	fdcache(pm->pm_space, va, PAGE_SIZE);
	if (pte & PTE_PROT(TLB_EXECUTE))
		ficache(pm->pm_space, va, PAGE_SIZE);
	return pte;
}

static pt_entry_t
pmap_pte_remove(struct pmap *pm, volatile pt_entry_t *pde, vaddr_t va)
{
	pt_entry_t pte, last;

	pte = pmap_pte_flush(pm, pde, va);
	last = pmap_pte_set(pm, pde, va, 0);
	pte |= last & PTE_PROT(TLB_DIRTY);
	if ((last & PTE_PROT(TLB_REFTRAP)) == 0)
		pte &= ~PTE_PROT(TLB_REFTRAP);
	return pte;
}

static __inline pt_entry_t
pmap_vp_find(struct pmap *pm, vaddr_t va)
{
	volatile pt_entry_t *pde;

	if (!(pde = pmap_pde_get(pm->pm_pdir, va)))
		return (0);

	return (pmap_pte_get(pde, va));
}

#ifdef DDB
void
pmap_dump_table(pa_space_t space, vaddr_t sva)
{
	pa_space_t sp;

	for (sp = 0; sp <= hppa_sid_max; sp++) {
		volatile pt_entry_t *pde;
		pt_entry_t pte;
		vaddr_t va, pdemask;
		u_int32_t *pd;

		if (((int)space >= 0 && sp != space) ||
		    !(pd = pmap_sdir_get(sp)))
			continue;

		for (pdemask = 1, va = sva ? sva : 0;
		    va < 0xfffff000; va += PAGE_SIZE) {
			if (pdemask != (va & PDE_MASK)) {
				pdemask = va & PDE_MASK;
				if (!(pde = pmap_pde_get(pd, va))) {
					va = pdemask + (~PDE_MASK + 1);
					va -= PAGE_SIZE;
					continue;
				}
				printf("%x:%8p:\n", sp, pde);
			}

			if (!(pte = pmap_pte_get(pde, va)))
				continue;

			printf("0x%08lx-0x%08x:%b\n", va, pte & ~PAGE_MASK,
			    TLB_PROT(pte & PAGE_MASK), TLB_BITS);
		}
	}
}

void
pmap_dump_pv(paddr_t pa)
{
	struct vm_page *pg;
	struct pv_entry *pve;

	pg = PHYS_TO_VM_PAGE(pa);
	if (pg != NULL) {
		for (pve = pg->mdpage.pvh_list; pve; pve = pve->pv_next)
			printf("%x:%lx\n", pve->pv_pmap->pm_space, pve->pv_va);
	}
}
#endif

int
pmap_check_alias(struct vm_page *pg, vaddr_t va, pt_entry_t pte)
{
	struct pv_entry *pve;
	pt_entry_t opte;
	int write, owrite;

	write = !(pte & PTE_PROT(TLB_GATEWAY)) &&
	    (pte & PTE_PROT(TLB_WRITE));
	for (pve = pg->mdpage.pvh_list; pve; pve = pve->pv_next) {
		opte = pmap_vp_find(pve->pv_pmap, pve->pv_va);
		owrite = !(opte & PTE_PROT(TLB_GATEWAY)) &&
		    (opte & PTE_PROT(TLB_WRITE));
		if ((va & HPPA_PGAOFF) != (pve->pv_va & HPPA_PGAOFF) &&
		    (write || owrite))
			return 1;
	}
	return 0;
}

static __inline struct pv_entry *
pmap_pv_alloc(void)
{
	struct pv_entry *pv;

	DPRINTF(PDB_FOLLOW|PDB_PV, ("pmap_pv_alloc()\n"));

	pv = pool_get(&pmap_pv_pool, PR_NOWAIT);

	DPRINTF(PDB_FOLLOW|PDB_PV, ("pmap_pv_alloc: %p\n", pv));

	return (pv);
}

static __inline void
pmap_pv_free(struct pv_entry *pv)
{
	pool_put(&pmap_pv_pool, pv);
}

static __inline void
pmap_pv_enter(struct vm_page *pg, struct pv_entry *pve, struct pmap *pm,
    vaddr_t va, struct vm_page *pdep)
{
	DPRINTF(PDB_FOLLOW|PDB_PV, ("pmap_pv_enter(%p, %p, %p, 0x%lx, %p)\n",
	    pg, pve, pm, va, pdep));
	pve->pv_pmap = pm;
	pve->pv_va = va;
	pve->pv_ptp = pdep;
	pve->pv_next = pg->mdpage.pvh_list;
	pg->mdpage.pvh_list = pve;
}

static __inline struct pv_entry *
pmap_pv_remove(struct vm_page *pg, struct pmap *pmap, vaddr_t va)
{
	struct pv_entry **pve, *pv;

	for (pv = *(pve = &pg->mdpage.pvh_list);
	    pv; pv = *(pve = &(*pve)->pv_next))
		if (pv->pv_pmap == pmap && pv->pv_va == va) {
			*pve = pv->pv_next;
			break;
		}
	return (pv);
}

void
pmap_bootstrap(vaddr_t vstart)
{
	extern int resvphysmem, etext, __rodata_end, __data_start;
	extern u_int *ie_mem;
	extern paddr_t hppa_vtop;
	vaddr_t va, addr = round_page(vstart), eaddr;
	vsize_t size;
	struct pmap *kpm;
	int i, npdes, nkpdes;

	DPRINTF(PDB_FOLLOW|PDB_INIT, ("pmap_bootstrap(0x%lx)\n", vstart));

	uvm_setpagesize();

	hppa_prot[PROT_NONE]  = TLB_AR_NA;
	hppa_prot[PROT_READ]  = TLB_AR_R;
	hppa_prot[PROT_WRITE] = TLB_AR_RW;
	hppa_prot[PROT_READ | PROT_WRITE] = TLB_AR_RW;
	hppa_prot[PROT_EXEC]  = TLB_AR_X;
	hppa_prot[PROT_READ | PROT_EXEC] = TLB_AR_RX;
	hppa_prot[PROT_WRITE | PROT_EXEC] = TLB_AR_RWX;
	hppa_prot[PROT_READ | PROT_WRITE | PROT_EXEC] = TLB_AR_RWX;

	/*
	 * Initialize kernel pmap
	 */
	kpm = &kernel_pmap_store;
	bzero(kpm, sizeof(*kpm));
	uvm_obj_init(&kpm->pm_obj, &pmap_pager, 1);
	kpm->pm_space = HPPA_SID_KERNEL;
	kpm->pm_pid = HPPA_PID_KERNEL;
	kpm->pm_pdir_pg = NULL;
	kpm->pm_pdir = (u_int32_t *)addr;
	bzero((void *)addr, PAGE_SIZE);
	fdcache(HPPA_SID_KERNEL, addr, PAGE_SIZE);
	addr += PAGE_SIZE;

	/*
	 * Allocate various tables and structures.
	 */

	mtctl(addr, CR_VTOP);
	hppa_vtop = addr;
	size = round_page((hppa_sid_max + 1) * 4);
	bzero((void *)addr, size);
	fdcache(HPPA_SID_KERNEL, addr, size);
	DPRINTF(PDB_INIT, ("vtop: 0x%lx @ 0x%lx\n", size, addr));
	addr += size;
	pmap_sdir_set(HPPA_SID_KERNEL, kpm->pm_pdir);

	ie_mem = (u_int *)addr;
	addr += 0x8000;

/* Hardware table walks cannot take the TLB lock. */
#if defined(USE_HPT) && !defined(MULTIPROCESSOR)
	if (pmap_hptsize) {
		struct vp_entry *hptp;
		int i, error;

		/* must be aligned to the size XXX */
		if (addr & (pmap_hptsize - 1))
			addr += pmap_hptsize;
		addr &= ~(pmap_hptsize - 1);

		bzero((void *)addr, pmap_hptsize);
		for (hptp = (struct vp_entry *)addr, i = pmap_hptsize / 16; i--;)
			hptp[i].vp_tag = 0xffff;
		pmap_hpt = addr;
		addr += pmap_hptsize;

		DPRINTF(PDB_INIT, ("hpt_table: 0x%x @ %p\n",
		    pmap_hptsize, addr));

		if ((error = (cpu_hpt_init)(pmap_hpt, pmap_hptsize)) < 0) {
			printf("WARNING: HPT init error %d -- DISABLED\n",
			    error);
			pmap_hpt = 0;
		} else
			DPRINTF(PDB_INIT,
			    ("HPT: installed for %d entries @ 0x%x\n",
			    pmap_hptsize / sizeof(struct vp_entry), addr));
	}
#endif

	/* XXX PCXS needs this inserted into an IBTLB */
	/*	and can block-map the whole phys w/ another */

	/*
	 * We use separate mappings for the first 4MB of kernel text
	 * and whetever is left to avoid the mapping to cover kernel
	 * data.
	 */
	for (va = 0; va < (vaddr_t)&etext; va += size) {
		size = (vaddr_t)&etext - va;
		if (size > 4 * 1024 * 1024)
			size = 4 * 1024 * 1024;

		if (btlb_insert(HPPA_SID_KERNEL, va, va, &size,
		    pmap_sid2pid(HPPA_SID_KERNEL) |
		    pmap_prot(pmap_kernel(), PROT_READ | PROT_EXEC)) < 0) {
			printf("WARNING: cannot block map kernel text\n");
			break;
		}
	}

	if (&__rodata_end < &__data_start) {
		physical_steal = (vaddr_t)&__rodata_end;
		physical_end = (vaddr_t)&__data_start;
		DPRINTF(PDB_INIT, ("physpool: 0x%lx @ 0x%lx\n",
		    physical_end - physical_steal, physical_steal));
	}

	/* kernel virtual is the last gig of the moohicans */
	nkpdes = physmem >> 14;	/* at least 16/gig for kmem */
	if (nkpdes < 4)
		nkpdes = 4;		/* ... but no less than four */
	nkpdes += MAXCPUS + 1;	/* copy windows and alignment */
	nkpdes += HPPA_IOLEN / PDE_SIZE; /* ... and io space too */
	npdes = nkpdes + (physmem + atop(PDE_SIZE) - 1) / atop(PDE_SIZE);

	/* map the pdes */
	for (va = 0; npdes--; va += PDE_SIZE, addr += PAGE_SIZE) {

		/* last nkpdes are for the kernel virtual */
		if (npdes == nkpdes - 1)
			va = SYSCALLGATE;
		if (npdes == HPPA_IOLEN / PDE_SIZE - 1)
			va = HPPA_IOBEGIN;
		/* now map the pde for the physmem */
		bzero((void *)addr, PAGE_SIZE);
		fdcache(HPPA_SID_KERNEL, addr, PAGE_SIZE);
		DPRINTF(PDB_INIT|PDB_VP,
		    ("pde premap 0x%lx 0x%lx\n", va, addr));
		pmap_pde_set(kpm, va, addr);
		kpm->pm_stats.resident_count++; /* count PTP as resident */
	}

	/* Each CPU has one page-table page covering every cache color. */
	va = (SYSCALLGATE + HPPA_PGALIAS) & ~HPPA_PGAOFF;
	for (i = 0; i < MAXCPUS; i++, va += HPPA_PGALIAS) {
		pmap_copy_cpu[i].pc_va = va;
		pmap_copy_cpu[i].pc_pde = pmap_pde_get(kpm->pm_pdir, va);
		KASSERT(pmap_copy_cpu[i].pc_pde != NULL);
	}
	pmap_copy_end = va;

	resvphysmem = atop(addr);
	eaddr = physmem - atop(round_page(MSGBUFSIZE));
	DPRINTF(PDB_INIT, ("physmem: 0x%x - 0x%lx\n", resvphysmem, eaddr));
	uvm_page_physload(0, eaddr, resvphysmem, eaddr, 0);

	/* TODO optimize/inline the kenter */
	for (va = 0; va < ptoa(physmem); va += PAGE_SIZE) {
		extern struct user *proc0paddr;
		vm_prot_t prot = PROT_READ | PROT_WRITE;

		if (va < (vaddr_t)&etext)
			prot = PROT_READ | PROT_EXEC;
		else if (va < (vaddr_t)&__rodata_end)
			prot = PROT_READ;
		else if (va == (vaddr_t)proc0paddr + USPACE)
			prot = PROT_NONE;

		pmap_kenter_pa(va, va, prot);
	}

	DPRINTF(PDB_INIT, ("bootstrap: mapped %p - 0x%lx\n", &etext, va));
}

void
pmap_init(void)
{
	DPRINTF(PDB_FOLLOW|PDB_INIT, ("pmap_init()\n"));

	pool_init(&pmap_pmap_pool, sizeof(struct pmap), 0, IPL_NONE, 0,
	    "pmappl", NULL);
	pool_init(&pmap_pv_pool, sizeof(struct pv_entry), 0, IPL_VM, 0,
	    "pmappv", NULL);
	pool_setlowat(&pmap_pv_pool, pmap_pvlowat);
	pool_sethiwat(&pmap_pv_pool, pmap_pvlowat * 32);

	pmap_initialized = 1;

	/*
	 * map SysCall gateways page once for everybody
	 * NB: we'll have to remap the phys memory
	 *     if we have any at SYSCALLGATE address (;
	 */
	{
		volatile pt_entry_t *pde;

		pmap_lock();
		if (!(pde = pmap_pde_get(pmap_kernel()->pm_pdir, SYSCALLGATE)) &&
		    !(pde = pmap_pde_alloc(pmap_kernel(), SYSCALLGATE, NULL)))
			panic("pmap_init: cannot allocate pde");

		pmap_pte_set(pmap_kernel(), pde, SYSCALLGATE,
		    (paddr_t)&gateway_page | PTE_PROT(TLB_GATE_PROT));
		pmap_unlock();
	}

	DPRINTF(PDB_FOLLOW|PDB_INIT, ("pmap_init(): done\n"));
}

void
pmap_virtual_space(vaddr_t *startp, vaddr_t *endp)
{
	*startp = pmap_copy_end;
	*endp = VM_MAX_KERNEL_ADDRESS;
}

struct pmap *
pmap_create(void)
{
	struct pmap *pmap;
	pa_space_t space;

	pmap = pool_get(&pmap_pmap_pool, PR_WAITOK);
	uvm_obj_init(&pmap->pm_obj, &pmap_pager, 1);
	if ((pmap->pm_pdir_pg = pmap_pagealloc(NULL, 0)) == NULL)
		panic("pmap_create: no pages");
	pmap->pm_ptphint = NULL;
	pmap->pm_pdir = (u_int32_t *)VM_PAGE_TO_PHYS(pmap->pm_pdir_pg);
	pmap->pm_stats.resident_count = 1;
	pmap->pm_stats.wired_count = 0;

	space = 1 + arc4random_uniform(hppa_sid_max);
	pmap_lock();
	while (pmap_sdir_get(space)) {
		if (++space > hppa_sid_max)
			space = 1;
	}
	pmap->pm_space = space;
	pmap->pm_pid = pmap_sid2pid(space);
	pmap_sdir_set(space, pmap->pm_pdir);
	pmap_unlock();
	return pmap;
}

void
pmap_destroy(struct pmap *pmap)
{
	paddr_t pa;
	register_t eiem;
	int refs;

	DPRINTF(PDB_FOLLOW|PDB_PMAP, ("pmap_destroy(%p)\n", pmap));

	refs = atomic_dec_int_nv(&pmap->pm_obj.uo_refs);
	if (refs > 0)
		return;

	pmap_lock();
	KASSERT(RBT_EMPTY(uvm_objtree, &pmap->pm_obj.memt));
	pmap_sdir_set(pmap->pm_space, 0);
	pmap_unlock();

	pa = VM_PAGE_TO_PHYS(pmap->pm_pdir_pg);
	pdcache(HPPA_SID_KERNEL, pa, PAGE_SIZE);
	eiem = pmap_tlb_enter();
	pdtlb(HPPA_SID_KERNEL, pa);
	pmap_tlb_leave(eiem);
	uvm_pagefree(pmap->pm_pdir_pg);

	pmap->pm_pdir_pg = NULL;
	pool_put(&pmap_pmap_pool, pmap);
}

/*
 * Add a reference to the specified pmap.
 */
void
pmap_reference(struct pmap *pmap)
{
	DPRINTF(PDB_FOLLOW|PDB_PMAP, ("pmap_reference(%p)\n", pmap));

	atomic_inc_int(&pmap->pm_obj.uo_refs);
}

int
pmap_enter(struct pmap *pmap, vaddr_t va, paddr_t pa, vm_prot_t prot, int flags)
{
	volatile pt_entry_t *pde;
	pt_entry_t old, pte;
	struct vm_page *pg, *ptp;
	struct pv_entry *pve = NULL, *pv;
	boolean_t wired = (flags & PMAP_WIRED) != 0;

	pmap_lock();
again:
	pg = pmap_initialized ? PHYS_TO_VM_PAGE(pa) : NULL;
	pv = NULL;
	if (pg != NULL) {
		for (pv = pg->mdpage.pvh_list; pv; pv = pv->pv_next) {
			if (pv->pv_pmap == pmap && pv->pv_va == va)
				break;
		}
	}
	if (pg != NULL && pv == NULL && pve == NULL) {
		pmap_unlock();
		pve = pmap_pv_alloc();
		pmap_lock();
		if (pve == NULL)
			goto nomem;
		goto again;
	}
	if (pg != NULL && pmap_check_alias(pg, va,
	    PTE_PROT(pmap_prot(pmap, prot)))) {
		pmap_page_remove_locked(pg);
		goto again;
	}

	pde = pmap_pde_get(pmap->pm_pdir, va);
	if (pde == NULL) {
		if (pmap_pde_alloc(pmap, va, NULL) == NULL)
			goto nomem;
		/* Allocation dropped the mapping lock. */
		goto again;
	}
	ptp = pmap == pmap_kernel() ? NULL : pmap_pde_ptp(pmap, pde);
	old = pmap_pte_get(pde, va);
	if (old != 0 && PTE_PAGE(old) == pa) {
		old = pmap_pte_flush(pmap, pde, va);
		if (pg != NULL)
			atomic_setbits_int(&pg->pg_flags, pmap_pvh_attrs(old));
		if (wired && !(old & PTE_PROT(TLB_WIRED)))
			pmap->pm_stats.wired_count++;
		else if (!wired && (old & PTE_PROT(TLB_WIRED)))
			pmap->pm_stats.wired_count--;
		if (pg != NULL) {
			for (pv = pg->mdpage.pvh_list; pv; pv = pv->pv_next) {
				if (pv->pv_pmap == pmap && pv->pv_va == va)
					break;
			}
			if (pv == NULL) {
				pmap_pv_enter(pg, pve, pmap, va, ptp);
				pve = NULL;
			}
		}
		pte = PTE_PROT(pmap_prot(pmap, prot)) |
		    (old & PTE_PROT(TLB_DIRTY | TLB_UNCACHABLE));
		if (wired)
			pte |= PTE_PROT(TLB_WIRED);
		if (prot & PROT_EXEC)
			ficache(pmap->pm_space, va, PAGE_SIZE);
		pmap_pte_update(pmap, pde, va, pte,
		    PTE_PROT(TLB_AR_MASK | TLB_WIRED));
		goto out;
	}

	/* Keep the table page until the replacement mapping is installed. */
	if (ptp != NULL)
		ptp->wire_count++;
	if (old != 0)
		pmap_remove_mapping(pmap, pde, va);
	if (pg != NULL) {
		pmap_pv_enter(pg, pve, pmap, va, ptp);
		pve = NULL;
	}
	pte = pa | PTE_PROT(pmap_prot(pmap, prot) | TLB_REFTRAP);
	if (IS_IOPAGE(pa))
		pte |= PTE_PROT(TLB_UNCACHABLE);
	if (wired) {
		pte |= PTE_PROT(TLB_WIRED);
		pmap->pm_stats.wired_count++;
	}
	pmap_pte_set(pmap, pde, va, pte);
	pmap->pm_stats.resident_count++;
	if (ptp != NULL) {
		ptp->wire_count++;
		pmap_pde_release(pmap, va, ptp);
	}
out:
	pmap_unlock();
	if (pve != NULL)
		pmap_pv_free(pve);
	return 0;
nomem:
	pmap_unlock();
	if (pve != NULL)
		pmap_pv_free(pve);
	if (flags & PMAP_CANFAIL)
		return ENOMEM;
	panic("pmap_enter: no memory");
}

void
pmap_remove_mapping(struct pmap *pmap, volatile pt_entry_t *pde, vaddr_t va)
{
	struct vm_page *pg, *ptp;
	struct pv_entry *pve;
	pt_entry_t pte;

	pte = pmap_pte_remove(pmap, pde, va);
	if (pte & PTE_PROT(TLB_WIRED))
		pmap->pm_stats.wired_count--;
	pmap->pm_stats.resident_count--;
	pg = pmap_initialized ? PHYS_TO_VM_PAGE(PTE_PAGE(pte)) : NULL;
	if (pg != NULL) {
		atomic_setbits_int(&pg->pg_flags, pmap_pvh_attrs(pte));
		pve = pmap_pv_remove(pg, pmap, va);
		if (pve != NULL) {
			pve->pv_next = pmap_free_pvs;
			pmap_free_pvs = pve;
		}
	}
	if (pmap != pmap_kernel()) {
		ptp = pmap_pde_ptp(pmap, pde);
		pmap_pde_release(pmap, va, ptp);
	}
}

void
pmap_remove(struct pmap *pmap, vaddr_t sva, vaddr_t eva)
{
	volatile pt_entry_t *pde;

	pmap_lock();
	for (; sva < eva; sva += PAGE_SIZE) {
		pde = pmap_pde_get(pmap->pm_pdir, sva);
		if (pde == NULL) {
			sva = (sva & PDE_MASK) + PDE_SIZE - PAGE_SIZE;
			continue;
		}
		if (pmap_pte_get(pde, sva) != 0)
			pmap_remove_mapping(pmap, pde, sva);
	}
	pmap_unlock();
}

void
pmap_page_write_protect(struct vm_page *pg)
{
	struct pv_entry *pve;
	volatile pt_entry_t *pde;
	pt_entry_t pte;
	int attrs = 0;

	pmap_lock();
	for (pve = pg->mdpage.pvh_list; pve; pve = pve->pv_next) {
		pde = pmap_pde_get(pve->pv_pmap->pm_pdir, pve->pv_va);
		pte = pmap_pte_get(pde, pve->pv_va);
		if (pte & PTE_PROT(TLB_GATEWAY))
			continue;
		if (pte & PTE_PROT(TLB_WRITE)) {
			pte = pmap_pte_flush(pve->pv_pmap, pde, pve->pv_va);
			pmap_pte_update(pve->pv_pmap, pde, pve->pv_va,
			    pte & PTE_PROT(TLB_DIRTY), PTE_PROT(TLB_WRITE));
		}
		attrs |= pmap_pvh_attrs(pte);
	}
	atomic_setbits_int(&pg->pg_flags, attrs);
	pmap_unlock();
}

void
pmap_write_protect(struct pmap *pmap, vaddr_t sva, vaddr_t eva, vm_prot_t prot)
{
	struct vm_page *pg;
	volatile pt_entry_t *pde;
	pt_entry_t pte, tlbprot;

	pmap_lock();
	for (sva = trunc_page(sva); sva < eva; sva += PAGE_SIZE) {
		pde = pmap_pde_get(pmap->pm_pdir, sva);
		if (pde == NULL) {
			sva = (sva & PDE_MASK) + PDE_SIZE - PAGE_SIZE;
			continue;
		}
		pte = pmap_pte_get(pde, sva);
		if (pte == 0)
			continue;
		tlbprot = PTE_PROT(pmap_prot(pmap, prot));
		if (!(tlbprot & PTE_PROT(TLB_GATEWAY)) &&
		    (!(pte & PTE_PROT(TLB_WRITE)) ||
		    (pte & PTE_PROT(TLB_GATEWAY))))
			tlbprot &= ~PTE_PROT(TLB_WRITE);
		if ((pte & PTE_PROT(TLB_AR_MASK)) == tlbprot)
			continue;
		pte = pmap_pte_flush(pmap, pde, sva);
		pg = PHYS_TO_VM_PAGE(PTE_PAGE(pte));
		if (pg != NULL)
			atomic_setbits_int(&pg->pg_flags, pmap_pvh_attrs(pte));
		if (prot & PROT_EXEC)
			ficache(pmap->pm_space, sva, PAGE_SIZE);
		pmap_pte_update(pmap, pde, sva,
		    tlbprot | (pte & PTE_PROT(TLB_DIRTY)),
		    PTE_PROT(TLB_AR_MASK));
	}
	pmap_unlock();
}

void
pmap_page_remove_locked(struct vm_page *pg)
{
	struct pv_entry *pve;
	volatile pt_entry_t *pde;

	while ((pve = pg->mdpage.pvh_list) != NULL) {
		pde = pmap_pde_get(pve->pv_pmap->pm_pdir, pve->pv_va);
		pmap_remove_mapping(pve->pv_pmap, pde, pve->pv_va);
	}
}

void
pmap_page_remove(struct vm_page *pg)
{
	pmap_lock();
	pmap_page_remove_locked(pg);
	pmap_unlock();
}

void
pmap_unwire(struct pmap *pmap, vaddr_t va)
{
	volatile pt_entry_t *pde;
	pt_entry_t pte = 0;

	pmap_lock();
	pde = pmap_pde_get(pmap->pm_pdir, va);
	if (pde != NULL) {
		pte = pmap_pte_update(pmap, pde, va, 0, PTE_PROT(TLB_WIRED));
		if (pte & PTE_PROT(TLB_WIRED))
			pmap->pm_stats.wired_count--;
	}
	pmap_unlock();
	KASSERT(pte != 0);
}

boolean_t
pmap_changebit(struct vm_page *pg, u_int set, u_int clear)
{
	struct pv_entry *pve;
	volatile pt_entry_t *pde;
	pt_entry_t pte;
	u_int attrs = 0, bits = 0, res;

	if (clear & PTE_PROT(TLB_DIRTY))
		bits |= PG_PMAP_MOD;
	if (set & PTE_PROT(TLB_REFTRAP))
		bits |= PG_PMAP_REF;
	pmap_lock();
	res = atomic_load_int(&pg->pg_flags) & bits;
	atomic_clearbits_int(&pg->pg_flags, bits);
	for (pve = pg->mdpage.pvh_list; pve; pve = pve->pv_next) {
		pde = pmap_pde_get(pve->pv_pmap->pm_pdir, pve->pv_va);
		if (clear & PTE_PROT(TLB_DIRTY)) {
			pte = pmap_pte_flush(pve->pv_pmap, pde, pve->pv_va);
			pmap_pte_update(pve->pv_pmap, pde, pve->pv_va,
			    set | (pte & PTE_PROT(TLB_WRITE)), clear);
		} else
			pte = pmap_pte_update(pve->pv_pmap, pde,
			    pve->pv_va, set, clear);
		res |= pmap_pvh_attrs(pte) & bits;
		attrs |= pmap_pvh_attrs((pte & ~clear) | set);
	}
	atomic_setbits_int(&pg->pg_flags, attrs);
	pmap_unlock();
	return res != 0;
}

boolean_t
pmap_testbit(struct vm_page *pg, int bit)
{
	struct pv_entry *pve;
	pt_entry_t pte;
	boolean_t ret;

	DPRINTF(PDB_FOLLOW|PDB_BITS, ("pmap_testbit(%p, %x)\n", pg, bit));

	pmap_lock();
	for (pve = pg->mdpage.pvh_list; !(pg->pg_flags & bit) && pve;
	    pve = pve->pv_next) {
		pte = pmap_vp_find(pve->pv_pmap, pve->pv_va);
		atomic_setbits_int(&pg->pg_flags, pmap_pvh_attrs(pte));
	}
	ret = ((pg->pg_flags & bit) != 0);
	pmap_unlock();
	return ret;
}

boolean_t
pmap_extract(struct pmap *pmap, vaddr_t va, paddr_t *pap)
{
	pt_entry_t pte;

	DPRINTF(PDB_FOLLOW|PDB_EXTRACT, ("pmap_extract(%p, %lx)\n", pmap, va));

	pmap_lock();
	pte = pmap_vp_find(pmap, va);
	pmap_unlock();

	if (pte) {
		if (pap)
			*pap = (pte & ~PGOFSET) | (va & PGOFSET);
		return (TRUE);
	}

	return (FALSE);
}

void
pmap_activate(struct proc *p)
{
	struct pmap *pmap = p->p_vmspace->vm_map.pmap;
	struct pcb *pcb = &p->p_addr->u_pcb;

	pcb->pcb_space = pmap->pm_space;
}

void
pmap_deactivate(struct proc *p)
{

}

void
pmap_zero_page(struct vm_page *pg)
{
	paddr_t pa = VM_PAGE_TO_PHYS(pg);
	register_t eiem;

	KASSERT(pg->mdpage.pvh_list == NULL);
	bzero((void *)pa, PAGE_SIZE);
	fdcache(HPPA_SID_KERNEL, pa, PAGE_SIZE);
	eiem = pmap_tlb_enter();
	pdtlb(HPPA_SID_KERNEL, pa);
	pmap_tlb_leave(eiem);
}

void
pmap_copy_page(struct vm_page *srcpg, struct vm_page *dstpg)
{
	paddr_t dpa = VM_PAGE_TO_PHYS(dstpg);
	register_t eiem;
	size_t done;
	int error;

	KASSERT(dstpg->mdpage.pvh_list == NULL);
	error = pmap_copy_pages(&srcpg, 1, 0, (void *)dpa, PAGE_SIZE, 0,
	    &done);
	if (error != 0 || done != PAGE_SIZE)
		panic("pmap_copy_page: incomplete copy");
	fdcache(HPPA_SID_KERNEL, dpa, PAGE_SIZE);
	eiem = pmap_tlb_enter();
	pdtlb(HPPA_SID_KERNEL, dpa);
	pmap_tlb_leave(eiem);
}

/*
 * The mapping lock keeps the selected cache color stable during each copy.
 * Read-only slots can coexist with writable mappings of the same color.
 * A destination has no other mappings. Remove the slot and finish its cache
 * and TLB flushes before releasing the lock, including after a copy fault.
 */
int
pmap_copy_pages(struct vm_page **pages, u_int npages, vsize_t off,
    void *buffer, vsize_t len, int flags, size_t *done)
{
	struct cpu_info *ci;
	struct pmap_copy_cpu *pc;
	struct vm_page *pg;
	struct pv_entry *pve;
	vaddr_t addr = (vaddr_t)buffer, va;
	vsize_t pos, piece;
	pt_entry_t pte;
	u_int i;
	int error = 0, s;

	if (done == NULL)
		return EINVAL;
	*done = 0;
	if ((flags & ~(PMAP_COPY_TO_PAGE | PMAP_COPY_USER)) != 0 ||
	    pages == NULL || npages == 0 || npages > PMAP_COPY_MAXPAGES ||
	    off >= PAGE_SIZE || len > (vsize_t)npages * PAGE_SIZE - off ||
	    (buffer == NULL && flags == 0))
		return EINVAL;
	if (len == 0)
		return 0;
	if (flags & PMAP_COPY_USER) {
		if (addr >= VM_MAXUSER_ADDRESS || curproc == NULL)
			return EFAULT;
	} else if (buffer != NULL && len > (vaddr_t)-1 - addr)
		return EINVAL;

	npages = atop(round_page(off + len));
	for (i = 0; i < npages; i++) {
		if (pages[i] == NULL)
			return EINVAL;
	}

	s = splvm();
	ci = curcpu();
	pc = &pmap_copy_cpu[cpu_number()];
	if (pc->pc_busy) {
		splx(s);
		return EBUSY;
	}
	pc->pc_busy = 1;
	if (flags & PMAP_COPY_USER)
		ci->ci_inatomic++;

	while (*done < len) {
		pos = off + *done;
		piece = MIN(len - *done, PAGE_SIZE - (pos & PAGE_MASK));
		if (flags & PMAP_COPY_USER) {
			if (addr >= VM_MAXUSER_ADDRESS) {
				error = EFAULT;
				break;
			}
			piece = MIN(piece, PAGE_SIZE - (addr & PAGE_MASK));
			piece = MIN(piece, VM_MAXUSER_ADDRESS - addr);
			if (!mtx_enter_try(&pmap_mtx)) {
				error = EBUSY;
				break;
			}
		} else
			mtx_enter(&pmap_mtx);

		pg = pages[atop(pos)];
		pve = pg->mdpage.pvh_list;
		va = pc->pc_va + ((pve ? pve->pv_va : VM_PAGE_TO_PHYS(pg)) &
		    (HPPA_PGAOFF & ~PAGE_MASK));
		pte = VM_PAGE_TO_PHYS(pg) | PTE_PROT(TLB_AR_R | TLB_REFTRAP);
		if (flags & PMAP_COPY_TO_PAGE) {
			KASSERT(pve == NULL && pg->wire_count == 0);
			KASSERT(pg->pg_flags & PG_BUSY);
			pte |= PTE_PROT(TLB_WRITE | TLB_DIRTY);
		}
		KASSERT(pmap_pte_get(pc->pc_pde, va) == 0);
		pmap_pte_set(pmap_kernel(), pc->pc_pde, va, pte);
		va += pos & PAGE_MASK;
		if (flags & PMAP_COPY_USER) {
			if (flags & PMAP_COPY_TO_PAGE)
				error = copyin((void *)addr, (void *)va, piece);
			else
				error = copyout((void *)va, (void *)addr, piece);
		} else if (flags & PMAP_COPY_TO_PAGE) {
			if (buffer == NULL)
				memset((void *)va, 0, piece);
			else
				memcpy((void *)va, (void *)addr, piece);
		} else
			memcpy((void *)addr, (void *)va, piece);

		pmap_pte_remove(pmap_kernel(), pc->pc_pde, trunc_page(va));
		mtx_leave(&pmap_mtx);
		if (error != 0)
			break;
		*done += piece;
		if (buffer != NULL || (flags & PMAP_COPY_USER))
			addr += piece;
	}

	if (flags & PMAP_COPY_USER)
		ci->ci_inatomic--;
	pc->pc_busy = 0;
	splx(s);
	return error;
}

void
pmap_kenter_pa(vaddr_t va, paddr_t pa, vm_prot_t prot)
{
	volatile pt_entry_t *pde;
	pt_entry_t pte;

	pmap_lock();
	pde = pmap_pde_get(pmap_kernel()->pm_pdir, va);
	if (pde == NULL)
		pde = pmap_pde_alloc(pmap_kernel(), va, NULL);
	if (pde == NULL)
		panic("pmap_kenter_pa: cannot allocate pde");
	if (pmap_pte_get(pde, va) != 0)
		pmap_remove_mapping(pmap_kernel(), pde, va);
	pte = pa | PTE_PROT(TLB_WIRED | TLB_REFTRAP |
	    pmap_prot(pmap_kernel(), prot));
	if (IS_IOPAGE(pa))
		pte |= PTE_PROT(TLB_UNCACHABLE);
	pmap_pte_set(pmap_kernel(), pde, va, pte);
	pmap_kernel()->pm_stats.wired_count++;
	pmap_kernel()->pm_stats.resident_count++;
	pmap_unlock();
}

void
pmap_kremove(vaddr_t va, vsize_t size)
{
	KASSERT(va >= ptoa(physmem));
	pmap_remove(pmap_kernel(), va, va + size);
}

void
pmap_proc_iflush(struct process *pr, vaddr_t va, vsize_t len)
{
	pmap_t pmap = vm_map_pmap(&pr->ps_vmspace->vm_map);
	vsize_t piece;

	while (len != 0) {
		piece = MIN(len, PAGE_SIZE - (va & PAGE_MASK));
		pmap_lock();
		fdcache(pmap->pm_space, va, piece);
		sync_caches();
		ficache(pmap->pm_space, va, piece);
		sync_caches();
		pmap_unlock();
		va += piece;
		len -= piece;
	}
}

struct vm_page *
pmap_unmap_direct(vaddr_t va)
{
	register_t eiem;

	fdcache(HPPA_SID_KERNEL, va, PAGE_SIZE);
	eiem = pmap_tlb_enter();
	pdtlb(HPPA_SID_KERNEL, va);
	pmap_tlb_leave(eiem);
	return (PHYS_TO_VM_PAGE(va));
}
