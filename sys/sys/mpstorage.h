/*
 * Copyright (c) 2026 Chris Cappuccio
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Independent storage MP support. Preserve UPC's storage MP default on
 * multiprocessor kernels. A uniprocessor UPC kernel uses locked storage
 * unless MPSTORAGE is explicitly selected. MPSTORAGE never enables UPC.
 */
#ifndef _SYS_MPSTORAGE_H_
#define _SYS_MPSTORAGE_H_

#if defined(UPC) && defined(MULTIPROCESSOR) && !defined(MPSTORAGE)
#define MPSTORAGE 1
#endif

/*
 * NVME_MPSAFE enables mapped-buffer NVMe I/O without the kernel lock on MP
 * kernels without UPC. It does not select MPSTORAGE. Other controllers retain
 * their configuration. PCI attachment must still verify the DMA tag and
 * controller capabilities.
 */
#if defined(MPSTORAGE) || \
    (defined(NVME_MPSAFE) && defined(MULTIPROCESSOR))
#define NVME_MP_ENABLED 1
#define MPSTORAGE_IO
#endif

/*
 * The unlocked sd provider and MP disk accounting are built together.
 * SCSIDEBUG or a backend capability check can still disable unlocked I/O.
 */
#if defined(MPSTORAGE) || \
    (defined(NVME_MPSAFE) && defined(MULTIPROCESSOR))
#define SD_MP_ENABLED 1
#endif

/* Count mount policy references for UPC and unlocked storage providers. */
#if defined(UPC) || defined(SD_MP_ENABLED)
#define BIO_PROVIDER_ENABLED 1
#endif

#if defined(_KERNEL) && defined(MPSTORAGE) && !defined(_LOCORE) && \
    !defined(__ASSEMBLER__)
#ifdef __HAVE_CPU_DISKDUMP
#define MPSTORAGE_DUMP_DISK
#endif
int	cpu_dump_park(void);
int	cpu_dump_parked(void);
#if defined(MULTIPROCESSOR) && defined(__HAVE_CPU_DUMP_IPI)
#define __HAVE_CPU_DUMP_PARK
void	cpu_dump_park_check(void);
int	cpu_dump_park_ipi(void);
#endif
#endif

#endif /* _SYS_MPSTORAGE_H_ */
