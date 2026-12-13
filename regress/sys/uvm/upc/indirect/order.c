/*
 * Copyright (c) 2026 Chris Cappuccio
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* Exercise the kernel's range completion with recording buffer operations. */
#include <sys/types.h>

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef NDEBUG
#error order regressions require enabled assertions
#endif
#ifndef __OpenBSD__
#define daddr_t int64_t
#endif
#define NDADDR 12
#define NIADDR 3
#define B_DELWRI 1
#define B_NOCACHE 2
#define IO_SYNC 1
#define IO_UNIT 2
#define IO_BACKING_FILE 4
#define UVM_PC_SYNC 1
#define UVM_PC_RETRYMAP (-100)
#define VN_IO_MAPRETRY 8
#ifndef ERESTART
#define ERESTART (-1)
#endif
#define KASSERT assert
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define ISSET(v, flag) ((v) & (flag))
#define SET(v, flag) ((v) |= (flag))
#define VTOI(v) ((v)->ip)
#define VFSTOUFS(m) (m)
#define MNINDIR(m) ((m)->fan)
#define NINDIR(f) ((f)->fan)
#define lblkno(f,off) ((off) / (f)->fs_bsize)
#define lblktosize(f,lbn) ((lbn) * (f)->fs_bsize)
#define blkoff(f,off) ((off) % (f)->fs_bsize)

struct ufsmount { int fan; };
struct fs { int fan, fs_bsize; };
struct inode { struct fs *i_fs; };
struct vnode { struct inode *ip; struct ufsmount *v_mount; int v_writeflags; };
struct buf { int b_flags; };
struct indir { daddr_t in_lbn; int in_off, in_exists; };

static struct buf buf;
static off_t start, length;
static daddr_t expected[16];
static int nblocks, probed, cached, examined, written, failat;
static int data_done, inode_done, cache_done;
static enum { SUCCESS, READ_ERROR, WRITE_ERROR, CLEAN, UNCACHED, MIXED, DATA_ERROR } mode;

static int
buf_incore(struct vnode *vp, daddr_t lbn)
{
	assert(data_done && !inode_done && !cache_done);
	assert(probed < nblocks && expected[probed] == lbn);

	probed++;
	if (mode == UNCACHED || (mode == MIXED && (probed & 1)))
		return 0;
	cached++;
	return 1;
}

static int
bread(struct vnode *vp, daddr_t lbn, int size, struct buf **bp)
{
	assert(data_done && !inode_done && !cache_done && size == vp->ip->i_fs->fs_bsize);
	assert(examined < cached && lbn == expected[probed - 1]);

	examined++;
	*bp = &buf;
	buf.b_flags = mode == CLEAN ? 0 : B_DELWRI;
	return mode == READ_ERROR && examined == failat ? ENOMEM : 0;
}

static int
bwrite(struct buf *bp)
{
	assert(bp == &buf && (bp->b_flags & B_NOCACHE));

	written++;
	assert(written == examined);
	return mode == WRITE_ERROR && written == failat ? ENOSPC : 0;
}

static void brelse(struct buf *bp) { assert(bp == &buf); }
static int vbioerror(struct vnode *vp) { return 0; }
static int
ufs_bmaparray(struct vnode *vp, daddr_t lbn, daddr_t *blk, struct indir *path,
    int *num, int *run)
{
	abort();
}

static int
uvm_pc_flush(struct vnode *vp, off_t off, size_t len, int how)
{
	assert(!data_done && !inode_done && !cache_done);
	assert(start == off && (size_t)length == len && how == UVM_PC_SYNC);

	data_done++;
	return mode == DATA_ERROR ? EIO : 0;
}

static int
UFS_UPDATE(struct inode *ip, int wait)
{
	assert(wait == 1 && data_done == 1 && !inode_done && !cache_done);
	assert(probed == nblocks && examined == cached);
	assert(written == (mode == CLEAN ? 0 : cached));

	inode_done++;
	return 0;
}

