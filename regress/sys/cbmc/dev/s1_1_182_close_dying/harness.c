/*
 * dev/s1_1_182_close_dying: sdclose() in sys/scsi/sd.c (patch 1.182).
 * sdclose tests SDF_DYING, then takes the disk lock, which can sleep
 * while sdactivate(DVACT_DEACTIVATE) sets SDF_DYING; the flag must be
 * tested again after the lock was obtained, before the partition state is
 * changed or a cache flush is submitted on the withdrawn link.
 *
 * sd.c is included and the real sdclose runs on a static softc and link
 * (removable or not, dirty or not, FWRITE or not, SDEV_EJECTING or not,
 * an arbitrary partition).  disk_lookup returns the softc; the disk lock
 * is a model that counts and may set SDF_DYING while it "sleeps"; so may
 * sd_flush (a model of the flush, which sleeps for the command); device
 * references and the lock release are counted.
 *
 * Property: nothing changes the partition state (disk_closepart) or
 * submits a flush (sd_flush) once the device is dying at the time the
 * lock is obtained; sdclose then returns ENXIO; the lock and the device
 * reference are released exactly once on every path.
 *
 * Not covered: the open and ioctl paths (review note); the rest of
 * sdclose after the lock (prevent/allow, eject: they have their own
 * SDF_DYING tests, left as they are); the contents of the flush
 * command; real rwlock sleeping.
 */
#include "cbmc_harness.h"
#include "sd.c"

static struct sd_softc g_sc;
static struct scsi_link g_link;
static int g_locks, g_unrefs, g_dying_at_lock;

struct device *
model_lookup(struct cfdriver *cd, int unit)
{
	return (&g_sc.sc_dev);
}

void
model_lock(struct disk *dk)
{
	g_locks++;
	/* the disk lock may sleep: the device is deactivated meanwhile */
	if (nondet_bool())
		SET(g_sc.flags, SDF_DYING);
	g_dying_at_lock = ISSET(g_sc.flags, SDF_DYING) ? 1 : 0;
}

void
model_unlock(struct disk *dk)
{
	__CPROVER_assert(g_locks == 1, "the disk lock is released once");
	g_locks--;
}

void
model_closepart(struct disk *dk, int part, int fmt)
{
	__CPROVER_assert(!ISSET(g_sc.flags, SDF_DYING),
	    "the partition state is not changed on a dying device");
}

int
model_flush(struct sd_softc *sc, int flags)
{
	__CPROVER_assert(!ISSET(g_sc.flags, SDF_DYING),
	    "no cache flush is submitted on a dying device");
	/* the command sleeps: the device may be deactivated meanwhile */
	if (nondet_bool())
		SET(g_sc.flags, SDF_DYING);
	return (nondet_int());
}

void
model_unref(struct device *dv)
{
	g_unrefs++;
}

int
main(void)
{
	int rv;

	g_sc.sc_link = &g_link;
	g_sc.sc_dk.dk_openmask = nondet_bool() ? 0 : 1;
	g_sc.flags = (nondet_bool() ? SDF_DIRTY : 0) |
	    (nondet_bool() ? SDF_DYING : 0);
	g_link.flags = (nondet_bool() ? SDEV_REMOVABLE : 0) |
	    (nondet_bool() ? SDEV_EJECTING : 0) | SDEV_OPEN;

	rv = sdclose(makedev(0, nondet_uint() % 8), nondet_bool() ? FWRITE : 0,
	    S_IFCHR, NULL);

	if (g_dying_at_lock)
		__CPROVER_assert(rv == ENXIO, "a device dying at lock time gives ENXIO");
	__CPROVER_assert(g_locks == 0, "the disk lock is released");
	__CPROVER_assert(g_unrefs == 1, "the device reference is dropped once");
	return (0);
}
