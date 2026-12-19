/*
 * dt/s1_1_94_bufcache_nargs: the buffer cache probes (patch 1.94).
 *
 * vfs_bio.c fires the probes with
 *	TRACEPOINT(vfs, bufcache_take, bp->b_flags, pages);
 *	TRACEPOINT(vfs, bufcache_rel, bp->b_flags, pages);
 * i.e. exactly two arguments.  dt_prov_static_hook() reads dtp_nargs
 * arguments with va_arg, so the declared count must not exceed what the
 * call site passes: with 3 the hook reads a third argument that was never
 * passed (CBMC reports the va_arg over-read).
 *
 * dt_prov_static.c is included (its probes are static initialisers).  The
 * call site is the real TRACEPOINT macro (DT_STATIC_ENTER) with tracing on
 * and recording enabled on the probe; one pcb is on the probe's list so the
 * hook copies its arguments into the event.  dt_pcb_ring_get/consume
 * (dt_dev.c) and smr_read_enter/leave are models.
 * Properties: the hook reads no more arguments than passed (va_arg bound),
 * and the declared dtp_nargs of both probes is 2.
 * Not covered: the other DT_STATIC_PROBE declarations, btrace's use of the
 * argument types, the real ring buffer.
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include "cbmc_harness.h"
/*
 * cbmc.sh builds with -Dmalloc=kmalloc; the probe table names the
 * uvm:malloc probe by token pasting, which then disagrees with its
 * definition.  The kernel has no such macro.
 */
#undef malloc
#undef free
#include "dt_prov_static.c"

volatile uint32_t dt_tracing;
static struct dt_evt g_evt;

struct dt_evt *
model_ring_get(struct dt_pcb *dp, int profiling)
{
	return (&g_evt);
}

void
model_ring_consume(struct dt_pcb *dp, struct dt_evt *dtev)
{
	/* the event carries the two arguments the call site passed */
	__CPROVER_assert(dtev->dtev_args[2] == 0 && dtev->dtev_args[3] == 0,
	    "dt hook: arguments beyond those passed are zero");
}

void
model_smr(void)
{
}

static void
arm(struct dt_probe *dtp)
{
	struct dt_pcb *dp = CBMC_NEW(struct dt_pcb);

	dtp->dtp_recording = 1;
	dtp->dtp_pcbs.smr_slh_first = dp;
	dp->dp_pnext.smr_sle_next = NULL;
}

int
main(void)
{
	long flags = nondet_long();
	int64_t pages = nondet_long();

	__CPROVER_assert(_DT_STATIC_P(vfs, bufcache_take).dtp_nargs == 2 &&
	    _DT_STATIC_P(vfs, bufcache_rel).dtp_nargs == 2,
	    "bufcache probes declare the 2 arguments the call sites pass");

	dt_tracing = 1;
	if (nondet_int()) {
		arm(&_DT_STATIC_P(vfs, bufcache_take));
		TRACEPOINT(vfs, bufcache_take, flags, pages);
	} else {
		arm(&_DT_STATIC_P(vfs, bufcache_rel));
		TRACEPOINT(vfs, bufcache_rel, flags, pages);
	}
	return (0);
}
