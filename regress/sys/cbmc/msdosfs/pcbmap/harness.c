/*
 * Harness: pcbmap() and the static fatblock() of sys/msdosfs/msdosfs_fat.c
 * (#included) on a denode whose file lives on a FAT12, FAT16 or FAT32
 * volume.  The FAT blocks bread hands out hold arbitrary bytes (an
 * untrusted disk image) or bread fails.
 *
 * Properties:
 *   - no access outside an object (the FAT block bread returned, the
 *     fat cache array, the statistics arrays);
 *   - the loops terminate (--unwinding-assertions, bounds below);
 *   - no buffer is held when pcbmap returns, none is released twice and
 *     none leaks (--memory-leak-check);
 *   - bread is never asked for sectors outside the FAT it reads
 *     ("bread: request inside the FAT": fatblock clamps the size of the
 *     last block to the FAT's end, the assertion checks that the clamp
 *     works for every block number the code computes);
 *   - on a return of 0, *sp (if given) is in (0, pm_bpcluster], *bnp
 *     (if given) was written and *cnp (if given) is not an EOF cluster;
 *   - a start cluster 0 (MSDOSFSROOT) that is not a directory maps
 *     nothing (E2BIG), the root directory maps exactly the clusters whose
 *     file offset is below de_FileSize;
 *   - the contract msdosfs_strategy, msdosfs_write and extendfile rely on
 *     since 8e23a26ff, which dropped the -1 "pcbmap failed" mark of
 *     b_blkno: a mapped block number is in [0, 2^32) ("pcbmap: *bnp is a
 *     block number, never -1"), a failure leaves *bnp alone ("pcbmap: *bnp
 *     untouched on error", so b_blkno still equals b_lblkno), and the
 *     result is 0, E2BIG (the chain ends before findcn: "damage" for a
 *     file with a size), EIO (an entry outside the FAT) or the error bread
 *     returned.  msdosfs/strategy and msdosfs/write model pcbmap with
 *     exactly these outcomes (assume/guarantee).
 *
 * The mount (struct msdosfsmount), built by mount_fields() below.
 * msdosfs_mountfs() (sys/msdosfs/msdosfs_vfsops.c) is the only writer of
 * the fields pcbmap reads.  The harness repeats its arithmetic on raw
 * BPB values that satisfy its checks, so the fields are exactly the
 * values mountfs can produce for the sizes chosen, no others.  The
 * restrictions, each by the text of its check:
 *   "if (!pmp->pm_BytesPerSec || !SecPerClust)" and
 *   "(SecPerClust & (SecPerClust - 1)) || (pmp->pm_BytesPerSec <
 *   DEV_BSIZE) || (pmp->pm_BytesPerSec & (pmp->pm_BytesPerSec - 1))":
 *	BytesPerSec is a power of two >= 512, SecPerClust a power of two:
 *	BytesPerSec 512, 1024 or 2048, SecPerClust 1, 2, 4 or 8 (sizes below);
 *   "SecPerClust * pmp->pm_BlkPerSec > MAXBSIZE / DEV_BSIZE":
 *	holds for these sizes (at most 32 <= 128);
 *   "(pmp->pm_HugeSectors == 0) || (pmp->pm_FATsecs == 0)": the raw
 *	HugeSectors and FATsecs are nonzero (the multiplication by
 *	pm_BlkPerSec after the check may still wrap a FAT32 count to 0:
 *	BigFATsecs 0x80000000 with BlkPerSec 2 or 4 is one of the raw values);
 *   "if (pmp->pm_RootDirEnts == 0) { if (pmp->pm_Sectors ||
 *   pmp->pm_FATsecs || getushort(b710->bpbFSVers)) { error = EINVAL;":
 *	FAT32 (RootDirEnts 0) has Sectors 0, FATsecs 0, FSVers 0 and its
 *	FAT size in BigFATsecs; a volume with RootDirEnts != 0 is FAT12 or
 *	FAT16 with its size in the 16-bit FATsecs;
 *   "if (pmp->pm_maxcluster <= ((CLUST_RSRVD - CLUST_FIRST) &
 *   FAT12_MASK))": FAT12 iff the unclamped maxcluster is <= 4084, else
 *	FAT16 (FAT32 is decided by RootDirEnts alone), mask, multiplier
 *	and divisor follow; fatblocksize is 3 * BytesPerSec for FAT12 and
 *	MAXBSIZE otherwise ("if (FAT12(pmp))");
 *   "if (pmp->pm_maxcluster >= fat_max_clusters)": maxcluster is clamped
 *	to fat_max_clusters - 1, computed in 32 bits as mountfs does;
 *   "if (pmp->pm_bpcluster ^ (1 << pmp->pm_cnshift))": holds for powers
 *	of two.
 * Nothing else in mountfs rejects a volume: fillinusemap() fails only
 * when bread fails, FSInfo and the in-use bitmap do not touch the fields.
 * The raw values not named are free: ResSectors (16 bits), FATs (8 bits,
 * 0 allowed), RootDirEnts (16 bits), Sectors (16 bits), the raw
 * HugeSectors (32 bits), RootClust (32 bits), ExtFlags (16 bits: the
 * FATMIRROR bit selects pm_curfat = ExtFlags & FATNUM, else 0).
 * "SecPerClust *= BlkPerSec" and the shift by pm_cnshift - pm_bnshift
 * are written as in mountfs; the division of the cluster count by
 * SecPerClust is a shift (SecPerClust is a power of two), cnshift is
 * ffs(bpcluster) - 1 written out.
 *
 * What the callers guarantee (sys/msdosfs/msdosfs_denode.c deget(),
 * detrunc(), msdosfs_fat.c extendfile(), msdosfs_lookup.c, msdosfs_vnops.c
 * msdosfs_bmap() and others; all take dep from deget()): dep->de_pmp is
 * the mount above, never NULL.  de_StartCluster is the 16-bit
 * "deStartCluster" of the on-disk entry, or with FAT32 also the high 16
 * bits ("DE_INTERNALIZE32"), or MSDOSFSROOT / pm_rootdirblk for the root
 * ("ldep->de_StartCluster = MSDOSFSROOT" in deget); the harness builds it
 * as a 16-bit value for FAT12/16 and a 32-bit value for FAT32 and does
 * not assume more: no check of it against pm_maxcluster exists in any
 * caller.  de_Attributes and de_FileSize come from the directory entry
 * unchecked (de_FileSize of a directory is set from pcbmap's own result
 * or is the on-disk 0): arbitrary.  The fat cache entries are written
 * only by fc_setcache() and fc_purge() (FCE_EMPTY), with values pcbmap
 * saw: arbitrary here.  findcn is a file-relative cluster number from a
 * file offset (de_cluster(), de_clcount()) or CLUST_END (deget): any
 * value; no __CPROVER_assume is used for any of this, the values are
 * built by clamping.  Some callers pass NULL for bnp, cnp or sp: all
 * eight combinations occur.
 *
 * History.  Until its fix, pcbmap read the entry of a cluster number
 * the FAT cannot hold (a start cluster of a directory entry or a FAT
 * entry; nothing compares it with pm_maxcluster) at byte offset bo of
 * a block of bsize bytes and tested only "bo >= bsize": (1) a FAT12
 * entry is read as 16 bits at bo, so bo = bsize - 1 read one byte past
 * the buffer (FATsecs 2 sectors of 512 bytes, de_StartCluster 682,
 * findcn 1: ofs = 1023, bsize 1024); (2) fatblock() computed the size as
 * min(fatblocksec, FATsecs - bn) with an unsigned FATsecs - bn, which
 * wraps when the block starts past the FAT, so the size was a whole
 * block of sectors that are not the FAT's (FAT12, FATsecs 2,
 * de_StartCluster 7594: bn = 21).  Now fatblock() gives such a block
 * the size 0 and pcbmap rejects an entry that does not fit its block
 * (EIO) before bread.  mutant_prefix/ holds the source before that
 * (VIOLATED on "bread: request inside the FAT" and on the read of
 * b_data); the other mutant directories hold the current file with one
 * test weakened.
 *
 * Bounds: see "Not covered".
 *
 * Models, from the source of each kernel function.
 *
 * bread(vp, blkno, size, &bp)  (kern/vfs_bio.c): returns 0 or an error
 * (EIO, EAGAIN?  any); *bpp is set in both cases (a buffer is returned
 * with an error too; the caller must brelse it, as pcbmap does), with
 * b_data a buffer of at least size bytes whose content is the block read
 * (here exactly size bytes, so an over-read of one byte is out of
 * bounds), or, after an error, undefined content; it sleeps (not
 * modelled: no other thread); it may return a cached buffer (the
 * content is then equal to an earlier read of the same block; the model
 * always returns fresh arbitrary bytes, so two reads of one block may
 * disagree, which the real cache does not allow within one call: pcbmap
 * reads each block once per run of equal block numbers).
 * The model produces: success with fresh arbitrary bytes, and error with
 * a buffer.  It does not produce: a NULL *bpp, a size larger than the
 * buffer's bufsize, EAGAIN-style retries.
 * brelse(bp) (kern/vfs_bio.c): releases the buffer, may wake waiters,
 * may free or cache the data; the caller must not touch bp afterwards.
 * The model frees the data and the buffer, so a second release or a use
 * after release is reported, and asserts bp != NULL.
 * printf is nobody (no memory side effect; used only by non-reached
 * code here).
 *
 * Not covered:
 *   - BytesPerSec is 512, 1024 or 2048 (real: 512 .. 32768), SecPerClust
 *     1 .. 8 (real: 1 .. 128 with SecPerClust * BlkPerSec <= 128), so
 *     pm_cnshift is 9 .. 14 (real: 9 .. 16), pm_bpcluster <= 16384 and
 *     FAT12 pm_fatblocksize 1536, 3072 or 6144 (real up to 98304);
 *     pm_fatblocksize of FAT16/FAT32 is the real MAXBSIZE.
 *   - the FAT size: raw FATsecs 1 .. 9, plus 0x80000000 for FAT32 (real:
 *     1 .. 65535, FAT32 up to 2^32 - 1).  A FAT12 FAT has at most
 *     36 sectors here (12 per block, so up to 3 blocks), FAT16/FAT32
 *     one block of at most 36 sectors (real: up to 128 sectors per
 *     block, many blocks); a last FAT12 block shorter than the others
 *     is covered; a block start past the end of the FAT (FAT16/FAT32
 *     cluster numbers up to 2^28) is covered.
 *   - findcn: either at most NITER (4) with a cache that holds no
 *     entry far below findcn, or any value with a cache slot 0 entry at
 *     most NITER below it; the loop walks at most NITER FAT entries
 *     (unwinding assertion).  A walk of more entries (findcn - i > 4,
 *     for example CLUST_END from deget with no cache) runs the same
 *     body from a state the earlier iterations produce (any cn), but
 *     its length is bounded by findcn - i only: on a FAT whose chain is
 *     a cycle that is up to 2^32 iterations, each a bread() of a cached
 *     block, and is not proved to be short.  Termination is proved
 *     only for walks of at most 4 entries.
 *   - at most 4 reads of FAT blocks per run (asserted, not assumed).
 *   - fc_lookup/fc_setcache: the cache entries of slots 1 and 2 are
 *     empty, equal to findcn or up to NITER below, or above findcn; an
 *     entry far below findcn when another entry is nearer is dominated.
 *     Cache fsrcn values: for frcn 0 any start cluster (16 bits, FAT32
 *     32 bits), else a masked FAT value or 0xfffffff6 .. 0xffffffff
 *     (what fc_setcache() is given); an entry that no earlier call of
 *     pcbmap could have stored (a stale one from another file system
 *     state) is not covered.
 *   - the FAT is read through the model's fresh-bytes bread: a block
 *     read twice (alternating blocks) can differ between the reads
 *     (see bread above).
 *   - pm_fsinfo, pm_flags, pm_inusemap, locks, the buffer cache's own
 *     state, and the denode fields other than those named above are not
 *     modelled or not read by pcbmap.
 *   - constants and widths in pcbmap the bounds do not reach:
 *     de_cn2off(pmp, findcn) = findcn << pm_cnshift wraps for findcn >=
 *     2^(32 - cnshift) (reached, findcn is any value for root dirs);
 *     the shifts pm_cnshift - pm_bnshift are 0 .. 5 here (real 0 ..
 *     7); FATOFS(pmp, cn) = cn * fatmult / fatdiv wraps in 32 bits for
 *     FAT32 cn >= 2^30 and FAT16 cn >= 2^31 (not reached: masked cn is
 *     < 2^28 or < 2^16, and a reserved cn is caught first); cn | ~mask
 *     and the comparison with CLUST_RSRVD (all widths); fc_lmdistance
 *     has LMMAX 20 entries and is indexed by findcn - i <= 4 only.
 *   - pm_FATs, pm_ResSectors, RootDirEnts, RootClust take all their
 *     values but only enter bread's block number, never an access.
 *   - non-zero B_* flags of the buffer, b_error and b_resid are not
 *     modelled (pcbmap reads none).
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/malloc.h>
#include "msdosfs_fat.c"

#define NITER	4		/* FAT entries one run may walk */
#define NFAT	10		/* raw FATsecs 1 .. NFAT - 1 */

