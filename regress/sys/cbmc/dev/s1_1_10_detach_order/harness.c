/*
 * dev/s1_1_10_detach_order: scsi_detach_link() of sys/scsi/scsiconf.c
 * (patch 1.10; scsiconf.c is included for the amd64 atomic as plain C).
 *
 * Property: the child device is deactivated (which makes it remove its
 * scsi_xshandler from the link, sd's DVACT_DEACTIVATE) before the link is
 * marked dying and scsi_link_shutdown() drains it: scsi_link_shutdown()
 * never runs while the child's handler is still registered (the
 * DIAGNOSTIC panic / the sleep on link->pending in scsi_base.c) and only
 * with SDEV_S_DYING set (the only thing that wakes that sleep); when
 * deactivation fails without DETACH_FORCE the link is left intact: the
 * error is returned, SDEV_S_DYING is not set, nothing was shut down or
 * freed.
 *
 * Model: a link with a device child, an iopool, on its bus's link list;
 * flags 0 or DETACH_FORCE (arbitrary).  config_deactivate: a model that
 * removes the child's handler (g_xsh = 0) and returns 0, or, without
 * DETACH_FORCE, fails with EBUSY leaving the handler (the review: no
 * scsi child's DVACT_DEACTIVATE fails today, and a forced failure is a
 * panic in the patch, left out here).  config_detach (step 2) removes the
 * handler too if it still exists (it deactivates the child itself) and
 * returns 0; scsi_link_shutdown is the model that asserts the above.
 * Not covered: the sleep in scsi_link_shutdown, in-flight commands, the
 * forced-deactivation panic, DVACT_DEACTIVATE of real drivers, config_detach's
 * failure path, adapters with dev_free.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include "cbmc_harness.h"

#undef atomic_setbits_int
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))

#include "scsiconf.c"

static int g_xsh = 1, g_shutdown, g_force;

int
model_deactivate(struct device *dev)
{
	if (!g_force && nondet_int())
		return (EBUSY);
	g_xsh = 0;
	return (0);
}

void
model_shutdown(struct scsi_link *link)
{
	g_shutdown++;
	__CPROVER_assert(g_xsh == 0,
	    "scsi: child handler removed before the link is shut down");
	__CPROVER_assert(ISSET(link->state, SDEV_S_DYING),
	    "scsi: link marked dying before shutdown waits");
}

int
model_detach(struct device *dev, int flags)
{
	g_xsh = 0;
	return (0);
}

int
main(void)
{
	struct scsibus_softc *sb = CBMC_NEW(struct scsibus_softc);
	struct scsi_link *link = CBMC_NEW(struct scsi_link);
	int flags, rv;

	sb->sb_adapter = CBMC_NEW(struct scsi_adapter);
	link->bus = sb;
	link->device_softc = CBMC_NEW(struct device);
	link->pool = CBMC_NEW(struct scsi_iopool);
	scsi_add_link(link);

	flags = nondet_int() ? DETACH_FORCE : 0;
	g_force = flags;
	rv = scsi_detach_link(link, flags);

	if (rv != 0) {
		__CPROVER_assert(rv == EBUSY, "scsi: deactivation error returned");
		__CPROVER_assert(!ISSET(link->state, SDEV_S_DYING) &&
		    g_shutdown == 0 && g_xsh == 1,
		    "scsi: failed deactivation leaves the link intact");
	} else {
		__CPROVER_assert(g_shutdown == 1, "scsi: link shut down once");
	}
	return (0);
}
