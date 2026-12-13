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
#include <sys/atomic.h>
#include <sys/lock.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/percpu.h>
#include <sys/proc.h>
#include <sys/smr.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/vnode.h>
#include <uvm/uvmexp.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif

#define FPL_DIRECTORY 1
#define FPL_MOUNT 2
#define FPL_MAXVNODES 32

/*
 * The interlock serializes snapshot writers. One sequence covers permission,
 * namespace, mount and reclamation changes. Overlapping mutation intervals
 * keep it odd until their last writer leaves. Saturation permanently declines
 * this vnode's fast reads rather than reusing a sequence value.
 */
void
cache_fpl_write_begin(struct vnode *vp)
{
	vnode_interlock_enter(vp);
	KASSERT(vp->v_fpl_writers < UINT_MAX);
	if (vp->v_fpl_writers++ == 0 && vp->v_fpl_seq != ULONG_MAX) {
		KASSERT((vp->v_fpl_seq & 1) == 0);
		WRITE_ONCE(vp->v_fpl_seq, vp->v_fpl_seq + 1);
	}
	membar_sync();
	WRITE_ONCE(vp->v_fpl_valid, 0);
	mtx_leave(&vp->v_interlock);
}

void
cache_fpl_write_end(struct vnode *vp)
{
	vnode_interlock_enter(vp);
	KASSERT(vp->v_fpl_writers != 0);
	if (--vp->v_fpl_writers == 0 && vp->v_fpl_seq != ULONG_MAX) {
		KASSERT(vp->v_fpl_seq & 1);
		membar_producer();
		WRITE_ONCE(vp->v_fpl_seq, vp->v_fpl_seq + 1);
	}
	mtx_leave(&vp->v_interlock);
}

/*
 * The caller holds the inode lock or protects the mounted root during lookup.
 */
static int
cache_fpl_publishable(struct vnode *vp)
{
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);
	return (vp->v_fpl_writers == 0 && vp->v_fpl_seq < ULONG_MAX - 1 &&
	    !(vp->v_lflag & (VXLOCK | VRECLAIM)) &&
	    vp->v_type == VDIR &&
	    vp->v_mount != NULL && vp->v_op != NULL &&
	    (vp->v_op->vop_flags & VOP_FPL_LOOKUP));
}

/*
 * Slow lookup copies permission attributes under the inode lock. Readers
 * use neither v_data nor a mount pointer. Leave the sequence unchanged when
 * the snapshot matches so concurrent prefix walks can continue.
 */
void
cache_fpl_publish(struct vnode *vp, mode_t mode, uid_t uid, gid_t gid)
{
	vnode_interlock_enter(vp);
	if (!cache_fpl_publishable(vp) || vp->v_mountedhere != NULL)
		goto out;
	if (vp->v_fpl_valid == FPL_DIRECTORY && vp->v_fpl_mode == mode &&
	    vp->v_fpl_uid == uid && vp->v_fpl_gid == gid)
		goto out;

	WRITE_ONCE(vp->v_fpl_seq, vp->v_fpl_seq + 1);
	membar_sync();
	WRITE_ONCE(vp->v_fpl_mode, mode);
	WRITE_ONCE(vp->v_fpl_uid, uid);
	WRITE_ONCE(vp->v_fpl_gid, gid);
	WRITE_ONCE(vp->v_fpl_valid, FPL_DIRECTORY);
	membar_producer();
	WRITE_ONCE(vp->v_fpl_seq, vp->v_fpl_seq + 1);
out:
	mtx_leave(&vp->v_interlock);
}

/*
 * The mount walker retains a shared mount reference and the root vnode. The
 * covered vnode's sequence, the root's v_id and the cached directory
 * attributes must still match before lookup can continue at the root.
 */
void
cache_fpl_mount(struct vnode *vp, struct mount *mp, struct vnode *root)
{
	u_int id = READ_ONCE(root->v_id);

	vnode_interlock_enter(vp);
	if (!cache_fpl_publishable(vp) || vp->v_mountedhere != mp)
		goto out;
	if (vp->v_fpl_valid == FPL_MOUNT && vp->v_fpl_root == root &&
	    vp->v_fpl_rootid == id)
		goto out;
	WRITE_ONCE(vp->v_fpl_seq, vp->v_fpl_seq + 1);
	membar_sync();
	WRITE_ONCE(vp->v_fpl_root, root);
	WRITE_ONCE(vp->v_fpl_rootid, id);
	WRITE_ONCE(vp->v_fpl_valid, FPL_MOUNT);
	membar_producer();
	WRITE_ONCE(vp->v_fpl_seq, vp->v_fpl_seq + 1);
out:
	mtx_leave(&vp->v_interlock);
}

