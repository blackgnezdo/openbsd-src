/*
 * Harness: ext2fs_dirconv2ffs() of sys/ufs/ext2fs/ext2fs_lookup.c
 * (#included), the conversion of one ext2 directory entry to a
 * struct dirent for getdents(2).  Arbitrary superblock revision and
 * incompatible features, an arbitrary entry (or one whose type byte the
 * write side stored, see below), arbitrary contents of the dirent before
 * the call.  strncpy is the libkern one.
 *
 * FT: the file system records a file type in its entries, which is the
 * condition the write side (ext2fs_direnter, ext2fs_mkdir) tests before
 * it stores e2d_type: rev > E2FS_REV0 and EXT2F_INCOMPAT_FTYPE.  In a
 * rev 0 entry the type byte is the high byte of a 16-bit name length.
 *
 * Properties:
 *   - d_type: with FT, the ext2 file type mapped as the ext2 spec gives
 *     it (a table of its own here), DT_UNKNOWN for 0 and for types
 *     >= EXT2_FT_MAX; without FT, DT_UNKNOWN whatever the type byte is;
 *   - round trip: for an entry the write side made for an inode of an
 *     arbitrary mode (e2d_type = FT ? inot2ext2dt(IFTODT(mode)) : 0),
 *     d_type is IFTODT(mode) with FT and a file format getdents knows
 *     (FIFO, CHR, DIR, BLK, REG, LNK, SOCK), DT_UNKNOWN otherwise;
 *   - d_fileno, d_namlen and the name are those of the entry, the bytes
 *     after the name are 0, d_off is 0 and d_reclen is DIRENT_SIZE
 *     (names of up to NAMEMAX bytes: the type does not depend on them).
 */
#include "cbmc_harness.h"
#include "ext2fs_lookup.c"

#ifndef NAMEMAX
#define NAMEMAX	8
#endif

void	ufs_dirbad(struct inode *ip, doff_t offset, char *how) { }

static u_int8_t
spec_dt(u_int8_t ft)
{
	static const u_int8_t t[EXT2_FT_MAX] = {
		[EXT2_FT_UNKNOWN] = DT_UNKNOWN,
		[EXT2_FT_REG_FILE] = DT_REG,
		[EXT2_FT_DIR] = DT_DIR,
		[EXT2_FT_CHRDEV] = DT_CHR,
		[EXT2_FT_BLKDEV] = DT_BLK,
		[EXT2_FT_FIFO] = DT_FIFO,
		[EXT2_FT_SOCK] = DT_SOCK,
		[EXT2_FT_SYMLINK] = DT_LNK,
	};

	return (ft < EXT2_FT_MAX ? t[ft] : DT_UNKNOWN);
}

int
main(void)
{
	static struct ext2fs e2fs;
	static struct ext2fs_direct de;
	static struct dirent d;
	u_int16_t mode = nondet_ushort();
	int ft, written, fmt, known;
	size_t i = nondet_ulong(), n;

	e2fs.e2fs_rev = nondet_uint();
	e2fs.e2fs_features_incompat = nondet_uint();
	__CPROVER_havoc_object(&de);
	__CPROVER_havoc_object(&d);
	__CPROVER_assume(de.e2d_namlen <= NAMEMAX);
	ft = e2fs.e2fs_rev > E2FS_REV0 &&
	    (e2fs.e2fs_features_incompat & EXT2F_INCOMPAT_FTYPE);

	/* the type byte as ext2fs_direnter/ext2fs_mkdir store it */
	written = nondet_bool();
	if (written)
		de.e2d_type = ft ? inot2ext2dt(IFTODT(mode)) : 0;

	ext2fs_dirconv2ffs(&e2fs, &de, &d);

	__CPROVER_assert(d.d_type == (ft ? spec_dt(de.e2d_type) : DT_UNKNOWN),
	    "dirconv: d_type is the spec mapping with FT, DT_UNKNOWN without");
	fmt = IFTODT(mode);
	known = fmt == DT_FIFO || fmt == DT_CHR || fmt == DT_DIR ||
	    fmt == DT_BLK || fmt == DT_REG || fmt == DT_LNK || fmt == DT_SOCK;
	if (written)
		__CPROVER_assert(d.d_type == (ft && known ? fmt : DT_UNKNOWN),
		    "dirconv: round trip of the inode's file format");

	__CPROVER_assert(d.d_fileno == letoh32(de.e2d_ino), "dirconv: d_fileno");
	__CPROVER_assert(d.d_namlen == de.e2d_namlen, "dirconv: d_namlen");
	__CPROVER_assert(d.d_off == 0, "dirconv: d_off 0");
	__CPROVER_assert(d.d_reclen == DIRENT_SIZE(&d), "dirconv: d_reclen");
	__CPROVER_assume(i < sizeof(d.d_name));
	/* the name: the entry's bytes up to d_namlen or a NUL, then 0 */
	n = 0;
	while (n < de.e2d_namlen && de.e2d_name[n] != 0)
		n++;
	__CPROVER_assert(d.d_name[i] == (i < n ? de.e2d_name[i] : 0),
	    "dirconv: d_name");
	return (0);
}
