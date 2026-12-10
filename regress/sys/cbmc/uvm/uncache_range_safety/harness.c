/*
 * P1: safety of uvm_vnp_uncache_range() and uvn_free_clean() (commit
 * b6e22099b).  Needs the fixed sys/uvm/uvm_vnode.c and uvm_vnode.h, so it
 * runs only with CBMC_OVERRIDE_DIR=<dir holding them>; on the tree the
 * functions do not exist and nothing is checked (README of the target).
 *
 * One uvn (struct uvm_vnode on a struct vnode), NPG = 2 pages at offsets
 * 0 and PAGE_SIZE (model.h), every page resident or not, with arbitrary
 * busy, clean, wired, queue, modified and mapped state.  Real code:
 * uvm_vnp_uncache_range, uvm_vnp_uncache, uvn_free_clean.  Models: the
 * page layer (model.h), vref, VOP_UNLOCK, vn_lock (they log an event) and
 * uvn_detach (replace: logs, checks that the object lock is not held,
 * drops the reference; the kill of the uvn is not run).  The target does
 * not call uvm_vnp_uncache_range with a lock held, as no caller does (ffs_write holds
 * the vnode lock, not the object lock).
 *
 * Phase 1, len == 0 behaves as the old uvm_vnp_uncache (the equivalence
 * claim of the commit): the same arbitrary state is built three times
 * and the tree's function (old_uncache.inc, a verbatim copy, see
 * check_copy.sh), uvm_vnp_uncache and uvm_vnp_uncache_range(vp, off, 0)
 * are run on it, each from a fresh copy; the return value, u_flags,
 * uo_refs, the event log and the state of every page must be equal.  off
 * is arbitrary.
 *
 * Phase 2, uvm_vnp_uncache_range(vp, off, len) on the same kind of state,
 * with 0 <= off < 3 pages and 0 <= len <= 2 pages (so that the range
 * can run past the last page and start in the middle of one).  Expected,
 * from the commit message ("free clean, idle (not busy, not wired, not
 * modified) pages of the written range when the uvn is in use"):
 *   - uvn valid, not blocked, in use (refs > 0), len > 0: page i is freed
 *     iff it overlaps [off, off+len) and it is clean, not busy, not wired,
 *     and its modified bit is clear.  A page in the range that is clean,
 *     not busy, not wired and modified is kept and is no longer clean.
 *     Every other page keeps its flags; a page that was not unmapped by
 *     uvn_free_clean keeps its mappings.
 *   - every other case: no page is touched (len == 0, refs == 0, not
 *     valid, blocked, no uvn).
 *   - what uvm_pagefree is given (model.h): idle, clean, unwired,
 *     unmodified, unmapped, off the paging queue, object locked.
 *   - lock held assertions: the real KASSERT in uvn_free_clean, and the
 *     page queue lock held where uvm_pagedequeue asserts it.
 *   - no use after free: a freed page is CBMC heap memory; the checker
 *     reports any later access, also by the harness.
 *   - the object lock is not held when uvn_detach is called, and is free
 *     on return.
 *
 * Not covered: more than NPG pages (the loop of uvn_free_clean is
 * unwound 4 times, a range of more than 3 page slots is outside the
 * bound), real uvn_detach/uvn_flush/uvn_get (other targets), concurrency
 * (uncache_pagein), pages of other objects, the page daemon, the
 * refs == 0 branch beyond the call sequence (the kill of the uvn is
 * not run), a pmap that sets the modified bit on a page that is
 * not mapped.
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
#include "vnode.h"		/* staged copy: the override dir's (declares uvm_vnp_uncache_range) */
#include <uvm/uvm.h>
#include "uvm_vnode.h"		/* staged copy: the override dir's header */
#include "uvm_vnode.c"

#define ENV_NTHR	0
#define ENV_FINISH	1
static int env_enabled(int t) { return 0; }
static void env_step(int t) { }
static int env_done(int t) { return 1; }
#include "uvmsched.h"
#include "model.h"

#include "old_uncache.inc"

/* event log: what the function did to the world outside the uvn */
#define E_VREF		1
#define E_UNLOCK	2
#define E_VNLOCK	3
#define E_DETACH	4
static int log_n, log_ev[8];

static void
logev(int e)
{
	__CPROVER_assert(log_n < 8, "harness: event log has room");
	log_ev[log_n++] = e;
}

void
vref(struct vnode *vp)
{
	logev(E_VREF);
}

int
VOP_UNLOCK(struct vnode *vp)
{
	logev(E_UNLOCK);
	return 0;
}

int
vn_lock(struct vnode *vp, int flags)
{
	logev(E_VNLOCK);
	return 0;
}

