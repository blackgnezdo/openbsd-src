/*
 * upc/ioseq_read: the v_ioseq seqlock that lets a warm read(2) copy
 * resident pages without v_iolock (vfs_vnops.c, "lockless atomic reads"
 * in the UPC notes).
 *
 * Real code: vn_read_user() (the optimistic copy, its two v_ioseq
 * checks, the fallback under the shared v_iolock and its reuse of the
 * optimistic prefix), vn_reader_register/unregister, vn_cached_size,
 * vnode_uvm, vn_read_attrflags, vn_mark_access, vn_io_advance,
 * vn_readahead_begin/limit/error (with no file: they do nothing),
 * vn_io_leave, and on the writer's side vn_ioseq_begin/vn_ioseq_end.
 *
 * Threads (CBMC's own threads, all sequentially consistent
 * interleavings of their shared accesses):
 *   R (main): one read(2) of COUNT bytes at OFF through vn_read_user.
 *   W: NW writes, each one a v_iolock writer section as vn_io_lock and
 *      vn_io_leave bracket it: take v_iolock exclusive, vn_ioseq_begin,
 *      store the new file size (as two 32-bit halves, low then high, as
 *      a 32-bit machine stores an off_t) and the new contents of both
 *      pages (one store per page), vn_ioseq_end, drop v_iolock.  Write
 *      k leaves every page holding k and the size SZ[k].  That covers
 *      write(2) in place, extension and truncation: under UPC every
 *      store to u_size is made with v_iolock held exclusive (read, not
 *      proved: uvm_vnp_setsize, uvm_pc_append_finish,
 *      uvm_pc_window_initialize_grow assert VN_IO_ASSERT_EXCLUSIVE;
 *      ffs_reload and the truncate and resize paths take vn_io_enter).
 *
 * Models (harness, replace file):
 *   uvm_pc_read_resident: copies a prefix of the requested pages, one
 *     load per page, into the user buffer UB[] and advances the uio as
 *     uvm_pc_copy_uio does; returns EAGAIN when it copied nothing (a
 *     miss), else 0 (a later miss or a fault ends the copy early with
 *     progress, as the real function does), or EIO (a copy error).
 *     It does not look at u_size: the real fast path does not either,
 *     it trusts the caller's EOF.
 *   vn_read_dispatch: the locked miss path; copies the rest up to EOF.
 *   vn_io_read_enter: waits until no writer holds v_iolock, then holds
 *     it shared; rwq_exit drops it.  W's exclusive entry waits for no
 *     writer and no shared holder.
 *   atomics: CBMC atomic sections.
 *
 * Properties:
 *   P1 every page R returns (any part of) holds the same write's data
 *      ("torn read");
 *   P2 that write k is one that was the file's current contents at some
 *      instant during the call: between the writes completed when R
 *      started and those completed when R returned ("stale read");
 *   P3 R returns exactly the bytes write k's size allows, min(COUNT,
 *      SZ[k] - OFF) and none past EOF, also on a short or failed copy
 *      only a prefix of that ("size not of the same write");
 *   P1-P3 are checked as one: some k in the interval matches all three.
 *   plus every KASSERT on the path (seqlock parity, reader counts).
 *
 * Inputs: v_ioseq starts at any even value or saturated (ULONG_MAX), so
 * the saturation paths of vn_ioseq_begin/end are covered; each size is
 * one of 0, P/2, 1.5P, 2P, 2^32 + P/2 (the last differs from the others
 * in both halves, so a torn load is a size no write had); R reads at
 * 0, P/2 or P, up to two pages; NOATIME either way.
 *
 * Mutants (vfs_vnops.c, CBMC_OVERRIDE_DIR), each must fail P1-P3:
 *   mutant_norecheck  success return without the v_ioseq recheck
 *   mutant_oddok      optimistic path taken with an odd sample
 *   mutant_prefix     fallback reuses the optimistic prefix unchecked
 *   mutant_noend      vn_ioseq_end restores the pre-write value
 *   mutant_eofcheck   no recheck between the EOF load and the copy:
 *                     NOT detected.  The final recheck alone keeps
 *                     P1-P3; the early check only stops a copy sized by
 *                     a torn EOF, which matters for which pages the real
 *                     uvm_pc_read_resident claims past EOF, not for what
 *                     R returns.  The model does not represent that.
 *
 * Not covered: one reader, one writer, NW = 2 writes, two pages;
 * sequential consistency only (the membars are preemption points, not
 * fences: weak memory is not checked); stores through shared mappings
 * (they do not change v_ioseq, by design); LOGICAL (nfs) files and the
 * v_attrseq check; uvm_pc_read_resident's SMR lookup and frame claims
 * (modelled); vn_io_lock itself (modelled by the two waits); vnode
 * reuse (v_ioseq kept across it, vfs_subr.c, by reading).
 */
