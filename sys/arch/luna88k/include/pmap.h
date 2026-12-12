/* $OpenBSD: pmap.h,v 1.5 2010/12/31 21:38:08 miod Exp $ */
/* public domain */
#include <m88k/pmap.h>

#ifdef _KERNEL
#define	__HAVE_PMAP_MPSAFE_FRAME_CLAIM
#define	__HAVE_PMAP_MPSAFE_IO_COPY
#define	pmap_mpsafe_frame_claim	pmap_mpsafe_copy
#define	pmap_mpsafe_io_copy	pmap_mpsafe_copy
#endif
