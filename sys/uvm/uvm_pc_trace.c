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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/limits.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/task.h>
#include <sys/tracepoint.h>

#include <uvm/uvm_pc_trace.h>

#if NDT > 0
#define UPC_TRACE_EVENTS 64
#define UPC_TRACE_BATCH 8

extern struct dt_probe _DT_STATIC_P(upc, write_submit);
extern struct dt_probe _DT_STATIC_P(upc, write_complete);
extern struct dt_probe _DT_STATIC_P(upc, sync_flush);
extern struct dt_probe _DT_STATIC_P(upc, budget_wait);
extern struct dt_probe _DT_STATIC_P(upc, reclaim);
extern struct dt_probe _DT_STATIC_P(upc, device);

static struct dt_probe *const upc_trace_probes[] = {
	[UVM_PC_TRACE_SUBMIT] = &_DT_STATIC_P(upc, write_submit),
	[UVM_PC_TRACE_COMPLETE] = &_DT_STATIC_P(upc, write_complete),
	[UVM_PC_TRACE_SYNC] = &_DT_STATIC_P(upc, sync_flush),
	[UVM_PC_TRACE_BUDGET] = &_DT_STATIC_P(upc, budget_wait),
	[UVM_PC_TRACE_RECLAIM] = &_DT_STATIC_P(upc, reclaim),
	[UVM_PC_TRACE_DEVICE] = &_DT_STATIC_P(upc, device)
};

/* [m] upc_trace_lock while queued (private after copying for output). */
struct upc_trace_event {
	enum uvm_pc_trace kind;	/* [m] */
	uintptr_t args[5];		/* [m] */
};

/*
 * dt wakeups can acquire the kernel lock on some ports. Keep dt out of
 * busy-page operations and interrupt completion. Queue copied scalars only.
 * All queue state is protected by upc_trace_lock. Emit after releasing it.
 */
static struct mutex upc_trace_lock = MUTEX_INITIALIZER(IPL_HIGH);
static struct upc_trace_event upc_trace_events[UPC_TRACE_EVENTS];
static unsigned int upc_trace_head, upc_trace_count;
static unsigned long upc_trace_dropped;
static void upc_trace_drain(void *);
static struct task upc_trace_task = TASK_INITIALIZER(upc_trace_drain, NULL);

static void
upc_trace_drain(void *arg)
{
	struct upc_trace_event event;
	unsigned long dropped;
	unsigned int i;
	int more;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&upc_trace_lock);
	dropped = upc_trace_dropped;
	mtx_leave(&upc_trace_lock);
	if (dropped != 0)
		TRACEPOINT(upc, dropped, (uintptr_t)dropped);

	for (i = 0; i < UPC_TRACE_BATCH; i++) {
		mtx_enter(&upc_trace_lock);
		if (upc_trace_count == 0) {
			mtx_leave(&upc_trace_lock);
			break;
		}
		event = upc_trace_events[upc_trace_head];
		upc_trace_head = (upc_trace_head + 1) % UPC_TRACE_EVENTS;
		upc_trace_count--;
		mtx_leave(&upc_trace_lock);
#define UPC_EMIT(name) TRACEPOINT(upc, name, event.args[0], event.args[1], \
    event.args[2], event.args[3], event.args[4])
		switch (event.kind) {
		case UVM_PC_TRACE_SUBMIT:
			UPC_EMIT(write_submit);
			break;
		case UVM_PC_TRACE_COMPLETE:
			UPC_EMIT(write_complete);
			break;
		case UVM_PC_TRACE_SYNC:
			UPC_EMIT(sync_flush);
			break;
		case UVM_PC_TRACE_BUDGET:
			UPC_EMIT(budget_wait);
			break;
		case UVM_PC_TRACE_RECLAIM:
			UPC_EMIT(reclaim);
			break;
		case UVM_PC_TRACE_DEVICE:
			UPC_EMIT(device);
			break;
		}
#undef UPC_EMIT
	}

	mtx_enter(&upc_trace_lock);
	more = upc_trace_count != 0;
	mtx_leave(&upc_trace_lock);
	if (more)
		task_add(systq, &upc_trace_task);

	/* Give dtread a chance to consume before another bounded batch. */
	if (i != 0)
		yield();
}

void
uvm_pc_trace(enum uvm_pc_trace kind, uintptr_t a0, uintptr_t a1,
    uintptr_t a2, uintptr_t a3, uintptr_t a4)
{
	struct upc_trace_event *event;

	KASSERT((unsigned int)kind < nitems(upc_trace_probes));

	/* TRACEPOINT repeats these lockless checks when the task emits. */
	if (!dt_tracing || !upc_trace_probes[kind]->dtp_recording)
		return;

	mtx_enter(&upc_trace_lock);
	if (upc_trace_count == UPC_TRACE_EVENTS) {
		if (upc_trace_dropped != ULONG_MAX)
			upc_trace_dropped++;
	} else {
		event = &upc_trace_events[(upc_trace_head + upc_trace_count) %
		    UPC_TRACE_EVENTS];
		event->kind = kind;
		event->args[0] = a0;
		event->args[1] = a1;
		event->args[2] = a2;
		event->args[3] = a3;
		event->args[4] = a4;
		upc_trace_count++;
	}
	mtx_leave(&upc_trace_lock);

	/*
	 * Every enqueue schedules, even if the task is running. task_add()
	 * coalesces queued work. A racing drain cannot strand this record.
	 */
	task_add(systq, &upc_trace_task);
}
#endif /* NDT > 0 */
