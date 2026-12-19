/*
 * ext2fs_readdir(): the loop of cb21eda8d0f (old) and of the cleanup
 * (new) take the same step from every state.  Run:
 *   cbmc --signed-overflow-check --unsigned-overflow-check \
 *       --conversion-check readdir_step.c
 *
 * The two loops differ only in their condition, the skip test and the
 * position update; the rest of the body is the same text, operating on
 * dp and off.  Old state: dp, off.  New state: pos, off, with
 * dp = dirbuf + pos.  Both start at dp = dirbuf (pos 0) with the same
 * off.  If from every state the two take the same branch and move off
 * and pos alike, they agree on every iteration (induction on the
 * iteration count; no bound on it).
 *
 * The expressions below are copied from the two versions, with
 * fs->e2fs_bsize as bsize, letoh16(dp->e2d_reclen) as the raw u_int16_t
 * (amd64), dp->e2d_namlen as namlen, and the pointer differences
 * dirbuf + readcnt - (char *)dp written as the ptrdiff_t they are.
 *
 * Inputs: any power-of-two block size from 1024 to 65536 (a superset:
 * e2fs_sbcheck allows 1024 to 4096), any offset off >= 0, any readcnt up to MAXBSIZE (the
 * buffer is at most that), any pos up to readcnt + bsize (the skip adds
 * at most bsize past an iteration that started below readcnt), any
 * reclen and namlen.
 *
 * VERIFIED (0 of 51 properties failed, under a second; 28 of them
 * without the three checks).  Three mutants
 * of the new side, each FAILED: "reclen >= blkleft" for "reclen >
 * blkleft"; "reclen > bufleft" dropped; loop test "pos < readcnt".
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define EXT2FS_DIRSIZ(len)	(( 8 + len + 3) &~ 3)
#define MAXBSIZE		(64 * 1024)

int nondet_int(void);
int64_t nondet_int64(void);
size_t nondet_size(void);
uint16_t nondet_u16(void);
uint8_t nondet_u8(void);

int
main(void)
{
	int lg = nondet_int();
	int32_t bsize;
	int64_t off = nondet_int64();
	size_t readcnt = nondet_size(), pos = nondet_size();
	uint16_t raw = nondet_u16();
	uint8_t namlen = nondet_u8();

	__CPROVER_assume(lg >= 10 && lg <= 16);
	bsize = 1 << lg;
	__CPROVER_assume(off >= 0 && off <= INT64_MAX - 2 * MAXBSIZE);
	__CPROVER_assume(readcnt <= MAXBSIZE);
	__CPROVER_assume(pos <= readcnt + bsize);

	/* old: dp = dirbuf + pos */
	ptrdiff_t left = (ptrdiff_t)readcnt - (ptrdiff_t)pos;
	int o_loop = (ptrdiff_t)pos < (ptrdiff_t)readcnt &&
	    left >= EXT2FS_DIRSIZ(0);
	/* new */
	int n_loop = pos + EXT2FS_DIRSIZ(0) <= readcnt;

	assert(o_loop == n_loop);
	if (!o_loop)
		return 0;

	/* old body, up to the skip test */
	int boff = off & (bsize - 1);
	int tail = bsize - boff < EXT2FS_DIRSIZ(0);
	int e2d_reclen = raw;
	int o_skip = tail ||
	    e2d_reclen < EXT2FS_DIRSIZ(namlen) ||
	    e2d_reclen % 4 != 0 ||
	    e2d_reclen > bsize - boff ||
	    e2d_reclen > left;
	int64_t o_off_skip = off + (bsize - boff);
	size_t o_pos_skip = pos + (bsize - boff);
	int64_t o_off_take = off + e2d_reclen;
	size_t o_pos_take = pos + e2d_reclen;

	/* new body, up to the skip test */
	int reclen = raw;
	int blkleft = bsize - (off & (bsize - 1));
	size_t bufleft = readcnt - pos;
	int n_skip = reclen < EXT2FS_DIRSIZ(namlen) ||
	    reclen % 4 != 0 ||
	    reclen > blkleft || reclen > bufleft;
	int64_t n_off_skip = off + blkleft;
	size_t n_pos_skip = pos + blkleft;
	int64_t n_off_take = off + reclen;
	size_t n_pos_take = pos + reclen;

	assert(o_skip == n_skip);
	if (o_skip) {
		assert(o_off_skip == n_off_skip && o_pos_skip == n_pos_skip);
		/* the next state is again in the input range */
		assert(n_pos_skip <= readcnt + bsize);
	} else {
		assert(o_off_take == n_off_take && o_pos_take == n_pos_take);
		assert(n_pos_take <= readcnt);
		/* the entry, with its name, lies in the bytes read */
		assert(pos + EXT2FS_DIRSIZ(namlen) <= readcnt);
	}
	/* the redundant term: tail implies a skip by the other tests */
	assert(!tail || reclen < EXT2FS_DIRSIZ(namlen) || reclen > blkleft);
	return 0;
}