#define UPC 1

#include <sys/types.h>
#include <sys/atomic.h>

/*
 * Preemption points.  CBMC's own threads cannot be used here (its
 * symbolic execution gives up on shared pointers: "pointer handling for
 * concurrency is unsound"), so W is a state machine that h_preempt()
 * runs for any number of steps.  Every READ_ONCE, every membar, every
 * atomic operation and every page load in the models is a point.  On
 * R's path through vn_read_user each plain load of shared state (u_size
 * in vn_cached_size) sits between two such points, so this explores
 * every sequentially consistent interleaving of R's shared accesses
 * with W's steps; each W step is one store (or vn_ioseq_begin/end, whose
 * load of v_ioseq only W changes).
 */
static void h_preempt(void);
static void w_step(void);
#undef READ_ONCE
#define READ_ONCE(x) ({							\
	h_preempt();							\
	*(volatile typeof(x) *)&(x);					\
})
#undef membar_producer
#undef membar_consumer
#define membar_producer()	h_preempt()
#define membar_consumer()	h_preempt()

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <machine/cpu.h>

/* One CPU structure the reader's curproc lives in. */
struct cpu_info h_cpu0;
#undef curcpu
#define curcpu()	(&h_cpu0)

#include "vfs_vnops.c"
#include "cbmc_harness.h"

#define NPG	2		/* pages of the file the model has */
#define NW	2		/* writes by W */
#define P	PAGE_SIZE

static struct vnode V;
static struct uvm_vnode U;
static struct vops OPS;
static struct proc RP;

/* File contents: one word per page. */
static volatile u_long PG[NPG];
/* What R copied out, per page; UB_NONE if nothing. */
#define UB_NONE	0xdeadUL
static u_long UB[NPG];

/* Write k's size, k = 0 the initial one. */
static off_t SZ[NW + 1];

/* Ghost state. */
static volatile int w_inside;		/* W holds v_iolock exclusive */
static volatile int r_shared;		/* R holds v_iolock shared */
static volatile int done;		/* writes whose stores are all made */

static off_t OFF;
static size_t COUNT;

static off_t
pick_size(void)
{
	switch (nondet_uint() % 5) {
	case 0:	return 0;
	case 1:	return P / 2;
	case 2:	return P + P / 2;
	case 3:	return 2 * P;
	default: return ((off_t)1 << 32) + P / 2;
	}
}

unsigned int
h_atomic_cas_uint(volatile unsigned int *p, unsigned int e, unsigned int n)
{
	unsigned int o;

	h_preempt();
	o = *p;
	if (o == e)
		*p = n;
	return o;
}

unsigned long
h_atomic_sub_int_nv(volatile unsigned int *p, unsigned int v)
{
	unsigned int r;

	h_preempt();
	r = *p - v;
	*p = r;
	return r;
}

void
h_atomic_setbits_u32(volatile u_int32_t *p, u_int32_t bits)
{
	h_preempt();
	*p |= bits;
}

/* Only W's v_ioseq calls ask, and only W holds v_iolock exclusive. */
int
h_rw_write_held(struct rwlock *rwl)
{
	return rwl == &V.v_iolock && w_inside;
}

int
h_one(void)
{
	return 1;
}

