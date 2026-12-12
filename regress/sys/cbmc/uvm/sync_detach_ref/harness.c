/*
 * S2: the u_syncref / uo_refs protocol of a925f1378.  R is sys_sync's
 * uvm_vnp_sync (real code: both branches of the new drop, and the real
 * uvn_detach under it, which clears u_syncref when the count reaches 0).
 * Run with CBMC_OVERRIDE_DIR=scratch/ws/fix_ws; on the tree there is no
 * u_syncref and the assertions are not compiled (WS_TREE).
 *
 * Threads: M maps the file shared writable (one reference, stores,
 * munmaps: uvn_detach); X is another process that maps the file read-only
 * (uvn_attach: uvn_reference takes no kernel lock either) and unmaps.  U2
 * gives sync a sleep after it has taken its reference on U (model.h).
 *
 * Properties:
 *   S2a u_syncref is set only while uvm_vnp_sync holds a unit of uo_refs
 *       (checked at R's lock-free points, after sync returns, at the end);
 *   S2b uvm_vnp_sync's unit implies u_syncref (the flush fires);
 *   S2c uo_refs never goes below zero (every decrement is asserted);
 *   S2d at the end uo_refs is 0 or X's one, the vnode's use count is back
 *       (vrele once per vref), no page is left, u_syncref is clear when
 *       nothing is mapped, and the uvn is either killed (flags 0) or
 *       persisting (VALID|CANPERSIST): killed exactly once is the pointer
 *       check on its page and the use count;
 *   no use after free of the page (CBMC pointer check).
 *
 * Not covered: one writer, one reader, one page; the mmap/uvm_fault paths
 * that call uvn_attach/uvn_reference are X's one step; sequential
 * consistency; sleeps with a timeout or signal; ENV order after sync
 * returns is M then X or X then M, each in program order.
 */
#define R_SYNC		1
#define IO_SLEEP	2
#define ENV_NTHR	2
#define ENV_KINDS	{ K_M, K_X }
#define ENV_FINISH	4
#define ENV_BURST	1
#define R_WAITN		3
static int env_enabled(int);
static void env_step(int);
static int env_done(int);
#include "model.h"

int
main(void)
{
	env_off = 1;
	ws_init(1, 0, 1);
	env_off = 0;

	_kernel_lock();		/* sys_sync is a locked syscall */
	uvm_vnp_sync(&MP);
	_kernel_unlock();

	ws_inv("sync returned");
	__CPROVER_assert(!stuck, "deadlock: threads stuck while sync ran");
	if (nondet_bool()) {
		env_do_at(0, 0); env_do_at(0, 1);
		env_do_at(1, 0); env_do_at(1, 1);
	} else {
		env_do_at(1, 0); env_do_at(1, 1);
		env_do_at(0, 0); env_do_at(0, 1);
	}
	__CPROVER_assert(env_all_done(), "harness: M and X finished");
	__CPROVER_assert(kl_depth == 0 && vn_owner == 0 && buf_owner == 0 &&
	    vmlock.rwl_owner == 0 && uvn_sync_lock.rwl_owner == 0,
	    "final: a lock is still held");
	ws_inv("end");
#ifndef WS_TREE
	__CPROVER_assert(U.u_syncref == 0,
	    "S2a: u_syncref is still set when no reference is left");
#endif
	__CPROVER_assert(U.u_obj.uo_refs == 0,
	    "S2d: uo_refs is not zero after every holder and sync dropped theirs");
	__CPROVER_assert(v_use == 1,
	    "S2d: the vnode use count is not back (one vrele per vref; U2's one stays)");
	__CPROVER_assert(Pg == NULL,
	    "S2d: a page is left on the uvn at the end");
	__CPROVER_assert(U.u_flags == 0 ||
	    U.u_flags == (UVM_VNODE_VALID | UVM_VNODE_CANPERSIST),
	    "S2d: the uvn is neither killed nor persisting at the end");
	return 0;
}
