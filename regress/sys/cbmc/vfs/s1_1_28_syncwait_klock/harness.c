/*
 * Harness: vfs_syncwait() of sys/kern/vfs_subr.c (#included, built with
 * MULTIPROCESSOR), patch 1.28, as run after a panic or from ddb.
 * Property: vfs_syncwait gives up the kernel lock (__mp_release_all) only
 * when this CPU holds it.  Releasing a lock another CPU holds advances
 * the ticket and lets a second CPU in (kern_lock.c: mpl_ticket++).  The
 * lock is returned to the state it was in on entry.
 * Model: the kernel lock is in one of three states: free, held by this
 * CPU, held by another CPU (arbitrary at entry).  panicstr is arbitrary
 * (nonzero: panic in progress), so _kernel_lock_held() is the real
 * definition (kern_lock.c): 1 if panicstr or db_active, otherwise
 * whether this CPU holds the lock.  __mp_lock_held is the owner test;
 * __mp_release_all asserts that this CPU is the owner and frees the lock,
 * __mp_acquire_count takes it again.  bufhead holds one heap buffer with
 * arbitrary B_BUSY and B_DELWRI; bawrite clears B_DELWRI; DELAY (delay_func)
 * lets the I/O finish (clears B_BUSY).  sys_sync, bufcache_take,
 * buf_acquire, splbio have no body.
 * Not covered: the lock state while DELAY runs (other CPUs taking and
 * dropping it), the recursion count of the real __mp_lock, other users
 * of _kernel_lock_held, more buffers.
 */
#define MULTIPROCESSOR	1
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/mplock.h>
#include <sys/malloc.h>
#include "cbmc_harness.h"

static struct cpu_info g_cpu;
#undef curcpu
#define curcpu()	(&g_cpu)

/* 0 free, 1 held by this CPU, 2 held by another CPU */
static int g_owner;

#include "vfs_subr.c"

static void
model_delay(int us)
{
	struct buf *b;

	LIST_FOREACH(b, &bufhead, b_list)
		b->b_flags &= ~B_BUSY;
}

void (*delay_func)(int) = model_delay;

struct bufhead bufhead = LIST_HEAD_INITIALIZER(bufhead);

int
model_mp_lock_held(struct __mp_lock *mpl, struct cpu_info *ci)
{
	return (g_owner == 1 && ci == &g_cpu);
}

int
model_kernel_lock_held(void)
{
	if (panicstr || db_active)
		return (1);
	return (g_owner == 1);
}

int
model_mp_release_all(struct __mp_lock *mpl)
{
	__CPROVER_assert(g_owner == 1,
	    "__mp_release_all only on a lock this CPU holds");
	g_owner = 0;
	return (1);
}

void
model_mp_acquire_count(struct __mp_lock *mpl, int count)
{
	__CPROVER_assert(g_owner == 0 && count == 1,
	    "__mp_acquire_count takes back what was released");
	g_owner = 1;
}

void
bawrite(struct buf *bp)
{
	__CPROVER_assert(bp->b_flags & B_DELWRI, "bawrite on a delayed write buffer");
	bp->b_flags &= ~B_DELWRI;
}

int
main(void)
{
	struct proc p;
	struct buf *b;
	int entry_owner;

	b = CBMC_NEW(struct buf);
	if (nondet_int())
		b->b_flags |= B_DELWRI;
	if (nondet_int())
		b->b_flags |= B_BUSY;
	LIST_INSERT_HEAD(&bufhead, b, b_list);
	g_owner = nondet_int() % 3;
	if (g_owner < 0)
		g_owner = -g_owner;
	if (g_owner > 2)
		g_owner = 2;
	entry_owner = g_owner;
	panicstr = nondet_int() ? "panic" : NULL;

	(void)vfs_syncwait(&p, 0);

	__CPROVER_assert(g_owner == entry_owner,
	    "vfs_syncwait leaves the kernel lock as it found it");
	return (0);
}
