/*	$OpenBSD: pmap.h,v 1.5 2005/11/07 02:19:46 brad Exp $	*/

#include <powerpc/pmap.h>

#ifdef _KERNEL
/* Cached RAM pages have coherent direct mappings on every CPU. */
#define __HAVE_PMAP_MPSAFE_FRAME_CLAIM
/* Destination pages must be busy, unwired and unmapped. */
#define __HAVE_PMAP_MPSAFE_IO_COPY
#endif