/* replace: uvn_detach:model_uvn_detach */
void
model_uvn_detach(struct uvm_object *uobj)
{
	logev(E_DETACH);
	__CPROVER_assert(uobj->vmobjlock->rwl_owner == 0,
	    "uvn_detach: object lock not held by the caller");
	__CPROVER_assert(uobj->uo_refs > 0, "uvn_detach: has a reference");
	uobj->uo_refs--;
}

/* ---- the world ---- */

static struct vnode vp;
static struct uvm_vnode uvn;
static struct rwlock vmobjlock;

struct seed {
	int vsel;			/* 0 valid, 1 +persist, 2 invalid,
					   3 dying, 4 no uvn */
	unsigned refs;
	int res[NPG], busy[NPG], clean[NPG], wire[NPG], q[NPG], mod[NPG],
	    mapped[NPG];
};

static void
seed_make(struct seed *s)
{
	int i;

	s->vsel = nondet_uint() % 5;
	s->refs = nondet_uint() % 3;
	for (i = 0; i < NPG; i++) {
		s->res[i] = nondet_uint() & 1;
		s->busy[i] = nondet_uint() & 1;
		s->clean[i] = nondet_uint() & 1;
		s->wire[i] = nondet_uint() & 1;
		/* a wired page is on no paging queue (uvm_pagewire) */
		s->q[i] = s->wire[i] ? 0 : nondet_uint() % 3;
		s->mod[i] = nondet_uint() & 1;
		s->mapped[i] = nondet_uint() & 1;
	}
}

static void
world_build(const struct seed *s)
{
	int i;

	memset(&vp, 0, sizeof(vp));
	memset(&uvn, 0, sizeof(uvn));
	memset(&vmobjlock, 0, sizeof(vmobjlock));
	memset(&uvm, 0, sizeof(uvm));
	log_n = 0;
	nfreed = 0;
	uvn.u_obj.vmobjlock = &vmobjlock;
	uvn.u_vnode = &vp;
	uvn.u_obj.uo_refs = s->refs;
	switch (s->vsel) {
	case 0:
		uvn.u_flags = UVM_VNODE_VALID;
		break;
	case 1:
		uvn.u_flags = UVM_VNODE_VALID | UVM_VNODE_CANPERSIST;
		break;
	case 2:
		uvn.u_flags = 0;
		break;
	case 3:
		uvn.u_flags = UVM_VNODE_VALID | UVM_VNODE_DYING;
		break;
	}
	vp.v_uvm = s->vsel == 4 ? NULL : &uvn;
	for (i = 0; i < NPG; i++) {
		pgs[i] = NULL;
		pgmod[i] = s->mod[i];
		pgmapped[i] = s->mapped[i];
		if (!s->res[i])
			continue;
		pgs[i] = CBMC_NEW(struct vm_page);
		pgs[i]->uobject = &uvn.u_obj;
		pgs[i]->offset = (voff_t)i * PAGE_SIZE;
		pgs[i]->pg_flags = (s->busy[i] ? PG_BUSY : 0) |
		    (s->clean[i] ? PG_CLEAN : 0) |
		    (s->q[i] == 1 ? PQ_ACTIVE : 0) |
		    (s->q[i] == 2 ? PQ_INACTIVE : 0);
		pgs[i]->wire_count = s->wire[i];
	}
}

struct snap {
	int ret, u_flags, refs, n, ev[8];
	int res[NPG];
	unsigned flags[NPG];
	int wire[NPG], mod[NPG], mapped[NPG];
};

static void
snap_take(struct snap *p, int ret)
{
	int i;

	p->ret = ret;
	p->u_flags = uvn.u_flags;
	p->refs = uvn.u_obj.uo_refs;
	p->n = log_n;
	for (i = 0; i < 8; i++)
		p->ev[i] = i < log_n ? log_ev[i] : 0;
	for (i = 0; i < NPG; i++) {
		p->res[i] = pgs[i] != NULL;
		p->flags[i] = pgs[i] ? pgs[i]->pg_flags : 0;
		p->wire[i] = pgs[i] ? pgs[i]->wire_count : 0;
		p->mod[i] = pgmod[i];
		p->mapped[i] = pgmapped[i];
	}
}