struct cache_fpl_node {
	struct vnode *vp;
	struct vnode *root;
	u_long sequence;
	u_int identity;
	u_int rootid;
	u_int valid;
	mode_t mode;
	uid_t uid;
	gid_t gid;
};

/* Vnode storage remains valid to inspect after its cache entry is removed. */
static int
cache_fpl_node(struct vnode *vp, struct cache_fpl_node *node)
{
	u_long sequence = READ_ONCE(vp->v_fpl_seq);

	if (sequence & 1) {
		return (0);
	}
	membar_consumer();
	node->vp = vp;
	node->sequence = sequence;
	node->identity = READ_ONCE(vp->v_id);
	node->valid = READ_ONCE(vp->v_fpl_valid);
	switch (node->valid) {
	case FPL_DIRECTORY:
		node->mode = READ_ONCE(vp->v_fpl_mode);
		node->uid = READ_ONCE(vp->v_fpl_uid);
		node->gid = READ_ONCE(vp->v_fpl_gid);
		break;
	case FPL_MOUNT:
		node->root = READ_ONCE(vp->v_fpl_root);
		node->rootid = READ_ONCE(vp->v_fpl_rootid);
		break;
	default:
		return (0);
	}
	membar_consumer();
	if (sequence != READ_ONCE(vp->v_fpl_seq) ||
	    node->identity != READ_ONCE(vp->v_id)) {
		return (0);
	}
	return (node->valid != 0);
}

/* The all-execute shortcut preserves owner and group precedence. */
static int
cache_fpl_access(const struct cache_fpl_node *node, struct ucred *cred)
{
	const mode_t all = S_IXUSR | S_IXGRP | S_IXOTH;

	if ((node->mode & all) == all || cred->cr_uid == 0)
		return (1);
	if (cred->cr_uid == node->uid)
		return ((node->mode & S_IXUSR) != 0);
	if (groupmember(node->gid, cred))
		return ((node->mode & S_IXGRP) != 0);
	return ((node->mode & S_IXOTH) != 0);
}

/* SMR keeps the hint addressable until this reader leaves. */
static inline void
cache_fpl_reference(struct namecache *entry)
{
	if (!READ_ONCE(entry->nc_referenced))
		WRITE_ONCE(entry->nc_referenced, 1);
}

/* Every captured interval includes the end of the initial prefix walk. */
static int
cache_fpl_validate(const struct cache_fpl_node *nodes, u_int count)
{
	u_int i;

	membar_consumer();
	for (i = 0; i < count; i++) {
		if (nodes[i].sequence != READ_ONCE(nodes[i].vp->v_fpl_seq) ||
		    nodes[i].identity != READ_ONCE(nodes[i].vp->v_id))
			return (0);
	}
	return (1);
}

/*
 * On a miss, unsupported component, stale sequence or failed parent
 * reference, restart the locked walk from the original location. Skip the
 * terminal component here. On success retain only the parent reference so
 * dropping the starting reference cannot run inactive with a child inode
 * locked.
 */