static int	g_reads, g_live, g_bread_err;
static struct msdosfsmount g_pmp;

static unsigned int
upto(unsigned int n)
{
	unsigned int v = nondet_uint();

	return (v > n ? n : v);
}

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *bp;
	uint32_t first = g_pmp.pm_fatblk + g_pmp.pm_curfat * g_pmp.pm_FATsecs;
	uint32_t rel = (uint32_t)blkno - first;

	__CPROVER_assert(g_reads < NITER, "bread: at most NITER reads");
	__CPROVER_assert(size >= 0 && rel < g_pmp.pm_FATsecs &&
	    (unsigned long long)rel + (unsigned int)size / DEV_BSIZE <=
	    g_pmp.pm_FATsecs, "bread: request inside the FAT");
	g_reads++;
	bp = malloc(sizeof(*bp), M_TEMP, M_WAITOK | M_ZERO);
	bp->b_data = malloc(size, M_TEMP, M_WAITOK);	/* arbitrary bytes */
	bp->b_bcount = size;
	bp->b_bufsize = size;
	g_live++;
	*bpp = bp;
	/* biowait() returns b_error: any errno the device driver chose */
	if (nondet_bool()) {
		g_bread_err = nondet_int();
		if (g_bread_err == 0)
			g_bread_err = EIO;
		return (g_bread_err);
	}
	return (0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(bp != NULL, "brelse: not NULL");
	g_live--;
	free(bp->b_data, M_TEMP, 0);
	free(bp, M_TEMP, 0);
}

