/*
 * Shared helpers of the S4 programs: read the superblock of an FFS on a vnd
 * and cut the backing file of the vnd short, so that reads of the buffer
 * cache beyond the cut return fewer bytes than asked WITHOUT an error
 * (vndstrategy() passes the vn_rdwr() residual count on, B_ERROR is not set:
 * bread() succeeds with b_resid != 0).
 */
#include "s1_common.h"
#include <sys/dkio.h>
#include <sys/mount.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>

static union { struct fs fs; char pad[8192]; } s4_sbu;
#define S4FS (&s4_sbu.fs)
static char s4_why[256];

/*
 * s4_open_fs RAW POFF: open RAW (partition a of a vnd, e.g. /dev/rvnd0a),
 * read the superblock into S4FS, store the byte offset of the partition in
 * the vnd in *POFF.  Returns the descriptor or -1 (s4_why says why).
 */
static int
s4_open_fs(const char *raw, off_t *poff)
{
	struct disklabel dl;
	int fd;

	if ((fd = open(raw, O_RDONLY)) == -1) {
		snprintf(s4_why, sizeof s4_why, "open %s: %s", raw,
		    strerror(errno));
		return -1;
	}
	memset(&dl, 0, sizeof dl);
	if (ioctl(fd, DIOCGDINFO, &dl) == -1) {
		snprintf(s4_why, sizeof s4_why, "DIOCGDINFO %s: %s", raw,
		    strerror(errno));
		close(fd);
		return -1;
	}
	*poff = (off_t)DL_GETPOFFSET(&dl.d_partitions[0]) * dl.d_secsize;
	if (pread(fd, &s4_sbu, sizeof s4_sbu, SBLOCK_UFS2) == sizeof s4_sbu &&
	    S4FS->fs_magic == FS_UFS2_MAGIC)
		return fd;
	if (pread(fd, &s4_sbu, sizeof s4_sbu, SBLOCK_UFS1) == sizeof s4_sbu &&
	    S4FS->fs_magic == FS_UFS1_MAGIC)
		return fd;
	snprintf(s4_why, sizeof s4_why, "no FFS superblock on %s", raw);
	close(fd);
	return -1;
}

/*
 * s4_cut BACKING SIZE: truncate the backing file of the vnd to SIZE bytes.
 * Refuses to extend it.  Returns 0 or -1 (s4_why says why).
 */
static int
s4_cut(const char *backing, off_t size)
{
	struct stat sb;

	if (stat(backing, &sb) == -1) {
		snprintf(s4_why, sizeof s4_why, "stat %s: %s", backing,
		    strerror(errno));
		return -1;
	}
	if (sb.st_size <= size) {
		snprintf(s4_why, sizeof s4_why,
		    "backing file is %lld bytes, the cut %lld is not inside it",
		    (long long)sb.st_size, (long long)size);
		return -1;
	}
	if (truncate(backing, size) == -1) {
		snprintf(s4_why, sizeof s4_why, "truncate %s: %s", backing,
		    strerror(errno));
		return -1;
	}
	return 0;
}
