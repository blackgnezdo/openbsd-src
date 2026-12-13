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

#ifndef _UVM_UVM_PC_TRACE_H_
#define _UVM_UVM_PC_TRACE_H_

#include <sys/types.h>

#include "dt.h"

/*
 * Native-word scalar snapshots, with unused arguments zero:
 * SUBMIT/COMPLETE: dev, fileid, offset, npages, error (COMPLETE only)
 * SYNC:           dev, fileid, start, length, error
 * BUDGET physical: dev, global limit, device share, device/global dirty pages
 * BUDGET logical: NODEV, domain, dirty, inflight, cumulative waits
 * DEVICE:         dev, domain, dirty, inflight, cumulative waits
 * RECLAIM:        dev, fileid, offset, npages, 0
 * dev is a physical dev_t or NODEV. The domain is zero for physical devices,
 * otherwise an opaque domain identity. No referenced objects are retained.
 * On 32-bit ports, file IDs, offsets and counters retain their low word.
 *
 * Probes run later on systq with the kernel lock held. Their timestamps,
 * CPU, thread and stacks describe that task, not the originating operation.
 * Use profile:hz for original-path stacks. Enable tracepoint:upc:dropped
 * along with the events to see queue loss. This cumulative count since boot
 * is repeated on later drains: use max, not sum. ULONG_MAX means at least
 * that many drops. dt(4)'s event loss remains separate.
 */
enum uvm_pc_trace {
	UVM_PC_TRACE_SUBMIT,
	UVM_PC_TRACE_COMPLETE,
	UVM_PC_TRACE_SYNC,
	UVM_PC_TRACE_BUDGET,
	UVM_PC_TRACE_RECLAIM,
	UVM_PC_TRACE_DEVICE
};

#if NDT > 0
void uvm_pc_trace(enum uvm_pc_trace, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t, uintptr_t);
#else
#define uvm_pc_trace(kind, a0, a1, a2, a3, a4) do { } while (0)
#endif

#endif /* _UVM_UVM_PC_TRACE_H_ */
