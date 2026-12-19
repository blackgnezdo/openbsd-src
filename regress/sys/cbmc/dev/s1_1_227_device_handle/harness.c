/*
 * dev/s1_1_227_device_handle: mpii_scsi_cmd() in sys/dev/pci/mpii.c
 * (patch 1.227) drops the kernel lock after looking up the device and
 * before it builds the request; the SAS event handlers free the
 * mpii_device under the kernel lock.  The handle must therefore be
 * copied out of the device before the lock is dropped.
 *
 * mpii.c is included and the real mpii_scsi_cmd runs on a static softc
 * with one device (target 0), allocated like the driver does (malloc,
 * handle arbitrary), and one ccb whose request frame is a CBMC_NEW
 * array.  _kernel_unlock is a model of the other CPU's removal event in
 * the window the lock drop opens: it frees the mpii_device and clears
 * sc_devs[0] (mpii_remove_dev and free, mpii.c event handlers).  The
 * scatter/gather loaders and mpii_poll are models that succeed or fail
 * (the poll and non-poll submission both run); mpii_start and the
 * hardware accesses have no body.
 *
 * Property: no access to the mpii_device after the lock is dropped, and
 * the request carries the handle the device had when it was looked up
 * (ccb_dev_handle and the request's dev_handle).
 *
 * Not covered: the removal racing at any other point than the lock drop;
 * mpii_load_xs itself; the CDB-too-long and missing-device exits (before
 * the lock is dropped); scsi_done.
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/systm.h>

/*
 * Without MULTIPROCESSOR the kernel lock macros are empty; the window the
 * patch is about exists on MP kernels, so KERNEL_UNLOCK is the model.
 */
void model_unlock(void);
#undef KERNEL_UNLOCK
#define KERNEL_UNLOCK()	model_unlock()

#include "mpii.c"

static struct mpii_softc g_sc;
static struct scsibus_softc g_bus;
static struct scsi_link g_link;
static struct scsi_xfer g_xs;
static struct mpii_ccb g_ccb;
static struct mpii_device *g_dev;

void
model_unlock(void)
{
	/* the event handler on another CPU removes and frees the device */
	g_sc.sc_devs[0] = NULL;
	free(g_dev, M_DEVBUF, sizeof(*g_dev));
}

int
model_load(struct mpii_ccb *ccb)
{
	return (nondet_int());
}

int
model_poll(struct mpii_softc *sc, struct mpii_ccb *ccb)
{
	return (nondet_int());
}

int
main(void)
{
	u_int16_t handle;
	struct mpii_msg_scsi_io *io;

	g_dev = malloc(sizeof(*g_dev), M_DEVBUF, M_WAITOK | M_ZERO);
	handle = nondet_ushort();
	g_dev->dev_handle = handle;
	g_sc.sc_devs = CBMC_NEW_ARRAY(struct mpii_device *, 1);
	g_sc.sc_devs[0] = g_dev;
	g_sc.sc_request_size = 128;
	g_sc.sc_flags = nondet_bool() ? MPII_F_SAS3 : 0;

	g_bus.sb_adapter_softc = &g_sc;
	g_link.bus = &g_bus;
	g_link.target = 0;
	g_link.lun = nondet_uchar();

	g_ccb.ccb_sc = &g_sc;
	g_ccb.ccb_cmd = CBMC_NEW_ARRAY(char, 128);
	io = g_ccb.ccb_cmd;

	g_xs.sc_link = &g_link;
	g_xs.io = &g_ccb;
	g_xs.cmdlen = nondet_uchar() % (MPII_CDB_LEN + 1);
	g_xs.flags = nondet_bool() ? SCSI_POLL : 0;

	mpii_scsi_cmd(&g_xs);

	__CPROVER_assert(g_ccb.ccb_dev_handle == handle &&
	    lemtoh16(&io->dev_handle) == handle,
	    "the request is built with the handle the device had at lookup");
	return (0);
}
