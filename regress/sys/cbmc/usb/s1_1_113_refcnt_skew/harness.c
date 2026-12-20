/*
 * usb/s1_1_113_refcnt_skew: the reference count of umass_detach() when the
 * scsibus child refuses to detach (fixup aaa7a658c2a of patch 1.113).
 *
 * Same model as usb/s1_1_113_detach_error.  umass_detach decrements
 * sc_refcnt (and waits for the holders of the softc) before it calls
 * umass_scsi_detach.  When the scsibus child then refuses (EBUSY) the
 * device stays attached, so the count must be what it was.  The holders
 * are g_users references: in the kernel the only ones are
 * umass_scsi_attach's config_found window (umass_scsi.c:122-124); g_users
 * is 0 or 1 here.  usb_detach_wait is a model: the holder leaves (its
 * decrement of sc_refcnt), and it asserts that there is one to wait for
 * (a wait without a holder would sleep for ever).
 *
 * Properties:
 *  1. umass_detach waits exactly when a holder exists;
 *  2. a failed one leaves sc_refcnt equal to the number of holders (0
 *     after the wait), the bus valid and the error returned;
 *  3. a holder that arrives after the failure (sc_refcnt++, as
 *     umass_scsi_attach does) is waited for by the retry with
 *     DETACH_FORCE (without the fixup the count is one short and the
 *     retry does not wait, then frees the softc under the holder);
 *  4. a successful detach leaves the softc marked (sc_refcnt < 0), frees
 *     the bus once, clears it.
 *
 * Not covered: real holders other than the attach window (there are none
 * in umass.c/umass_scsi.c; sd's own references are the scsibus's);
 * more than one holder; the real usb_detach_wait/wakeup sleep (a
 * holder that never leaves); the real config_detach; other bus types.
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

static struct umass_softc g_sc_s;
static int g_users, g_waits;

void
model_detach_wait(struct device *dv)
{
	__CPROVER_assert(g_users > 0,
	    "umass_detach waits only for a holder of the softc");
	g_waits++;
	while (g_users > 0) {		/* the holders leave */
		g_users--;
		g_sc_s.sc_refcnt--;
	}
}

int
main(void)
{
	static struct usbd_device udev;
	static struct usbd_pipe pipe;
	struct umass_softc *scp = &g_sc_s;
	void *scbus;
	int flags = nondet_bool() ? DETACH_FORCE : 0;
	int rv, u0, late;

	scp->sc_udev = &udev;
	scp->sc_pipe[0] = nondet_bool() ? &pipe : NULL;
	if (nondet_bool()) {
		scp->transfer_state = TSTATE_BBB_COMMAND;
		scp->transfer_cb = model_transfer_cb;
		scp->transfer_priv = scp;
	} else
		scp->transfer_state = TSTATE_IDLE;

	umass_scsi_attach(scp);		/* the bus, with a child (g_child) */
	scbus = scp->bus;
	u0 = nondet_bool();
	g_users = u0;
	scp->sc_refcnt = u0;

	rv = umass_detach(&scp->sc_dev, flags);

	__CPROVER_assert(g_waits == u0,
	    "umass_detach waits for the holders of the softc, and only then");
	if (rv != 0) {
		__CPROVER_assert(rv == EBUSY,
		    "failed detach returns the child's error");
		__CPROVER_assert(scp->sc_refcnt == g_users,
		    "failed detach leaves sc_refcnt as it was");
		__CPROVER_assert(scp->bus == scbus &&
		    __CPROVER_r_ok(scbus, sizeof(void *)) &&
		    *(struct device **)scbus == &g_child,
		    "failed detach keeps the bus the child uses");
		/* a holder arrives, then the device is detached for good */
		late = nondet_bool();
		if (late) {
			scp->sc_refcnt++;
			g_users++;
		}
		g_waits = 0;
		rv = umass_detach(&scp->sc_dev, DETACH_FORCE);
		__CPROVER_assert(g_waits == late,
		    "the retry waits for a holder that arrived after the failure");
	}
	__CPROVER_assert(rv == 0 && scp->bus == NULL,
	    "detach succeeds and clears the bus");
	__CPROVER_assert(scp->sc_refcnt < 0,
	    "a detached softc is marked (no holder, sc_refcnt < 0)");
	return (0);
}