int
cache_fplookup(struct nameidata *ndp)
{
	struct cache_fpl_node nodes[FPL_MAXVNODES], *node;
	struct componentname *cnp = &ndp->ni_cnd;
	struct unveil_fast unveil;
	struct namecache *entry;
	struct vnode *start = ndp->ni_startdir, *vp, *parent = NULL;
	const char *original = cnp->cn_nameptr;
	const char *cursor = original, *end, *next;
	u_int count = 0, components = 0, length;
	int success = 0, revive = 0;

	if (cold || panicstr != NULL ||
	    !READ_ONCE(doingcache) ||
	    ndp->ni_loopcnt != 0 || ndp->ni_pathlen < 2 ||
	    cnp->cn_flags & (REALPATH | EXECPATH | BPU_ZONEINFO))
		goto account;

	while (*cursor == '/')
		cursor++;
	if (*cursor == '\0')
		goto account;

	/* A path with only a terminal component needs no prefix walk. */
	end = cursor;
	while (*end != '\0' && *end != '/')
		end++;
	next = end;
	while (*next == '/')
		next++;
	if (*next == '\0' || (cursor[0] == '.' && (end - cursor == 1 ||
	    (end - cursor == 2 && cursor[1] == '.'))))
		goto account;

	if (!unveil_fast_prepare(cnp->cn_proc, ndp, &unveil)) {
		goto account;
	}
	smr_read_enter();
	if (!cache_fpl_node(start, &nodes[count++]) ||
	    nodes[0].valid != FPL_DIRECTORY)
		goto leave;
	for (;;) {
		node = &nodes[count - 1];
		vp = node->vp;
		end = cursor;
		while (*end != '\0' && *end != '/')
			end++;
		next = end;
		while (*next == '/')
			next++;
		if (*next == '\0')
			break;
		length = end - cursor;
		if (length == 0 || length > NAMECACHE_MAXLEN ||
		    (cursor[0] == '.' && (length == 1 ||
		    (length == 2 && cursor[1] == '.'))))
			goto leave;
		if (!cache_fpl_access(node, cnp->cn_cred)) {
			goto leave;
		}
		if (!unveil_fast_component(cnp->cn_proc, &unveil, vp)) {
			goto leave;
		}
		entry = cache_smr_lookup(&vp->v_nc_smr, cursor, length);

		if (entry == NULL || entry->nc_vp == NULL ||
		    entry->nc_dvp != vp || entry->nc_dvpid != node->identity ||
		    READ_ONCE(entry->nc_live) != NCH_LIVE) {
			goto leave;
		}
		vp = entry->nc_vp;
		if (count == FPL_MAXVNODES) {
			goto leave;
		}
		if (!cache_fpl_node(vp, &nodes[count]))
			goto leave;
		if (nodes[count].identity != entry->nc_vpid) {
			goto leave;
		}
		count++;

		while (nodes[count - 1].valid == FPL_MOUNT) {
			node = &nodes[count - 1];
			if ((cnp->cn_flags & NOCROSSMOUNT) || node->root == NULL)
				goto leave;
			if (count == FPL_MAXVNODES) {
				goto leave;
			}
			if (!cache_fpl_node(node->root, &nodes[count]))
				goto leave;
			if (nodes[count].identity != node->rootid) {
				goto leave;
			}
			count++;
		}
		if (nodes[count - 1].valid != FPL_DIRECTORY)
			goto leave;

		cache_fpl_reference(entry);
		cursor = next;
		components++;
	}

	node = &nodes[count - 1];
	if (components == 0)
		goto leave;
	if (!cache_fpl_validate(nodes, count)) {
		goto leave;
	}
	if (!unveil_fast_validate(cnp->cn_proc, &unveil)) {
		goto leave;
	}
	if (!vref_fplookup(node->vp, node->identity, node->sequence)) {
		/* A zero count is a hint. Attempt vget after leaving SMR. */
		revive = READ_ONCE(node->vp->v_usecount) == 0;
		goto leave;
	}

	parent = node->vp;
	success = 1;

leave:
	smr_read_leave();
	if (!success && !revive)
		goto account;
	if (revive) {
		/*
		 * Persistent vnode storage permits
		 * a checked reference after SMR.
		 */
		if (cache_fpl_validate(nodes, count) &&
		    vref_fplookup_leaf(node->vp, node->identity, VDIR)) {
			parent = node->vp;
			success = 1;
		}
	}

	if (success && !cache_fpl_validate(nodes, count)) {
		success = 0;
	}
	if (success && !unveil_fast_commit(cnp->cn_proc, ndp, &unveil)) {
		success = 0;
	}
	if (!success) {
		if (parent != NULL)
			vrele(parent);
		goto account;
	}

	ndp->ni_startdir = parent;
	cnp->cn_nameptr = (char *)cursor;
	ndp->ni_pathlen -= cursor - original;
	vrele(start);

account:

	return (success);
}

static struct namecache *
cache_fpl_terminal_entry(const struct cache_fpl_node *parent, const char *name,
    u_int len)
{
	struct namecache *entry;

	entry = cache_smr_lookup(&parent->vp->v_nc_smr, name, len);
	if (entry == NULL || entry->nc_dvp != parent->vp ||
	    entry->nc_dvpid != parent->identity || READ_ONCE(entry->nc_live) != NCH_LIVE)
		return (NULL);
	return (entry);
}

/*
 * The search cache covers access, reload and detachment. A completed
 * unmount has detached every vnode before setting MNT_UNMOUNT. Creation
 * removes a cached negative result under the exclusive directory lock before
 * installing the name. A missing index entry still requires directory lookup.
 */
