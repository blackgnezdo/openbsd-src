/*
 * model.h: models shared by the uncache_range_* targets.  Included by each
 * harness after the kernel files, and before uvmsched.h's users run.
 *
 * What it models (all of it is harness code, none is kernel code):
 *
 * The pages of ONE uvn: NPG pages, at offsets 0 and PAGE_SIZE, in the
 * arrays pgs[] (the page, or NULL if not resident) and pg* (ghost state
 * that the kernel keeps in pmap or on disk):
 *	pgmod[i]    the hardware modified bit of page i (pmap_is_modified)
 *	pgmapped[i] some pmap maps page i (cleared by pmap_page_protect NONE)
 *	pgver[i]    ghost: version of the data the page holds (references/
 *	            persistence.md): 1 = what the disk held before the write,
 *	            2 = what the buffer cache holds after it
 *	blk_new[i]  ghost: the buffer cache holds the written data (version
 *	            2) for the bytes of page i that the write covers
 * uvm_pagelookup is the real function's contract over those arrays
 * (NULL for an offset that is not page aligned, as the page tree has
 * no such key, and outside the arrays).  An object has
 * no other pages: RBT is never walked.
 *
 * uvm_pagefree follows uvm_pageclean (uvm_page.c:908-958): the object is
 * write locked, "all valid mappings of pg are gone", a page still on a
 * paging queue is dequeued under the page queue lock (so a caller that
 * holds that lock recurses: mtx_enter asserts), flags are cleared, and
 * the page is freed with CBMC's free, so a later access is a pointer
 * check failure.  When free_idle_check is set (targets P1, P2, P3) it also
 * asserts what uvn_free_clean promises: the page is not busy, is clean,
 * is not wired and is not modified.
 *
 * pmap_is_modified asserts that the page is no longer mapped: while it is
 * mapped the modified bit can be set at any moment by a store through the
 * mapping, so the value read is not final (uvn_free_clean's comment
 * "unmap it first, so that the modified bit is final").
 *
 * Atomic bit operations: x86_atomic_setbits_u32 and clearbits are inline
 * asm that CBMC ignores; the replace file maps them to model_setbits and
 * model_clearbits.  uvmsched.h does the same for the counters.
 */
#define NPG		2

static struct vm_page *pgs[NPG];
static int pgmod[NPG], pgmapped[NPG], pgver[NPG], blk_new[NPG];
static int free_idle_check;
static int saw_busy_lookup;	/* R's uvm_pagelookup returned a busy page */
static int nfreed;
static int mapped_clear_calls;

struct uvm uvm;
struct rwlock netlock;
/* UPC tree: no uvm.pageqlock / uvm_lock_pageq; a ghost queue lock stands in */
struct mutex uvm_pq;
#define uvm_lock_pageq()	mtx_enter(&uvm_pq)
#define uvm_unlock_pageq()	mtx_leave(&uvm_pq)

#undef free
void free(void *);		/* CBMC's, with the double-free check */
#define free(p, ...) free(p)

/* replace: x86_atomic_setbits_u32:model_setbits etc. */
void
model_setbits(volatile u_int32_t *p, u_int32_t bits)
{
	*p |= bits;
}

void
model_clearbits(volatile u_int32_t *p, u_int32_t bits)
{
	*p &= ~bits;
}

int
rw_lock_held(struct rwlock *rwl)
{
	return rwl->rwl_owner != 0;
}

int
rw_write_held(struct rwlock *rwl)
{
	return rwl->rwl_owner == (in_env ? 2 : 1);
}

static int
pgindex(struct vm_page *pg)
{
	int i = pg->offset >> PAGE_SHIFT;

	__CPROVER_assert(i >= 0 && i < NPG && pgs[i] == pg,
	    "harness: page is one of the object's pages");
	return i;
}

struct vm_page *
uvm_pagelookup(struct uvm_object *uobj, voff_t off)
{
	__CPROVER_assert(rw_lock_held(uobj->vmobjlock),
	    "uvm_pagelookup: object locked");
	if ((off & PAGE_MASK) != 0)
		return NULL;		/* the tree has no page at such a key */
	if (off < 0 || off >= (voff_t)NPG * PAGE_SIZE)
		return NULL;
	if (!in_env && pgs[off >> PAGE_SHIFT] != NULL &&
	    (pgs[off >> PAGE_SHIFT]->pg_flags & PG_BUSY) != 0)
		saw_busy_lookup = 1;
	return pgs[off >> PAGE_SHIFT];
}

