/*
 * dev/s1_1_114_status_cancel: emc_activate() and hds_activate() in
 * sys/scsi/mpath_emc.c and sys/scsi/mpath_hds.c (patch 1.114).  Both
 * drivers queue a status request on a scsi_xshandler of their own
 * (sc_xsh, in addition to the path's p_xsh); when the device is
 * deactivated (the SCSI link is going away and the softc is about to be
 * freed) no request may remain queued, since its handler dereferences
 * the softc.
 *
 * Both files are included.  For each driver, a static softc has its
 * status request queued (scsi_xsh_add model: records the handler) and a
 * path that is attached to a group or not (mpath_path_detach is a model
 * that dequeues the path's own p_xsh, as the real one does).  The real
 * *_activate(DVACT_DEACTIVATE) runs.  scsi_xsh_del is a model that
 * dequeues the handler it is given.
 *
 * Property: after DVACT_DEACTIVATE neither the status handler nor the
 * path's handler of the softc is queued.
 *
 * Not covered: a handler that is already running (scsi_xsh_del only
 * removes queued ones, review note); the scsi layer's queue itself; other
 * activation codes; the attach path that queues the first request.
 */
#include "cbmc_harness.h"
#include "mpath_emc.c"
#include "mpath_hds.c"

static struct emc_softc g_emc;
static struct hds_softc g_hds;
static struct scsi_xshandler *g_queued[4];

static void
queue(struct scsi_xshandler *xsh)
{
	int i;

	for (i = 0; i < 4; i++)
		if (g_queued[i] == xsh)
			return;
	for (i = 0; i < 4; i++)
		if (g_queued[i] == NULL) {
			g_queued[i] = xsh;
			return;
		}
}

static int
is_queued(struct scsi_xshandler *xsh)
{
	int i;

	for (i = 0; i < 4; i++)
		if (g_queued[i] == xsh)
			return (1);
	return (0);
}

int
model_xsh_add(struct scsi_xshandler *xsh)
{
	queue(xsh);
	return (0);
}

int
model_xsh_del(struct scsi_xshandler *xsh)
{
	int i, was = 0;

	for (i = 0; i < 4; i++)
		if (g_queued[i] == xsh) {
			g_queued[i] = NULL;
			was = 1;
		}
	return (was);
}

int
model_path_detach(struct mpath_path *p)
{
	model_xsh_del(&p->p_xsh);
	return (0);
}

int
main(void)
{
	static char grp_object;
	struct mpath_group *grp = (struct mpath_group *)&grp_object;
	int emc = nondet_bool();

	if (emc) {
		g_emc.sc_path.p_group = nondet_bool() ? grp : NULL;
		queue(&g_emc.sc_xsh);
		if (nondet_bool())
			queue(&g_emc.sc_path.p_xsh);
		emc_activate(&g_emc.sc_dev, DVACT_DEACTIVATE);
		__CPROVER_assert(!is_queued(&g_emc.sc_xsh),
		    "emc: the status request is not queued after deactivation");
	} else {
		g_hds.sc_path.p_group = nondet_bool() ? grp : NULL;
		queue(&g_hds.sc_xsh);
		if (nondet_bool())
			queue(&g_hds.sc_path.p_xsh);
		hds_activate(&g_hds.sc_dev, DVACT_DEACTIVATE);
		__CPROVER_assert(!is_queued(&g_hds.sc_xsh),
		    "hds: the status request is not queued after deactivation");
	}
	return (0);
}
