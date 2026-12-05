/*
 * Harness: the split superblock times of sys/ufs/ext2fs/ext2fs.h
 * (#included from the staged copy): struct ext2fs, __e2fs_set_time(),
 * e2fs_time() and e2fs_set_time(), added by cc3ce0af6.  Users: the kernel
 * (ext2fs_mountroot: inittodr(e2fs_time(wtime)), ext2fs_mount and
 * ext2fs_sync: e2fs_set_time(wtime, gettime())), newfs_ext2fs, fsck_ext2fs.
 * The superblock is read from and written to the disk as the 1024 bytes
 * of this struct (e2fs_sbload, e2fs_sbsave: memcpy of SBSIZE bytes), so
 * the layout is the on-disk format: the new fields were carved out of
 * e2fs_reserved.  The byte order of the macros (low half in the 32 bit
 * field, bits 32..39 in the u_int8_t after e2fs_chksum_seed) is the
 * ext4 on-disk format (s_wtime_hi at 0x274 ...), checked below on a
 * little endian host.
 *
 * Properties:
 *   - layout: sizeof(struct ext2fs) is SBSIZE, every field the commit
 *     added or moved is at the offset of the ext4 superblock, and the
 *     fields before them did not move ("layout: ...");
 *   - e2fs_time of any superblock is low | hi << 32: the low half is
 *     zero extended (not sign extended) and the result is in [0, 2^40)
 *     ("e2fs_time: ...");
 *   - e2fs_set_time of any time_t t stores t mod 2^40: reading it back
 *     gives t for 0 <= t < 2^40 and t & (2^40 - 1) otherwise (a time
 *     before 1970 is stored as a time in the year 36812: no caller
 *     passes one, gettime() and tv_sec of the clock are not negative);
 *     the bytes of the superblock are the little endian low half at
 *     the field's offset and the byte t >> 32 at the _hi field's
 *     offset ("e2fs_set_time: ...");
 *   - it writes the two fields and no other byte of the superblock
 *     ("e2fs_set_time: no other byte changes": an arbitrary byte
 *     position is followed through the call).
 * All six attributes that have a _hi field are covered for reading;
 * wtime, mtime, lastfsck and mkfs_time (the four the code sets) for
 * writing.
 *
 * Not covered: the users (what inittodr does with a base up to 2^40 - 1
 * is MD code; the userland tools do not compile here); big endian
 * hosts (e2fs_sb_bswap memcpy()s the struct before swapping the fields it
 * knows, so the u_int8_t _hi fields survive; e2fs_encoding,
 * e2fs_encoding_flags and e2fs_orphan_file_inum are not swapped and not
 * used).
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/systm.h>
#include "ext2fs.h"

#define MASK40	0xffffffffffLL

#define OFF(f, o)	__CPROVER_assert(offsetof(struct ext2fs, f) == (o), \
			    "layout: " #f " at " #o)

#define READ_CHECK(a) do {						\
	time_t t = e2fs_time(&sb, a);					\
	__CPROVER_assert(t == (time_t)sb.a + ((time_t)sb.a ## _hi << 32),	\
	    "e2fs_time: low | hi << 32");				\
	__CPROVER_assert(t >= 0 && t <= MASK40,				\
	    "e2fs_time: zero extended, in [0, 2^40)");			\
} while (0)

/* set one attribute, check it and (an arbitrary byte of) the rest */
#define SET_CHECK(a, lowoff, hioff) do {				\
	struct ext2fs before = sb;					\
	unsigned int i = nondet_uint();					\
	unsigned char *b = (unsigned char *)&before;			\
	unsigned char *n = (unsigned char *)&sb;			\
	if (i >= SBSIZE)						\
		i = SBSIZE - 1;						\
	e2fs_set_time(&sb, a, t);					\
	__CPROVER_assert(e2fs_time(&sb, a) == (t & MASK40),		\
	    "e2fs_set_time: stores t mod 2^40");			\
	if (t >= 0 && t <= MASK40)					\
		__CPROVER_assert(e2fs_time(&sb, a) == t,		\
		    "e2fs_set_time: reads back t in [0, 2^40)");	\
	__CPROVER_assert(n[hioff] == (unsigned char)(t >> 32) &&	\
	    n[lowoff] == (unsigned char)t &&				\
	    n[lowoff + 1] == (unsigned char)(t >> 8) &&			\
	    n[lowoff + 2] == (unsigned char)(t >> 16) &&		\
	    n[lowoff + 3] == (unsigned char)(t >> 24),			\
	    "e2fs_set_time: bytes at the ext4 offsets");		\
	if ((i < (lowoff) || i >= (lowoff) + 4) && i != (hioff))	\
		__CPROVER_assert(n[i] == b[i],				\
		    "e2fs_set_time: no other byte changes");		\
} while (0)

int
main(void)
{
	struct ext2fs sb;		/* arbitrary content */
	time_t t = nondet_long();	/* any time_t */

	/* the size, and the fields in the order of struct ext4_super_block */
	__CPROVER_assert(sizeof(struct ext2fs) == SBSIZE,
	    "layout: sizeof(struct ext2fs) is SBSIZE");
	OFF(e2fs_mtime, 0x2c);
	OFF(e2fs_wtime, 0x30);
	OFF(e2fs_lastfsck, 0x40);
	OFF(e2fs_mkfs_time, 0x108);
	OFF(e2fs_first_errtime, 0x198);
	OFF(e2fs_last_errtime, 0x1cc);
	OFF(e2fs_chksum_seed, 0x270);
	OFF(e2fs_wtime_hi, 0x274);
	OFF(e2fs_mtime_hi, 0x275);
	OFF(e2fs_mkfs_time_hi, 0x276);
	OFF(e2fs_lastfsck_hi, 0x277);
	OFF(e2fs_first_errtime_hi, 0x278);
	OFF(e2fs_last_errtime_hi, 0x279);
	OFF(e2fs_first_errcode, 0x27a);
	OFF(e2fs_last_errcode, 0x27b);
	OFF(e2fs_encoding, 0x27c);
	OFF(e2fs_encoding_flags, 0x27e);
	OFF(e2fs_orphan_file_inum, 0x280);
	OFF(e2fs_reserved, 0x284);
	OFF(e2fs_sbchksum, 0x3fc);

	READ_CHECK(e2fs_mtime);
	READ_CHECK(e2fs_wtime);
	READ_CHECK(e2fs_lastfsck);
	READ_CHECK(e2fs_mkfs_time);
	READ_CHECK(e2fs_first_errtime);
	READ_CHECK(e2fs_last_errtime);

	switch (nondet_uint() % 4) {
	case 0:
		SET_CHECK(e2fs_wtime, 0x30, 0x274);
		break;
	case 1:
		SET_CHECK(e2fs_mtime, 0x2c, 0x275);
		break;
	case 2:
		SET_CHECK(e2fs_lastfsck, 0x40, 0x277);
		break;
	default:
		SET_CHECK(e2fs_mkfs_time, 0x108, 0x276);
		break;
	}
	return (0);
}
