/*
 * P2: after ffs_write's uncache and buffer cache write, no page of the uvn
 * in the written range still holds the data from before the write, except
 * a page that is busy, wired, dirty or modified (commit b6e22099b).
 *
 * Real code: ffs_write (ufs/ffs/ffs_vnops.c, included: the patched file
 * under CBMC_OVERRIDE_DIR, the tree's otherwise), and through it
 * uvm_vnp_uncache_range (patched) or uvm_vnp_uncache (tree), uvn_free_clean.
 * Everything else is a model: ../uncache_range_safety/ffsmodel.h for the
 * buffer cache and the file system, model.h for the pages, vref, VOP_UNLOCK,
 * vn_lock below, and uvn_detach (replace).  See those files for what each
 * model does and does not do.  A single call of ffs_write, one block.
 *
 * The write: off0 = nondet in [0, 8192), n0 = 1 + nondet in
 * [0, 8192 - off0): one iteration of ffs_write's loop, inside the file
 * (no extension).  The uvn is valid and not blocked, with uo_refs in
 * {0, 1, 2} and CANPERSIST arbitrary; each of the NPG = 2 pages is
 * resident or not with arbitrary busy, clean, wired, queue, modified and
 * mapped state.  Every resident page holds the pre-write version (1).
 *
 * Properties (each its own assertion text):
 *   P2 before: at the moment uiomove copies the new bytes into the buffer,
 *      no page overlapping [off0, off0 + n0) is resident unless it is in
 *      the exception set E.
 *   P2 after: when ffs_write returns, the same holds, and no resident page
 *      overlapping the range holds version 1 unless it is in E.
 *   E (exact) = busy, or wired, or not PG_CLEAN, or its modified bit is set.
 *      "Dirty" is "not PG_CLEAN or modified": uvn_free_clean turns a clean
 *      page with the modified bit into a not-clean one, so the two
 *      coincide after the call.
 *   P2 kept: with the uvn in use (refs > 0), a page of E, and a page that
 *      does not overlap the range, is still resident afterwards (nothing
 *      outside the exception set is freed, nothing outside the range is
 *      touched): this is what makes E exact in both directions.
 *   P2 uvn_detach: when the uvn is not in use (refs == 0, the uvn persists)
 *      uvm_vnp_uncache kills it: the model of uvn_detach drops every page
 *      that is not busy and not wired (uvn_flush with PGO_FREE: dirty pages
 *      are written back first; checked by reading, README of the target).
 *   buffer: the written bytes were released into the buffer cache.
 *
 * The exception set is where the commit leaves stale data: a dirty page
 * keeps the old bytes for the later msync to write over the new data;
 * a busy page may be one a pagein reads before the write and installs
 * after (target uncache_range_pagein).
 *
 * Not covered: more than one block or page-aligned multi-page ranges
 * beyond 2 pages, a write that extends the file, bsize other than 2
 * pages, more than one uvn, concurrency (uncache_range_pagein), the
 * kill of the uvn itself (uvn_detach is a model), the vnode lock dropped
 * by uvm_vnp_uncache while it kills the uvn (VOP_UNLOCK is a model),
 * a page with PG_FAKE or PG_RELEASED, uvm_vnp_setsize.
 */
#include "cbmc_harness.h"

#include <sys/mutex.h>
#undef MUTEX_ASSERT_LOCKED
#define MUTEX_ASSERT_LOCKED(mtx)					\
	__CPROVER_assert((mtx)->mtx_owner != 0, "MUTEX_ASSERT_LOCKED")

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include "vnode.h"		/* staged: the override dir's, with the prototype */
#include "ffs_vnops.c"
#include <uvm/uvm.h>
#include "uvm_vnode.h"		/* staged copy: the override dir's header */
#include "uvm_vnode.c"

#define ENV_NTHR	0
#define ENV_FINISH	1
static int env_enabled(int t) { return 0; }
static void env_step(int t) { }
static int env_done(int t) { return 1; }
#include "../uncache_range_safety/uvmsched.h"
#include "../uncache_range_safety/model.h"
#include "../uncache_range_safety/ffsmodel.h"

static struct uvm_vnode uvn;
static struct rwlock vmobjlock;
static int refs0, exc0[NPG], res0[NPG];

#define OVERLAP(i)							\
	((voff_t)(i) * PAGE_SIZE < off0 + (voff_t)n0 &&			\
	    ((voff_t)(i) + 1) * PAGE_SIZE > off0)