static void
snap_equal(const struct snap *a, const struct snap *b, const char *what)
{
	int i;

	__CPROVER_assert(a->ret == b->ret, "equiv: same return value");
	__CPROVER_assert(a->u_flags == b->u_flags, "equiv: same u_flags");
	__CPROVER_assert(a->refs == b->refs, "equiv: same uo_refs");
	__CPROVER_assert(a->n == b->n, "equiv: same number of events");
	for (i = 0; i < 8; i++)
		__CPROVER_assert(a->ev[i] == b->ev[i],
		    "equiv: same sequence of events");
	for (i = 0; i < NPG; i++) {
		__CPROVER_assert(a->res[i] == b->res[i],
		    "equiv: same pages resident");
		__CPROVER_assert(a->flags[i] == b->flags[i],
		    "equiv: same page flags");
		__CPROVER_assert(a->wire[i] == b->wire[i],
		    "equiv: same wire counts");
		__CPROVER_assert(a->mod[i] == b->mod[i] &&
		    a->mapped[i] == b->mapped[i], "equiv: same pmap state");
	}
}

#define IN_RANGE(i, off, len)						\
	((voff_t)(i) * PAGE_SIZE < (off) + (len) &&			\
	    ((voff_t)(i) + 1) * PAGE_SIZE > (off))

int
main(void)
{
	struct seed s;
	struct snap a, b, c;
	int i, ret, inuse;
	off_t off, len;
	unsigned pre_flags[NPG];
	struct vm_page *pre[NPG];

	free_idle_check = 1;

	/* phase 1: len == 0 is the old uvm_vnp_uncache */
	seed_make(&s);
	off = nondet_long();
	world_build(&s);
	ret = old_uvm_vnp_uncache(&vp);
	snap_take(&a, ret);
	world_build(&s);
	ret = uvm_vnp_uncache(&vp);
	snap_take(&b, ret);
	world_build(&s);
	ret = uvm_vnp_uncache_range(&vp, off, 0);
	snap_take(&c, ret);
	snap_equal(&a, &b, "uvm_vnp_uncache");
	snap_equal(&a, &c, "uvm_vnp_uncache_range(len 0)");

	/* phase 2: the freeing */
	seed_make(&s);
	off = nondet_uint() % (3 * PAGE_SIZE);
	len = nondet_uint() % (2 * PAGE_SIZE + 1);
	world_build(&s);
	for (i = 0; i < NPG; i++) {
		pre[i] = pgs[i];
		pre_flags[i] = pgs[i] ? pgs[i]->pg_flags : 0;
	}
	inuse = s.vsel < 2 && s.refs > 0 && len > 0;
	ret = uvm_vnp_uncache_range(&vp, off, len);
	__CPROVER_assert(vmobjlock.rwl_owner == 0,
	    "object lock released on return");
	__CPROVER_assert(uvm.pageqlock.mtx_owner == 0,
	    "page queue lock released on return");
	for (i = 0; i < NPG; i++) {
		int elig, rng;

		if (!s.res[i]) {
			__CPROVER_assert(pgs[i] == NULL,
			    "no page appears");
			continue;
		}
		rng = IN_RANGE(i, off, len);
		elig = s.clean[i] && !s.busy[i] && !s.wire[i] && !s.mod[i];
		if (inuse && rng && elig) {
			__CPROVER_assert(pgs[i] == NULL,
			    "free: every clean idle page of the range is freed");
			continue;
		}
		/* kept: nothing but the clean bit of a modified page changes */
		__CPROVER_assert(pgs[i] == pre[i],
		    "free: a page is freed only if clean, idle, unwired, unmodified and in the range");
		if (pgs[i] == NULL)
			continue;
		__CPROVER_assert(pgs[i]->wire_count == s.wire[i],
		    "kept page: wire count unchanged");
		if (inuse && rng && s.clean[i] && !s.busy[i] && !s.wire[i] &&
		    s.mod[i]) {
			__CPROVER_assert((pgs[i]->pg_flags & PG_CLEAN) == 0,
			    "free: a modified page is marked dirty");
			__CPROVER_assert(!pgmapped[i],
			    "free: a modified page was unmapped first");
			__CPROVER_assert((pgs[i]->pg_flags & ~PG_CLEAN) ==
			    (pre_flags[i] & ~PG_CLEAN),
			    "kept modified page: other flags unchanged");
		} else {
			__CPROVER_assert(pgs[i]->pg_flags == pre_flags[i],
			    "kept page: flags unchanged");
			__CPROVER_assert(pgmapped[i] == s.mapped[i],
			    "kept page: mappings untouched");
		}
		__CPROVER_assert(pgmod[i] == s.mod[i],
		    "kept page: modified bit untouched");
	}
	if (!inuse)
		__CPROVER_assert(nfreed == 0, "no page freed outside the case");
	__CPROVER_assert(ret == !(s.vsel < 2 && s.refs > 0),
	    "return value: FALSE iff the uvn is valid and in use");
	return 0;
}
