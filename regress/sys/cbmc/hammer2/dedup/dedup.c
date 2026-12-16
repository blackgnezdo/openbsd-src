/* CBMC: hammer2_dedup_mask and the lsize/pbase prologue of hammer2_io_alloc
 * (hammer2_io.c). Function text is verbatim (mask_body.inc / alloc_prologue.inc,
 * extracted by awk). Full-size constants (PBUFSIZE 64K), not scaled. */
#include <stdint.h>
#include <stdlib.h>
typedef uint64_t hammer2_off_t;
typedef unsigned int u_int;
#define HAMMER2_PBUFRADIX 16
#define HAMMER2_PBUFSIZE 65536
#define HAMMER2_OFF_MASK_RADIX 0x3FULL
typedef struct { hammer2_off_t pbase; } hammer2_io_t;
#define hpanic(...) __CPROVER_assume(0)	/* panic path: execution stops */

#include "frag_defs.inc"
#include "mask_body.inc"

/* returns 1 when io_alloc would accept data_off, filling lsize/pbase; the
 * prologue is exactly the text from hammer2_io_alloc */
static int accept(hammer2_off_t data_off, int *lsz, hammer2_off_t *pb)
{
	hammer2_off_t lbase, pbase, pmask;
	int lsize, psize;
#include "alloc_prologue.inc"
	*lsz = lsize; *pb = pbase;
	return 1;
}

int main(void)
{
	hammer2_off_t data_off; int lsize; hammer2_off_t pbase;
#ifdef RADIX_LIMIT
	__CPROVER_assume((data_off & HAMMER2_OFF_MASK_RADIX) <= HAMMER2_PBUFRADIX);
#endif
	accept(data_off, &lsize, &pbase);	/* panic path assumed away */
	/* here: io_alloc accepted. Now the dedup_set use: bytes = lsize */
	hammer2_io_t dio = { pbase };
	uint64_t m = hammer2_dedup_mask(&dio, data_off, (u_int)lsize);
	hammer2_off_t lbase = data_off & ~HAMMER2_OFF_MASK_RADIX;
	unsigned bbeg = (lbase - pbase) >> 10, bits = ((unsigned)lsize + 1023) >> 10;
	for (int i = 0; i < 64; i++)
		__CPROVER_assert(((m >> i) & 1) == (i >= bbeg && i < bbeg + bits),
		    "mask == contiguous range of the block's 1KB fragments");
	return 0;
}
