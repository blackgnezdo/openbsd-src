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

/*
 * Query the final DMA tag after bus_dma_init().
 *
 * bus_dmatag_mpsafe() covers NOWAIT loads of wired kernel buffers (p ==
 * NULL), sync and unload on maps preallocated with the given flags. The
 * caller must have exclusive use of the map. These operations may run on any
 * CPU without the kernel lock, allocation, sleep or a shared backend lock.
 * They may update atomic counters and copy via the map's private bounce
 * buffers. Map creation, destruction and DMA memory setup have separate
 * requirements. After creating a map, use bus_dmamap_mpsafe() to check its
 * actual capabilities.
 *
 * The nobounce queries check whether any valid future load could need a
 * bounce buffer while the tag and platform constraints stay the same. The map
 * query checks its actual flags and resources. A driver that cannot copy data
 * on its running queue or during emergency I/O may require both properties.
 *
 * bus_dmamap_mpsafe_direct() checks a loaded map for coherent DMA with
 * no bounce buffers in use. The result holds until the map is unloaded.
 * A driver can use it for permanently mapped rings while checking private
 * data maps separately with bus_dmamap_mpsafe().
 *
 * Drivers must still synchronize DMA, coordinate CPU and device access, and
 * fence DMA when unmapping or isolating a device. MP safety makes no promise
 * about address translation. Emergency I/O must also follow the driver's
 * hardware and stopped-CPU protocol. Backends that cannot guarantee a
 * property return false.
 */
#ifndef _SYS_BUS_DMA_H_
#define _SYS_BUS_DMA_H_

#include <machine/bus.h>
#include <sys/errno.h>

/* A NOWAIT load of wired kernel memory on a verified private map. */
#ifndef BUS_DMA_MPSAFE
#define BUS_DMA_MPSAFE	0
#endif

/* The MD availability marker covers the DMA capability queries. */
#ifdef __HAVE_BUS_DMATAG_MPSAFE
int bus_dmatag_mpsafe(bus_dma_tag_t, int);
int bus_dmamap_mpsafe(bus_dma_tag_t, bus_dmamap_t);
int bus_dmatag_nobounce(bus_dma_tag_t, int);
int bus_dmamap_nobounce(bus_dma_tag_t, bus_dmamap_t);
int bus_dmamap_mpsafe_direct(bus_dma_tag_t, bus_dmamap_t);
#else
static inline int
bus_dmatag_mpsafe(bus_dma_tag_t dmat, int flags)
{
	(void)dmat;
	(void)flags;
	return 0;
}

static inline int
bus_dmamap_mpsafe(bus_dma_tag_t dmat, bus_dmamap_t map)
{
	(void)dmat;
	(void)map;
	return 0;
}

static inline int
bus_dmatag_nobounce(bus_dma_tag_t dmat, int flags)
{
	(void)dmat;
	(void)flags;
	return 0;
}

static inline int
bus_dmamap_nobounce(bus_dma_tag_t dmat, bus_dmamap_t map)
{
	(void)dmat;
	(void)map;
	return 0;
}

static inline int
bus_dmamap_mpsafe_direct(bus_dma_tag_t dmat, bus_dmamap_t map)
{
	(void)dmat;
	(void)map;
	return 0;
}
#endif

/*
 * Load pinned data pages without a kernel mapping. The caller keeps the page
 * vector and pages valid through post-sync and unload. Use the MD page
 * loader. The segments expected by load_raw contain private DMA memory, cache
 * and translation fields that an MI caller cannot supply. Supported maps
 * allow NOWAIT loads without allocation. After loading, sync and unload as
 * usual. Check support separately for queue or descriptor memory and for
 * calls without the kernel lock.
 */
struct vm_page;
#ifdef __HAVE_BUS_DMAMAP_LOAD_PAGES
int bus_dmamap_pages_supported(bus_dma_tag_t, bus_dmamap_t);
int bus_dmamap_load_pages(bus_dma_tag_t, bus_dmamap_t,
    struct vm_page *const *, int, size_t, size_t, int);
#else
static inline int
bus_dmamap_pages_supported(bus_dma_tag_t t, bus_dmamap_t map)
{
	(void)t;
	(void)map;
	return 0;
}

static inline int
bus_dmamap_load_pages(bus_dma_tag_t t, bus_dmamap_t map,
    struct vm_page *const *pages, int npages, size_t offset, size_t len,
    int flags)
{
	(void)t;
	(void)map;
	(void)pages;
	(void)npages;
	(void)offset;
	(void)len;
	(void)flags;
	return EOPNOTSUPP;
}
#endif

#endif /* _SYS_BUS_DMA_H_ */