int
h_vn_io_read_enter(struct vnode *vp, int locked, struct ucred *cred,
    int sleepflags, struct vn_io_guard *guard)
{
	memset(guard, 0, sizeof(*guard));
	h_preempt();
	/* Sleep until W leaves v_iolock: W runs until it does. */
	while (w_inside)
		w_step();
	r_shared = 1;
	guard->ug_vp = vp;
	guard->ug_ops = READ_ONCE(vp->v_op);
	guard->ug_proc = curproc;
	guard->ug_acquired = 1;
	guard->ug_shared = 1;
	guard->ug_read = 1;
	return 0;
}

void
h_rwq_exit(struct rwlock *rwl)
{
	__CPROVER_assert(rwl == &V.v_iolock && r_shared,
	    "harness: R drops a shared v_iolock it holds");
	r_shared = 0;
}

/* Copy whole model pages [first, last] of uio's range, as uvm_pc_copy_uio. */
static void
h_copy(struct uio *uio, size_t n)
{
	off_t o = uio->uio_offset;
	size_t step;

	while (n > 0) {
		int pg = o / P;

		__CPROVER_assert(pg >= 0 && pg < NPG, "harness: copy in model");
		h_preempt();
		UB[pg] = PG[pg];
		step = MIN(n, (size_t)(P - (o % P)));
		uio->uio_iov->iov_base = (char *)uio->uio_iov->iov_base + step;
		uio->uio_iov->iov_len -= step;
		uio->uio_resid -= step;
		uio->uio_offset += step;
		o += step;
		n -= step;
	}
}

int
h_read_resident(struct vnode *vp, struct uio *uio, size_t len, off_t size)
{
	size_t n, first;
	int fault;

	if (len == 0 || len > uio->uio_resid)
		return EINVAL;
	if (size < 0 || len > (u_int64_t)size ||
	    uio->uio_offset > size - (off_t)len)
		return EAGAIN;
	/* How much is resident and copies: a prefix, ending on a page. */
	first = P - (uio->uio_offset % P);
	switch (nondet_uint() % 3) {
	case 0:	n = 0; break;
	case 1:	n = MIN(len, first); break;
	default: n = len; break;
	}
	fault = nondet_bool();
	h_copy(uio, n);
	if (n == 0)
		return EAGAIN;
	if (n < len && fault && nondet_bool())
		return EIO;
	return 0;
}

int
h_read_dispatch(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, struct vn_read_context *context)
{
	off_t size = U.u_size;
	size_t n;

	__CPROVER_assert(r_shared && !w_inside,
	    "harness: miss path without the shared v_iolock");
	if (uio->uio_offset >= size)
		return 0;
	n = MIN(uio->uio_resid, (size_t)(size - uio->uio_offset));
	h_copy(uio, n);
	return 0;
}

/*
 * W's steps.  Write k: enter (v_iolock exclusive, only while R does not
 * hold it shared), vn_ioseq_begin, low half of u_size, high half, page
 * 0, page 1, vn_ioseq_end, leave.
 */
#define W_STEPS	8
static int w_pc;		/* next step, over all writes */
static int w_running;		/* no preemption inside W's own steps */

static void
w_step_at(int i)
{
	volatile u_int32_t *half = (volatile u_int32_t *)&U.u_size;
	int k = 1 + i / W_STEPS;
	off_t sz = SZ[k];

	w_running = 1;
	switch (i % W_STEPS) {
	case 0:
		if (r_shared) {		/* waits for R */
			w_running = 0;
			return;
		}
		w_inside = 1;
		WRITE_ONCE(V.v_ioproc, &RP + 1);	/* another thread */
		break;
	case 1:
		vn_ioseq_begin(&V);
		break;
	case 2:
		half[0] = (u_int32_t)sz;		/* little endian */
		break;
	case 3:
		half[1] = (u_int32_t)((u_int64_t)sz >> 32);
		break;
	case 4:
		PG[0] = k;
		break;
	case 5:
		PG[1] = k;
		done = k;	/* all of write k's stores are made */
		break;
	case 6:
		vn_ioseq_end(&V);
		break;
	case 7:
		WRITE_ONCE(V.v_ioproc, NULL);
		w_inside = 0;
		break;
	}
	w_pc = i + 1;
	w_running = 0;
}

