/*
 * S4w: as sync_detach_other, judged only on runs where M's munmap found
 * sync's reference held (u_syncref set): the claim a fix for (3) must meet.
 * Runs where sync finished before the munmap leave a dirty page under any
 * code: a mapped file, write(2) cannot free the dirty page (outside sync).
 *
 * S4 / counterexample (3): the lost write of S1 when the reference left
 * besides sync's is another mapping's.  As sync_detach_lost, with one more
 * mapper RO that holds a reference on U (a read-only mapping of the file:
 * uvn_attach with PROT_READ takes a reference and changes nothing else).
 * U has refs {M, RO} and sync takes a third.
 *
 * M stores and munmaps while RO and sync hold their references, so M's
 * uvn_detach leaves two references, not sync's alone: a925f1378's flush
 * condition (uo_refs == 1 && u_syncref) does not hold, the page stays
 * dirty, W's write(2) cannot get rid of it (uvm_vnp_uncache_range frees only
 * clean pages), and sync's flush writes the stale page over W's data.  RO
 * unmaps at the end (after sync and W), as an epilogue (R's own call, no
 * interleaving).
 *
 * The flush condition is correct as the commit states it (sync's reference
 * the only one); the case here is outside its claim and is not fixed by
 * it: the same failure occurs on the tree.  No variant of the fix repairs
 * it without writing the page into the buffer W holds: the flush would have
 * to run in write(2) (uvm_vnp_uncache_range), which holds the vnode lock
 * (uvn_io's vn_lock is LK_RECURSEFAIL: EDEADLK) and the buffer (VNISLOCKED
 * would let it into VOP_WRITE, which then waits for the buffer W holds).
 *
 * CANPERSIST: U is built with CANPERSIST clear (what uvm_mmap's
 * uvm_vnp_uncache leaves after a writable shared attach, and WRITEABLE
 * uvns are only made by a writable shared attach), so the condition's
 * third conjunct is true; see sync_detach_lost for the other bounds.
 */
#define R_SYNC		1
#define W_AFTER_M	1
#define IO_SLEEP	2
#define ENV_NTHR	2
#define ENV_KINDS	{ K_M, K_W }
#define ENV_FINISH	6
#define ENV_BURST	1
#define R_WAITN		3
static int env_enabled(int);
static void env_step(int);
static int env_done(int);
#define WS_WINDOW 1
#include "model.h"

int
main(void)
{
	env_off = 1;
	ws_init(2, 0, 1);	/* M's reference and RO's */
	env_off = 0;

	_kernel_lock();
	uvm_vnp_sync(&MP);
	_kernel_unlock();

	__CPROVER_assert(!stuck, "deadlock: threads stuck while sync ran");
	env_do_at(0, 0);
	env_do_at(0, 1);
	env_do_at(1, 0);
	env_do_at(1, 1);
	env_do_at(1, 2);
	env_do_at(1, 3);
	__CPROVER_assert(env_all_done(), "harness: M and W finished");

	/* RO's munmap: the last reference, the uvn is killed and flushed */
	env_off = 1;
	uvn_detach(&U.u_obj);
	env_off = 0;

	__CPROVER_assert(kl_depth == 0 && vn_owner == 0 && buf_owner == 0 &&
	    vmlock.rwl_owner == 0 && uvn_sync_lock.rwl_owner == 0,
	    "final: a lock is still held");
	ws_inv("end");
	__CPROVER_assert(!m_win || B_ver == newest,
	    "S1c: the buffer cache (disk) ends without the newest data");
	return 0;
}
