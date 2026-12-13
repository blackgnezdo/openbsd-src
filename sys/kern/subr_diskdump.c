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

#include <sys/param.h>
#include <sys/mpstorage.h>

#ifdef MPSTORAGE
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/core.h>
#include <sys/diskdump.h>
#include <sys/exec.h>

#include "sd.h"

extern int dumpsize;
static char diskdump_page[PAGE_SIZE] __aligned(PAGE_SIZE);

void
diskdump_conf(const phys_ram_seg_t *segs, unsigned int nsegs)
{
	daddr_t blocks;
	uint64_t pages = 0;
	unsigned int i;

	dumplo = 0;
	dumpsize = 0;
	if (dumpdev == NODEV || major(dumpdev) >= nblkdev ||
	    bdevsw[major(dumpdev)].d_psize == NULL || nsegs == 0)
		return;
	for (i = 0; i < nsegs; i++) {
		if (((segs[i].start | segs[i].size) & PAGE_MASK) != 0 ||
		    segs[i].size == 0 ||
		    segs[i].start > UINT64_MAX - segs[i].size ||
		    (segs[i].size >> PAGE_SHIFT) > INT_MAX - pages)
			return;
		pages += (segs[i].size >> PAGE_SHIFT);
	}
	blocks = bdevsw[major(dumpdev)].d_psize(dumpdev);
	if (blocks <= 0 || (uint64_t)blocks / btodb(PAGE_SIZE) < pages + 2)
		return;
	/* Keep a page at the front of the partition for the disk label. */
	dumplo = (blocks / btodb(PAGE_SIZE) - pages - 1) * btodb(PAGE_SIZE);
	dumpsize = pages;
}

int
diskdump_write(const void *hdr, size_t hdrlen, const phys_ram_seg_t *segs,
    unsigned int nsegs)
{
	kcore_seg_t *seg = (kcore_seg_t *)diskdump_page;
	const size_t skip = ALIGN(sizeof(*seg));
	int (*dump)(dev_t, daddr_t, caddr_t, size_t);
	daddr_t block;
	uint64_t off;
	unsigned int i;
	int error;

	if (dumpdev == NODEV || dumplo <= 0 || dumpsize <= 0 ||
	    nsegs == 0 || hdrlen > PAGE_SIZE - skip ||
	    nsegs > (PAGE_SIZE - skip - hdrlen) / sizeof(*segs))
		return EINVAL;
#if NSD > 0
	if (bdevsw[major(dumpdev)].d_dump != sddump)
		return EOPNOTSUPP;
#else
	return EOPNOTSUPP;
#endif

	error = cpu_dump_park();
	if (error)
		return error;
#if NSD > 0
	if (!sd_dump_mpsafe(dumpdev))
		return EOPNOTSUPP;
#endif

	dump = bdevsw[major(dumpdev)].d_dump;
	/* A partial dump must not carry a valid header from an earlier boot. */
	memset(diskdump_page, 0, PAGE_SIZE);
	error = dump(dumpdev, dumplo, diskdump_page, PAGE_SIZE);
	if (error)
		return error;

	block = dumplo + btodb(PAGE_SIZE);
	for (i = 0; i < nsegs; i++) {
		for (off = 0; off < segs[i].size; off += PAGE_SIZE) {
			cpu_dump_copy(segs[i].start + off, diskdump_page);
			error = dump(dumpdev, block, diskdump_page, PAGE_SIZE);
			if (error)
				return error;
			block += btodb(PAGE_SIZE);
		}
	}

	memset(diskdump_page, 0, PAGE_SIZE);
	CORE_SETMAGIC(*seg, KCORE_MAGIC, MID_MACHINE, CORE_CPU);
	seg->c_size = PAGE_SIZE - skip;
	memcpy(diskdump_page + skip, hdr, hdrlen);
	memcpy(diskdump_page + skip + hdrlen, segs, nsegs * sizeof(*segs));
	return dump(dumpdev, dumplo, diskdump_page, PAGE_SIZE);
}
#endif