/* msdosfs_mountfs() on raw BPB values that pass its checks. */
static void
mount_fields(struct msdosfsmount *pmp)
{
	uint8_t SecPerClust;
	unsigned int bk, k, shift;
	uint32_t fat_max_clusters, raw;
	uint16_t flags;

	bk = upto(2);
	pmp->pm_BytesPerSec = 512 << bk;
	k = upto(3);
	SecPerClust = 1 << k;
	pmp->pm_ResSectors = nondet_ushort();
	pmp->pm_FATs = nondet_uchar();
	pmp->pm_RootDirEnts = nondet_ushort();
	pmp->pm_BlkPerSec = pmp->pm_BytesPerSec / DEV_BSIZE;
	shift = k + bk;			/* log2(SecPerClust * BlkPerSec) */

	raw = nondet_uint();
	if (raw == 0)
		raw = 1;
	if (pmp->pm_RootDirEnts == 0) {
		pmp->pm_Sectors = 0;
		pmp->pm_HugeSectors = raw;
		pmp->pm_fatmask = FAT32_MASK;
		pmp->pm_fatmult = 4;
		pmp->pm_fatdiv = 1;
		pmp->pm_FATsecs = nondet_bool() ? 0x80000000U : 1 + upto(NFAT - 2);
		flags = nondet_ushort();
		if (flags & FATMIRROR)
			pmp->pm_curfat = flags & FATNUM;
		else
			pmp->pm_flags |= MSDOSFS_FATMIRROR;
	} else {
		pmp->pm_Sectors = nondet_ushort();
		pmp->pm_HugeSectors = pmp->pm_Sectors == 0 ? raw :
		    pmp->pm_Sectors;
		pmp->pm_FATsecs = 1 + upto(NFAT - 2);
		pmp->pm_flags |= MSDOSFS_FATMIRROR;
	}

	pmp->pm_HugeSectors *= pmp->pm_BlkPerSec;
	pmp->pm_FATsecs *= pmp->pm_BlkPerSec;
	pmp->pm_fatblk = pmp->pm_ResSectors * pmp->pm_BlkPerSec;
	SecPerClust *= pmp->pm_BlkPerSec;

	if (FAT32(pmp)) {
		pmp->pm_rootdirblk = nondet_uint();	/* bpbRootClust */
		pmp->pm_firstcluster = pmp->pm_fatblk
		    + (pmp->pm_FATs * pmp->pm_FATsecs);
	} else {
		pmp->pm_rootdirblk = pmp->pm_fatblk +
		    (pmp->pm_FATs * pmp->pm_FATsecs);
		pmp->pm_rootdirsize = (pmp->pm_RootDirEnts * sizeof(struct direntry)
		    + DEV_BSIZE - 1) / DEV_BSIZE;
		pmp->pm_firstcluster = pmp->pm_rootdirblk + pmp->pm_rootdirsize;
	}

	pmp->pm_nmbrofclusters = (pmp->pm_HugeSectors - pmp->pm_firstcluster) >>
	    shift;				/* "/ SecPerClust" */
	pmp->pm_maxcluster = pmp->pm_nmbrofclusters + 1;
	pmp->pm_fatsize = pmp->pm_FATsecs * DEV_BSIZE;

	if (pmp->pm_fatmask == 0) {
		if (pmp->pm_maxcluster
		    <= ((CLUST_RSRVD - CLUST_FIRST) & FAT12_MASK)) {
			pmp->pm_fatmask = FAT12_MASK;
			pmp->pm_fatmult = 3;
			pmp->pm_fatdiv = 2;
		} else {
			pmp->pm_fatmask = FAT16_MASK;
			pmp->pm_fatmult = 2;
			pmp->pm_fatdiv = 1;
		}
	}
	if (FAT12(pmp))
		pmp->pm_fatblocksize = 3 * pmp->pm_BytesPerSec;
	else
		pmp->pm_fatblocksize = MAXBSIZE;

	fat_max_clusters = pmp->pm_fatsize / pmp->pm_fatmult;
	fat_max_clusters *= pmp->pm_fatdiv;
	if (pmp->pm_maxcluster >= fat_max_clusters)
		pmp->pm_maxcluster = fat_max_clusters - 1;

	pmp->pm_fatblocksec = pmp->pm_fatblocksize / DEV_BSIZE;
	pmp->pm_bnshift = 9;			/* ffs(DEV_BSIZE) - 1 */
	pmp->pm_bpcluster = SecPerClust * DEV_BSIZE;
	pmp->pm_crbomask = pmp->pm_bpcluster - 1;
	pmp->pm_cnshift = 9 + shift;		/* ffs(pm_bpcluster) - 1 */
}

