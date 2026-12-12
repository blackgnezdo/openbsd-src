/*	$OpenBSD: kcore.h,v 1.2 2021/05/12 01:20:52 jsg Exp $	*/

/* public domain */

#define RISCV64_KCORE_MAGIC	0x52564344
#define RISCV64_KCORE_VERSION	1

/* nmemsegs physical RAM descriptors follow this header. */
typedef struct cpu_kcore_hdr {
	u_int32_t	magic;
	u_int32_t	version;
	u_int64_t	satp;
	u_int64_t	cached_start;
	u_int64_t	uncached_start;
	u_int64_t	uncached_end;
	u_int64_t	nmemsegs;
	u_int64_t	pc;
	u_int64_t	sp;
	u_int64_t	fp;
} cpu_kcore_hdr_t;
