/*
 * dev/s1_1_116_crypto_failure: sr_crypto_rw() of softraid_crypto.c, patch 1.116
 * (sr_raid1c_rw() has the sibling target s1_1_116_raid1c_failure: the two
 * files include different headers, so one harness cannot match both).
 *
 * Property: when crypto_invoke() fails for a write, the workunit's xs gets
 * XS_DRIVER_STUFFUP, the function returns the error (the caller,
 * sr_scsi_cmd(), then completes the xs exactly once), it does not call
 * sr_scsi_done() itself, and it does not go on to submit the write
 * (sr_crypto_dev_rw / sr_raid1c_dev_rw are not called).  When
 * crypto_invoke() succeeds the write is submitted once and nothing is
 * completed here.
 *
 * Model: a write xs (SCSI_DATA_OUT, no rebuild flag) on an arbitrary
 * workunit; sr_validate_io succeeds; sr_crypto_prepare returns a crwu
 * (zeroed, with a crypto request pointer); crypto_invoke fails or
 * succeeds (arbitrary); sr_*_dev_rw and sr_scsi_done are counting models.
 * Not covered: sr_crypto_prepare and the real crypto framework; the
 * read path; what sr_scsi_cmd does with the returned error (the review's
 * concern that sr_raid_recreate_wu / sr_rebuild panic or fail on a
 * non-zero sd_scsi_rw result is outside this target).
 */
#include "bio.h"

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/device.h>
#include <sys/ioctl.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/kernel.h>
#include <sys/disk.h>
#include <sys/rwlock.h>
#include <sys/queue.h>
#include <sys/fcntl.h>
#include <sys/disklabel.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/sensors.h>
#include <sys/stat.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/dkio.h>
#include <sys/task.h>
#include <crypto/cryptodev.h>
#include <crypto/rijndael.h>
#include <crypto/md5.h>
#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <crypto/hmac.h>
#include <scsi/scsi_all.h>
#include <scsi/scsiconf.h>
#include <scsi/scsi_disk.h>
#include <dev/softraidvar.h>
#include "cbmc_harness.h"

int sr_crypto_rw(struct sr_workunit *);

static int g_invoke_fail, g_dev_rw, g_done;

int
model_validate_io(struct sr_workunit *wu, daddr_t *blk, const char *func)
{
	*blk = 0;
	return (0);
}

struct sr_crypto_wu *
model_prepare(struct sr_workunit *wu, struct sr_crypto *mdd, int encrypt)
{
	static struct cryptop crp;
	struct sr_crypto_wu *crwu = CBMC_NEW(struct sr_crypto_wu);

	crwu->cr_crp = &crp;
	return (crwu);
}

int
model_invoke(struct cryptop *crp)
{
	g_invoke_fail = nondet_int();
	return (g_invoke_fail ? ENOMEM : 0);
}

int
model_crypto_dev_rw(struct sr_workunit *wu, struct sr_crypto_wu *crwu)
{
	g_dev_rw++;
	return (0);
}

void
model_scsi_done(struct sr_discipline *sd, struct scsi_xfer *xs)
{
	g_done++;
}

int
main(void)
{
	struct sr_workunit *wu = CBMC_NEW(struct sr_workunit);
	int rv;

	wu->swu_xs = CBMC_NEW(struct scsi_xfer);
	wu->swu_dis = CBMC_NEW(struct sr_discipline);
	wu->swu_xs->flags = SCSI_DATA_OUT;
	wu->swu_flags = 0;

	rv = sr_crypto_rw(wu);

	if (g_invoke_fail) {
		__CPROVER_assert(rv != 0, "softraid: crypto failure returned");
		__CPROVER_assert(wu->swu_xs->error == XS_DRIVER_STUFFUP,
		    "softraid: failed write marked STUFFUP");
		__CPROVER_assert(g_done == 0,
		    "softraid: xs not completed by the failing function");
		__CPROVER_assert(g_dev_rw == 0,
		    "softraid: write not submitted after encryption failed");
	} else {
		__CPROVER_assert(g_dev_rw == 1 && g_done == 0,
		    "softraid: encrypted write submitted once");
	}
	return (0);
}