/* findcn - d, d <= NITER, never FCE_EMPTY (no entry holds that value) */
static uint32_t
near_frcn(uint32_t findcn)
{
	uint32_t d = upto(NITER);

	if (d > findcn)
		d = findcn;
	if (findcn - d == FCE_EMPTY)
		d++;
	return (findcn - d);
}

/*
 * The cluster a cache entry maps frcn to: fc_setcache() stores a masked
 * FAT entry or its forced reserved form (0xfffffff6 .. 0xffffffff), and
 * for file cluster 0 the start cluster as read from the directory entry
 * (16 bits, FAT32 32 bits, not masked).
 */
static uint32_t
slot_fsrcn(struct msdosfsmount *pmp, uint32_t frcn)
{
	if (frcn == 0)
		return (FAT32(pmp) ? nondet_uint() : (uint32_t)nondet_ushort());
	return (nondet_bool() ? nondet_uint() & pmp->pm_fatmask :
	    0xfffffff6U + upto(9));
}

static void
slot(struct fatcache *fc, uint32_t findcn)
{
	switch (upto(2)) {
	case 0:
		fc->fc_frcn = FCE_EMPTY;
		break;
	case 1:
		fc->fc_frcn = near_frcn(findcn);
		break;
	default:				/* above findcn: ignored */
		fc->fc_frcn = findcn == FCE_EMPTY ? FCE_EMPTY : findcn + 1;
		break;
	}
	fc->fc_fsrcn = slot_fsrcn(&g_pmp, fc->fc_frcn);
}

