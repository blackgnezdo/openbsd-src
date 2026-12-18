/*
 * usb/s1_1_113_refcnt_skew: state kept by a non-forced umass_detach that
 * fails (review concern of patch 1.113).
 *
 * Same model as usb/s1_1_113_detach_error.  umass_detach decrements
 * sc_refcnt, aborts the pipes and fails the transfer before it calls
 * umass_scsi_detach; when the scsibus child then refuses (EBUSY) the
 * device stays attached, so the detach must leave sc_refcnt as it was,
 * or a later forced detach no longer waits for a user of the softc.
 *
 * Property: a failed umass_detach leaves sc_refcnt == its value before.
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <machine/bus.h>
#include <scsi/scsi_all.h>
#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>
#include <dev/usb/usbdivar.h>
#include <dev/usb/umassvar.h>
#include <dev/usb/umass_scsi.h>

int umass_detach(struct device *, int);


int
model_config_detach(struct device *dev, int flags)
{
	if (flags & DETACH_FORCE)
		return (0);
	return (nondet_bool() ? EBUSY : 0);
}

struct device g_child;

struct device *
model_config_found(struct device *parent, void *aux, cfprint_t print,
    cfmatch_t submatch)
{
	return (&g_child);
}

static void
model_transfer_cb(struct umass_softc *sc, void *priv, int residue, int status)
{
}

int
main(void)
{
	static struct umass_softc sc;
	static struct usbd_device udev;
	static struct usbd_pipe pipe;
	void *scbus;
	int flags = nondet_bool() ? DETACH_FORCE : 0;
	int rv;

	sc.sc_udev = &udev;
	sc.sc_pipe[0] = nondet_bool() ? &pipe : NULL;
	if (nondet_bool()) {
		sc.transfer_state = TSTATE_BBB_COMMAND;
		sc.transfer_cb = model_transfer_cb;
		sc.transfer_priv = &sc;
	} else
		sc.transfer_state = TSTATE_IDLE;

	umass_scsi_attach(&sc);		/* the bus, with a child (g_child) */
	scbus = sc.bus;
	sc.sc_refcnt = 0;

	rv = umass_detach(&sc.sc_dev, flags);

	if (rv != 0) {
		__CPROVER_assert(sc.sc_refcnt == 0,
		    "failed detach leaves sc_refcnt as it was");
		__CPROVER_assert(sc.bus == scbus,
		    "failed detach keeps the bus the child uses");
		__CPROVER_assert(__CPROVER_r_ok(scbus, sizeof(void *)) &&
		    *(struct device **)scbus == &g_child,
		    "bus of a failed detach is still valid (not freed)");
		rv = umass_detach(&sc.sc_dev, DETACH_FORCE);
	}
	__CPROVER_assert(rv == 0 && sc.bus == NULL,
	    "detach succeeds and clears the bus");
	return (0);
}
