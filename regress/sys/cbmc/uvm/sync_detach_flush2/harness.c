/*
 * S5: two threads flushing the same uvn.  R is munmap's uvn_detach, which
 * (a925f1378) flushes the uvn with PGO_CLEANIT|PGO_FREE|PGO_ALLPAGES while
 * uvm_vnp_sync holds the only other reference; SY is sync's own step 3 on
 * the same uvn (uvn_flush with PGO_CLEANIT|PGO_ALLPAGES|PGO_DOACTCLUST, then
 * its drop).  Here uvn_flush, uvm_pager_put, uvm_mk_pcluster,
 * uvm_pager_dropcluster, uvn_cluster, uvn_put and uvn_io are all the
 * kernel's own code (REAL_FLUSH, uvm_pager.c included); only the page layer
 * and the vnode layer are models (model.h).  R's disk write sleeps (IO_SLEEP
 * models biowait with the page busy), and SY runs meanwhile.
 *
 * Properties: the page is written back at most once ("S5: written back
 * twice": wb_count; it is dirtied once), no page is freed twice or used
 * after free (CBMC's pointer checks on the page, freed with free(3)), no page
 * is freed holding data the buffer lacks (S1b), no lock is left held, the
 * threads finish (no deadlock), the object ends empty.
 *
 * Not covered: one page, one write-back possible; no write(2); the flush
 * of SY is a step (atomic when it does not block, which is when no I/O is
 * needed or the vnode lock and buffer are free).
 */
#define REAL_FLUSH	1
#define NO_STALE_ASSERT	1
#define IO_SLEEP	2
#define ENV_NTHR	1
#define ENV_KINDS	{ K_SY }
#define ENV_FINISH	3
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
	ws_init(1, 0, 0);
	m_store();
	env_off = 0;

	uvn_detach(&U.u_obj);		/* munmap */
	m_fin = 1;

	fin = env_finish();
	__CPROVER_assert(!stuck && fin != ENV_STUCK,
	    "deadlock: threads stuck after munmap returned");
	__CPROVER_assert(fin == ENV_ALLDONE, "harness: ENV_FINISH bounds the run");
	__CPROVER_assert(kl_depth == 0 && vn_owner == 0 && buf_owner == 0 &&
	    vmlock.rwl_owner == 0 && uvn_sync_lock.rwl_owner == 0,
	    "final: a lock is still held");
	__CPROVER_assert(wb_count <= 1, "S5: the page was written back twice");
	__CPROVER_assert(B_ver == newest,
	    "S1c: the buffer cache (disk) ends without the newest data");
	__CPROVER_assert(Pg == NULL && U.u_obj.uo_npages == 0,
	    "S5: the object still has a page at the end");
	ws_inv("end");
	return 0;
}