int
main(void)
{
	static struct denode dep;
	static struct vnode devvp;
	struct msdosfsmount *pmp = &g_pmp;
	uint32_t findcn, cn = 0;
	daddr_t bn = 0x7777777777LL, *bnp;
	int sp = -1, *spp, r;
	uint32_t *cnp;

	mount_fields(pmp);
	pmp->pm_devvp = &devvp;
	dep.de_pmp = pmp;
	dep.de_Attributes = nondet_uchar();
	dep.de_FileSize = nondet_uint();
	dep.de_StartCluster = FAT32(pmp) ? nondet_uint() :
	    (uint32_t)nondet_ushort();

	if (nondet_bool()) {
		findcn = nondet_uint();
		dep.de_fc[0].fc_frcn = near_frcn(findcn);
		dep.de_fc[0].fc_fsrcn = slot_fsrcn(pmp,
		    dep.de_fc[0].fc_frcn);
	} else {
		findcn = upto(NITER);
		slot(&dep.de_fc[0], findcn);
	}
	slot(&dep.de_fc[1], findcn);
	slot(&dep.de_fc[2], findcn);

	bnp = nondet_bool() ? &bn : NULL;
	cnp = nondet_bool() ? &cn : NULL;
	spp = nondet_bool() ? &sp : NULL;

	r = pcbmap(&dep, findcn, bnp, cnp, spp);

	__CPROVER_assert(g_live == 0, "pcbmap: no buffer held on return");
	if (r == 0 && spp != NULL)
		__CPROVER_assert(sp > 0 && (uint32_t)sp <= pmp->pm_bpcluster,
		    "pcbmap: *sp in (0, pm_bpcluster]");
	if (r == 0 && bnp != NULL) {
		__CPROVER_assert(bn != 0x7777777777LL, "pcbmap: *bnp written");
		__CPROVER_assert(bn >= 0 && bn <= 0xffffffffLL,
		    "pcbmap: *bnp is a block number, never -1");
	}
	if (r != 0 && bnp != NULL)
		__CPROVER_assert(bn == 0x7777777777LL,
		    "pcbmap: *bnp untouched on error");
	__CPROVER_assert(r == 0 || r == E2BIG || r == EIO ||
	    (g_reads > 0 && r == g_bread_err),
	    "pcbmap: result is 0, E2BIG, EIO or bread's error");
	if (r == 0 && cnp != NULL)
		__CPROVER_assert(!MSDOSFSEOF(pmp, cn),
		    "pcbmap: success cluster is not EOF");
	if (bnp != NULL || cnp != NULL || spp != NULL) {
		/* "NOTE: Either bnp or cnp must be non-null" and the comment
		 * of the root directory: a file with start cluster 0 that is
		 * not a directory "is just an empty file", maps nothing;
		 * the root directory maps the clusters below its size. */
		if (dep.de_StartCluster == MSDOSFSROOT &&
		    !(dep.de_Attributes & ATTR_DIRECTORY))
			__CPROVER_assert(r == E2BIG,
			    "pcbmap: empty file maps nothing");
		if (dep.de_StartCluster == MSDOSFSROOT &&
		    (dep.de_Attributes & ATTR_DIRECTORY))
			__CPROVER_assert((r == 0) == (de_cn2off(pmp, findcn) <
			    dep.de_FileSize) && (r == 0 || r == E2BIG),
			    "pcbmap: root directory maps the clusters below its size");
	}
	return (0);
}
