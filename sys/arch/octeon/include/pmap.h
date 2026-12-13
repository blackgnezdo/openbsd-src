/* $OpenBSD: pmap.h,v 1.1 2010/09/20 06:32:30 syuu Exp $ */
/* public domain */
#include <mips64/pmap.h>

#ifdef _KERNEL
/*
 * Octeon has coherent data caches without virtual aliases. Retained pages
 * use the permanent XKPHYS mapping at IPL_VM. User-copy faults return
 * through pcb_onfault while ci_inatomic is set, before VM fault resolution.
 */
#define __HAVE_PMAP_MPSAFE_FRAME_CLAIM
/* PV locks and synchronous TLB invalidation protect page I/O preparation. */
#define __HAVE_PMAP_MPSAFE_IO_COPY
#endif
