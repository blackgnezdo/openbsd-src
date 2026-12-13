/* $OpenBSD: pmap.h,v 1.1.1.1 2009/07/31 09:26:26 miod Exp $ */
/* public domain */
#include <mips64/pmap.h>

#if defined(_KERNEL) && !defined(CPU_LOONGSON2C)
/*
 * The supported 2E/2F and 3A CPUs have no virtual cache aliases with
 * 16KB pages. Normal managed RAM uses CCA_CACHED, coherent across the
 * 3A CPUs. Retained pages use the permanent XKPHYS mapping at IPL_VM.
 * User-copy faults return through pcb_onfault with ci_inatomic set,
 * before VM fault resolution.
 */
#define __HAVE_PMAP_MPSAFE_FRAME_CLAIM
/* PV locks and synchronous TLB invalidation protect page I/O preparation. */
#define __HAVE_PMAP_MPSAFE_IO_COPY
#endif