static int
in_E(int i)
{
	return (pgs[i]->pg_flags & PG_BUSY) != 0 || pgs[i]->wire_count != 0 ||
	    (pgs[i]->pg_flags & PG_CLEAN) == 0 || pgmod[i];
}

/* the state of the world around uvm_vnp_uncache's kill of the uvn */
void
vref(struct vnode *vp)
{
}

int
VOP_UNLOCK(struct vnode *vp)
{
	return 0;
}

int
vn_lock(struct vnode *vp, int flags)
{
	return 0;
}

/* replace: uvn_detach:model_uvn_detach */
void
model_uvn_detach(struct uvm_object *uobj)
{
	int i, saved = free_idle_check;

	__CPROVER_assert(uobj->vmobjlock->rwl_owner == 0,
	    "uvn_detach: object lock not held by the caller");
	__CPROVER_assert(uobj->uo_refs == 1, "uvn_detach: our reference");
	uobj->uo_refs = 0;
	/* uvn_flush(PGO_CLEANIT|PGO_FREE|PGO_ALLPAGES): all but busy/wired */
	rw_enter(uobj->vmobjlock, RW_WRITE);
	free_idle_check = 0;
	for (i = 0; i < NPG; i++)
		if (pgs[i] != NULL && (pgs[i]->pg_flags & PG_BUSY) == 0 &&
		    pgs[i]->wire_count == 0) {
			pgmapped[i] = 0;
			uvm_pagefree(pgs[i]);
		}
	free_idle_check = saved;
	rw_exit(uobj->vmobjlock);
}

/* the check at the moment the buffer's bytes change */
static int
uiomove_hook(off_t lo, size_t n)
{
	int i;

	for (i = 0; i < NPG; i++) {
		if (pgs[i] == NULL || !OVERLAP(i))
			continue;
		__CPROVER_assert(in_E(i),
		    "P2 before: no clean idle page of the range survives the uncache");
	}
	return 0;
}

int
main(void)
{
	int i, ret;
	unsigned vsel;

	free_idle_check = 1;
	off0 = nondet_uint() % 8192;
	n0 = 1 + nondet_uint() % (8192 - off0);
	ffs_setup(off0, n0);

	refs0 = nondet_uint() % 3;
	vsel = nondet_uint() & 1;
	uvn.u_obj.vmobjlock = &vmobjlock;
	uvn.u_vnode = &fvp;
	uvn.u_obj.uo_refs = refs0;
	uvn.u_flags = UVM_VNODE_VALID | (vsel ? UVM_VNODE_CANPERSIST : 0);
	uvn.u_size = 2 * PAGE_SIZE;
	fvp.v_uvm = &uvn;
	for (i = 0; i < NPG; i++) {
		int wire = nondet_uint() & 1;

		pgs[i] = NULL;
		pgmod[i] = nondet_uint() & 1;
		pgmapped[i] = nondet_uint() & 1;
		pgver[i] = 1;
		blk_new[i] = 0;
		res0[i] = nondet_uint() & 1;
		if (!res0[i])
			continue;
		pgs[i] = CBMC_NEW(struct vm_page);
		pgs[i]->uobject = &uvn.u_obj;
		pgs[i]->offset = (voff_t)i * PAGE_SIZE;
		pgs[i]->wire_count = wire;
		pgs[i]->pg_flags = ((nondet_uint() & 1) ? PG_BUSY : 0) |
		    ((nondet_uint() & 1) ? PG_CLEAN : 0);
		if (!wire) {
			unsigned q = nondet_uint() % 3;

			pgs[i]->pg_flags |= q == 1 ? PQ_ACTIVE :
			    q == 2 ? PQ_INACTIVE : 0;
		}
		exc0[i] = in_E(i);
	}

	ret = ffs_write(&fap);

	__CPROVER_assert(ret == 0, "harness: the write succeeds");
	__CPROVER_assert(buf_released == 1 && wr_lo == off0 &&
	    wr_hi == off0 + (off_t)n0,
	    "buffer: the written bytes were released into the buffer cache");
	for (i = 0; i < NPG; i++) {
		if (OVERLAP(i)) {
			__CPROVER_assert(blk_new[i], "harness: ghost of the buffer");
			if (pgs[i] != NULL)
				__CPROVER_assert(pgver[i] == 2 || in_E(i),
				    "P2 after: no resident page of the range holds pre-write data except E");
		}
		if (refs0 > 0 && res0[i] && (exc0[i] || !OVERLAP(i)))
			__CPROVER_assert(pgs[i] != NULL,
			    "P2 kept: a page of E or outside the range stays");
	}
	return 0;
}
