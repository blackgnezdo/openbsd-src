/* CBMC: bigmask_get (hammer2_bulkfree.c), verbatim via bigmask.inc.
 * Property: for every bitmap, if an aligned run of 2^k two-bit entries (k=0..5)
 * is all zero then bit (14+k) of bigmask is set (bigmask must be a superset). */
#include <stdint.h>
typedef uint64_t hammer2_bitmap_t;
#define HAMMER2_BMAP_ELEMENTS 8
#define HAMMER2_BMAP_BITS_PER_ELEMENT 64
#define HAMMER2_FREEMAP_BLOCK_RADIX 14
typedef struct { hammer2_bitmap_t bitmapq[8]; } hammer2_bmap_data_t;
#include "bigmask.inc"
int main(void)
{
	hammer2_bmap_data_t b;
	uint32_t m = bigmask_get(&b);
	for (int k = 0; k <= 5; k++) {
		int w = 2 << k;			/* bits per run */
		for (int e = 0; e < 8; e++)
			for (int j = 0; j < 64; j += w) {
				uint64_t run = (w == 64) ? ~0ULL : (((1ULL << w) - 1) << j);
				if ((b.bitmapq[e] & run) == 0)
					__CPROVER_assert((m >> (14 + k)) & 1, "free run implies bigmask bit");
			}
	}
	return 0;
}
