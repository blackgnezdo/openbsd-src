/*	$OpenBSD: uvm_vnode.h,v 1.24 2025/11/10 15:53:06 mpi Exp $	*/
/*	$NetBSD: uvm_vnode.h,v 1.9 2000/03/26 20:54:48 kleink Exp $	*/

/*
 *
 * Copyright (c) 1997 Charles D. Cranor and Washington University.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. All advertising materials mentioning features or use of this software
 *    must display the following acknowledgement:
 *      This product includes software developed by Charles D. Cranor and
 *      Washington University.
 * 4. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * from: Id: uvm_vnode.h,v 1.1.2.4 1997/10/03 21:18:24 chuck Exp
 */

#ifndef _UVM_UVM_VNODE_H_
#define _UVM_UVM_VNODE_H_

/*
 * uvm_vnode.h
 *
 * vnode handle into the VM system.
 */

#ifdef UPC
#include <sys/percpu.h>
#include <sys/time.h>
#include <uvm/uvm_page_smr.h>

TAILQ_HEAD(uvm_pc_dirtyq, uvm_pc_map);

/* One vnode-exclusive CLEAN-only flush (all fields use vmobjlock). */
struct uvm_pc_flush {
	struct uvm_pc_dirtyq uf_dirtyq;	/* [v] pages to write */
	voff_t uf_start;		/* [v] start of flush range */
	voff_t uf_stop;			/* [v] end of flush range */
	unsigned int uf_jobs;		/* [v] incomplete captured jobs */
	int uf_error;			/* [v] first error */
};
#endif

struct vnode;
int uvm_vnp_writeback_ready(struct uvm_object *);
void uvm_vnp_writeback_done(struct uvm_object *, uint64_t, int);

/*
 * the uvm_vnode structure.
 *
 *  Locks used to protect struct members in this file:
 *	I	immutable after creation
 *	K	kernel lock
 *	W	uvn_wlist_mtx in UPC kernels. Otherwise kernel lock
 *	S	uvn_sync_lock
 *	a	atomic access
 *	v	u_obj's vmobjlock
 *	r	ratecheck's internal mutex
 *	p	private to the caller
 */
struct uvm_vnode {
	struct uvm_object u_obj;	/* the actual VM object */
#ifndef UPC
	struct vnode *u_vnode;		/* [I] pointer back to vnode */
	int u_flags;			/* [v] flags */
#endif
	int u_nio;			/* [v] number of running I/O requests */
	unsigned int u_wiring;		/* [v] count of map wiring operations */
#ifndef UPC
	voff_t u_size;			/* [v] size of object */
#endif
	uint64_t u_wb_deadline;		/* [v] background retry, monotonic ns */
	uint64_t u_wb_serial;		/* [v] writeback failure generation */
	u_int u_wb_failures;		/* [v] saturating retry exponent */
#ifdef UPC
	/* [v] These slow faults run before a new write epoch. */
	unsigned int u_faultwait;
	uint64_t u_fileid;		/* [I] file identity for this epoch */
	struct timeval u_wb_lasterror;	/* [r] last reported write error */
	voff_t u_wb_first;		/* [v] start of writeback image */
	voff_t u_wb_end;		/* [v] end of writeback image */
	voff_t u_resize_first;		/* [v] first page in resize */
	/* [v] next same-object recycle offset */
	voff_t u_reclaim_next;
	voff_t u_write_first;		/* [v] first rollback-protected page */
	voff_t u_write_end;		/* [v] end of rollback range */
	/* [v] changes when a write ends or the vnode object is reclaimed */
	uint64_t u_write_serial;
	unsigned int u_dirty_pages;	/* [v] charged file pages */
	unsigned int u_queued_maps;	/* [v] maps on either dirty queue */
	/*
	 * Borrow the device vnode until reclaim, even after individual maps
	 * are removed.
	 */
	struct vnode *u_wb_devvp;	/* [v] provider for this object epoch */
	unsigned int u_io_class;	/* [v] provider's execution class */
	unsigned int u_cleanleft;	/* [v] remaining charged scan */
	/* [v] charged pages selected for writeback */
	unsigned int u_wb_pages;
	/* A retry hint. A cleaner or I/O request need not be queued yet. */
	/* [a] pending background writeback request */
	unsigned int u_wb_pending;
	/* [a] request to synchronize retained output */
	unsigned int u_sync_pending;
	/* [v] unscheduled charged maps */
	struct uvm_pc_dirtyq u_dirtyq;
	/* [v] prepared output, including zero-page LOGICAL sync jobs */
	LIST_HEAD(, uvm_pc_job) u_wb_jobs;
	/* [v] also defers new cleaner/pageout submissions for this object */
	struct uvm_pc_flush *u_flush;
	/* [v] FFS keeps new output closed through metadata/cache sync. */
	unsigned int u_fsync;
	/* [v] write preparations in progress or retained */
	unsigned int u_write_prepared;
	/* Opaque/nested providers retain their independent fallback. */
	/* [v] NULL on hardware leaves */
	struct uvm_pc_image *u_private_image;
#endif


