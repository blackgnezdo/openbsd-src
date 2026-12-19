/*
 * Harness (series1 1.93): the exec-image reference of sys/kern/vfs_vnops.c
 * (vn_exec_hold, vn_exec_ref, vn_exec_mapped, vn_exec_rele, vn_writechk).
 *
 * One regular vnode.  Before exec starts: arbitrary writers (v_writecount
 * 0 or 1), arbitrary existing mmap references (uvn uo_refs 0 or 1, VTEXT
 * set only if there is a mapping, as uvn_detach/the old vn_marktext keep
 * it), no exec references.  Exec preparation then: hold (check_exec,
 * under the vnode lock), a writer's open(O_WRONLY) check (vn_writechk)
 * at an arbitrary point while no mapping exists yet (the race the patch
 * closes: reading the header, interpreter lookup), 0..1 more references
 * (new_vmcmd, vn_exec_ref), an optional successful mapping
 * (vn_exec_mapped), then the releases of every reference taken (error
 * paths, kill_vmcmds, textout).
 * Properties:
 *  - a hold fails when a writer already has the file open (ETXTBSY);
 *  - while a hold succeeded and any reference is outstanding a writer is
 *    refused (vn_writechk gives ETXTBSY), also before any mapping exists;
 *  - after the releases the count is back to 0, a failed preparation (no
 *    mapping made) on a vnode without mappings leaves VTEXT clear, and a
 *    vnode that is mapped (before, or by this exec) has VTEXT;
 *  - once everything is released and nothing is mapped a writer is
 *    allowed again.
 * The pre-patch file has none of vn_exec_*: the calls then have no body
 * (arbitrary result, no effect) and vn_writechk only looks at VTEXT, so
 * a writer gets in during the preparation.
 * Model: vfs_vnops.c included; uvm_vnp_uncache = TRUE iff the uvn has no mapping reference;
 * VOP_ISLOCKED = LK_EXCLUSIVE; kernel lock held; rw locks have no body.
 * Not covered: the callers' placement of the calls (check_exec, elf_load_file,
 * kill_vmcmds, vmcmd_map_pagedvn), interpreter replacement of ep_vp, the
 * writer side after the check (open then increments v_writecount under the
 * vnode lock), concurrency itself (writer modelled as a check at one
 * point), UINT_MAX refs, uvn_detach's VTEXT test.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include "cbmc_harness.h"
#include "vfs_vnops.c"

int
model_uncache(struct vnode *vp)
{
	return (vp->v_uvm == NULL || vp->v_uvm->u_obj.uo_refs == 0);
}

int
model_islocked(struct vnode *vp)
{
	return (LK_EXCLUSIVE);
}

int
model_kernel_lock_held(void)
{
	return (1);
}

int
main(void)
{
	struct vnode *vp = CBMC_NEW(struct vnode);
	struct uvm_vnode *uvn = CBMC_NEW(struct uvm_vnode);
	struct rwlock *lk = CBMC_NEW(struct rwlock);
	int writer0 = nondet_int(), mapped0 = nondet_int();
	int h, extra = nondet_int(), mapok = nondet_int(), taken = 0;
	int w_early = nondet_int(), r;

	vp->v_type = VREG;
	vp->v_uvm = uvn;
	uvn->u_obj.vmobjlock = lk;
	vp->v_writecount = writer0 ? 1 : 0;
	if (mapped0) {
		uvn->u_obj.uo_refs = 1;
		vp->v_flag |= VTEXT;
	}
	vp->v_exec_refs = 0;

	h = vn_exec_hold(vp);
	if (writer0)
		__CPROVER_assert(h != 0,
		    "exec: a file open for writing cannot be held for exec");
	if (h == 0) {
		taken = 1;
		if (w_early) {
			r = vn_writechk(vp);
			__CPROVER_assert(r == ETXTBSY,
			    "exec: writer refused while exec preparation holds the vnode");
		}
		if (extra) {
			vn_exec_ref(vp);
			taken = 2;
		}
		if (mapok) {
			vn_exec_mapped(vp);
			uvn->u_obj.uo_refs++;	/* the mapping holds the uvn */
		}
		if (taken == 2) {
			vn_exec_rele(vp);
			taken = 1;
			r = vn_writechk(vp);
			__CPROVER_assert(r == ETXTBSY,
			    "exec: writer refused while a reference is outstanding");
		}
		vn_exec_rele(vp);
		taken = 0;
		__CPROVER_assert(vp->v_exec_refs == 0,
		    "exec: every reference taken was released");
		if (uvn->u_obj.uo_refs == 0)
			__CPROVER_assert(!(vp->v_flag & VTEXT),
			    "exec: no mapping and no reference leaves no VTEXT");
		else
			__CPROVER_assert(vp->v_flag & VTEXT,
			    "exec: a mapped vnode keeps VTEXT");
		if (uvn->u_obj.uo_refs == 0) {
			r = vn_writechk(vp);
			__CPROVER_assert(r == 0, "exec: writer allowed once released");
		}
	}
	return (0);
}
