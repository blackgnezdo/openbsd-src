/*
 * 1.125: softraid counted a rebuild (sd_reb_active) only inside the rebuild
 * thread, which starts later (kthread_create_deferred).  A volume deleted in
 * that window was freed under the thread.
 *
 * usage: s2_125 VOLUME CHUNKDEV VOLID
 *   VOLUME   the volume's disk name (sd3)
 *   CHUNKDEV the block device to rebuild onto (/dev/sd1e)
 *   VOLID    the volume's index in the softraid list (0: the only volume)
 *
 * The volume is degraded.  One BIOCSETSTATE(BIOC_SSREBUILD), which only
 * queues the thread, is followed at once by BIOCDELETERAID of the same
 * volume from the same process (a few microseconds apart, a bioctl(8)
 * after bioctl(8) is slower than the thread start).
 * Prints "INFO 125 setstate=E delete=E": errno of the two ioctls.  The
 * verdict is the caller's (a stock kernel panics or not; this prints nothing
 * conclusive itself).
 */
#include "s1_common.h"
#include <dev/biovar.h>

int
main(int argc, char **argv)
{
	struct bio_locate bl;
	struct bioc_setstate bs;
	struct bioc_deleteraid bd;
	struct stat sb;
	int fd, e1, e2;

	if (argc != 4)
		errx(1, "usage: s2_125 VOLUME CHUNKDEV VOLID");
	if (stat(argv[2], &sb) == -1)
		err(1, "stat %s", argv[2]);
	if ((fd = open("/dev/bio", O_RDWR)) == -1)
		err(1, "/dev/bio");
	memset(&bl, 0, sizeof bl);
	bl.bl_name = "softraid0";
	if (ioctl(fd, BIOCLOCATE, &bl) == -1)
		err(1, "BIOCLOCATE");
	memset(&bs, 0, sizeof bs);
	bs.bs_bio.bio_cookie = bl.bl_bio.bio_cookie;
	bs.bs_status = BIOC_SSREBUILD;
	bs.bs_volid = atoi(argv[3]);
	bs.bs_other_id_type = BIOC_SSOTHER_DEVT;
	bs.bs_other_id = sb.st_rdev;
	memset(&bd, 0, sizeof bd);
	bd.bd_bio.bio_cookie = bl.bl_bio.bio_cookie;
	strlcpy(bd.bd_dev, argv[1], sizeof bd.bd_dev);
	e1 = ioctl(fd, BIOCSETSTATE, &bs) == -1 ? errno : 0;
	e2 = ioctl(fd, BIOCDELETERAID, &bd) == -1 ? errno : 0;
	printf("INFO 125 setstate=%d delete=%d\n", e1, e2);
	close(fd);
	return 0;
}