static int
ffs_sync_dev_cache(struct ufsmount *mp)
{
	assert(inode_done == 1 && !cache_done);

	cache_done++;
	return 0;
}

#include "order.inc"

/* A height-h node covering first data block b has lbn -(b + h - 1).
 * Enumerate intersections independently of ufs_getlbns and its path array. */
static void
geometry(int fan, daddr_t first, daddr_t last)
{
	daddr_t base, end, low, high, i, span, power[4] = {1};
	int h, domain;

	for (h = 1; h <= NIADDR; h++)
		power[h] = power[h - 1] * fan;

	nblocks = 0;
	for (h = 1; h <= NIADDR; h++) {
		base = NDADDR;
		span = power[h];
		for (domain = 1; domain <= NIADDR; domain++, base = end) {
			end = base + power[domain];
			low = first > base ? first : base;
			high = last < end ? last : end - 1;
			if (domain < h || low > high)
				continue;
			for (i = (low - base) / span; i <= (high - base) / span; i++) {
				assert(nblocks < 16);
				expected[nblocks++] = -(base + i * span + h - 1);
			}
		}
	}
}

static void
trial(struct vnode *vp, daddr_t first, int which, int fail, int flags)
{
	int got, want = 0, synced = 0;
	int bs = vp->ip->i_fs->fs_bsize;

	mode = which;
	failat = fail;
	start = first * bs + 512;
	length = (off_t)bs * 3 - 1024;
	probed = cached = examined = written = inode_done = cache_done = data_done = 0;
	if (mode == READ_ERROR)
		want = ENOMEM;
	if (mode == WRITE_ERROR)
		want = ENOSPC;
	if (mode == DATA_ERROR)
		want = EIO;

	got = ffs_sync_written(vp, start + length, flags,
	    start + length, length, 0, &synced);

	assert(got == want && synced == (want == 0));
	assert(inode_done == synced && cache_done == synced);
	assert(data_done == 1 && vp->v_writeflags == VN_IO_MAPRETRY);
	if (mode == DATA_ERROR)
		assert(!examined && !written);
	if (mode == READ_ERROR || mode == WRITE_ERROR) {
		assert(examined == failat);
		assert(written == failat - (mode == READ_ERROR));
	}
}

int
main(void)
{
	struct fs fs = {0, 8192};
	struct ufsmount m;
	struct inode ip = {&fs};
	struct vnode v = {&ip, &m, VN_IO_MAPRETRY};
	int fmt, k, cases, flags, provider;
	size_t i;
	daddr_t f, triple;

	for (fmt = 1; fmt <= 2; fmt++) {
		f = m.fan = fs.fan = fs.fs_bsize / (fmt == 1 ? 4 : 8);
		triple = NDADDR + f + f*f;
		daddr_t pivots[] = {0, NDADDR-1, NDADDR, NDADDR+f-1,
		    NDADDR+2*f-1, triple-1, triple+f-1, triple+f*f-1};

		cases = 0;
		for (i = 0; i < sizeof(pivots)/sizeof(pivots[0]); i++) {
			geometry(f, pivots[i], pivots[i]+2);
			for (provider = 0; provider <= 1; provider++) {
				flags = IO_SYNC | (provider ? IO_BACKING_FILE : 0);
				trial(&v, pivots[i], SUCCESS, 0, flags);
				trial(&v, pivots[i], CLEAN, 0, flags);
				trial(&v, pivots[i], UNCACHED, 0, flags);
				trial(&v, pivots[i], MIXED, 0, flags);
				trial(&v, pivots[i], DATA_ERROR, 0, flags);
				cases += 5;
				for (k = 1; k <= nblocks; k++) {
					trial(&v, pivots[i], READ_ERROR, k, flags);
					trial(&v, pivots[i], WRITE_ERROR, k, flags);
					cases += 2;
				}
			}
		}
		printf("FFS%d: %d ordered synchronous completion cases passed\n", fmt, cases);
	}
	return 0;
}
