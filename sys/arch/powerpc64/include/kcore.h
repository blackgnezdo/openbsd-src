/* Public domain. */
#ifndef _MACHINE_KCORE_H_
#define _MACHINE_KCORE_H_

#define POWERPC64_KCORE_VERSION	1

typedef struct cpu_kcore_hdr {
	u_int64_t	version;
	u_int64_t	kernel_start;
	u_int64_t	kernel_end;
	u_int64_t	htab;		/* physical hash table address */
	u_int64_t	htab_mask;	/* mask for the PTE group index */
	u_int64_t	nmemsegs;	/* phys_ram_seg_t entries follow */
} cpu_kcore_hdr_t;

#endif
