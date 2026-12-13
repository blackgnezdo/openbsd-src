/*	$OpenBSD: kvm_powerpc64.c,v 1.3 2021/12/01 21:45:19 deraadt Exp $	*/

/*
 * Copyright (c) 2007 Miodrag Vallat.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice, this permission notice, and the disclaimer below
 * appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>
#include <sys/kcore.h>

#include <stdint.h>
#include <unistd.h>
#include <stdlib.h>
#include <nlist.h>
#include <kvm.h>

#include <db.h>

#include "kvm_private.h"

#include <machine/kcore.h>
#include <machine/pte.h>
#include <machine/vmparam.h>

#include "kvm_dump_ram.h"

void
_kvm_freevtop(kvm_t *kd)
{
}

int
_kvm_initvtop(kvm_t *kd)
{
	const cpu_kcore_hdr_t *hdr = kd->cpu_data;

	if (hdr != NULL && kd->cpu_dsize >= sizeof(*hdr) &&
	    hdr->version == POWERPC64_KCORE_VERSION &&
	    hdr->kernel_start < hdr->kernel_end && (hdr->htab & 127) == 0 &&
	    hdr->htab_mask <= (UINT64_MAX - hdr->htab - 127) / 128 &&
	    (hdr->htab_mask & (hdr->htab_mask + 1)) == 0 &&
	    hdr->nmemsegs <= (kd->cpu_dsize - sizeof(*hdr)) /
	    sizeof(phys_ram_seg_t) &&
	    kvm_ram_valid((const phys_ram_seg_t *)(hdr + 1), hdr->nmemsegs,
	    kd->dump_off))
		return 0;
	_kvm_err(kd, 0, "invalid CPU dump header");
	return -1;
}

off_t
_kvm_pa2off(kvm_t *kd, paddr_t pa)
{
	const cpu_kcore_hdr_t *hdr = kd->cpu_data;

	return kvm_ram_offset(kd, (const phys_ram_seg_t *)(hdr + 1),
	    hdr->nmemsegs, pa);
}

int
_kvm_kvatop(kvm_t *kd, u_long va, paddr_t *pa)
{
	const cpu_kcore_hdr_t *hdr = kd->cpu_data;
	struct pte group[8];
	uint64_t esid, vsid, tag, index, hash, i;
	off_t off;
	int secondary;

	if (ISALIVE(kd) || hdr == NULL)
		goto bad;
	if (va >= hdr->kernel_start && va < hdr->kernel_end) {
		*pa = va;
		return 4096 - (va & 4095);
	}

	esid = va >> ADDR_ESID_SHIFT;
	vsid = ((((esid << 8) | (esid > 28)) * 0x13bb) &
	    (0x1000000000ULL - 1)) | 0x1000000000ULL;
	hash = (vsid & 0x7fffffffffULL) ^ ((va & ADDR_PIDX) >> ADDR_PIDX_SHIFT);
	index = hash & hdr->htab_mask;
	tag = (vsid << PTE_VSID_SHIFT) |
	    ((va & ADDR_PIDX) >> (ADDR_VSID_SHIFT - PTE_VSID_SHIFT));
	tag = (tag & PTE_AVPN) | PTE_VALID;

	for (secondary = 0; secondary < 2; secondary++) {
		off = _kvm_pa2off(kd, hdr->htab + index * sizeof(group));
		if (off == -1 || _kvm_pread(kd, kd->pmfd, group, sizeof(group),
		    off) != sizeof(group))
			goto bad;
		for (i = 0; i < 8; i++) {
			if ((group[i].pte_hi & ~PTE_WIRED) == tag) {
				*pa = (group[i].pte_lo & PTE_RPGN) |
				    (va & 4095);
				return 4096 - (va & 4095);
			}
		}
		tag |= PTE_HID;
		index ^= hdr->htab_mask;
	}

bad:
	_kvm_err(kd, 0, "kernel address %lx outside dump", va);
	return 0;
}
