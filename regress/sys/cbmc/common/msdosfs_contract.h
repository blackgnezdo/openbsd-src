/*
 * What the callers of pcbmap() (sys/msdosfs/msdosfs_fat.c) can rely on when
 * they pass a bnp and no cnp or sp: the contract proved by msdosfs/pcbmap
 * ("pcbmap: *bnp is a block number, never -1", "*bnp untouched on error",
 * "result is 0, E2BIG, EIO or bread's error").  The targets of the callers
 * (msdosfs/strategy, msdosfs/write) replace pcbmap by a model that calls
 * msdosfs_pcbmap_outcome(), so that the assumed outcomes are in one place
 * and the same as the proved ones.
 *
 * msdosfs_pcbmap_outcome(bnp, &ok, &bn, &err): either
 *   - returns 0, writes *bnp (a block number in [0, 2^32): the mapping) and
 *     sets *okp, *bnout to what it wrote, or
 *   - returns an error and leaves *bnp alone: E2BIG (the cluster chain ends
 *     before findcn), EIO (a FAT entry outside the FAT), or any other
 *     non-zero value (the error bread returned), and sets *errp.
 * It never produces -1 or a value outside [0, 2^32) as a block number.
 */
#ifndef MSDOSFS_CONTRACT_H
#define MSDOSFS_CONTRACT_H

static int
msdosfs_pcbmap_outcome(daddr_t *bnp, int *okp, daddr_t *bnout, int *errp)
{
	int e;

	switch (nondet_uint() % 4) {
	case 0:
		*bnout = (daddr_t)nondet_uint();
		*bnp = *bnout;
		*okp = 1;
		*errp = 0;
		return (0);
	case 1:
		e = E2BIG;
		break;
	case 2:
		e = EIO;
		break;
	default:
		e = nondet_int();
		if (e == 0)
			e = EIO;
		break;
	}
	*okp = 0;
	*errp = e;
	return (e);
}

#endif /* MSDOSFS_CONTRACT_H */
