/*	$OpenBSD: kvm_riscv64.c,v 1.3 2021/12/01 21:45:19 deraadt Exp $	*/
/*
 * Copyright (c) 2006 Miodrag Vallat.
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
/*-
 * Copyright (C) 1996 Wolfgang Solfrank.
 * Copyright (C) 1996 TooLs GmbH.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. All advertising materials mentioning features or use of this software
 *    must display the following acknowledgement:
 *	This product includes software developed by TooLs GmbH.
 * 4. The name of TooLs GmbH may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY TOOLS GMBH ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL TOOLS GMBH BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
 * OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
 * ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * RISCV machine dependent routines for kvm.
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

#include "kvm_dump_ram.h"

/* Earlier headers described only the kernel's static mapping. */
struct riscv64_kcore_v0 {
	uint64_t base, offset, size, unused[13];
	phys_ram_seg_t ram[8];
};

static int
legacy_header(kvm_t *kd)
{
	const struct riscv64_kcore_v0 *old = kd->cpu_data;

	return kd->cpu_dsize >= sizeof(*old) &&
	    ((const cpu_kcore_hdr_t *)kd->cpu_data)->magic !=
	    RISCV64_KCORE_MAGIC;
}

static unsigned int
legacy_segments(const struct riscv64_kcore_v0 *old)
{
	unsigned int n = 0;

	while (n < 8 && old->ram[n].size != 0)
		n++;
	return n;
}

void
_kvm_freevtop(kvm_t *kd)
{
}

int
_kvm_initvtop(kvm_t *kd)
{
	const cpu_kcore_hdr_t *hdr = kd->cpu_data;

	if (hdr != NULL && legacy_header(kd)) {
		const struct riscv64_kcore_v0 *old = kd->cpu_data;

		if (old->size && old->base <= UINT64_MAX - old->offset &&
		    kvm_ram_valid(old->ram, legacy_segments(old), kd->dump_off))
			return 0;
	}

	if (hdr != NULL && kd->cpu_dsize >= sizeof(*hdr) &&
	    hdr->magic == RISCV64_KCORE_MAGIC &&
	    hdr->version == RISCV64_KCORE_VERSION &&
	    hdr->satp >> 60 == 8 &&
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

	if (legacy_header(kd)) {
		const struct riscv64_kcore_v0 *old = kd->cpu_data;

		return kvm_ram_offset(kd, old->ram, legacy_segments(old), pa);
	}

	return kvm_ram_offset(kd, (const phys_ram_seg_t *)(hdr + 1),
	    hdr->nmemsegs, pa);
}

int
_kvm_kvatop(kvm_t *kd, u_long va, paddr_t *pa)
{
	const cpu_kcore_hdr_t *hdr = kd->cpu_data;
	const uint64_t ppn_mask = (1ULL << 44) - 1;
	uint64_t pte, table, address, mask;
	off_t off;
	int shift;

	if (ISALIVE(kd) || hdr == NULL)
		goto bad;
	if (legacy_header(kd)) {
		const struct riscv64_kcore_v0 *old = kd->cpu_data;

		if (va < old->base + old->offset ||
		    va - (old->base + old->offset) >= old->size ||
		    va - old->base > UINT64_MAX - old->ram[0].start)
			goto bad;
		*pa = va - old->base + old->ram[0].start;
		return 4096 - (va & 4095);
	}
	if ((int64_t)va >> 38 != 0 && (int64_t)va >> 38 != -1)
		goto bad;

	table = (hdr->satp & ppn_mask) << 12;
	for (shift = L1_SHIFT; shift >= L3_SHIFT; shift -= Ln_ENTRIES_SHIFT) {
		off = _kvm_pa2off(kd,
		    table + ((va >> shift) & Ln_ADDR_MASK) * 8);
		if (off == -1 || _kvm_pread(kd, kd->pmfd, &pte, sizeof(pte),
		    off) != sizeof(pte) || !(pte & PTE_V) ||
		    ((pte & (PTE_W | PTE_R)) == PTE_W))
			goto bad;
		address = ((pte >> PTE_PPN0_S) & ppn_mask) << 12;
		if (pte & (PTE_R | PTE_X)) {
			mask = (1ULL << shift) - 1;
			if (address & mask)
				goto bad;
			address |= va & mask;
			if (hdr->uncached_end &&
			    address >= hdr->uncached_start &&
			    address <= hdr->uncached_end)
				address = hdr->cached_start +
				    (address - hdr->uncached_start);
			*pa = address;
			return 4096 - (va & 4095);
		}
		table = address;
	}

bad:
	_kvm_err(kd, 0, "kernel address %lx outside dump", va);
	return 0;
}
