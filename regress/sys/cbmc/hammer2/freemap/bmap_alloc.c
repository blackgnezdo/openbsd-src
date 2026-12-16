/* CBMC: hammer2_bmap_alloc (hammer2_freemap.c), function text verbatim
 * (bmap_alloc.inc via awk), constants verbatim (defs.inc via grep/awk).
 * KK=1: KKASSERT is a checked assertion (reachable => a panic on the input).
 * KK=0: KKASSERT is a no-op (shows what memory safety depends on it). */
#include <stdint.h>
#include <stddef.h>
typedef uint64_t hammer2_bitmap_t;
typedef uint64_t hammer2_key_t;
typedef int32_t i32;
typedef struct hammer2_bmap_data {
	int32_t linear; uint16_t class; uint32_t avail;
	hammer2_bitmap_t bitmapq[8];
} hammer2_bmap_data_t;
struct hmp_s { uint64_t allocator_free; };
typedef struct hmp_s hammer2_dev_t;
#include "defs.inc"
#define HAMMER2_BREF_TYPE_DATA 3
#define HAMMER2_ERROR_ENOSPC 0x20
#if KK
#define KKASSERT(c) __CPROVER_assert((c), "KKASSERT " #c)
#else
#define KKASSERT(c) ((void)0)
#endif
#define hammer2_voldata_lock(h) ((void)0)
#define hammer2_voldata_unlock(h) ((void)0)
#define hammer2_voldata_modify(h) ((void)0)
#define voldata_allocator_free allocator_free
#define hmp_voldata voldata
/* hmp->voldata.allocator_free */
struct vd { uint64_t allocator_free; };
#include "bmap_alloc.inc"

int main(void)
{
	hammer2_dev_t hmp = { 1 << 30 };
	hammer2_bmap_data_t bm, old;
	uint16_t class; int n, sub_key, radix;
	hammer2_key_t base = 0;
	__CPROVER_assume(radix >= HAMMER2_RADIX_MIN && radix <= 16);	/* callers: 1K..64K */
	/* class>>8 = type, any */
	bm.avail = 0;
#ifdef VALID
	__CPROVER_assume(bm.linear >= 0 && bm.linear <= HAMMER2_SEGSIZE && (bm.linear & (HAMMER2_ALLOC_MIN - 1)) == 0);
#endif
#ifdef ALIGNED
	__CPROVER_assume((sub_key & ((1 << radix) - 1)) == 0);
#endif
	old = bm;
	int r = hammer2_bmap_alloc(&hmp, &bm, class, n, sub_key, radix, &base);
	if (r == 0) {
		/* returned offset (base) is inside the 4MB segment and size aligned? */
		size_t size = (size_t)1 << radix;
		__CPROVER_assert(base < HAMMER2_SEGSIZE, "offset inside segment");
		__CPROVER_assert(base + size <= HAMMER2_SEGSIZE, "range inside segment");
		/* every 16K block of [base, base+size) is marked allocated afterwards */
		int blk0 = base >> 14, blk1 = (base + size - 1) >> 14;
		for (int b = blk0; b <= blk1; b++) {
			int e = b / 32, sh = (b % 32) * 2;
			__CPROVER_assert(((bm.bitmapq[e] >> sh) & 3) != 0, "blocks of result marked");
		}
		/* never hands out a block that was fully allocated (11) before, unless sub-16K packing */
		if (radix >= 14)
			for (int b = blk0; b <= blk1; b++) {
				int e = b / 32, sh = (b % 32) * 2;
				__CPROVER_assert(((old.bitmapq[e] >> sh) & 3) == 0, "no double allocation (radix>=14)");
			}
	}
	return 0;
}
