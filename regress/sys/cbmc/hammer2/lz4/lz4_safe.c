/* CBMC: LZ4_decompress_safe memory safety (HAMMER2 port, hammer2_lz4.c).
 * Input and output are exact-size heap objects so that every out-of-bounds
 * read/write, including the 8-byte wildcopy overshoot, is detected.
 * Build: cbmc -DN=.. -DM=.. --bounds-check --pointer-check
 *        --pointer-overflow-check --unwind K --unwinding-assertions */
#ifndef LZ4_C
#define LZ4_C "hammer2_lz4.c"
#endif
#include LZ4_C
#include <stdlib.h>
#ifndef N
#define N 12
#endif
#ifndef M
#define M 24
#endif
int main(void)
{
	char *in = malloc(N), *out = malloc(M);
	__CPROVER_assume(in && out);
	/* contents symbolic (malloc'ed memory is nondet in CBMC) */
	int r = LZ4_decompress_safe(in, out, N, M);
	__CPROVER_assert(r <= M, "result within output");
	return 0;
}
