import os, sys
src, out = sys.argv[1:3]
mutant = sys.argv[3] if len(sys.argv) > 3 else None
s = open(src).read()
def rep(s, a, b):
    assert s.count(a) == 1, a
    return s.replace(a, b)
# Builds the target's ext2fs_vnops.c from the tree's: patch 9 of the ext2
# series ("write a symlink's target before entering its name") and its
# fix (truncate a written target in bad: before VNON).  usage:
#   python3 mkp9fix.py sys/ufs/ext2fs/ext2fs_vnops.c out.c [async]
# ext2fs_extern.h (next to src) is inlined with the new prototype in
# place of its #include: cbmc.sh overrides .c files only.
# "async" also applies the mutant: the update before ext2fs_direnter
# does not wait.  run.sh uses both.
# patch 9
s = rep(s, """	return (ext2fs_makeinode(MAKEIMODE(ap->a_vap->va_type,
	    ap->a_vap->va_mode), ap->a_dvp, ap->a_vpp, ap->a_cnp));""",
"""	return (ext2fs_makeinode(MAKEIMODE(ap->a_vap->va_type,
	    ap->a_vap->va_mode), ap->a_dvp, ap->a_vpp, ap->a_cnp, NULL));""")
s = rep(s, """	error = ext2fs_makeinode(MAKEIMODE(vap->va_type, vap->va_mode),
	    ap->a_dvp, vpp, ap->a_cnp);""", """	error = ext2fs_makeinode(MAKEIMODE(vap->va_type, vap->va_mode),
	    ap->a_dvp, vpp, ap->a_cnp, NULL);""")
s = rep(s, """	struct vnode *vp, **vpp = ap->a_vpp;
	struct inode *ip;
	int len, error;
""", """	struct vnode **vpp = ap->a_vpp;
	int error;
""")
s = rep(s, """			      vpp, ap->a_cnp);
	vput(ap->a_dvp);
	if (error)
		return (error);
	vp = *vpp;
	len = strlen(ap->a_target);
	if (len < EXT2_MAXSYMLINKLEN) {
		ip = VTOI(vp);
		memcpy(ip->i_e2din->e2di_shortlink, ap->a_target, len);
		error = ext2fs_setsize(ip, len);
		if (error)
			goto bad;
		ip->i_flag |= IN_CHANGE | IN_UPDATE;
	} else
		error = vn_rdwr(UIO_WRITE, vp, ap->a_target, len, (off_t)0,
		    UIO_SYSSPACE, IO_NODELOCKED, ap->a_cnp->cn_cred, NULL,
		    curproc);
bad:
	vput(vp);
	return (error);
}""", """			      vpp, ap->a_cnp, ap->a_target);
	vput(ap->a_dvp);
	if (error)
		return (error);
	vput(*vpp);
	return (0);
}""")
s = rep(s, """ext2fs_makeinode(int mode, struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp)
{""", """ext2fs_makeinode(int mode, struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp, const char *target)
{""")
s = rep(s, """		ip->i_e2fs_mode &= ~ISGID;

	/*
	 * Make sure inode goes to disk before directory entry.""",
"""		ip->i_e2fs_mode &= ~ISGID;

	/*
	 * A symlink's target goes in before the directory entry, as on
	 * Linux: if writing it fails (ENOSPC), the bad: path frees the
	 * inode instead of leaving a name for an empty symlink, which
	 * e2fsck clears as invalid.
	 */
	if (target != NULL) {
		int len = strlen(target);

		if (len < EXT2_MAXSYMLINKLEN) {
			memcpy(ip->i_e2din->e2di_shortlink, target, len);
			error = ext2fs_setsize(ip, len);
		} else
			error = vn_rdwr(UIO_WRITE, tvp, (caddr_t)target, len,
			    (off_t)0, UIO_SYSSPACE, IO_NODELOCKED,
			    cnp->cn_cred, NULL, curproc);
		if (error != 0)
			goto bad;
	}

	/*
	 * Make sure inode goes to disk before directory entry.""")

# the fix (patch9-fix.diff)
s = rep(s, """	pool_put(&namei_pool, cnp->cn_pnbuf);
	ip->i_e2fs_nlink = 0;""", """	pool_put(&namei_pool, cnp->cn_pnbuf);
	if (target != NULL && ext2fs_size(ip) != 0)
		(void)ext2fs_truncate(ip, (off_t)0, 0, NOCRED);
	ip->i_e2fs_nlink = 0;""")

# the patched prototype, inlined
h = open(os.path.join(os.path.dirname(src), "ext2fs_extern.h")).read()
h = rep(h, """int	ext2fs_makeinode(int, struct vnode *, struct vnode **,
	    struct componentname *cnp);""",
"""int	ext2fs_makeinode(int, struct vnode *, struct vnode **,
	    struct componentname *cnp, const char *);""")
s = rep(s, "#include <ufs/ext2fs/ext2fs_extern.h>\n", h)

if mutant == "async":
    s = rep(s, """	 * Make sure inode goes to disk before directory entry.
	 */
	if ((error = ext2fs_update(ip, 1)) != 0)""",
"""	 * Make sure inode goes to disk before directory entry.
	 */
	if ((error = ext2fs_update(ip, 0)) != 0)""")
elif mutant is not None:
    sys.exit("unknown mutant: " + mutant)
open(out, "w").write(s)
