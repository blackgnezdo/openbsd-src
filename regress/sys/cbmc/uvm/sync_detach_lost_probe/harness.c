#define REACH_PROBE 1
/*
 * S1: the lost write of a925f1378.  R is sys_sync's uvm_vnp_sync (real
 * code, with real uvn_flush/uvn_put/uvn_io/uvn_detach below it).  Run on
 * the tree (CBMC_OVERRIDE_DIR=scratch/ws/tree_ws) and on the fixed files
 * (scratch/ws/fix_ws): see sync_detach_common/model.h.
 *
 * Threads (the commit's story): M maps the file shared writable (one
 * reference, the uvn is on uvn_wlist, CANPERSIST clear), stores through the
 * mapping (page dirty, version 1) and munmaps (uvn_detach); W is write(2)
 * of the same block, started after M's munmap has returned (the commit's
 * order: munmap, then write(2)): vnode lock, buffer, uvm_vnp_uncache_range
 * (the tree: uvm_vnp_uncache), then version 2 into the buffer; R is
 * sync(2).
 *
 * Properties (each its own assertion text):
 *   S1a no pageout writes a page older than the buffer's data over it
 *       ("stale dirty page written back over newer data");
 *   S1b no page is freed that holds data the buffer does not ("page
 *       freed holding data that is not in the buffer cache");
 *   S1c at the end the buffer cache (the disk) holds the newest version;
 *   S1d at the end no dirty page is left;
 *   plus the scheduler's: deadlock, lock order, uo_refs and use counts.
 *
 * Not covered: one uvn, one page, one buffer, one write; M and W once;
 * sequential consistency; page-in (a second mapping) and the persisting
 * (CANPERSIST) uvn; uvn_io's PGO_NOWAIT/AGAIN paths (pagermapin always
 * succeeds, vget never fails, VOP_WRITE never fails); uvn_flush's
 * clustering (one page: the cluster is the page); the user-level store
 * and fault are the model's step M0 (page dirty at the first store); W
 * runs only after M (so write(2) before munmap, which the patch does not
 * claim to fix, is not explored: see sync_detach_other); the scheduler
 * switches only where R takes a lock, an atomic operation, or waits.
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
#include "model.h"

int
main(void)
{
	int fin;

	env_off = 1;
	ws_init(1, 0, 1);
	env_off = 0;

	/* UPC tree: sys_sync is NOLOCK (syscalls.master:105) */
	uvm_vnp_sync(&MP);

	/*
	 * What M and W have left to do runs in the only order they can
	 * (W starts after M's munmap): the steps by pc, one copy of each.
	 */
	__CPROVER_assert(!stuck, "deadlock: threads stuck while sync ran");
	env_do_at(0, 0);
	env_do_at(0, 1);
	env_do_at(1, 0);
	env_do_at(1, 1);
	env_do_at(1, 2);
	env_do_at(1, 3);
	__CPROVER_assert(env_all_done(), "harness: M and W finished");
	__CPROVER_assert(m_fin && w_fin, "harness: M and W finished");
	__CPROVER_assert(kl_depth == 0 && vn_owner == 0 && buf_owner == 0 &&
	    vmlock.rwl_owner == 0 && uvn_sync_lock.rwl_owner == 0,
	    "final: a lock is still held");
	ws_inv("end");
	__CPROVER_assert(B_ver == newest,
	    "S1c: the buffer cache (disk) ends without the newest data");
	__CPROVER_assert(Pg == NULL || (Pg->pg_flags & PG_CLEAN) != 0,
	    "S1d: a dirty page is left behind");
	return 0;
}
