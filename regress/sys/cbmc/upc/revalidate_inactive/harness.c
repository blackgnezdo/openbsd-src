/*
 * upc/revalidate_inactive: KASAN finding U3.  nfs_inactive() discards
 * the pages of a sillyrenamed file through nfs_vinvalbuf ->
 * nfs_invalidate_pages -> uvm_pc_revalidate_begin/commit.  Inside
 * VOP_INACTIVE v_usecount is 0 and the persisting object has uo_refs 0,
 * so uvm_pc_revalidate_begin's "uo_refs 0 -> 1, vref(vp)" panics with
 * "vref used where vget required"; and even with a reference, the
 * release in uvn_detach would vrele the vnode back to 0 and re-enter
 * VOP_INACTIVE.
 *
 * Real code: uvm_pc_revalidate_begin, uvm_pc_revalidate_commit,
 * uvm_pc_revalidate_abort (uvm_pc.c), uvn_detach (uvm_vnode.c), both
 * of its paths (_kernel_lock_held() has no body: either answer).
 *
 * Models:
 *   vref, vrele: the use count and the two checks they make here:
 *     vref panics on a count of 0 (vfs_subr.c, same text); a vrele that
 *     takes the count to 0 calls VOP_INACTIVE, which must not happen
 *     while the caller is VOP_INACTIVE of the same vnode.
 *   vn_pageio_mode: LOGICAL (nfs with vfs.nfs.upcenable=1).
 *   _rb_nfind: NULL, the object has no resident pages.  The page walks
 *     are not what the finding is about; they are not checked.
 *   atomics: plain C (one thread).
 *
 * Callers (both kinds are checked):
 *   I  nfs_inactive (nfs_node.c): vnode locked exclusive, v_usecount 0,
 *      the object VALID|PC|CANPERSIST with uo_refs 0 (no mapping can
 *      exist: a mapping holds a vnode reference);
 *   N  nfs_setattr_pages, nfs_invalidate_pages from nfs_vinvalbuf on a
 *      referenced vnode: v_usecount 1 or 2, uo_refs 0 to 2 with
 *      uo_refs <= v_usecount (each mapping's object reference is backed
 *      by the one vnode reference taken at 0 -> 1).
 * After uvm_pc_revalidate_begin, commit (with the size unchanged) or,
 * if begin succeeded, abort instead.  For N, another thread may map the
 * file between begin and the release and unmap it afterwards.
 *
 * Properties:
 *   V1 vref is not used on a vnode with no references (the panic);
 *   V2 no VOP_INACTIVE is started from inside VOP_INACTIVE;
 *   V3 v_usecount and uo_refs are back to their values on entry;
 *   V4 vrele is not called on a count of 0.
 *
 * Expected: VIOLATED (V1, V2) with mutant_prefix_u3 (the tree before
 * the fix); VERIFIED on the tree.  Mutants of the fix:
 *   mutant_alwaysborrow    borrows also with a vnode reference held: a
 *                          concurrent mapper's object reference is left
 *                          without its vnode reference (V3, and the
 *                          fix's own KASSERT uo_refs == 1);
 *   mutant_detachborrowed  releases a borrowed reference through
 *                          uvn_detach (V4).
 *
 * Not covered: resident pages and the page walks, writeback (the save
 * path when UVM_PC_DISCARD is clear), other threads; the real vref and
 * vrele (vfs_subr.c) beyond the two checks.
 */
#define UPC 1

#include "uvm_pc.c"
#include "uvm_vnode.c"
#include "cbmc_harness.h"

static struct vnode V;
static struct uvm_vnode *U;
static struct vops OPS;
static int in_inactive;

unsigned long
h_atomic_add_int_nv(volatile unsigned int *p, unsigned int v)
{
	*p += v;
	return *p;
}

unsigned long
h_atomic_sub_int_nv(volatile unsigned int *p, unsigned int v)
{
	*p -= v;
	return *p;
}

void
h_atomic_inc_int(volatile unsigned int *p)
{
	(*p)++;
}

void
h_atomic_dec_int(volatile unsigned int *p)
{
	(*p)--;
}

void
h_atomic_setbits_u32(volatile u_int32_t *p, u_int32_t bits)
{
	*p |= bits;
}

void
h_atomic_clearbits_u32(volatile u_int32_t *p, u_int32_t bits)
{
	*p &= ~bits;
}

void
h_vref(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount != 0,
	    "V1: vref used where vget required");
	vp->v_usecount++;
}

int
h_vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount != 0,
	    "V4: vrele of a vnode with no references");
	if (vp->v_usecount == 0)
		return 0;
	if (--vp->v_usecount == 0) {
		__CPROVER_assert(!in_inactive,
		    "V2: VOP_INACTIVE re-entered from VOP_INACTIVE");
		return 1;
	}
	return 0;
}

/* The caller holds the vnode lock exclusive; vmobjlock as taken. */
int
h_held(struct rwlock *rwl)
{
	return 1;
}

int
h_vop_islocked(struct vnode *vp)
{
	return LK_EXCLUSIVE;
}

unsigned int
h_pageio_mode(struct vnode *vp)
{
	return VNODE_PAGEIO_LOGICAL;
}

void *
h_rb_nfind(const struct rb_type *t, struct rb_tree *rbt, const void *key)
{
	return NULL;
}

int
main(void)
{
	struct uvm_pc_revalidate token;
	u_int use0, refs0;
	int error, flags, mapper;

	U = CBMC_NEW(struct uvm_vnode);
	V.v_type = VREG;
	V.v_op = &OPS;
	V.v_uvm = U;
	U->u_vnode = &V;
	U->u_obj.pgops = &uvm_vnodeops;
	U->u_flags = UVM_VNODE_VALID | UVM_VNODE_PC | UVM_VNODE_CANPERSIST;

	in_inactive = nondet_bool();
	if (in_inactive) {
		use0 = 0;
		refs0 = 0;
	} else {
		use0 = 1 + nondet_uint() % 2;
		refs0 = nondet_uint() % 3;
		if (refs0 > use0)
			refs0 = use0;
	}
	V.v_usecount = use0;
	U->u_obj.uo_refs = refs0;

	/* nfs_inactive passes V_SAVE clear: UVM_PC_DISCARD. */
	flags = in_inactive || nondet_bool() ? UVM_PC_DISCARD : 0;
	error = uvm_pc_revalidate_begin(&V, flags, &token);
	/*
	 * N only: another thread maps the file meanwhile (uvn_attach's
	 * "regain vref if we were persisting", uvm_vnode.c) and unmaps it
	 * after the release (uvn_detach).  During VOP_INACTIVE nothing can:
	 * vget() waits while v_inactcount is set (vfs_subr.c).
	 */
	mapper = !in_inactive && nondet_bool();
	if (mapper && atomic_inc_int_nv(&U->u_obj.uo_refs) == 1)
		vref(&V);
	if (error == 0) {
		if (in_inactive || nondet_bool())
			uvm_pc_revalidate_commit(&V, &token, U->u_size);
		else
			uvm_pc_revalidate_abort(&V, &token);
	}
	if (mapper)
		uvn_detach(&U->u_obj);

	__CPROVER_assert(V.v_usecount == use0 && U->u_obj.uo_refs == refs0,
	    "V3: vnode or object reference counts not restored");
	return 0;
}
