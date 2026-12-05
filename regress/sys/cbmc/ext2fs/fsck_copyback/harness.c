/*
 * Harness: copyback_sb() of sbin/fsck_ext2fs/setup.c (#included, with
 * stand-ins for the userland headers in ustub/: the file is compiled as
 * userland code against the kernel's ufs/ext2fs headers), the function
 * behind sbdirty(): fsck keeps the superblock it checks in sblock.e2fs
 * (loaded from the disk buffer sblk with e2fs_sbload) and writes it back
 * with copyback_sb(), which copies the fields fsck can change into the
 * buffer that is written to the disk.  cc3ce0af6 split the times of the
 * superblock into a 32 bit field and a u_int8_t _hi field and made fsck
 * set wtime and lastfsck with e2fs_set_time (main.c: "e2fs_set_time(
 * &sblock.e2fs, e2fs_wtime, t)").
 *
 * Property: after the load (or, for the alternate superblock that
 * setup.c writes with copyback_sb(&asblk), with sblock's times unrelated
 * to the buffer's), the update of wtime and lastfsck that main.c does when
 * fsck modified the file system, and copyback_sb(), the buffer that goes
 * to the disk holds the times sblock holds ("copyback_sb: ...
 * reaches the disk buffer", e2fs_time of both).  The disk buffer's
 * content is arbitrary (a superblock written by another OS: a _hi
 * byte other than 0 is a valid superblock), t is any time in [0, 2^40)
 * (fsck's time(3), a time from the clock).
 *
 * Models: none; every function the harness calls is the real one.  The
 * host is little endian: letoh32 and letoh16 do nothing, e2fs_sbload is a
 * memcpy.
 */
#include "cbmc_harness.h"
#include <sys/param.h>
/*
 * CBMC 6.8 reads a non-first member of a union of pointers (b_un.b_fs)
 * back as an arbitrary value (README "Known limits"; diffblue/cbmc#9447).
 * copyback_sb uses only b_fs, so the union becomes a struct.
 */
#define union struct
#include "setup.c"
#undef union

/* defined by main.c */
struct bufarea	bufhead, sblk, asblk;
struct m_ext2fs	sblock;

static struct bufarea	bp;

int
main(void)
{
	time_t t = nondet_long() & 0xffffffffffLL;
	struct ext2fs *disk;

	disk = CBMC_NEW(struct ext2fs);
	bp.b_un.b_fs = disk;

	disk->e2fs_mtime = nondet_uint();
	disk->e2fs_mtime_hi = nondet_uchar();
	disk->e2fs_wtime = nondet_uint();
	disk->e2fs_wtime_hi = nondet_uchar();
	disk->e2fs_lastfsck = nondet_uint();
	disk->e2fs_lastfsck_hi = nondet_uchar();

	if (nondet_bool()) {
		/* readsb: e2fs_sbload(sblk.b_un.b_fs, &sblock.e2fs) and
		 * copyback_sb(&sblk): sblock came from this buffer */
		sblock.e2fs = *disk;
	} else {
		/* setup.c: copyback_sb(&asblk) with sblock loaded from
		 * sblk: the buffer is the alternate superblock, its times
		 * are not sblock's */
		sblock.e2fs.e2fs_mtime = nondet_uint();
		sblock.e2fs.e2fs_mtime_hi = nondet_uchar();
		sblock.e2fs.e2fs_wtime = nondet_uint();
		sblock.e2fs.e2fs_wtime_hi = nondet_uchar();
		sblock.e2fs.e2fs_lastfsck = nondet_uint();
		sblock.e2fs.e2fs_lastfsck_hi = nondet_uchar();
	}
	/* main.c, checkfilesys: if (fsmodified) */
	if (nondet_bool()) {
		e2fs_set_time(&sblock.e2fs, e2fs_wtime, t);
		e2fs_set_time(&sblock.e2fs, e2fs_lastfsck, t);
	}

	copyback_sb(&bp);

	__CPROVER_assert(e2fs_time(disk, e2fs_mtime) ==
	    e2fs_time(&sblock.e2fs, e2fs_mtime),
	    "copyback_sb: mtime reaches the disk buffer");
	__CPROVER_assert(e2fs_time(disk, e2fs_wtime) ==
	    e2fs_time(&sblock.e2fs, e2fs_wtime),
	    "copyback_sb: wtime reaches the disk buffer");
	__CPROVER_assert(e2fs_time(disk, e2fs_lastfsck) ==
	    e2fs_time(&sblock.e2fs, e2fs_lastfsck),
	    "copyback_sb: lastfsck reaches the disk buffer");
	return (0);
}
