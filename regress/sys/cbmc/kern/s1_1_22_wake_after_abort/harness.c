/*
 * kern/s1_1_22_wake_after_abort: hibernate_resume() of
 * sys/kern/subr_hibernate.c (patch 1.22).  Once the devices were asked to
 * quiesce, an aborted resume must send DVACT_WAKEUP to the device tree,
 * after the interrupt priority was restored by splx() (the wakeup
 * callbacks can sleep).  A failed config_suspend_all(DVACT_QUIESCE) leaves
 * the drivers that quiesced earlier quiesced.
 *
 * subr_hibernate.c is included; hibernate_resume() runs for real.  The
 * disk I/O helpers (read image, signature, block io), the machine
 * dependent switch routines and pmap_extract have no body (their results
 * are unconstrained).  splraise/spllower keep the current priority level;
 * config_suspend_all records the actions; hibernate_unpack_image does not
 * return (a successful resume never comes back).  get_hibernate_info
 * succeeds and the block device has no-op open/close.
 *
 * Properties: whenever hibernate_resume returns after DVACT_QUIESCE was
 * issued, DVACT_WAKEUP was issued exactly once, at the base priority level
 * and after the quiesce; no wakeup is sent when quiesce was not issued.
 *
 * Not covered: the content of the image and of the signature; real device
 * drivers (quiesce/wakeup are one model); MULTIPROCESSOR rehatching.
 */
#include "cbmc_harness.h"
#include <sys/hibernate.h>
#include <sys/malloc.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <machine/cpu.h>

static struct cpu_info g_ci;
static struct proc g_proc;
#undef curcpu
#define curcpu()	(&g_ci)

static int g_spl;
static int g_quiesce, g_wakeup, g_suspend;

int
model_splraise(int level)
{
	int old = g_spl;

	if (level > g_spl)
		g_spl = level;
	return (old);
}

int
model_spllower(int level)
{
	g_spl = level;
	return (0);
}

int
model_suspend_all(int act)
{
	if (act == DVACT_QUIESCE) {
		g_quiesce++;
		return (nondet_bool() ? 1 : 0);
	}
	if (act == DVACT_SUSPEND) {
		g_suspend++;
		return (nondet_bool() ? 1 : 0);
	}
	if (act == DVACT_WAKEUP) {
		__CPROVER_assert(g_spl == 0,
		    "DVACT_WAKEUP is sent after splx restored the priority");
		__CPROVER_assert(g_quiesce > 0,
		    "DVACT_WAKEUP follows a DVACT_QUIESCE");
		g_wakeup++;
	}
	return (0);
}

void
model_unpack(union hibernate_info *hib)
{
	__CPROVER_assume(0);	/* a successful resume does not return */
}

static int
bd_open(dev_t dev, int fl, int ty, struct proc *p)
{
	return (0);
}

static int
bd_close(dev_t dev, int fl, int ty, struct proc *p)
{
	return (0);
}

struct bdevsw bdevsw[1];

#include "subr_hibernate.c"

int
main(void)
{
	g_ci.ci_curproc = &g_proc;
	disk_hib.magic = HIBERNATE_MAGIC;	/* the signature block is found */
	bdevsw[0].d_open = bd_open;
	bdevsw[0].d_close = bd_close;

	hibernate_resume();

	__CPROVER_assert(g_quiesce == 0 || g_wakeup == 1,
	    "devices that were quiesced are woken once after an aborted resume");
	__CPROVER_assert(g_quiesce != 0 || g_wakeup == 0,
	    "no wakeup without a quiesce");
	return (0);
}
