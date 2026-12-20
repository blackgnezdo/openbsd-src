/*
 * usb/s1_1_113_detach_error: umass_detach() / umass_scsi_detach() of
 * sys/dev/usb/umass.c, umass_scsi.c (patch 1.113 and its fixup aaa7a658c2a)
 * when the scsibus child refuses to detach.
 *
 * A umass softc with a SCSI bus (made by the real umass_scsi_attach, whose
 * config_found is a model returning a child device), an open pipe or
 * none, and, arbitrarily, a transfer in flight.  config_detach is a model:
 * it returns 0 or EBUSY for a detach without DETACH_FORCE, and 0 for
 * DETACH_FORCE (a forced detach does not fail: subr_autoconf.c panics).
 * umass_detach runs with flags 0 or DETACH_FORCE.  If it fails, the
 * harness reads the bus the child still uses (scbus->sc_child), as the
 * next command through the child's iopool would, and then retries with
 * DETACH_FORCE, which is what a USB disconnect does later.  usbd_*,
 * usb_detach_wait/wakeup and the transfer callback (failing the
 * transfer) are models without effect on the bus.
 *
 * Properties:
 *  1. a failed umass_detach returns the child's error (EBUSY);
 *  2. a failed one leaves sc->bus the allocation the child uses (valid,
 *     not freed);
 *  3. a failed one leaves the device attached: the open pipe is not
 *     closed (umass_disco does not run), a successful one closes it;
 *  4. a successful one returns 0, frees the bus exactly once and clears
 *     sc->bus; the retry after a failure succeeds the same way
 *     (--memory-leak-check: nothing left behind, nothing freed twice).
 * The reference count is in usb/s1_1_113_refcnt_skew.
 *
 * Not covered: the real config_detach of the scsibus and its children
 * (modelled as 0 or EBUSY); other bus types (umass_scsi only); the use of
 * the bus by a real command after the failed detach (only its validity
 * is checked); the pipes' abort and close (bodiless usbd_*).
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
	struct usbd_pipe *p0;
	int flags = nondet_bool() ? DETACH_FORCE : 0;
	int rv;

	sc.sc_udev = &udev;
	sc.sc_pipe[0] = nondet_bool() ? &pipe : NULL;
	p0 = sc.sc_pipe[0];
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
		__CPROVER_assert(rv == EBUSY,
		    "failed detach returns the child's error");
		__CPROVER_assert(sc.bus == scbus,
		    "failed detach keeps the bus the child uses");
		__CPROVER_assert(__CPROVER_r_ok(scbus, sizeof(void *)) &&
		    *(struct device **)scbus == &g_child,
		    "bus of a failed detach is still valid (not freed)");
		__CPROVER_assert(sc.sc_pipe[0] == p0,
		    "failed detach leaves the device attached (pipes open)");
		rv = umass_detach(&sc.sc_dev, DETACH_FORCE);
	}
	__CPROVER_assert(rv == 0 && sc.bus == NULL,
	    "detach succeeds and clears the bus");
	__CPROVER_assert(sc.sc_pipe[0] == NULL,
	    "a successful detach closes the pipes");
	return (0);
}
