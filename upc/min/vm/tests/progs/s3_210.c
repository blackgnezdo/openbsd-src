/*
 * 1.210: helper for the 1.210 suite.  Makes block pointer 0 of a file on an
 * unmounted UFS2 filesystem point 2^32 blocks further (a corrupt or crafted
 * image).
 *
 * usage: s3_210 patch RAWDEV INO
 *
 * The verdict is given by the suite (dmesg): stock ffs_blkfree() tests
 * (u_int)bno, so 2^32+k passes as k, picks cylinder group (2^32+k)/fpg and
 * silently fails in ffs_cgread(); patched, it rejects the pointer with a
 * "bad block" message.
 */
#include "s1_common.h"
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>

int
main(int argc, char **argv)
{
	static union { struct fs fs; char pad[8192]; } sbu;
	char sec[512];
	struct fs *fs = &sbu.fs;
	struct ufs2_dinode *dp;
	off_t off, base;
	int64_t old;
	ino_t ino;
	int fd;

	if (argc != 4 || strcmp(argv[1], "patch") != 0)
		errx(1, "usage: s3_210 patch RAWDEV INO");
	ino = strtoull(argv[3], NULL, 10);
	if ((fd = open(argv[2], O_RDWR)) == -1)
		err(1, "open %s", argv[2]);
	if (pread(fd, &sbu, sizeof sbu, SBLOCK_UFS2) != sizeof sbu)
		err(1, "read superblock");
	if (fs->fs_magic != FS_UFS2_MAGIC)
		errx(1, "not a UFS2 filesystem (magic 0x%x)", fs->fs_magic);
	off = (off_t)ino_to_fsba(fs, ino) * fs->fs_fsize +
	    (off_t)ino_to_fsbo(fs, ino) * sizeof(struct ufs2_dinode);
	base = off & ~(off_t)511;
	if (pread(fd, sec, sizeof sec, base) != sizeof sec)
		err(1, "read inode sector at %lld", (long long)base);
	dp = (struct ufs2_dinode *)(sec + (off - base));
	old = dp->di_db[0];
	if (old == 0 || dp->di_size == 0)
		errx(1, "inode %llu has no block 0 (db0 %lld size %lld)",
		    (unsigned long long)ino, (long long)old, (long long)dp->di_size);
	dp->di_db[0] = old + ((int64_t)1 << 32);
	if (pwrite(fd, sec, sizeof sec, base) != sizeof sec)
		err(1, "write inode sector");
	s1info("inode %llu: db[0] %lld -> %lld (fs_size %lld, fpg %d, ncg %d)",
	    (unsigned long long)ino, (long long)old, (long long)dp->di_db[0],
	    (long long)fs->fs_size, fs->fs_fpg, fs->fs_ncg);
	close(fd);
	return 0;
}