/* uvm_page.c:1281: uvm_pagedequeue, the part that matters here */
void
uvm_pagedequeue(struct vm_page *pg)
{
	MUTEX_ASSERT_LOCKED(&uvm_pq);
	KASSERT(pg->wire_count == 0);
	atomic_clearbits_int(&pg->pg_flags, PQ_ACTIVE | PQ_INACTIVE);
}

int
uvm_pagefree(struct vm_page *pg)
{
	int i = pgindex(pg);

	__CPROVER_assert(rw_write_held(pg->uobject->vmobjlock),
	    "uvm_pageclean: object write locked");
	__CPROVER_assert(!pgmapped[i],
	    "uvm_pageclean: all valid mappings of the page are gone");
	if (free_idle_check) {
		__CPROVER_assert((pg->pg_flags & PG_BUSY) == 0,
		    "freed page is not busy");
		__CPROVER_assert((pg->pg_flags & PG_CLEAN) != 0,
		    "freed page is clean");
		__CPROVER_assert(pg->wire_count == 0,
		    "freed page is not wired");
		__CPROVER_assert(!pgmod[i],
		    "freed page is not modified");
	}
	if (pg->pg_flags & (PQ_ACTIVE | PQ_INACTIVE)) {
		uvm_lock_pageq();	/* recursion if the caller holds it */
		uvm_pagedequeue(pg);
		uvm_unlock_pageq();
	}
	pgs[i] = NULL;
	nfreed++;
	free(pg);
	return 0;
}

void
pmap_page_protect(struct vm_page *pg, vm_prot_t prot)
{
	int i = pgindex(pg);

	if (prot == PROT_NONE)
		pgmapped[i] = 0;
}

int
pmap_test_attrs(struct vm_page *pg, unsigned bits)
{
	int i = pgindex(pg);

	__CPROVER_assert(!pgmapped[i],
	    "pmap_is_modified: page is unmapped, the modified bit is final");
	return pgmod[i];
}

/*
 * Page allocation and the pager's kernel mapping, for targets that run
 * uvn_get/uvn_io.  uvm_pagealloc is uvm_pagealloc_pg (uvm_page.c:689-718)
 * plus the flags of a page from the allocator: PG_BUSY|PG_FAKE, and
 * PG_CLEAN (uvm_page.c:821).  Its data version is 0 (not read yet).
 * uvm_pagermapin always finds kernel address space: the outcome "pager
 * map full, uvn_io returns VM_PAGER_AGAIN" is not modelled.
 * uvm_pageactivate is uvm_page.c:1260-1275 without the queues.
 */
struct vm_page *
uvm_pagealloc(struct uvm_object *obj, voff_t off, struct vm_anon *anon,
    int flags)
{
	int i = off >> PAGE_SHIFT;
	struct vm_page *pg;

	__CPROVER_assert(rw_write_held(obj->vmobjlock),
	    "uvm_pagealloc: object write locked");
	__CPROVER_assert((off & PAGE_MASK) == 0 && i >= 0 && i < NPG &&
	    pgs[i] == NULL, "harness: page slot is free");
	pg = CBMC_NEW(struct vm_page);
	pg->uobject = obj;
	pg->offset = off;
	pg->pg_flags = PG_BUSY | PG_FAKE | PG_CLEAN;
	pgs[i] = pg;
	pgmapped[i] = 0;
	pgmod[i] = 0;
	pgver[i] = 0;
	return pg;
}

vaddr_t
uvm_pagermapin(struct vm_page **pps, int npages, int flags)
{
	return 0x1000;
}

void
uvm_pagermapout(vaddr_t kva, int npages)
{
}

void
uvm_pageactivate(struct vm_page *pg)
{
	if (pg->wire_count > 0)
		return;
	uvm_lock_pageq();
	uvm_pagedequeue(pg);
	atomic_setbits_int(&pg->pg_flags, PQ_ACTIVE);
	uvm_unlock_pageq();
}

int
pmap_clear_attrs(struct vm_page *pg, unsigned long bits)
{
	int i = pgindex(pg);

	pgmod[i] = 0;
	return 0;
}

/*
 * curcpu() is &cpu_info_primary, a pointer into cpu_info_full_primary
 * (amd64/include/cpu.h:275, 323); the object is defined elsewhere in the
 * kernel.  A target that evaluates curproc (uvn_io: uio_procp = curproc)
 * needs it to exist: ci_curproc is NULL, nobody dereferences it.
 */
struct cpu_info_full { char pad[4 * 4096]; };
struct cpu_info_full cpu_info_full_primary;
