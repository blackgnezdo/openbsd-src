/*
 * S3: deadlock freedom and lock order of the uvn_flush that uvn_detach now
 * calls with the object lock and the kernel lock held.  R is munmap's
 * uvn_detach (real code, with the real uvn_put and uvn_io below the
 * flush's model, model.h): R is the thread that waits, so its waits are
 * the real ones: the vnode lock (uvn_io's vn_lock, after it has dropped the
 * object lock), the buffer of the block (VOP_WRITE's bread), a busy page
 * (uvm_pagewait).  Each wait is lwsched.h's R_WAIT: R gives up the kernel
 * lock and the other threads run; if none can, "deadlock".  Every blocking
 * acquisition asserts a lock order (ranks: sync lock 1 < vnode lock 2 <
 * buffer 3 < object lock 4; ws_vn_lock, ws_VOP_WRITE, ws_uvm_pagewait,
 * lw_rw_take).
 *
 * Environment: SY is uvm_vnp_sync, a copy of its statements (step 2, then
 * step 3 with the real uvn_flush model and the real uvn_detach for its
 * drop), holding uvn_sync_lock across its steps; W is write(2): vnode lock
 * and buffer, then uvm_vnp_uncache_range (uvm_vnp_uncache on the tree),
 * then the data into the buffer.  R's first action is the store through
 * M's mapping (the page is dirty), then the munmap.
 *
 * Properties: no assertion fails (lock order, "R waits for X and nobody can
 * release it", env steps never block), every thread finishes (a stuck or
 * bound-exhausted run is its own assertion), nothing is held at the end,
 * S1b (a page is never freed holding data the buffer lacks), and the
 * ghost-invariants of S2 (ws_inv).  Not S1a: W is not ordered after R here,
 * so a write(2) between the store and the munmap is allowed, and the dirty
 * page then overwrites it at munmap (NO_STALE_ASSERT, a pre-existing property
 * of mmap against write(2) that no commit here claims to change).
 *
 * Not covered: one uvn, one page; the kernel lock held by write(2) is
 * released at every env step boundary (more schedules); outside holders of
 * the object lock (LW_CONTEND) are only the inert U2 (not used here);
 * vget and pagermapin never fail; the step bodies SY and W are copies.
 */
#define NO_STALE_ASSERT	1
#define IO_SLEEP	2
#define ENV_NTHR	2
#define ENV_KINDS	{ K_SY, K_W }
#define ENV_FINISH	8
#define ENV_BURST	1
#define R_WAITN		7
static int env_enabled(int);
static void env_step(int);
static int env_done(int);
#include "model.h"

int
main(void)
{
	int fin;

	env_off = 1;
	ws_init(1, 0, 0);
	m_store();
	/*
	 * Either thread may already be part way when munmap starts:
	 * Sy has queued the uvn (took its reference), W holds the vnode
	 * lock.  Their first steps are kernel-lock-free single steps.
	 */
	if (nondet_int())
		env_do_at(0, 0);
	if (nondet_int())
		env_do_at(1, 0);
	env_off = 0;

	uvn_detach(&U.u_obj);		/* munmap: not a locked syscall */
	m_fin = 1;

	fin = env_finish();
	__CPROVER_assert(!stuck && fin != ENV_STUCK,
	    "deadlock: threads stuck after munmap returned");
	__CPROVER_assert(fin == ENV_ALLDONE, "harness: ENV_FINISH bounds the run");
	__CPROVER_assert(kl_depth == 0 && vn_owner == 0 && buf_owner == 0 &&
	    vmlock.rwl_owner == 0 && uvn_sync_lock.rwl_owner == 0,
	    "final: a lock is still held");
	ws_inv("end");
	__CPROVER_assert(v_use == 0 || U.u_obj.uo_refs != 0,
	    "S2d: the vnode use count is not back");
	return 0;
}