/* One step of W (R sleeps on v_iolock). */
static void
w_step(void)
{
	int i;

	for (i = 0; i < NW * W_STEPS; i++)
		if (w_pc == i) {
			w_step_at(i);
			return;
		}
}

/*
 * W runs any number of steps (stopping where it must wait for R).  The
 * loop is unrolled with a constant i, so each step's body is its own
 * straight-line code.
 */
static void
h_preempt(void)
{
	int i, target;

	if (w_running)
		return;
	target = nondet_int();
	for (i = 0; i < NW * W_STEPS; i++)
		if (w_pc == i && i < target)
			w_step_at(i);
}

int
main(void)
{
	struct uio uio;
	struct iovec iov;
	char ubuf;		/* never dereferenced: copies are modelled */
	int error, k, i, d0, d1, ok;
	size_t got, want;
	u_long seq0;

	for (k = 0; k <= NW; k++)
		SZ[k] = pick_size();

	/* A vnode of an ffs file whose object is in the page cache. */
	V.v_type = VREG;
	V.v_op = &OPS;
	OPS.vop_pageio_mode = VNODE_PAGEIO_PHYSICAL;
	V.v_attrflags = VATTR_READ | (nondet_bool() ? VATTR_NOATIME : 0);
	V.v_uvm = &U;
	U.u_vnode = &V;
	U.u_flags = UVM_VNODE_VALID | UVM_VNODE_CANPERSIST | UVM_VNODE_PC;
	U.u_size = SZ[0];
	/* Any even start, also next to saturation. */
	seq0 = nondet_ulong();
	__CPROVER_assume((seq0 & 1) == 0 || seq0 == ULONG_MAX);
	V.v_ioseq = seq0;
	for (i = 0; i < NPG; i++) {
		PG[i] = 0;
		UB[i] = UB_NONE;
	}
	RP.p_p = NULL;
	LIST_INIT(&RP.p_vnio_guards);
	h_cpu0.ci_curproc = &RP;

	/* R reads at a page boundary or inside page 0, up to two pages. */
	switch (nondet_uint() % 3) {
	case 0:	OFF = 0; break;
	case 1:	OFF = P / 2; break;
	default: OFF = P; break;
	}
	COUNT = (nondet_bool() ? P : 2 * P) - (OFF % P);
	if (OFF + COUNT > NPG * P)
		COUNT = NPG * P - OFF;
	iov.iov_base = &ubuf;
	iov.iov_len = COUNT;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = OFF;
	uio.uio_resid = COUNT;
	uio.uio_segflg = UIO_USERSPACE;
	uio.uio_rw = UIO_READ;
	uio.uio_procp = &RP;

	d0 = done;
	error = vn_read_user(&V, &uio, 0, NOCRED, PCATCH, NULL);
	d1 = done;

	__CPROVER_assert(!r_shared, "harness: R left v_iolock held");
	__CPROVER_assert(V.v_ioreaders == 0,
	    "R left its reader registration");

	got = COUNT - uio.uio_resid;
	__CPROVER_assert(uio.uio_offset == OFF + (off_t)got,
	    "offset and residual disagree");
	ok = 0;
	for (k = 0; k <= NW; k++) {
		if (k < d0 || k > d1)
			continue;
		want = SZ[k] <= OFF ? 0 : MIN(COUNT, (size_t)(SZ[k] - OFF));
		if (error == 0 ? got != want : got > want)
			continue;
		for (i = 0; i < NPG; i++) {
			off_t lo = (off_t)i * P, hi = lo + P;

			if (got > 0 && lo < OFF + (off_t)got && hi > OFF &&
			    UB[i] != k)
				break;
		}
		if (i == NPG)
			ok = 1;
	}
	__CPROVER_assert(ok,
	    "P1-P3: read returned data or a size no single write had "
	    "while the read ran");
	return 0;
}
