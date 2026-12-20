/*
 * 1.211: UFS2 inode block initialisation must be written before the
 * allocation is committed.
 *
 * usage: s3_211 prep RAWDEV DIR       (all writes still work)
 *        s3_211 boom DIR NEXTINO IPG  (writes now fail)
 *
 * ffs_nodealloccg() initialises the next block of inodes when the inode it
 * hands out is within INOPB of cg_initediblk (ipref + INOPB > cg_initediblk).
 * prep reads cylinder group 0 from the raw device (after sync), prints
 *   PREP <cg_initediblk> <fs_ipg> <fs_ncg> <next inode>
 * and creates files in DIR until the next inode to be handed out is the first
 * one that triggers the initialisation.  The suite then makes every write to
 * the device fail (the filesystem is mounted async, so ordinary inode updates
 * are delayed and do not notice) and calls boom, which creates one file:
 *   stock:   the bawrite() of the new inode block is lost silently and the
 *            file gets inode NEXTINO in cylinder group 0
 *   patched: the B_NOCACHE bwrite() fails, cg 0 is left alone: ENOSPC (one
 *            cylinder group) or an inode of another cylinder group (>= IPG)
 */
#include "s1_common.h"
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>

static int
rd(const char *raw, unsigned *inited, unsigned *ipg, int *ncg, unsigned *inopb)
{
	static union { struct fs fs; char pad[8192]; } sbu;
	struct fs *fs = &sbu.fs;
	struct cg *cgp;
	char *cgb;
	int fd;

	sync();
	sleep(2);
	if ((fd = open(raw, O_RDONLY)) == -1)
		err(1, "open %s", raw);
	if (pread(fd, &sbu, sizeof sbu, SBLOCK_UFS2) != sizeof sbu)
		err(1, "read superblock");
	if (fs->fs_magic != FS_UFS2_MAGIC)
		errx(1, "not UFS2 (magic 0x%x)", fs->fs_magic);
	if ((cgb = malloc(fs->fs_cgsize)) == NULL)
		err(1, "malloc");
	if (pread(fd, cgb, fs->fs_cgsize, (off_t)cgtod(fs, 0) * fs->fs_fsize) !=
	    (ssize_t)fs->fs_cgsize)
		err(1, "read cg 0");
	cgp = (struct cg *)cgb;
	if (cgp->cg_magic != CG_MAGIC)
		errx(1, "cg 0 magic 0x%x", cgp->cg_magic);
	*inited = cgp->cg_initediblk;
	*ipg = fs->fs_ipg;
	*ncg = fs->fs_ncg;
	*inopb = INOPB(fs);
	free(cgb);
	close(fd);
	return 0;
}

static int
prep(const char *raw, const char *dir)
{
	struct stat sb;
	char name[PATH_MAX];
	unsigned cur, cur2, ipg, inopb, target = 0;
	int fd, i = 0, round, ncg;

	rd(raw, &cur, &ipg, &ncg, &inopb);
	for (round = 0; round < 20; round++) {
		if (cur < 2 * inopb)
			errx(1, "cg_initediblk %u too small", cur);
		/* inodes up to cur - inopb do not trigger an initialisation */
		target = cur - inopb;
		for (;; i++) {
			snprintf(name, sizeof name, "%s/p%d", dir, i);
			if ((fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600)) == -1)
				err(1, "create %s", name);
			if (fstat(fd, &sb) == -1)
				err(1, "fstat");
			close(fd);
			if (sb.st_ino >= target)
				break;
			if (i > 100000)
				errx(1, "inode %u never reached", target);
		}
		if (sb.st_ino != target)
			errx(1, "inode %llu jumped over %u", (unsigned long long)sb.st_ino, target);
		rd(raw, &cur2, &ipg, &ncg, &inopb);
		if (cur2 == cur)
			break;
		cur = cur2;
	}
	if (round == 20)
		errx(1, "cg_initediblk keeps moving");
	printf("PREP %u %u %d %u\n", cur, ipg, ncg, target + 1);
	fflush(stdout);
	return 0;
}

static int
boom(const char *dir, unsigned next, unsigned ipg)
{
	struct stat sb;
	char name[PATH_MAX];
	int fd, e;

	snprintf(name, sizeof name, "%s/boom", dir);
	fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600);
	e = errno;
	if (fd == -1) {
		s1info("create after the writes started to fail: %s", strerror(e));
		if (e == ENOSPC)
			s1chk("1.211", "OK", "the allocation that needed a new inode block was refused (ENOSPC) because the block's write failed");
		else
			s1chk("1.211", "SKIP", "create failed with %s, expected ENOSPC or success", strerror(e));
		return 0;
	}
	if (fstat(fd, &sb) == -1)
		err(1, "fstat");
	close(fd);
	s1info("create after the writes started to fail: inode %llu (expected %u in group 0 on stock; %u per group)",
	    (unsigned long long)sb.st_ino, next, ipg);
	if (sb.st_ino >= ipg)
		s1chk("1.211", "OK", "inode %llu comes from another cylinder group: group 0 refused the allocation whose inode block write failed",
		    (unsigned long long)sb.st_ino);
	else if (sb.st_ino == next)
		s1chk("1.211", "BUG", "inode %llu was allocated in group 0 although the write of the inode block it initialised failed (cg_initediblk advanced over it)",
		    (unsigned long long)sb.st_ino);
	else
		s1chk("1.211", "SKIP", "inode %llu in group 0, expected %u", (unsigned long long)sb.st_ino, next);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc == 4 && strcmp(argv[1], "prep") == 0)
		return prep(argv[2], argv[3]);
	if (argc == 5 && strcmp(argv[1], "boom") == 0)
		return boom(argv[2], strtoul(argv[3], NULL, 10),
		    strtoul(argv[4], NULL, 10));
	errx(1, "usage: s3_211 prep RAWDEV DIR | boom DIR NEXTINO IPG");
}
