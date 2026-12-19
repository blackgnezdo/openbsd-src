/*
 * dev/s1_1_117_arc_children: arc_detach() and arc_activate(DVACT_POWERDOWN)
 * of sys/dev/pci/arc.c (patch 1.117).  arc.c is included (arc_softc).
 *
 * Property: arc_detach detaches its scsibus children first and, when a
 * child refuses, returns that error without having stopped the background
 * work or flushed the cache; after the children are gone it stops the
 * background work and flushes the cache once each.  DVACT_POWERDOWN only
 * stops the background work and flushes the cache (once each), and does
 * not detach children.
 *
 * Model: config_detach_children fails (EBUSY) or succeeds (arbitrary);
 * config_activate_children succeeds; arc_stop_bgrb_proc and
 * arc_flush_cache are counting models that assert the children are gone
 * when called from arc_detach.
 * Not covered: the real config_detach_children, the bgrb process and
 * cache flush commands, other DVACT actions, the interrupt/register
 * release of the rest of the detach path (arc_detach does not release
 * any, the unmaps happen in the attach failure path only).
 */
#include "cbmc_harness.h"
#include "arc.c"

static int g_cdc, g_cdc_rv, g_children_gone, g_stop, g_flush, g_in_detach;

int
model_cdc(struct device *self, int flags)
{
	g_cdc++;
	g_cdc_rv = nondet_int() ? EBUSY : 0;
	if (g_cdc_rv == 0)
		g_children_gone = 1;
	return (g_cdc_rv);
}

int
model_cac(struct device *self, int act)
{
	return (0);
}

void
model_stop(struct arc_softc *sc)
{
	if (g_in_detach)
		__CPROVER_assert(g_children_gone,
		    "arc: children detached before the background work stops");
	g_stop++;
}

void
model_flush(struct arc_softc *sc)
{
	if (g_in_detach)
		__CPROVER_assert(g_children_gone,
		    "arc: children detached before the cache is flushed");
	g_flush++;
}

int
main(void)
{
	struct arc_softc *sc = CBMC_NEW(struct arc_softc);
	int rv;

	if (nondet_int()) {
		g_in_detach = 1;
		rv = arc_detach((struct device *)sc,
		    nondet_int() ? DETACH_FORCE : 0);
		if (rv != 0) {
			__CPROVER_assert(g_cdc == 1 && rv == g_cdc_rv,
			    "arc: child detach error returned");
			__CPROVER_assert(g_stop == 0 && g_flush == 0,
			    "arc: adapter intact after a refused detach");
		} else {
			__CPROVER_assert(g_stop == 1 && g_flush == 1,
			    "arc: background work stopped and cache flushed");
		}
	} else {
		rv = arc_activate((struct device *)sc, DVACT_POWERDOWN);
		__CPROVER_assert(g_cdc == 0 && g_stop == 1 && g_flush == 1,
		    "arc: powerdown only stops and flushes");
	}
	return (0);
}
