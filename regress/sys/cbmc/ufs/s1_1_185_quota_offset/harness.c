/*
 * Harness: dqget() and dqsync() of sys/ufs/ufs/ufs_quota.c (#included),
 * patch 1.185, the offset of a user's record in the quota file.
 * Property: the uio offset handed to VOP_READ (dqget) and VOP_WRITE
 * (dqsync) is id * sizeof(struct dqblk) computed in 64 bits, for every
 * 32-bit id: no wrap that selects another user's record.
 * Model: this tree is built LP64, where size_t arithmetic cannot wrap.
 * The failure exists only on 32-bit architectures (size_t, u_long 32 bits),
 * so the harness emulates ILP32 after the headers: sizeof(...) is cast to
 * a 32-bit unsigned type and u_long is a 32-bit unsigned type, so the
 * kernel's own multiplication id * sizeof(struct dqblk) is evaluated in
 * 32 bits where the source leaves it in 32 bits (pre-patch) and in 64
 * bits where it converts the id to off_t first (patched).  The expected
 * value is computed in the harness with an explicit 64-bit product.
 * dqget runs with an empty dquot cache and one hash chain (SipHash has no
 * body, any chain index is masked to 0); dqsync with a modified dquot
 * whose id is arbitrary.  VOP_READ/VOP_WRITE are models that check the
 * offset; VOP_READ may fail, VOP_WRITE may fail or leave resid.
 * Not covered: real 32-bit types elsewhere in the file (other u_long
 * uses), a cache hit, the free list, quota file contents.
 */
#include "cbmc_harness.h"

/* ILP32 emulation: the shim crypto/siphash.h (incdir), included last by
 * ufs_quota.c, defines u_long and sizeof for the file's own code */
#include "ufs_quota.c"

#undef sizeof
#undef u_long

static unsigned int g_id;
static int g_checked;

static void
check_offset(struct uio *uio, struct dqblk *unused)
{
	__CPROVER_assert(uio->uio_offset ==
	    (off_t)g_id * (off_t)sizeof(struct dqblk),
	    "quota record offset is id * sizeof(struct dqblk), no wrap");
	g_checked = 1;
}

int
model_vop_read(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
	check_offset(uio, NULL);
	if (nondet_bool())
		return (EIO);
	uio->uio_resid = nondet_bool() ? 0 : uio->uio_resid;
	return (0);
}

int
model_vop_write(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
	check_offset(uio, NULL);
	if (nondet_bool())
		return (EIO);
	uio->uio_resid = 0;
	return (0);
}

int
main(void)
{
	static struct vnode dqvp, vp;
	static struct ufsmount ump;
	static struct ucred cred;
	static struct dquot dq;
	struct dquot *dqp = NULL;
	int type = nondet_bool();

	g_id = nondet_uint();
	ump.um_quotas[type] = &dqvp;
	ump.um_cred[type] = &cred;
	if (nondet_bool()) {
		dqhashtbl = CBMC_NEW(struct dqhash);
		dqhash = 0;
		(void)dqget(&vp, g_id, &ump, type, &dqp);
	} else {
		dq.dq_flags = DQ_MOD;
		dq.dq_vp = &dqvp;
		dq.dq_id = g_id;
		dq.dq_cred = &cred;
		(void)dqsync(&vp, &dq);
	}
	__CPROVER_assert(g_checked, "the quota file was accessed");
	return (0);
}