	/* [W] list links. The next link uses [v] until queued for insertion. */
	TAILQ_ENTRY(uvm_vnode) u_wlist;

	SIMPLEQ_ENTRY(uvm_vnode) u_syncq; /* [S] vnode objs due for a "sync" */
#ifdef UPC
	/* The vnode buffer mutex protects the logical syncer counts. */
	u_int u_syncer_dirty;
	u_int u_syncer_retained;

	struct uvm_page_smr_tree u_memt_smr;
	struct vnode *u_vnode;		/* [I] pointer back to vnode */
	int u_flags;			/* [v] flags */
	voff_t u_size;			/* [v] size of object */
#endif
#if defined(UPC) && defined(MULTIPROCESSOR) && defined(__LP64__) && \
    CACHELINESIZE == 64
} __aligned(CACHELINESIZE);
#else
};
#endif

/*
 * u_flags values
 */
#define UVM_VNODE_VALID		0x001	/* we are attached to the vnode */
#define UVM_VNODE_CANPERSIST	0x002	/* we can persist after ref == 0 */
#ifdef UPC
#define UVM_VNODE_TEXT		0x004	/* resident pages belong to text */
#endif
#define UVM_VNODE_DYING		0x008	/* final detach/terminate in 
					   progress */
#define UVM_VNODE_RELKILL	0x010	/* uvn should be killed by releasepg
					   when final i/o is done */
#define UVM_VNODE_WANTED	0x020	/* someone is waiting for alock,
					   dying, or relkill to clear */
#define UVM_VNODE_VNISLOCKED	0x040	/* underlying vnode struct is locked
					   (valid when DYING is true) */
#define UVM_VNODE_IOSYNC	0x080	/* I/O sync in progress ... setter
					   sleeps on &uvn->u_nio */
#define UVM_VNODE_WRITEABLE	0x200	/* uvn has pages that are writeable */

#define UVM_VNODE_RESIZING 0x400	/* no new PTE or wire grants */
/* shared file pages for a regular vnode */
#define UVM_VNODE_PC		0x800
#define UVM_VNODE_WRITING	0x1000	/* no new wires in rollback range */

/*
 * UVM_VNODE_BLOCKED: any condition that should new processes from
 * touching the vnode [set WANTED and sleep to wait for it to clear]
 */
#ifdef UPC
#define UVM_VNODE_WRITEIMAGE	0x10000	/* writeback image in flight */
/* waiting for writeback image */
#define UVM_VNODE_WRITEIMAGEWAIT	0x20000
#endif
#define UVM_VNODE_BLOCKED \
	(UVM_VNODE_DYING|UVM_VNODE_RELKILL)

#ifdef UPC
/* Both changes require the object write lock. */
void	uvm_vnp_settext(struct uvm_vnode *, int);
void	uvm_vnp_reclaim_invalidate(struct uvm_vnode *);

/* Both predicates run with the VM object locked. */
static inline int
uvm_pc_snapshot_page(struct uvm_vnode *uvn, voff_t off)
{
	return (uvn->u_flags & UVM_VNODE_WRITEIMAGE) &&
	    off >= uvn->u_wb_first && off < uvn->u_wb_end;
}

static inline int
uvm_pc_page_blocked(struct uvm_vnode *uvn, voff_t off)
{
	return ((uvn->u_flags & UVM_VNODE_RESIZING) &&
	    off >= uvn->u_resize_first) || uvm_pc_snapshot_page(uvn, off);
}
#endif

/*
 * Wiring attempts and whole-file write exclusions wake the same waiters.
 * Release vnode and map locks and clear map busy before waiting.
 */
int			uvm_vnp_wire_enter(struct uvm_object *, voff_t, voff_t);
void			uvm_vnp_wire_leave(struct uvm_object *);
int			uvm_vnp_wire_blocked(struct uvm_object *, voff_t);
void			uvm_vnp_wire_activity(int);
#ifdef UPC
void			uvm_vnp_fault_activity(int);
#endif
unsigned int		uvm_vnp_wiregen(void);
int			uvm_vnp_wirewait(unsigned int);
/* Map callers observe blocker completion, never their own failed unwind. */
unsigned int		uvm_vnp_mapwiregen(void);
int			uvm_vnp_mapwirewait(unsigned int);

int			uvm_vnp_fault_ready(struct uvm_object *, voff_t);

struct uvm_object	*uvn_attach(struct vnode *, vm_prot_t);
void			uvm_vnp_terminate(struct vnode *);
int			uvm_vnp_fsync(struct uvm_object *);

#endif /* _UVM_UVM_VNODE_H_ */