int
cache_fpl_terminal(struct nameidata *ndp)
{
	struct componentname *cnp = &ndp->ni_cnd;
	struct vnode *dvp = ndp->ni_startdir, *vp;
	struct cache_fpl_node parent;
	struct namecache *entry;
	char *name = cnp->cn_nameptr;
	u_int len, id;
	enum vtype type = VNON;
	int valid, lockleaf = cnp->cn_flags & LOCKLEAF;
	int locked = 0, follow = 0;

	if (cold || panicstr != NULL ||
	    !READ_ONCE(doingcache) ||
	    cnp->cn_nameiop != LOOKUP ||
	    cnp->cn_flags & (LOCKPARENT | WANTPARENT | SAVESTART | NOCACHE |
	    REALPATH | EXECPATH | BPU_LOCALTIME | BPU_ZONEINFO))
		return (EAGAIN);
	while (*name == '/')
		name++;
	len = ndp->ni_pathlen - (name - cnp->cn_nameptr) - 1;
	if (len == 0 || len > NAMECACHE_MAXLEN || memchr(name, '/', len) ||
	    (name[0] == '.' && (len == 1 || (len == 2 && name[1] == '.'))))
		return (EAGAIN);

	smr_read_enter();
	if (!cache_fpl_node(dvp, &parent) ||
	    parent.valid != FPL_DIRECTORY ||
	    !cache_fpl_access(&parent, cnp->cn_cred))
		goto decline;
	entry = cache_fpl_terminal_entry(&parent, name, len);
	if (entry == NULL)
		goto decline;
	vp = entry->nc_vp;
	id = entry->nc_vpid;
	if (vp != NULL) {
		type = READ_ONCE(vp->v_type);
		if ((type != VREG && type != VDIR && type != VLNK) ||
		    READ_ONCE(vp->v_id) != id)
			goto decline;
		follow = (type == VLNK && (cnp->cn_flags & FOLLOW)) ||
		    (type == VDIR && !(cnp->cn_flags & NOCROSSMOUNT) &&
		    SMR_PTR_GET(&vp->v_mountedhere) != NULL);
	}
	if (!cache_fpl_validate(&parent, 1))
		goto decline;
	if (vp == NULL)
		cache_fpl_reference(entry);
	smr_read_leave();

	if (vp != NULL) {
		locked = lockleaf || follow;
		if (!vref_fplookup_leaf(vp, id, type))
			return (EAGAIN);
		if (locked && vn_lock(vp, LK_EXCLUSIVE | LK_NOWAIT |
		    LK_RECURSEFAIL) != 0) {
			vrele(vp);
			return (EAGAIN);
		}
		/* Look up the name again after taking the leaf reference. */
		smr_read_enter();
		entry = cache_fpl_terminal_entry(&parent, name, len);
		valid = entry != NULL && entry->nc_vp == vp &&
		    entry->nc_vpid == id && READ_ONCE(vp->v_type) == type &&
		    (type != VDIR || (cnp->cn_flags & NOCROSSMOUNT) || follow ||
		    SMR_PTR_GET(&vp->v_mountedhere) == NULL) &&
		    READ_ONCE(vp->v_id) == id && cache_fpl_validate(&parent, 1);
		if (valid)
			cache_fpl_reference(entry);
		smr_read_leave();
		if (!valid) {
			if (locked)
				vput(vp);
			else
				vrele(vp);
			return (EAGAIN);
		}
	}

	cnp->cn_nameptr = name;
	cnp->cn_namelen = len;
	cnp->cn_consume = 0;
	cnp->cn_flags &= ~(ISDOTDOT | REQUIREDIR | PDIRUNLOCK);
	cnp->cn_flags |= ISLASTCN | MAKEENTRY;
	ndp->ni_next = name + len;
	ndp->ni_pathlen = 1;
	ndp->ni_vp = vp;
	ndp->ni_dvp = dvp;
	if (vp != NULL)
		cnp->cn_flags |= PDIRUNLOCK;
	/* namei retains the directory through the final unveil decision. */
	unveil_check_component(cnp->cn_proc, ndp, dvp);
	cache_nchstats_terminal(vp == NULL);

	if (follow)
		return (CACHE_FPL_CONTINUE);
	return (vp == NULL ? ENOENT : 0);

decline:
	smr_read_leave();
	return (EAGAIN);
}
