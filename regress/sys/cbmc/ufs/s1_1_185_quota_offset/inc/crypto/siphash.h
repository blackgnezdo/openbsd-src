/*
 * Shim for s1_1_185_quota_offset: ufs_quota.c includes this header last,
 * so the ILP32 emulation below applies to the file's own code and not to
 * the kernel headers.  See harness.c.
 */
#include_next <crypto/siphash.h>

#define u_long		unsigned int
#define sizeof(x)	((unsigned int)sizeof(x))
