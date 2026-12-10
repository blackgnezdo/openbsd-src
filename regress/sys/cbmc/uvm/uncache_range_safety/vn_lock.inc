int
vn_lock(struct vnode *vp, int flags)
{
	int error, xlocked, do_wakeup;

	do {
		mtx_enter(&vnode_mtx);
		if (vp->v_lflag & VXLOCK) {
			vp->v_lflag |= VXWANT;
			msleep_nsec(vp, &vnode_mtx, PINOD, "vn_lock", INFSLP);
			mtx_leave(&vnode_mtx);
			error = ENOENT;
		} else {
			vp->v_lockcount++;
			mtx_leave(&vnode_mtx);

			error = VOP_LOCK(vp, flags);

			mtx_enter(&vnode_mtx);
			vp->v_lockcount--;
			do_wakeup = (vp->v_lockcount == 0);
			xlocked = vp->v_lflag & VXLOCK;
			mtx_leave(&vnode_mtx);

			if (error == 0) {
				if (!xlocked)
					return (0);

				/*
				 * The vnode was exclusively locked while
				 * acquiring the requested lock. Release it and
				 * try again.
				 */
				error = ENOENT;
				VOP_UNLOCK(vp);
			}
			if (do_wakeup && xlocked)
				wakeup_one(&vp->v_lockcount);
		}
	} while (flags & LK_RETRY);
	return (error);
}
