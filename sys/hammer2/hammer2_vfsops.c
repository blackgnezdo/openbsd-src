/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2022-2023 Tomohiro Kusumi <tkusumi@netbsd.org>
 * Copyright (c) 2011-2023 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@backplane.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "hammer2.h"
#include "hammer2_mount.h"

#include <sys/sysctl.h>
#include <sys/specdev.h>
#include <sys/buf.h>

#include <uvm/uvm.h>
#include <uvm/uvm_pc.h>

static int hammer2_unmount(struct mount *, int, struct proc *);
static int hammer2_recovery(hammer2_dev_t *);
static int hammer2_fixup_pfses(hammer2_dev_t *);
static int hammer2_remount_impl(hammer2_dev_t *);
static int hammer2_remount(hammer2_dev_t *, struct mount *);
static int hammer2_statfs(struct mount *, struct statfs *, struct proc *);
static void hammer2_update_pmps(hammer2_dev_t *);
static int hammer2_devvp_same(const hammer2_devvp_t *,
    const hammer2_devvp_t *);
static int hammer2_devvp_list_exact_match(const hammer2_devvp_list_t *,
    const hammer2_devvp_list_t *);
static void hammer2_pfs_schedule_sync(hammer2_pfs_t *);
static void hammer2_mount_helper(struct mount *, hammer2_pfs_t *);
static void hammer2_unmount_helper(struct mount *, hammer2_pfs_t *,
    hammer2_dev_t *);

struct pool hammer2_pool_inode;
struct pool hammer2_pool_xops;

/* global list of HAMMER2 */
TAILQ_HEAD(hammer2_mntlist, hammer2_dev); /* <-> hammer2_dev::mntentry */
typedef struct hammer2_mntlist hammer2_mntlist_t;
static hammer2_mntlist_t hammer2_mntlist;

/* global list of PFS */
hammer2_pfslist_t hammer2_pfslist;
static hammer2_pfslist_t hammer2_spmplist;

hammer2_lk_t hammer2_mntlk;

/* sysctl */
static int hammer2_supported_version = HAMMER2_VOL_VERSION_DEFAULT;
int hammer2_dedup_enable = 1;
int hammer2_count_inode_allocated;
int hammer2_count_chain_allocated;
int hammer2_count_chain_modified;
int hammer2_count_dio_allocated;
int hammer2_dio_limit = 256;
int hammer2_bulkfree_tps = 5000;
int hammer2_limit_scan_depth;
int hammer2_limit_saved_chains;
int hammer2_limit_dirty_chains;
int hammer2_limit_dirty_inodes;
int hammer2_always_compress;
int hammer2_flush_pipe = 100;

/* not sysctl */
int malloc_leak_m_hammer2;
int malloc_leak_m_hammer2_rbuf;
int malloc_leak_m_hammer2_wbuf;
int malloc_leak_m_hammer2_lz4;
int malloc_leak_m_temp;

static const struct sysctl_bounded_args hammer2_vars[] = {
	{ HAMMER2CTL_SUPPORTED_VERSION, &hammer2_supported_version, SYSCTL_INT_READONLY, },
	{ HAMMER2CTL_DEDUP_ENABLE, &hammer2_dedup_enable, 0, INT_MAX, },
	{ HAMMER2CTL_INODE_ALLOCATED, &hammer2_count_inode_allocated, SYSCTL_INT_READONLY, },
	{ HAMMER2CTL_CHAIN_ALLOCATED, &hammer2_count_chain_allocated, SYSCTL_INT_READONLY, },
	{ HAMMER2CTL_CHAIN_MODIFIED, &hammer2_count_chain_modified, SYSCTL_INT_READONLY, },
	{ HAMMER2CTL_DIO_ALLOCATED, &hammer2_count_dio_allocated, SYSCTL_INT_READONLY, },
	{ HAMMER2CTL_DIO_LIMIT, &hammer2_dio_limit, 0, INT_MAX, },
	{ HAMMER2CTL_BULKFREE_TPS, &hammer2_bulkfree_tps, 0, INT_MAX, },
	{ HAMMER2CTL_LIMIT_SCAN_DEPTH, &hammer2_limit_scan_depth, 0, INT_MAX, },
	{ HAMMER2CTL_LIMIT_SAVED_CHAINS, &hammer2_limit_saved_chains, 0, INT_MAX, },
	{ HAMMER2CTL_ALWAYS_COMPRESS, &hammer2_always_compress, 0, INT_MAX, },
	{ HAMMER2CTL_FLUSH_PIPE, &hammer2_flush_pipe, 0, INT_MAX, },
	{ HAMMER2CTL_LIMIT_DIRTY_CHAINS, &hammer2_limit_dirty_chains, 1, INT_MAX, },
	{ HAMMER2CTL_LIMIT_DIRTY_INODES, &hammer2_limit_dirty_inodes, 1, INT_MAX, },
};

static int
hammer2_assert_clean(void)
{
	int error = 0;

	if (hammer2_count_inode_allocated > 0) {
		hprintf("%d inode left\n", hammer2_count_inode_allocated);
		error = EINVAL;
	}
	KKASSERT(hammer2_count_inode_allocated == 0);

	if (hammer2_count_chain_allocated > 0) {
		hprintf("%d chain left\n", hammer2_count_chain_allocated);
		error = EINVAL;
	}
	KKASSERT(hammer2_count_chain_allocated == 0);

	if (hammer2_count_chain_modified > 0) {
		hprintf("%d modified chain left\n",
		    hammer2_count_chain_modified);
		error = EINVAL;
	}
	KKASSERT(hammer2_count_chain_modified == 0);

	if (hammer2_count_dio_allocated > 0) {
		hprintf("%d dio left\n", hammer2_count_dio_allocated);
		error = EINVAL;
	}
	KKASSERT(hammer2_count_dio_allocated == 0);

	return (error);
}

static int
hammer2_start(struct mount *mp, int flags, struct proc *p)
{
	return (0);
}

static int
hammer2_init(struct vfsconf *vfsp)
{

	KASSERT(sizeof(struct hammer2_mount_info) == sizeof(struct hammer2_args));
	KASSERT(sizeof(struct hammer2_mount_info) <= 160); /* union mount_info */

	hammer2_assert_clean();

	/* Idle groups retain kernel address space after page reclaim. */
	hammer2_dio_limit = MIN(sizeof(void *) == 4 ? 128 : 4096,
	    MAX(16, (uint64_t)physmem * PAGE_SIZE / 32 /
	    uvm_pc_backing_charge(HAMMER2_PBUFSIZE)));

	pool_init(&hammer2_pool_inode, sizeof(hammer2_inode_t), 0,
	    IPL_NONE, PR_WAITOK, "h2inopool", NULL);

	pool_init(&hammer2_pool_xops, sizeof(hammer2_xop_t), 0,
	    IPL_NONE, PR_WAITOK, "h2xopspool", NULL);

	hammer2_lk_init(&hammer2_mntlk, "h2_mnt");

	TAILQ_INIT(&hammer2_mntlist);
	TAILQ_INIT(&hammer2_pfslist);
	TAILQ_INIT(&hammer2_spmplist);

#define desiredvnodes	maxvnodes
	hammer2_limit_dirty_chains = desiredvnodes / 10;
	if (hammer2_limit_dirty_chains > HAMMER2_LIMIT_DIRTY_CHAINS)
		hammer2_limit_dirty_chains = HAMMER2_LIMIT_DIRTY_CHAINS;
	if (hammer2_limit_dirty_chains < 1000)
		hammer2_limit_dirty_chains = 1000;

	hammer2_limit_dirty_inodes = desiredvnodes / 25;
	if (hammer2_limit_dirty_inodes < 100)
		hammer2_limit_dirty_inodes = 100;
	if (hammer2_limit_dirty_inodes > HAMMER2_LIMIT_DIRTY_INODES)
		hammer2_limit_dirty_inodes = HAMMER2_LIMIT_DIRTY_INODES;

	hammer2_limit_saved_chains = hammer2_limit_dirty_chains * 5;

	return (0);
}

/*
 * Core PFS allocator.  Used to allocate or reference the pmp structure
 * for PFS cluster mounts and the spmp structure for media (hmp) structures.
 */
hammer2_pfs_t *
hammer2_pfsalloc(hammer2_chain_t *chain, const hammer2_inode_data_t *ripdata,
    hammer2_dev_t *force_local)
{
	hammer2_pfs_t *pmp = NULL;
	hammer2_inode_t *iroot;
	int i, j;

	/*
	 * Locate or create the PFS based on the cluster id.  If ripdata
	 * is NULL this is a spmp which is unique and is always allocated.
	 *
	 * If the device is mounted in local mode all PFSs are considered
	 * independent and not part of any cluster.
	 */
	if (ripdata) {
		TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
			if (force_local != pmp->force_local)
				continue;
			if (force_local == NULL &&
			    bcmp(&pmp->pfs_clid, &ripdata->meta.pfs_clid,
			    sizeof(pmp->pfs_clid)) == 0)
				break;
			else if (force_local && pmp->pfs_names[0] &&
			    strcmp(pmp->pfs_names[0],
			    (const char *)ripdata->filename) == 0)
				break;
		}
		/* A label lookup can only mount a previously probed PFS. */
		if (chain == NULL)
			return (pmp);
	}

	if (pmp == NULL) {
		pmp = hmalloc(sizeof(*pmp), M_HAMMER2, M_WAITOK | M_ZERO);
		pmp->force_local = force_local;
		hammer2_trans_manage_init(pmp);
		hammer2_spin_init(&pmp->blockset_spin, "h2mp_bset");
		hammer2_spin_init(&pmp->list_spin, "h2mp_list");
		for (i = 0; i < HAMMER2_IHASH_SIZE; i++) {
			hammer2_lk_init(&pmp->xop_lock[i], "h2mp_xop");
			hammer2_lkc_init(&pmp->xop_cv[i], "h2mp_xop_cv");
		}
		hammer2_lk_init(&pmp->trans_lock, "h2mp_tx");
		hammer2_lkc_init(&pmp->trans_cv, "h2mp_tx_cv");
		hammer2_lk_init(&pmp->bioq_lock, "h2mp_bioq");
		hammer2_lkc_init(&pmp->bioq_cv, "h2mp_bioq_cv");
		hammer2_lk_init(&pmp->memory_lock, "h2mp_mem");
		rw_init(&pmp->rename_lock, "h2rename");
		TAILQ_INIT(&pmp->syncq);
		TAILQ_INIT(&pmp->depq);
		hammer2_inum_hash_init(pmp);

		KKASSERT((HAMMER2_IHASH_SIZE & (HAMMER2_IHASH_SIZE - 1)) == 0);
		pmp->ipdep_lists = hashinit(HAMMER2_IHASH_SIZE, M_HAMMER2,
		    M_WAITOK, &pmp->ipdep_mask);
		KKASSERT(HAMMER2_IHASH_SIZE == pmp->ipdep_mask + 1);

		if (ripdata) {
			pmp->pfs_clid = ripdata->meta.pfs_clid;
			TAILQ_INSERT_TAIL(&hammer2_pfslist, pmp, mntentry);
		} else {
			pmp->flags |= HAMMER2_PMPF_SPMP;
			TAILQ_INSERT_TAIL(&hammer2_spmplist, pmp, mntentry);
		}
	}

	/*
	 * Create the PFS's root inode. The mount lock keeps the PFS stable.
	 * hammer2_inode_chain() locks the chain with the inode locked.
	 * Hold the data but drop the chain lock before locking the inode
	 * to avoid reversing that order.
	 */
	if (chain != NULL) {
		hammer2_chain_ref_hold(chain);
		hammer2_chain_unlock(chain);
	}
	if ((iroot = pmp->iroot) == NULL) {
		iroot = hammer2_inode_get(pmp, NULL, 1, -1);
		pmp->iroot = iroot;
		hammer2_inode_ref(iroot);
	} else {
		hammer2_inode_ref(iroot);
		hammer2_mtx_ex(&iroot->lock);
	}

	/* Stop here if no chain was passed in for the super-root. */
	if (chain == NULL) {
		hammer2_inode_unlock(iroot);
		return (pmp);
	}
	hammer2_chain_lock(chain, HAMMER2_RESOLVE_ALWAYS);
	hammer2_chain_drop_unhold(chain);
	ripdata = &chain->data->ipdata;

	/*
	 * When a chain is passed in we must add it to the PFS's root
	 * inode, update pmp->pfs_types[].
	 *
	 * When forcing local mode, mark the PFS as a MASTER regardless.
	 *
	 * At the moment empty spots can develop due to removals or failures.
	 * Ultimately we want to re-fill these spots but doing so might
	 * confused running code. XXX
	 */
	j = iroot->cluster.nchains;
	if (j == 0)
		iroot->meta = ripdata->meta;

	if (j == HAMMER2_MAXCLUSTER) {
		hprintf("cluster full\n");
		/* XXX fatal error? */
	} else {
		KKASSERT(chain->pmp == NULL);
		chain->pmp = pmp;
		hammer2_chain_ref(chain);
		if (force_local)
			pmp->pfs_types[j] = HAMMER2_PFSTYPE_MASTER;
		else
			pmp->pfs_types[j] = ripdata->meta.pfs_type;
		pmp->pfs_names[j] = hstrdup((const char *)ripdata->filename);
		pmp->pfs_hmps[j] = chain->hmp;
		hammer2_spin_ex(&pmp->blockset_spin);
		pmp->pfs_iroot_blocksets[j] = chain->data->ipdata.u.blockset;
		pmp->pfs_iroot_brefs[j] = chain->bref;
		hammer2_spin_unex(&pmp->blockset_spin);

		/*
		 * If the PFS is already mounted we must account
		 * for the mount_count here.
		 */
		if (pmp->mp)
			++chain->hmp->mount_count;
		if (chain->flags & HAMMER2_CHAIN_MODIFIED)
			hammer2_pfs_memory_inc(pmp);
		hammer2_spin_ex(&iroot->cluster_spin);
		iroot->cluster.array[j].chain = chain;
		iroot->cluster.nchains = j + 1;
		hammer2_assert_cluster(&iroot->cluster);
		hammer2_spin_unex(&iroot->cluster_spin);
	}

	hammer2_inode_unlock(iroot);
	return (pmp);
}

/*
 * Deallocate an element of a probed PFS.
 *
 * This function does not physically destroy the PFS element in its device
 * under the super-root  (see hammer2_ioctl_pfs_delete()).
 */
void
hammer2_pfsdealloc(hammer2_pfs_t *pmp, int clindex, int destroying __unused)
{
	hammer2_inode_t *iroot;
	hammer2_chain_t *chain;

	/*
	 * Cleanup our reference on iroot.  iroot is (should) not be needed
	 * by the flush code.
	 */
	iroot = pmp->iroot;
	if (iroot) {
		/* Remove the cluster index from the group. */
		hammer2_mtx_ex(&iroot->lock);
		chain = iroot->cluster.array[clindex].chain;
		iroot->cluster.array[clindex].chain = NULL;
		pmp->pfs_types[clindex] = HAMMER2_PFSTYPE_NONE;
		hammer2_mtx_unlock(&iroot->lock);

		/* Release the chain. */
		if (chain) {
			atomic_set_int(&chain->flags, HAMMER2_CHAIN_RELEASE);
			hammer2_chain_drop(chain);
		}
	}
}

/*
 * Destroy a PFS, typically only occurs after the last mount on a device
 * has gone away.
 */
static void
hammer2_pfsfree(hammer2_pfs_t *pmp)
{
	hammer2_inode_t *iroot;
	hammer2_chain_t *chain;
	int i, chains_still_present = 0;

	/* Cleanup our reference on iroot. */
	if (pmp->flags & HAMMER2_PMPF_SPMP)
		TAILQ_REMOVE(&hammer2_spmplist, pmp, mntentry);
	else
		TAILQ_REMOVE(&hammer2_pfslist, pmp, mntentry);

	/* Clean up iroot. */
	iroot = pmp->iroot;
	if (iroot) {
		for (i = 0; i < iroot->cluster.nchains; ++i) {
			chain = iroot->cluster.array[i].chain;
			if (chain && !RB_EMPTY(&chain->core.rbtree))
				chains_still_present = 1;
		}
		KASSERTMSG(iroot->refs == 1,
		    "iroot inum %016llx refs %d not 1",
		    (long long)iroot->meta.inum, iroot->refs);
		hammer2_inode_drop(iroot);
		pmp->iroot = NULL;
	}

	/* Free remaining pmp resources. */
	if (chains_still_present) {
		KKASSERT(pmp->mp);
		hprintf("PFS still in use\n");
	} else {
		hammer2_spin_destroy(&pmp->blockset_spin);
		hammer2_spin_destroy(&pmp->list_spin);
		for (i = 0; i < HAMMER2_IHASH_SIZE; i++) {
			KKASSERT(pmp->xop_waiters[i] == 0);
			hammer2_lk_destroy(&pmp->xop_lock[i]);
			hammer2_lkc_destroy(&pmp->xop_cv[i]);
		}
		hammer2_lk_destroy(&pmp->trans_lock);
		hammer2_lkc_destroy(&pmp->trans_cv);
		hammer2_lk_destroy(&pmp->bioq_lock);
		hammer2_lkc_destroy(&pmp->bioq_cv);
		hammer2_lk_destroy(&pmp->memory_lock);
		hammer2_inum_hash_destroy(pmp);
		hashfree(pmp->ipdep_lists, HAMMER2_IHASH_SIZE, M_HAMMER2);
		if (pmp->fspec)
			hfree(pmp->fspec, M_HAMMER2, strlen(pmp->fspec) + 1);
		hfree(pmp, M_HAMMER2, sizeof(*pmp));
	}
}

/*
 * Remove all references to hmp from the pfs list.  Any PFS which becomes
 * empty is terminated and freed.
 */
static void
hammer2_pfsfree_scan(hammer2_dev_t *hmp, int which)
{
	hammer2_pfs_t *pmp;
	hammer2_inode_t *iroot;
	hammer2_chain_t *rchain;
	struct hammer2_pfslist *wlist;
	int i;

	if (which == 0)
		wlist = &hammer2_pfslist;
	else
		wlist = &hammer2_spmplist;
again:
	TAILQ_FOREACH(pmp, wlist, mntentry) {
		if ((iroot = pmp->iroot) == NULL)
			continue;

		/* Determine if this PFS is affected. */
		for (i = 0; i < HAMMER2_MAXCLUSTER; ++i)
			if (pmp->pfs_hmps[i] == hmp)
				break;
		if (i == HAMMER2_MAXCLUSTER)
			continue;

		/*
		 * A forced unmount can leave inode references on the queue
		 * after a write error. Drain them before dropping the root.
		 * The error still prevents a volume header write.
		 */
		if (pmp->mp != NULL)
			(void)hammer2_vfs_sync_pmp(pmp, MNT_WAIT);
		else if (pmp->spmp_hmp == NULL || !hammer2_pfs_error(pmp))
			(void)hammer2_pfs_commit(pmp);

		/*
		 * Lock the inode and clean out matching chains.
		 * Note that we cannot use hammer2_inode_lock_*()
		 * here because that would attempt to validate the
		 * cluster that we are in the middle of ripping
		 * apart.
		 */
		hammer2_mtx_ex(&iroot->lock);

		/* Remove the chain from matching elements of the PFS. */
		for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
			if (pmp->pfs_hmps[i] != hmp)
				continue;
			rchain = iroot->cluster.array[i].chain;
			iroot->cluster.array[i].chain = NULL;
			pmp->pfs_types[i] = HAMMER2_PFSTYPE_NONE;
			if (pmp->pfs_names[i]) {
				hstrfree(pmp->pfs_names[i]);
				pmp->pfs_names[i] = NULL;
			}
			if (rchain) {
				hammer2_chain_drop(rchain);
				/* focus hint */
				if (iroot->cluster.focus == rchain)
					iroot->cluster.focus = NULL;
			}
			pmp->pfs_hmps[i] = NULL;
		}
		hammer2_mtx_unlock(&iroot->lock);

		/* Cleanup trailing chains.  Gaps may remain. */
		for (i = HAMMER2_MAXCLUSTER - 1; i >= 0; --i)
			if (pmp->pfs_hmps[i])
				break;
		iroot->cluster.nchains = i + 1;

		/* If the PMP has no elements remaining we can destroy it. */
		if (iroot->cluster.nchains == 0) {
			/*
			 * If this was the hmp's spmp, we need to clean
			 * a little more stuff out.
			 */
			if (hmp->spmp == pmp) {
				hmp->spmp = NULL;
				hmp->vchain.pmp = NULL;
				hmp->fchain.pmp = NULL;
			}

			/* Free the pmp and restart the loop. */
			hammer2_pfsfree(pmp);
			goto again;
		}
	}
}

/*
 * Mount or remount HAMMER2 fileystem from physical media.
 */
static int
hammer2_mount(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	struct hammer2_mount_info *args = data;
	hammer2_dev_t *hmp = NULL, *hmp_tmp, *force_local;
	hammer2_pfs_t *pmp = NULL, *spmp;
	hammer2_key_t key_next, key_dummy, lhc;
	hammer2_chain_t *chain, *parent;
	const hammer2_inode_data_t *ripdata;
	hammer2_devvp_list_t devvpl;
	hammer2_devvp_t *e;
	hammer2_chain_t *schain;
	hammer2_xop_head_t *xop;
	hammer2_cluster_t *cluster;
	char devstr[MNAMELEN] = {0};
	char fnamestr[MNAMELEN] = {0};
	char *label = NULL;
	int rdonly = (mp->mnt_flag & MNT_RDONLY) != 0;
	int i, error;
	size_t dlen;

	if (args == NULL) {
		hprintf("NULL args\n");
		return (EINVAL);
	}

	/* HMNT2_LOCAL is not allowed, it's already broken in DragonFly. */
	if (args->hflags & HMNT2_LOCAL) {
		hprintf("HMNT2_LOCAL is not allowed\n");
		return (EINVAL);
	}
	KKASSERT((args->hflags & HMNT2_LOCAL) == 0);

	if (mp->mnt_flag & MNT_UPDATE) {
		struct vnode *root = ndp->ni_vp;
		int oldmode, flags = WRITECLOSE;

		/*
		 * A bulkfree scan can hold the mount lock while syncing
		 * this PFS. Drop the root lock before waiting for either.
		 * The mount update still excludes changes to this mount.
		 */
		error = 0;
		pmp = MPTOPMP(mp);
		VOP_UNLOCK(root);
		hammer2_lk_ex(&hammer2_mntlk);
		oldmode = pmp->rdonly;
		if (!oldmode && rdonly) {
			if (mp->mnt_flag & MNT_FORCE)
				flags |= FORCECLOSE;
			error = hammer2_sync(mp, MNT_WAIT, 0, p->p_ucred, p);
			if (error == 0)
				error = vflush(mp, NULL, flags);
		}
		/*
		 * The cluster is embedded in the root inode and cannot
		 * be locked directly. The mount lock protects the list
		 * of devices while we update the mount.
		 */
		cluster = &pmp->iroot->cluster;
		for (i = 0; !error && i < cluster->nchains; ++i) {
			if (cluster->array[i].chain == NULL)
				continue;
			hmp = cluster->array[i].chain->hmp;
			error = hammer2_remount(hmp, mp);
		}
		/* Process export requests. */
		if (!error && args->fspec == NULL)
			error = vfs_export(mp, &pmp->pm_export,
			    &args->export_info);
		if (error)
			WRITE_ONCE(pmp->rdonly, oldmode);
		hammer2_lk_unlock(&hammer2_mntlk);
		vn_lock(root, LK_EXCLUSIVE | LK_RETRY);
		return (error);
	}

	/*
	 * Not an update, or updating the name: look up the name
	 * and verify that it refers to a sensible block device.
	 */
	error = copyinstr(args->fspec, devstr, sizeof(devstr), NULL);
	if (error) {
		hprintf("copyinstr failed %d\n", error);
		return (error);
	}
	/* Note that path is already in kernel space. */
	debug_hprintf("devstr \"%s\" mntpt \"%s\"\n", devstr, path);

	/*
	 * Extract device and label, automatically mount @DATA if no label
	 * specified.  Error out if no label or device is specified.  This is
	 * a convenience to match the default label created by newfs_hammer2,
	 * our preference is that a label always be specified.
	 *
	 * NOTE: We allow 'mount @LABEL <blah>'... that is, a mount command
	 *	 that does not specify a device, as long as some HAMMER2 label
	 *	 has already been mounted from that device.  This makes
	 *	 mounting snapshots a lot easier.
	 */
	label = strchr(devstr, '@');
	if (label == NULL || label[1] == 0) {
		/*
		 * DragonFly HAMMER2 uses either "BOOT", "ROOT" or "DATA"
		 * based on label[-1].
		 */
		label = __DECONST(char *, "DATA");
	} else {
		*label = '\0';
		label++;
	}

	debug_hprintf("device \"%s\" label \"%s\" rdonly %d\n",
	    devstr, label, rdonly);

	/* Initialize all device vnodes. */
	TAILQ_INIT(&devvpl);
	error = hammer2_init_devvp(mp, devstr, &devvpl, ndp, p);
	if (error) {
		hprintf("failed to initialize devvp in %s\n", devstr);
		hammer2_cleanup_devvp(&devvpl);
		return (error);
	}

	/*
	 * Determine if the device has already been mounted.  After this
	 * check hmp will be non-NULL if we are doing the second or more
	 * HAMMER2 mounts from the same device.
	 */
	hammer2_lk_ex(&hammer2_mntlk);
	if (!TAILQ_EMPTY(&devvpl)) {
		/*
		 * Match the device.  Due to the way devfs works,
		 * we may not be able to directly match the vnode pointer,
		 * so also check to see if the underlying device matches.
		 */
		TAILQ_FOREACH(hmp_tmp, &hammer2_mntlist, mntentry) {
			if (!hammer2_devvp_list_exact_match(&hmp_tmp->devvp_list,
			    &devvpl))
				continue;
			hmp = hmp_tmp;
			debug_hprintf("hmp matched\n");
			break;
		}
		/*
		 * If no match this may be a fresh H2 mount, make sure
		 * the device is not mounted on anything else.
		 */
		if (hmp == NULL) {
			TAILQ_FOREACH(e, &devvpl, entry) {
				KKASSERT(e->devvp);
				error = vfs_mountedon(e->devvp);
				if (error) {
					hprintf("%s mounted %d\n", e->path,
					    error);
					hammer2_cleanup_devvp(&devvpl);
					hammer2_lk_unlock(&hammer2_mntlk);
					return (error);
				}
			}
		}
	} else {
		/* Match the label to a pmp already probed. */
		TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
			for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
				if (pmp->pfs_names[i] &&
				    strcmp(pmp->pfs_names[i], label) == 0) {
					hmp = pmp->pfs_hmps[i];
					break;
				}
			}
			if (hmp)
				break;
		}
		if (hmp == NULL) {
			hprintf("PFS label \"%s\" not found\n", label);
			hammer2_cleanup_devvp(&devvpl);
			hammer2_lk_unlock(&hammer2_mntlk);
			return (ENOENT);
		}
	}

	/*
	 * Open the device if this isn't a secondary mount and construct the
	 * HAMMER2 device mount (hmp).
	 */
	if (hmp == NULL) {
		/* Now open the device(s). */
		KKASSERT(!TAILQ_EMPTY(&devvpl));
		error = hammer2_open_devvp(mp, &devvpl, p);
		if (error) {
			hammer2_close_devvp(&devvpl, p);
			hammer2_cleanup_devvp(&devvpl);
			hammer2_lk_unlock(&hammer2_mntlk);
			return (error);
		}

		/* Construct volumes and link with device vnodes. */
		hmp = hmalloc(sizeof(*hmp), M_HAMMER2, M_WAITOK | M_ZERO);
		hmp->devvp = NULL;
		error = hammer2_init_volumes(&devvpl, hmp->volumes,
		    &hmp->voldata, &hmp->volhdrno, &hmp->devvp);
		if (error) {
			hammer2_close_devvp(&devvpl, p);
			hammer2_cleanup_devvp(&devvpl);
			hammer2_lk_unlock(&hammer2_mntlk);
			hfree(hmp, M_HAMMER2, sizeof(*hmp));
			return (error);
		}
		if (!hmp->devvp) {
			hprintf("failed to initialize root volume\n");
			hammer2_close_devvp(&devvpl, p);
			hammer2_cleanup_devvp(&devvpl);
			hammer2_lk_unlock(&hammer2_mntlk);
			hfree(hmp, M_HAMMER2, sizeof(*hmp));
			return (EINVAL);
		}

		hmp->rdonly = rdonly;
		hmp->hflags = args->hflags & HMNT2_DEVFLAGS;

		TAILQ_INSERT_TAIL(&hammer2_mntlist, hmp, mntentry);
		hammer2_mtx_init(&hmp->iohash_lock, "h2dev_iohash");
		hammer2_io_hash_init(hmp);

		hammer2_lk_init(&hmp->vollk, "h2dev_vol");
		hammer2_lk_init(&hmp->bulklk, "h2dev_bulk");
		hammer2_lk_init(&hmp->bflk, "h2dev_bf");

		/*
		 * vchain setup.  vchain.data is embedded.
		 * vchain.refs is initialized and will never drop to 0.
		 */
		hmp->vchain.hmp = hmp;
		hmp->vchain.refs = 1;
		hmp->vchain.data = (void *)&hmp->voldata;
		hmp->vchain.bref.type = HAMMER2_BREF_TYPE_VOLUME;
		hmp->vchain.bref.data_off = 0 | HAMMER2_PBUFRADIX;
		hammer2_chain_init(&hmp->vchain);

		/*
		 * fchain setup.  fchain.data is embedded.
		 * fchain.refs is initialized and will never drop to 0.
		 *
		 * The data is not used but needs to be initialized to
		 * pass assertion muster.  We use this chain primarily
		 * as a placeholder for the freemap's top-level radix tree
		 * so it does not interfere with the volume's topology
		 * radix tree.
		 */
		hmp->fchain.hmp = hmp;
		hmp->fchain.refs = 1;
		hmp->fchain.data = (void *)&hmp->voldata.freemap_blockset;
		hmp->fchain.bref.type = HAMMER2_BREF_TYPE_FREEMAP;
		hmp->fchain.bref.data_off = 0 | HAMMER2_PBUFRADIX;
		hmp->fchain.bref.methods =
		    HAMMER2_ENC_CHECK(HAMMER2_CHECK_FREEMAP) |
		    HAMMER2_ENC_COMP(HAMMER2_COMP_NONE);
		hammer2_chain_init(&hmp->fchain);

		/* Initialize volume header related fields. */
		KKASSERT(hmp->voldata.magic == HAMMER2_VOLUME_ID_HBO ||
		    hmp->voldata.magic == HAMMER2_VOLUME_ID_ABO);
		hmp->volsync = hmp->voldata;
		hmp->free_reserved = hmp->voldata.allocator_size / 20;

		/*
		 * Must use hmp instead of volume header for these two
		 * in order to handle volume versions transparently.
		 */
		if (hmp->voldata.version >= HAMMER2_VOL_VERSION_MULTI_VOLUMES) {
			hmp->nvolumes = hmp->voldata.nvolumes;
			hmp->total_size = hmp->voldata.total_size;
		} else {
			hmp->nvolumes = 1;
			hmp->total_size = hmp->voldata.volu_size;
		}
		KKASSERT(hmp->nvolumes > 0);

		/* Move devvpl entries to hmp. */
		TAILQ_INIT(&hmp->devvp_list);
		while ((e = TAILQ_FIRST(&devvpl)) != NULL) {
			TAILQ_REMOVE(&devvpl, e, entry);
			TAILQ_INSERT_TAIL(&hmp->devvp_list, e, entry);
		}
		KKASSERT(TAILQ_EMPTY(&devvpl));
		KKASSERT(!TAILQ_EMPTY(&hmp->devvp_list));

		/*
		 * Really important to get these right or teardown code
		 * will get confused.
		 */
		hmp->spmp = hammer2_pfsalloc(NULL, NULL, hmp);
		spmp = hmp->spmp;
		spmp->pfs_hmps[0] = hmp;

		/*
		 * Dummy-up vchain and fchain's modify_tid.
		 * mirror_tid is inherited from the volume header.
		 */
		hmp->vchain.bref.mirror_tid = hmp->voldata.mirror_tid;
		hmp->vchain.bref.modify_tid = hmp->vchain.bref.mirror_tid;
		hmp->vchain.pmp = spmp;
		hmp->fchain.bref.mirror_tid = hmp->voldata.freemap_tid;
		hmp->fchain.bref.modify_tid = hmp->fchain.bref.mirror_tid;
		hmp->fchain.pmp = spmp;

		/*
		 * First locate the super-root inode, which is key 0
		 * relative to the volume header's blockset.
		 *
		 * Then locate the root inode by scanning the directory keyspace
		 * represented by the label.
		 */
		parent = hammer2_chain_lookup_init(&hmp->vchain, 0);
		schain = hammer2_chain_lookup(&parent, &key_dummy,
		    HAMMER2_SROOT_KEY, HAMMER2_SROOT_KEY, &error, 0);
		hammer2_chain_lookup_done(parent);
		if (schain == NULL) {
			hprintf("invalid super-root\n");
			hammer2_unmount_helper(mp, NULL, hmp);
			hammer2_lk_unlock(&hammer2_mntlk);
			hammer2_unmount(mp, MNT_FORCE, curproc);
			return (EINVAL);
		}
		if (schain->error) {
			hprintf("chain error %08x reading super-root\n",
			    schain->error);
			hammer2_chain_unlock(schain);
			hammer2_chain_drop(schain);
			schain = NULL;
			hammer2_unmount_helper(mp, NULL, hmp);
			hammer2_lk_unlock(&hammer2_mntlk);
			hammer2_unmount(mp, MNT_FORCE, curproc);
			return (EINVAL);
		}

		/*
		 * The super-root always uses an inode_tid of 1 when
		 * creating PFSs.
		 */
		spmp->inode_tid = 1;
		spmp->modify_tid = schain->bref.modify_tid + 1;

		/*
		 * Sanity-check schain's pmp and finish initialization.
		 * Any chain belonging to the super-root topology should
		 * have a NULL pmp (not even set to spmp).
		 */
		ripdata = &schain->data->ipdata;
		KKASSERT(schain->pmp == NULL);
		spmp->pfs_clid = ripdata->meta.pfs_clid;

		/*
		 * Replace the dummy spmp->iroot with a real one.  It's
		 * easier to just do a wholesale replacement than to try
		 * to update the chain and fixup the iroot fields.
		 *
		 * The returned inode is locked with the supplied cluster.
		 */
		xop = pool_get(&hammer2_pool_xops, PR_WAITOK | PR_ZERO);
		hammer2_dummy_xop_from_chain(xop, schain);
		spmp->pfs_types[0] = ripdata->meta.pfs_type;
		/*
		 * hammer2_inode_get() locks the inode. Keep the chain
		 * data for the XOP without reversing the inode and
		 * chain lock order.
		 */
		hammer2_chain_ref_hold(schain);
		hammer2_chain_unlock(schain);
		hammer2_inode_drop(spmp->iroot);
		spmp->iroot = hammer2_inode_get(spmp, xop, -1, -1);
		spmp->spmp_hmp = hmp;
		spmp->rdonly = rdonly;
		hammer2_inode_ref(spmp->iroot);
		hammer2_inode_unlock(spmp->iroot);
		hammer2_chain_drop_unhold(schain);
		hammer2_chain_drop(schain);
		schain = NULL;
		pool_put(&hammer2_pool_xops, xop);
		/* Leave spmp->iroot with one ref. */

		if (!hmp->rdonly) {
			error = hammer2_remount_impl(hmp);
			if (error) {
				hammer2_unmount_helper(mp, NULL, hmp);
				hammer2_lk_unlock(&hammer2_mntlk);
				return (error);
			}
		}

		hammer2_update_pmps(hmp);
		hammer2_bulkfree_init(hmp);
	} else {
		/* hmp->devvp_list is already constructed. */
		hammer2_cleanup_devvp(&devvpl);
		spmp = hmp->spmp;
		/* A failed volume commit can leave a new label in memory. */
		error = hammer2_pfs_error(spmp);
		if (error) {
			hammer2_lk_unlock(&hammer2_mntlk);
			return (error);
		}
		if (args->hflags & HMNT2_DEVFLAGS)
			hprintf("WARNING: mount flags pertaining to the whole "
			    "device may only be specified on the first mount "
			    "of the device: %08x\n",
			    args->hflags & HMNT2_DEVFLAGS);
	}

	/*
	 * Force local mount (disassociate all PFSs from their clusters).
	 * Used primarily for debugging.
	 */
	force_local = (hmp->hflags & HMNT2_LOCAL) ? hmp : NULL;

	/*
	 * Lookup the mount point under the media-localized super-root.
	 * Scanning hammer2_pfslist doesn't help us because it represents
	 * PFS cluster ids which can aggregate several named PFSs together.
	 */
	hammer2_inode_lock(spmp->iroot, 0);
	parent = hammer2_inode_chain(spmp->iroot, 0, HAMMER2_RESOLVE_ALWAYS);
	lhc = hammer2_dirhash(label, strlen(label));
	chain = hammer2_chain_lookup(&parent, &key_next, lhc,
	    lhc + HAMMER2_DIRHASH_LOMASK, &error, 0);
	while (chain) {
		if (chain->error)
			break;
		if (chain->bref.type == HAMMER2_BREF_TYPE_INODE &&
		    strcmp(label, (char *)chain->data->ipdata.filename) == 0)
			break;
		chain = hammer2_chain_next(&parent, chain, &key_next,
		    lhc + HAMMER2_DIRHASH_LOMASK, &error, 0);
	}
	if (parent) {
		hammer2_chain_unlock(parent);
		hammer2_chain_drop(parent);
	}
	hammer2_inode_unlock(spmp->iroot);

	/* PFS could not be found? */
	if (chain == NULL) {
		hammer2_unmount_helper(mp, NULL, hmp);
		hammer2_lk_unlock(&hammer2_mntlk);
		hammer2_unmount(mp, MNT_FORCE, curproc);

		if (error) {
			hprintf("PFS label \"%s\" error %08x\n", label, error);
			return (EINVAL);
		} else {
			hprintf("PFS label \"%s\" not found\n", label);
			return (ENOENT);
		}
	}

	/* Acquire the pmp structure. */
	if (chain->error) {
		hprintf("PFS label \"%s\" chain error %08x\n",
		    label, chain->error);
	} else {
		ripdata = &chain->data->ipdata;
		pmp = hammer2_pfsalloc(NULL, ripdata, force_local);
	}
	hammer2_chain_unlock(chain);
	hammer2_chain_drop(chain);

	/* PFS to mount must exist at this point. */
	if (pmp == NULL) {
		hprintf("failed to acquire PFS structure\n");
		hammer2_unmount_helper(mp, NULL, hmp);
		hammer2_lk_unlock(&hammer2_mntlk);
		hammer2_unmount(mp, MNT_FORCE, curproc);
		return (EINVAL);
	}

	if (pmp->mp) {
		hprintf("PFS already mounted!\n");
		hammer2_unmount_helper(mp, NULL, hmp);
		hammer2_lk_unlock(&hammer2_mntlk);
		hammer2_unmount(mp, MNT_FORCE, curproc);
		return (EBUSY);
	}

	strlcpy(mp->mnt_stat.f_mntonname, path, MNAMELEN);
	if (hammer2_getnewfsid(mp)) {
		hprintf("failed to get new fsid\n");
		hammer2_unmount_helper(mp, NULL, hmp);
		hammer2_lk_unlock(&hammer2_mntlk);
		hammer2_unmount(mp, MNT_FORCE, curproc);
		return (EINVAL);
	}

	/* A read-only mount may later be made writable. */
	KASSERT(mp->mnt_writeback_domain == NULL);
	WRITE_ONCE(mp->mnt_writeback_domain, uvm_pc_domain_create(4096));
	error = mp->mnt_writeback_domain == NULL ? ENOMEM :
	    hammer2_upc_init(pmp);
	if (error) {
		uvm_pc_domain_destroy(mp->mnt_writeback_domain);
		WRITE_ONCE(mp->mnt_writeback_domain, NULL);
		hammer2_unmount_helper(mp, NULL, hmp);
		hammer2_lk_unlock(&hammer2_mntlk);
		return (error);
	}
	mp->mnt_stat.f_namemax = HAMMER2_INODE_MAXNAME;
	atomic_setbits_int(&mp->mnt_flag, MNT_LOCAL);

	/* Required mount structure initializations. */
	mp->mnt_stat.f_iosize = HAMMER2_PBUFSIZE;
	mp->mnt_stat.f_bsize = HAMMER2_PBUFSIZE;

	/* Connect up mount pointers. */
	hammer2_mount_helper(mp, pmp);

	/* Update readonly hmp if !rdonly. */
	WRITE_ONCE(pmp->rdonly, rdonly);
	if (hmp->rdonly && !rdonly) {
		error = hammer2_remount_impl(hmp);
		if (error) {
			hprintf("failed to update to rw\n");
			hammer2_unmount_helper(mp, pmp, NULL);
			hammer2_lk_unlock(&hammer2_mntlk);
			hammer2_unmount(mp, MNT_FORCE, curproc);
			return (error);
		}
	}
	hammer2_lk_unlock(&hammer2_mntlk);

	/* Initial statfs to prime mnt_stat. */
	hammer2_statfs(mp, &mp->mnt_stat, p);

	/* Keep devstr string in PFS mount. */
	dlen = strlen(devstr) + strlen(label) + 1 + 1;
	pmp->fspec = hmalloc(dlen, M_HAMMER2, M_WAITOK | M_ZERO);
	snprintf(pmp->fspec, dlen, "%s@%s", devstr, label);

	/* Build f_mntfromspec buffer. */
	bzero(fnamestr, sizeof(fnamestr));
	for (i = 0; i < hmp->nvolumes; i++) {
		strlcat(fnamestr, hmp->volumes[i].dev->fname, sizeof(fnamestr));
		if (i != hmp->nvolumes - 1)
			strlcat(fnamestr, ":", sizeof(fnamestr));
	}
	strlcat(fnamestr, "@", sizeof(fnamestr));
	strlcat(fnamestr, label, sizeof(fnamestr));

	/* Set mnt_stat.f_xxx. */
	bzero(mp->mnt_stat.f_mntfromname, MNAMELEN);
	strlcpy(mp->mnt_stat.f_mntfromname, fnamestr, MNAMELEN);
	bzero(mp->mnt_stat.f_mntfromspec, MNAMELEN);
	strlcpy(mp->mnt_stat.f_mntfromspec, pmp->fspec, MNAMELEN);
	bcopy(args, &mp->mnt_stat.mount_info.hammer2_args, sizeof(*args));
	mp->mnt_stat.mount_info.hammer2_args.fspec = NULL;

	/* These two are usually the same. */
	if (strncmp(mp->mnt_stat.f_mntfromname, mp->mnt_stat.f_mntfromspec,
	    MNAMELEN))
		debug_hprintf("f_mntfromname=%s != f_mntfromspec=%s\n",
		    mp->mnt_stat.f_mntfromname, mp->mnt_stat.f_mntfromspec);

	return (0);
}

/*
 * Scan PFSs under the super-root and create hammer2_pfs structures.
 */
static void
hammer2_update_pmps(hammer2_dev_t *hmp)
{
	hammer2_dev_t *force_local;
	hammer2_pfs_t *spmp;
	const hammer2_inode_data_t *ripdata;
	hammer2_chain_t *parent;
	hammer2_chain_t *chain;
	hammer2_key_t key, key_next;
	int error;

	/*
	 * Force local mount (disassociate all PFSs from their clusters).
	 * Used primarily for debugging.
	 */
	force_local = (hmp->hflags & HMNT2_LOCAL) ? hmp : NULL;

	/* Lookup mount point under the media-localized super-root. */
	spmp = hmp->spmp;
	hammer2_inode_lock(spmp->iroot, 0);
	/* Resume by key so the scan holds no parent chain in pfsalloc. */
	key = HAMMER2_KEY_MIN;
	do {
		parent = hammer2_inode_chain(spmp->iroot, 0,
		    HAMMER2_RESOLVE_ALWAYS);
		chain = hammer2_chain_lookup(&parent, &key_next, key,
		    HAMMER2_KEY_MAX, &error, 0);
		if (parent) {
			hammer2_chain_unlock(parent);
			hammer2_chain_drop(parent);
		}
		if (chain == NULL)
			break;
		key = chain->bref.key +
		    ((hammer2_key_t)1 << chain->bref.keybits);
		if (chain->error) {
			hprintf("chain error %08x reading PFS root\n",
			    chain->error);
		} else if (chain->bref.type != HAMMER2_BREF_TYPE_INODE) {
			hprintf("non inode chain type %d under super-root\n",
			    chain->bref.type);
		} else {
			ripdata = &chain->data->ipdata;
			hammer2_pfsalloc(chain, ripdata, force_local);
		}
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	} while (key != 0);
	hammer2_inode_unlock(spmp->iroot);
}

static int
hammer2_unmount(struct mount *mp, int mntflags, struct proc *p)
{
	hammer2_pfs_t *pmp = MPTOPMP(mp);
	int flags = 0, error = 0, sync_error, i;

	/* Still NULL during mount before hammer2_mount_helper() called. */
	if (pmp == NULL)
		return (0);

	hammer2_lk_ex(&hammer2_mntlk);

	/*
	 * If mount initialization proceeded far enough we must flush
	 * its vnodes and sync the underlying mount points.  Three syncs
	 * are required to fully flush the filesystem (freemap updates lag
	 * by one flush, and one extra for safety).
	 */
	if (mntflags & MNT_FORCE)
		flags |= FORCECLOSE;
	if (pmp->iroot) {
		error = vflush(mp, NULL, flags);
		if (error) {
			hprintf("vflush failed %d\n", error);
			goto failed;
		}
		for (i = 0; i < 3; ++i) {
			sync_error = hammer2_sync(mp, MNT_WAIT, 0, NULL, NULL);
			/* A later pass retries what a memory shortage left. */
			if (error == ENOMEM)
				error = 0;
			if (sync_error && error == 0)
				error = sync_error;
		}
		if (error) {
			if ((mntflags & MNT_FORCE) == 0)
				goto failed;
			hprintf("forced unmount after sync error %d; "
			    "uncommitted data may be lost\n", error);
		}
		/* A retained sync error can bypass the normal logical-I/O drain. */
		hammer2_bioq_sync(pmp);
	} else {
		debug_hprintf("no root inode"); /* failed before allocation */
	}

	hammer2_unmount_helper(mp, pmp, NULL);
	/* Returning a sync error here would leave VFS with a detached mount. */
	error = 0;
failed:
	if (TAILQ_EMPTY(&hammer2_mntlist))
		hammer2_assert_clean();
	hammer2_lk_unlock(&hammer2_mntlk);

	return (error);
}

static int
hammer2_devvp_same(const hammer2_devvp_t *a, const hammer2_devvp_t *b)
{

	KKASSERT(a->devvp);
	KKASSERT(b->devvp);
	if (a->devvp == b->devvp)
		return (1);
	if (a->devvp->v_rdev && a->devvp->v_rdev == b->devvp->v_rdev)
		return (1);
	return (0);
}

static int
hammer2_devvp_list_exact_match(const hammer2_devvp_list_t *lhs,
    const hammer2_devvp_list_t *rhs)
{
	const hammer2_devvp_t *e1, *e2;
	int n1 = 0, n2 = 0, found;

	TAILQ_FOREACH(e1, lhs, entry)
		++n1;
	TAILQ_FOREACH(e2, rhs, entry)
		++n2;
	if (n1 != n2)
		return (0);

	TAILQ_FOREACH(e1, lhs, entry) {
		found = 0;
		TAILQ_FOREACH(e2, rhs, entry) {
			if (hammer2_devvp_same(e1, e2)) {
				found = 1;
				break;
			}
		}
		if (!found)
			return (0);
	}
	return (1);
}

/* The memory lock protects pmp->mp until the mount read succeeds. */
static void
hammer2_pfs_schedule_sync(hammer2_pfs_t *pmp)
{
	struct mount *mp = pmp->mp;
	u_int flags;

	rw_assert_wrlock(&pmp->memory_lock);
	if (mp == NULL || !vfs_mount_read_enter(mp, &flags))
		return;
	if (!(flags & MNT_RDONLY) && mp->mnt_syncer != NULL)
		vn_syncer_add_to_worklist(mp->mnt_syncer, 1);
	vfs_mount_read_leave(mp);
}

/*
 * Never clear a failed backend transaction just because a later flush
 * succeeds.  A memory shortage is not a failed transaction: the flush
 * leaves the chains flagged and the volume header unwritten, and UPC
 * keeps the pages dirty, so the next sync retries.
 */
void
hammer2_pfs_record_error(hammer2_pfs_t *pmp, int error)
{
	hammer2_dev_t *hmp;
	int i;

	if (error == 0 || error == ENOMEM)
		return;
	(void)atomic_cas_uint(&pmp->write_error, 0, error);
	/* PFSs share a volume root: another PFS must not publish failed state. */
	for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
		hmp = pmp->pfs_hmps[i];
		if (hmp)
			hammer2_wsync_record_error(hmp->wsync, error);
	}
	if (pmp->spmp_hmp)
		hammer2_wsync_record_error(pmp->spmp_hmp->wsync, error);
}

int
hammer2_pfs_error(hammer2_pfs_t *pmp)
{
	hammer2_dev_t *hmp;
	int error, i;

	error = READ_ONCE(pmp->write_error);
	for (i = 0; error == 0 && i < HAMMER2_MAXCLUSTER; ++i) {
		hmp = pmp->pfs_hmps[i];
		if (hmp)
			error = hammer2_wsync_error(hmp->wsync);
	}
	if (error == 0 && pmp->spmp_hmp)
		error = hammer2_wsync_error(pmp->spmp_hmp->wsync);
	return (error);
}

/*
 * Call this before starting a modifying transaction. Vnode locks may
 * be held, so request writeback without waiting for the syncer or
 * dropping the vnode lock. Dirty counts are not resource reservations.
 * Exceeding a threshold must not fail a file system operation with
 * EAGAIN. Report any earlier write error.
 */
int
hammer2_pfs_memory_check(hammer2_pfs_t *pmp, int reclaim __unused)
{
	unsigned long inodes;
	int chains, error, high;

	error = hammer2_pfs_error(pmp);
	if (error)
		return (error);
	hammer2_lk_ex(&pmp->memory_lock);
	chains = pmp->inmem_dirty_chains;
	inodes = READ_ONCE(pmp->sideq_count);
	high = chains > hammer2_limit_dirty_chains / 2 ||
	    inodes > (unsigned long)hammer2_limit_dirty_inodes / 2;
	if (high)
		hammer2_pfs_schedule_sync(pmp);
	hammer2_lk_unlock(&pmp->memory_lock);
	return (0);
}

int
hammer2_pfs_fsync_devices(hammer2_pfs_t *pmp, int waitfor)
{
	hammer2_dev_t *hmp;
	int error = 0, i, rv;

	if (pmp == NULL || waitfor != MNT_WAIT)
		return (0);
	for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
		hmp = pmp->pfs_hmps[i];
		if (hmp == NULL)
			continue;
		rv = hammer2_fsync_devices(hmp);
		if (rv == 0)
			rv = hammer2_barrier_devices(hmp);
		if (error == 0)
			error = rv;
	}
	if (error == 0)
		error = hammer2_pfs_error(pmp);
	return (error);
}

void
hammer2_pfs_memory_wakeup(hammer2_pfs_t *pmp, int count)
{
	if (pmp == NULL)
		return;
	hammer2_lk_ex(&pmp->memory_lock);
	pmp->inmem_dirty_chains += count;
	if (pmp->inmem_dirty_chains < 0)
		pmp->inmem_dirty_chains = 0;
	hammer2_lk_unlock(&pmp->memory_lock);
}

void
hammer2_pfs_memory_inc(hammer2_pfs_t *pmp)
{
	int dirty_chains;
	int dirty_inodes;
	int dosched = 0;

	if (pmp == NULL)
		return;
	hammer2_lk_ex(&pmp->memory_lock);
	++pmp->inmem_dirty_chains;
	dirty_chains = pmp->inmem_dirty_chains;
	dirty_inodes = READ_ONCE(pmp->sideq_count);
	if (dirty_chains > hammer2_limit_dirty_chains / 2 ||
	    dirty_inodes > hammer2_limit_dirty_inodes / 2)
		dosched = 1;
	if (dosched)
		hammer2_pfs_schedule_sync(pmp);
	hammer2_lk_unlock(&pmp->memory_lock);
}

/*
 * Connect the system mount to the PFS. The mount lock is held.
 * Each mounted PFS contributes to the mount count of every device
 * backing it.
 */
static void
hammer2_mount_helper(struct mount *mp, hammer2_pfs_t *pmp)
{
	hammer2_cluster_t *cluster;
	hammer2_chain_t *rchain;
	int i;

	mp->mnt_data = pmp;
	hammer2_lk_ex(&pmp->memory_lock);
	pmp->mp = mp;
	hammer2_lk_unlock(&pmp->memory_lock);

	/* After pmp->mp is set adjust hmp->mount_count. */
	cluster = &pmp->iroot->cluster;
	for (i = 0; i < cluster->nchains; ++i) {
		rchain = cluster->array[i].chain;
		if (rchain == NULL)
			continue;
		++rchain->hmp->mount_count;
	}
}

/*
 * A device shared by several PFSs must still refer to a mounted PFS
 * after the first mount goes away. The last close clears the pointer.
 */
static void
hammer2_device_remount(hammer2_dev_t *hmp, struct mount *old)
{
	hammer2_pfs_t *pmp;
	hammer2_devvp_t *e;
	int i;

	KERNEL_ASSERT_LOCKED();
	TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
		if (pmp->mp == NULL)
			continue;
		for (i = 0; i < HAMMER2_MAXCLUSTER; i++)
			if (pmp->pfs_hmps[i] == hmp)
				break;
		if (i == HAMMER2_MAXCLUSTER)
			continue;
		TAILQ_FOREACH(e, &hmp->devvp_list, entry) {
			if (e->devvp->v_type == VBLK &&
			    e->devvp->v_specmountpoint == old)
				WRITE_ONCE(e->devvp->v_specmountpoint, pmp->mp);
		}
		return;
	}
}

/*
 * A failed recovery can leave dirty freemap blocks without a valid
 * parent. After dropping all PFS roots, walk the private tree from
 * the leaves up. Keep a reference on each ancestor while dropping
 * its last child. No chain needs to be read from disk.
 */
static void
hammer2_discard_chains(hammer2_chain_t *root)
{
	hammer2_chain_t *chain, *child, *parent;

	chain = root;
	for (;;) {
		while ((child = RB_ROOT(&chain->core.rbtree)) != NULL) {
			hammer2_chain_ref(child);
			chain = child;
		}
		if (chain->flags & HAMMER2_CHAIN_MODIFIED)
			atomic_add_int(&hammer2_count_chain_modified, -1);
		atomic_clear_int(&chain->flags, HAMMER2_CHAIN_FLUSH_MASK);
		if (chain == root)
			break;
		parent = chain->parent;
		KKASSERT(chain->refs == 1);
		hammer2_chain_drop(chain);
		chain = parent;
	}
}

/*
 * Disconnect the system mount from the PFS. The mount lock is held.
 *
 * If pmp is supplied, several devices might be backing the PFS.
 * Disconnect it from each device and adjust hmp->mount_count.
 * Other PFSs may still be mounted on some of the same devices.
 *
 * If hmp is supplied, a mount failed or the last PFS on the device
 * was unmounted. If the failed mount was the first to open the block
 * device, clean up the device and all PFSs using it just as on the
 * last unmount. Leave a device with other mounts alone.
 */
static void
hammer2_unmount_helper(struct mount *mp, hammer2_pfs_t *pmp, hammer2_dev_t *hmp)
{
	hammer2_cluster_t *cluster;
	hammer2_chain_t *rchain;
	int i;

	if (pmp) {
		struct export_args ex = { .ex_flags = MNT_DELEXPORT };

		KKASSERT(hmp == NULL);
		KKASSERT(MPTOPMP(mp) == pmp);

		/* No vnode can start page I/O after vflush succeeds. */
		uvm_pc_domain_destroy(mp->mnt_writeback_domain);
		WRITE_ONCE(mp->mnt_writeback_domain, NULL);
		hammer2_upc_fini(pmp);
		(void)vfs_export(mp, &pmp->pm_export, &ex);
		if (pmp->fspec) {
			hfree(pmp->fspec, M_HAMMER2, strlen(pmp->fspec) + 1);
			pmp->fspec = NULL;
		}
		hammer2_lk_ex(&pmp->memory_lock);
		pmp->mp = NULL;
		hammer2_lk_unlock(&pmp->memory_lock);
		mp->mnt_data = NULL;
		atomic_clearbits_int(&mp->mnt_flag, MNT_LOCAL);

		/*
		 * After pmp->mp is cleared we have to account for
		 * mount_count.
		 */
		cluster = &pmp->iroot->cluster;
		for (i = 0; i < cluster->nchains; ++i) {
			rchain = cluster->array[i].chain;
			if (rchain == NULL)
				continue;
			if (--rchain->hmp->mount_count != 0)
				hammer2_device_remount(rchain->hmp, mp);
			/* Scrapping hmp now may invalidate the pmp. */
		}
again:
		TAILQ_FOREACH(hmp, &hammer2_mntlist, mntentry) {
			if (hmp->mount_count == 0) {
				hammer2_unmount_helper(NULL, NULL, hmp);
				goto again;
			}
		}
		return;
	}

	/*
	 * Try to terminate the block device.  We can't terminate it if
	 * there are still PFSs referencing it.
	 */
	if (hmp->mount_count) {
		hprintf("%d PFS mounts still exist\n", hmp->mount_count);
		return;
	}

	hammer2_bulkfree_uninit(hmp);
	hammer2_pfsfree_scan(hmp, 0);
	if (hammer2_pfs_error(hmp->spmp)) {
		hammer2_pfsfree_scan(hmp, 1);
		hammer2_discard_chains(&hmp->vchain);
		hammer2_discard_chains(&hmp->fchain);
		goto close;
	}

	/*
	 * Flush whatever is left.  Unmounted but modified PFS's might still
	 * have some dirty chains on them.
	 */
	hammer2_chain_lock(&hmp->vchain, HAMMER2_RESOLVE_ALWAYS);
	hammer2_chain_lock(&hmp->fchain, HAMMER2_RESOLVE_ALWAYS);

	if (hmp->fchain.flags & HAMMER2_CHAIN_FLUSH_MASK) {
		hammer2_voldata_modify(hmp);
		hammer2_flush(&hmp->fchain,
		    HAMMER2_FLUSH_TOP | HAMMER2_FLUSH_ALL);
	}
	hammer2_chain_unlock(&hmp->fchain);

	if (hmp->vchain.flags & HAMMER2_CHAIN_FLUSH_MASK)
		hammer2_flush(&hmp->vchain,
		    HAMMER2_FLUSH_TOP | HAMMER2_FLUSH_ALL);
	hammer2_chain_unlock(&hmp->vchain);

	if ((hmp->vchain.flags | hmp->fchain.flags) &
	    HAMMER2_CHAIN_FLUSH_MASK) {
		hprintf("chains left over after final sync "
		    "vchain %08x fchain %08x\n",
		    hmp->vchain.flags, hmp->fchain.flags);
		KKASSERT(0);
	}

	hammer2_pfsfree_scan(hmp, 1);
	KKASSERT(hmp->spmp == NULL);

close:
	/*
	 * Clear vchain/fchain flags that might prevent final cleanup
	 * of these chains.
	 */
	if (hmp->vchain.flags & HAMMER2_CHAIN_MODIFIED) {
		atomic_add_int(&hammer2_count_chain_modified, -1);
		atomic_clear_int(&hmp->vchain.flags, HAMMER2_CHAIN_MODIFIED);
		hammer2_pfs_memory_wakeup(hmp->vchain.pmp, -1);
	}
	if (hmp->vchain.flags & HAMMER2_CHAIN_UPDATE)
		atomic_clear_int(&hmp->vchain.flags, HAMMER2_CHAIN_UPDATE);

	if (hmp->fchain.flags & HAMMER2_CHAIN_MODIFIED) {
		atomic_add_int(&hammer2_count_chain_modified, -1);
		atomic_clear_int(&hmp->fchain.flags, HAMMER2_CHAIN_MODIFIED);
		hammer2_pfs_memory_wakeup(hmp->fchain.pmp, -1);
	}
	if (hmp->fchain.flags & HAMMER2_CHAIN_UPDATE)
		atomic_clear_int(&hmp->fchain.flags, HAMMER2_CHAIN_UPDATE);

#ifdef HAMMER2_INVARIANTS
	hammer2_dump_chain(&hmp->vchain, 0, 0, -1, 'v');
	hammer2_dump_chain(&hmp->fchain, 0, 0, -1, 'f');
#endif
	/*
	 * Final drop of embedded volume/freemap root chain to clean up
	 * [vf]chain.core ([vf]chain structure is not flagged ALLOCATED so
	 * it is cleaned out and then left to rot).
	 */
	hammer2_chain_drop(&hmp->vchain);
	hammer2_chain_drop(&hmp->fchain);

	hammer2_mtx_ex(&hmp->iohash_lock);
	hammer2_io_hash_cleanup_all(hmp);
	KASSERT(hmp->iofree_count == 0);
	hammer2_mtx_unlock(&hmp->iohash_lock);

	/* Close the devices after dropping all references to their blocks. */
	hammer2_close_devvp(&hmp->devvp_list, NULL);
	hammer2_cleanup_devvp(&hmp->devvp_list);
	KKASSERT(TAILQ_EMPTY(&hmp->devvp_list));

	TAILQ_REMOVE(&hammer2_mntlist, hmp, mntentry);
	hammer2_mtx_destroy(&hmp->iohash_lock);
	hammer2_io_hash_destroy(hmp);

	hammer2_lk_destroy(&hmp->vollk);
	hammer2_lk_destroy(&hmp->bulklk);
	hammer2_lk_destroy(&hmp->bflk);

	hammer2_print_iostat(&hmp->iostat_read, "read");
	hammer2_print_iostat(&hmp->iostat_write, "write");

	hfree(hmp, M_HAMMER2, sizeof(*hmp));

	if (TAILQ_EMPTY(&hammer2_mntlist)) {
		if (malloc_leak_m_hammer2)
			hprintf("XXX M_HAMMER2 %d bytes leaked\n",
			    malloc_leak_m_hammer2);
		if (malloc_leak_m_hammer2_rbuf)
			hprintf("XXX M_HAMMER2_RBUF %d bytes leaked\n",
			    malloc_leak_m_hammer2_rbuf);
		if (malloc_leak_m_hammer2_wbuf)
			hprintf("XXX M_HAMMER2_WBUF %d bytes leaked\n",
			    malloc_leak_m_hammer2_wbuf);
		if (malloc_leak_m_hammer2_lz4)
			hprintf("XXX M_HAMMER2_LZ4 %d bytes leaked\n",
			    malloc_leak_m_hammer2_lz4);
		if (malloc_leak_m_temp)
			hprintf("XXX M_TEMP %d bytes leaked\n",
			    malloc_leak_m_temp);
	}
}

/*
 * Mount-time recovery (RW mounts)
 *
 * Updates to the free block table are allowed to lag flushes by one
 * transaction.  In case of a crash, then on a fresh mount we must do an
 * incremental scan of the last committed transaction id and make sure that
 * all related blocks have been marked allocated.
 */
struct hammer2_recovery_elm {
	TAILQ_ENTRY(hammer2_recovery_elm) entry;
	hammer2_chain_t *chain;
	hammer2_tid_t sync_tid;
};

TAILQ_HEAD(hammer2_recovery_list, hammer2_recovery_elm);

struct hammer2_recovery_info {
	struct hammer2_recovery_list list;
	hammer2_tid_t mtid;
	int depth;
};

static int hammer2_recovery_scan(hammer2_dev_t *, hammer2_chain_t *,
    struct hammer2_recovery_info *, hammer2_tid_t);

#define HAMMER2_RECOVERY_MAXDEPTH	10

static int
hammer2_recovery(hammer2_dev_t *hmp)
{
	struct hammer2_recovery_info info;
	struct hammer2_recovery_elm *elm;
	hammer2_chain_t *parent;
	hammer2_tid_t sync_tid, mirror_tid;
	int error;

	hammer2_trans_init(hmp->spmp, 0);

	sync_tid = hmp->voldata.freemap_tid;
	mirror_tid = hmp->voldata.mirror_tid;

	if (sync_tid >= mirror_tid)
		debug_hprintf("no recovery needed\n");
	else
		hprintf("freemap recovery %016llx-%016llx\n",
		    (long long)sync_tid + 1, (long long)mirror_tid);

	TAILQ_INIT(&info.list);
	info.depth = 0;
	parent = hammer2_chain_lookup_init(&hmp->vchain, 0);
	error = hammer2_recovery_scan(hmp, parent, &info, sync_tid);
	hammer2_chain_lookup_done(parent);

	while ((elm = TAILQ_FIRST(&info.list)) != NULL) {
		TAILQ_REMOVE(&info.list, elm, entry);
		parent = elm->chain;
		sync_tid = elm->sync_tid;
		hfree(elm, M_HAMMER2, sizeof(*elm));

		if (error == 0) {
			hammer2_chain_lock(parent, HAMMER2_RESOLVE_ALWAYS);
			error = hammer2_recovery_scan(hmp, parent, &info,
			    sync_tid);
			hammer2_chain_unlock(parent);
		}
		hammer2_chain_drop(parent);
	}

	hammer2_trans_done(hmp->spmp, 0);

	return (error);
}

static int
hammer2_recovery_scan(hammer2_dev_t *hmp, hammer2_chain_t *parent,
    struct hammer2_recovery_info *info, hammer2_tid_t sync_tid)
{
	hammer2_chain_t *chain;
	hammer2_blockref_t bref;
	struct hammer2_recovery_elm *elm;
	const hammer2_inode_data_t *ripdata;
	int error, first;

	if (parent->error)
		return (parent->error);
	if (parent->bref.type != HAMMER2_BREF_TYPE_VOLUME &&
	    (parent->bref.data_off & HAMMER2_OFF_MASK_RADIX)) {
		error = hammer2_freemap_adjust(hmp, &parent->bref,
		    HAMMER2_FREEMAP_DORECOVER);
		if (error)
			return (error);
	}

	switch (parent->bref.type) {
	case HAMMER2_BREF_TYPE_VOLUME:
		break;
	case HAMMER2_BREF_TYPE_INODE:
	case HAMMER2_BREF_TYPE_INDIRECT:
		/*
		 * Resolve the data for the DIRECTDATA test and for
		 * recursion. An inode with embedded data has no block
		 * references to scan.
		 */
		hammer2_chain_lock(parent, HAMMER2_RESOLVE_ALWAYS);
		error = parent->error;
		hammer2_chain_unlock(parent);
		if (error)
			return (error);
		if (parent->bref.type == HAMMER2_BREF_TYPE_INODE) {
			ripdata = &parent->data->ipdata;
			if (ripdata->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA)
				return (0);
		}
		break;
	case HAMMER2_BREF_TYPE_DIRENT:
	case HAMMER2_BREF_TYPE_DATA:
	case HAMMER2_BREF_TYPE_FREEMAP:
	case HAMMER2_BREF_TYPE_FREEMAP_NODE:
	case HAMMER2_BREF_TYPE_FREEMAP_LEAF:
		return (0);
	default:
		return (HAMMER2_ERROR_BADBREF);
	}

	/* Defer operation if depth limit reached. */
	if (info->depth >= HAMMER2_RECOVERY_MAXDEPTH) {
		elm = hmalloc(sizeof(*elm), M_HAMMER2, M_ZERO | M_WAITOK);
		elm->chain = parent;
		elm->sync_tid = sync_tid;
		hammer2_chain_ref(parent);
		TAILQ_INSERT_TAIL(&info->list, elm, entry);
		/* unlocked by caller */
		return (0);
	}

	/*
	 * Only blocks newer than the last freemap flush can be missing.
	 * The scan returns just a block reference for a leaf. We can
	 * recover its allocation without reading its contents.
	 */
	chain = NULL;
	first = 1;
	for (;;) {
		error = hammer2_chain_scan(parent, &chain, &bref, &first,
		    HAMMER2_LOOKUP_NODATA);
		if (error)
			return (error == HAMMER2_ERROR_EOF ? 0 : error);
		if (chain == NULL) {
			if (bref.mirror_tid > sync_tid &&
			    (bref.data_off & HAMMER2_OFF_MASK_RADIX)) {
				error = hammer2_freemap_adjust(hmp, &bref,
				    HAMMER2_FREEMAP_DORECOVER);
				if (error)
					return (error);
			}
			continue;
		}

		/*
		 * Recovery can run before the PFSs have been assigned.
		 * Do not leave chains cached after scanning them.
		 */
		atomic_set_int(&chain->flags, HAMMER2_CHAIN_RELEASE);
		error = chain->error;
		if (error == 0 && bref.mirror_tid > sync_tid) {
			++info->depth;
			error = hammer2_recovery_scan(hmp, chain, info,
			    sync_tid);
			--info->depth;
		}
		/*
		 * Flush the recovery at the PFS boundary to stage it for
		 * the final flush of the super-root topology.
		 */
		if (error == 0 && (bref.flags & HAMMER2_BREF_FLAG_PFSROOT) &&
		    (chain->flags & HAMMER2_CHAIN_ONFLUSH))
			error = hammer2_flush(chain,
			    HAMMER2_FLUSH_TOP | HAMMER2_FLUSH_ALL);
		if (error) {
			hammer2_chain_lookup_done(chain);
			return (error);
		}
	}
}

/*
 * This fixes up an error introduced in earlier H2 implementations where
 * moving a PFS inode into an indirect block wound up causing the
 * HAMMER2_BREF_FLAG_PFSROOT flag in the bref to get cleared.
 */
static int
hammer2_fixup_pfses(hammer2_dev_t *hmp)
{
	hammer2_pfs_t *spmp = hmp->spmp;
	hammer2_chain_t *parent, *chain;
	hammer2_key_t key_next;
	int error;

	hammer2_trans_init(spmp, 0);
	hammer2_inode_lock(spmp->iroot, 0);
	/* Look up the PFS roots under the media-localized super-root. */
	parent = hammer2_inode_chain(spmp->iroot, 0, HAMMER2_RESOLVE_ALWAYS);
	chain = hammer2_chain_lookup(&parent, &key_next, HAMMER2_KEY_MIN,
	    HAMMER2_KEY_MAX, &error, 0);
	while (chain) {
		error |= chain->error;
		if (error)
			break;
		if (chain->bref.type != HAMMER2_BREF_TYPE_INODE) {
			error = HAMMER2_ERROR_BADBREF;
			break;
		}
		if ((chain->bref.flags & HAMMER2_BREF_FLAG_PFSROOT) == 0) {
			error = hammer2_chain_modify(chain,
			    chain->bref.modify_tid, 0, 0);
			if (error)
				break;
			chain->bref.flags |= HAMMER2_BREF_FLAG_PFSROOT;
			atomic_set_int(&chain->flags, HAMMER2_CHAIN_PFSBOUNDARY);
			error = hammer2_flush(chain,
			    HAMMER2_FLUSH_TOP | HAMMER2_FLUSH_ALL);
			if (error)
				break;
		}
		chain = hammer2_chain_next(&parent, chain, &key_next,
		    HAMMER2_KEY_MAX, &error, 0);
	}
	hammer2_chain_lookup_done(chain);
	hammer2_chain_lookup_done(parent);
	hammer2_inode_unlock(spmp->iroot);
	hammer2_trans_done(spmp, 0);
	return (error);
}

static int
hammer2_remount_impl(hammer2_dev_t *hmp)
{
	int error;

	error = hammer2_pfs_error(hmp->spmp);
	if (error)
		return (error);
	error = hammer2_recovery(hmp);
	if (error == 0)
		error = hammer2_fixup_pfses(hmp);
	error = hammer2_error_to_errno(error);
	if (error == 0)
		error = hammer2_pfs_error(hmp->spmp);
	if (error) {
		/* Do not write a volume header after partial recovery. */
		hammer2_pfs_record_error(hmp->spmp, error);
		return (error);
	}
	WRITE_ONCE(hmp->rdonly, 0);
	WRITE_ONCE(hmp->spmp->rdonly, 0);

	return (0);
}

static int
hammer2_remount(hammer2_dev_t *hmp, struct mount *mp)
{
	hammer2_pfs_t *pmp = MPTOPMP(mp);
	int error;

	if (mp->mnt_flag & MNT_WANTRDWR) {
		if (hmp->rdonly) {
			error = hammer2_remount_impl(hmp);
			if (error)
				return (error);
		}
		WRITE_ONCE(pmp->rdonly, 0);
	} else if (mp->mnt_flag & MNT_RDONLY)
		WRITE_ONCE(pmp->rdonly, 1);

	debug_hprintf("MNT_WANTRDWR %d MNT_RDONLY %d rdonly %d/%d/%d\n",
	    (mp->mnt_flag & MNT_WANTRDWR) ? 1 : 0,
	    (mp->mnt_flag & MNT_RDONLY) ? 1 : 0,
	    hmp->rdonly, hmp->spmp->rdonly, pmp->rdonly);

	return (0);
}

/*
 * Sync a mount point; this is called periodically on a per-mount basis from
 * the filesystem syncer, and whenever a user issues a sync.
 */
int
hammer2_sync(struct mount *mp, int waitfor, int stall, struct ucred *cred,
    struct proc *p)
{
	return (hammer2_vfs_sync_pmp(MPTOPMP(mp), waitfor));
}

static int
hammer2_sync_select(struct vnode *vp, void *arg)
{
	return (vp->v_type == VREG && vn_syncer_has_dirty_locked(vp));
}

static int
hammer2_sync_pages(struct vnode *vp, void *arg)
{
	if (vp->v_type != VREG)
		return (0);
	return (uvm_pc_flush(vp, 0, 0, UVM_PC_SYNC));
}

/*
 * Write the pages before moving inodes to syncq. A page writer can
 * wait for an inode on that queue. The flush thread must never wait
 * for the same writer while it still has inodes to remove.
 */
static int hammer2_vfs_sync_pmp_impl(hammer2_pfs_t *, int, int);

int
hammer2_vfs_sync_pmp(hammer2_pfs_t *pmp, int waitfor)
{
	return (hammer2_vfs_sync_pmp_impl(pmp, waitfor, 1));
}

/*
 * Bulkfree must not run before every dirty page is written and the
 * topology committed: a block allocated by a pageout that the sync
 * skipped could be staged by one pass and freed by the next.  With
 * writers active some vnode is nearly always locked, so a single
 * retry almost never succeeds.  Keep retrying for a while.
 */
int
hammer2_vfs_sync_pmp_waitbusy(hammer2_pfs_t *pmp)
{
	return (hammer2_vfs_sync_pmp_impl(pmp, MNT_WAIT, 0));
}

static int
hammer2_vfs_sync_pmp_impl(hammer2_pfs_t *pmp, int waitfor, int retries)
{
	struct mount *mp = pmp->mp;
	int error, skipped, retry, waited = 0;

	/* An unsuccessful upgrade leaves the device read-only. */
	if (pmp->pfs_hmps[0] && READ_ONCE(pmp->pfs_hmps[0]->rdonly))
		return (0);
	error = hammer2_pfs_error(pmp);
	if (error)
		return (error);
	if (mp != NULL && !READ_ONCE(pmp->rdonly)) {
		/*
		 * Retry a busy vnode before refusing a synchronous snapshot.
		 * retries == 0: wait (bounded) until no vnode is skipped.
		 */
		retry = waitfor == MNT_WAIT ? retries : 0;
		do {
			skipped = 0;
			error = vfs_mount_foreach_vnode_locked(mp,
			    hammer2_sync_select, hammer2_sync_pages, NULL,
			    &skipped);
			if (error)
				return (error);
			if (skipped == 0 || waitfor != MNT_WAIT)
				break;
			if (retries == 0) {
				/* Up to about 10 s; a signal ends it early. */
				if (++waited > 1000)
					return (EBUSY);
				error = tsleep_nsec(&waited, PCATCH | PRIBIO,
				    "h2bfsync", MSEC_TO_NSEC(10));
				if (error != EWOULDBLOCK)
					return (error ? error : EBUSY);
				continue;
			}
			if (!retry)
				return (EBUSY);
			retry = 0;
			sched_pause(yield);
		} while (1);
	}
	return (hammer2_pfs_commit(pmp));
}

int
hammer2_pfs_commit(hammer2_pfs_t *pmp)
{
	hammer2_inode_t *ip;
	hammer2_depend_t *depend, *depend_next;
	struct vnode *vp;
	uint32_t pass2;
	int xflags, chain_error = 0;
	int error = 0, dorestart, wakecount;

	/*
	 * Move all inodes on sideq to syncq.  This will clear sideq.
	 * This should represent all flushable inodes.  These inodes
	 * will already have refs due to being on syncq or sideq.  We
	 * must do this all at once with the spinlock held to ensure that
	 * all inode dependencies are part of the same flush.
	 *
	 * We should be able to do this asynchronously from frontend
	 * operations because we will be locking the inodes later on
	 * to actually flush them, and that will partition any frontend
	 * op using the same inode.  Either it has already locked the
	 * inode and we will block, or it has not yet locked the inode
	 * and it will block until we are finished flushing that inode.
	 *
	 * When restarting, only move the inodes flagged as PASS2 from
	 * SIDEQ to SYNCQ.  PASS2 propagation by inode_lock4() and
	 * inode_depend() are atomic with the spin-lock.
	 */
	error = hammer2_pfs_error(pmp);
	if (error && pmp->mp != NULL)
		return (error);

	hammer2_trans_init(pmp, HAMMER2_TRANS_ISFLUSH);
	debug_hprintf("FILESYSTEM SYNC BOUNDARY\n");
	dorestart = 0;
	wakecount = 0;

	/*
	 * Move inodes from depq to syncq, releasing the related
	 * depend structures.
	 */
restart:
	debug_hprintf("FILESYSTEM SYNC RESTART (%d)\n", dorestart);
	hammer2_trans_setflags(pmp, 0);
	hammer2_trans_clearflags(pmp, HAMMER2_TRANS_RESCAN);

	/*
	 * Move inodes from depq to syncq.  When restarting, only depq's
	 * marked pass2 are moved.
	 */
	hammer2_spin_ex(&pmp->list_spin);
	depend_next = TAILQ_FIRST(&pmp->depq);

	while ((depend = depend_next) != NULL) {
		depend_next = TAILQ_NEXT(depend, entry);
		if (dorestart && depend->pass2 == 0)
			continue;
		TAILQ_FOREACH(ip, &depend->sideq, qentry) {
			KKASSERT(ip->flags & HAMMER2_INODE_SIDEQ);
			atomic_set_int(&ip->flags, HAMMER2_INODE_SYNCQ);
			atomic_clear_int(&ip->flags, HAMMER2_INODE_SIDEQ);
			ip->depend = NULL;
		}

		/* NOTE: pmp->sideq_count includes both sideq and syncq */
		TAILQ_CONCAT(&pmp->syncq, &depend->sideq, qentry);

		depend->count = 0;
		depend->pass2 = 0;
		TAILQ_REMOVE(&pmp->depq, depend, entry);
	}

	hammer2_spin_unex(&pmp->list_spin);
	dorestart = 0;
	hammer2_pfs_memory_wakeup(pmp, 0);

	/*
	 * Now run through all inodes on syncq.
	 * Flush transactions only interlock with other flush transactions.
	 * Any conflicting frontend operations will block on the inode, but
	 * may hold a vnode lock while doing so.
	 */
	hammer2_spin_ex(&pmp->list_spin);
	while ((ip = TAILQ_FIRST(&pmp->syncq)) != NULL) {
		/*
		 * Remove the inode from the SYNCQ, transfer the syncq ref
		 * to us.  We must clear SYNCQ to allow any potential
		 * front-end deadlock to proceed.  We must set PASS2 so
		 * the dependency code knows what to do.
		 */
		pass2 = READ_ONCE(ip->flags);
		if (atomic_cmpset_int(&ip->flags, pass2,
		    (pass2 & ~(HAMMER2_INODE_SYNCQ | HAMMER2_INODE_SYNCQ_WAKEUP)) |
		    HAMMER2_INODE_SYNCQ_PASS2) == 0)
			continue;
		TAILQ_REMOVE(&pmp->syncq, ip, qentry);
		atomic_dec_long((volatile unsigned long *)&pmp->sideq_count);
		hammer2_spin_unex(&pmp->list_spin);

		/*
		 * Tickle anyone waiting on ip->flags or the hysteresis
		 * on the dirty inode count.
		 */
		if (pass2 & HAMMER2_INODE_SYNCQ_WAKEUP)
			wakeup(&ip->flags);
		if (++wakecount >= hammer2_limit_dirty_inodes / 20 + 1) {
			wakecount = 0;
			hammer2_pfs_memory_wakeup(pmp, 0);
		}

		/*
		 * A mount may hold the covered directory locked while
		 * waiting for a PFS scan. Directories have no file data
		 * pages and the inode lock protects their metadata.
		 *
		 * Taking the inode lock and then the vnode lock can
		 * deadlock. hammer2_igetv_nowait() drops the inode lock
		 * while trying to lock the vnode. Even then, a caller
		 * holding several vnodes locked may be waiting for
		 * another inode on SYNCQ.
		 *
		 * Put a busy inode back on SIDEQ and restart the flush
		 * after exhausting the current SYNCQ. New dependencies
		 * may have formed, so retry the entire dependency group
		 * marked for PASS2.
		 */
		vp = NULL;
		hammer2_mtx_ex(&ip->lock);
		if (ip->meta.type != HAMMER2_OBJTYPE_DIRECTORY &&
		    hammer2_igetv_nowait(ip, &vp)) {
			dorestart |= 1;
			hammer2_inode_delayed_sideq(ip);
			hammer2_mtx_unlock(&ip->lock);
			hammer2_inode_drop(ip);
			if (pass2 & HAMMER2_INODE_SYNCQ_PASS2)
				dorestart |= 2;
			hammer2_spin_ex(&pmp->list_spin);
			continue;
		}

		/*
		 * If the inode wound up on a SIDEQ again it will already be
		 * prepped for another PASS2.  In this situation if we flush
		 * it now we will just wind up flushing it again in the same
		 * syncer run, so we might as well not flush it now.
		 */
		if (ip->flags & HAMMER2_INODE_SIDEQ) {
			hammer2_mtx_unlock(&ip->lock);
			hammer2_inode_drop(ip);
			if (vp)
				vput(vp);
			dorestart |= 1;
			hammer2_spin_ex(&pmp->list_spin);
			continue;
		}

		/*
		 * The inode and any vnode we acquired are now locked
		 * exclusively.
		 *
		 * If the inode has not yet been inserted into the tree
		 * we must do so.  Then sync and flush it.  The flush should
		 * update the parent.
		 */
		if (ip->flags & HAMMER2_INODE_DELETING) {
			debug_hprintf("inum %016llx destroy\n",
			    (long long)ip->meta.inum);
			chain_error |= hammer2_inode_chain_des(ip);
		} else if (ip->flags & HAMMER2_INODE_CREATING) {
			debug_hprintf("inum %016llx insert\n",
			    (long long)ip->meta.inum);
			chain_error |= hammer2_inode_chain_ins(ip);
		}

		/*
		 * Because I kinda messed up the design and index the inodes
		 * under the root inode, along side the directory entries,
		 * we can't flush the inode index under the iroot until the
		 * end.  If we do it now we might miss effects created by
		 * other inodes on the SYNCQ.
		 *
		 * Do a normal (non-FSSYNC) flush instead, which allows the
		 * vnode code to work the same.  We don't want to force iroot
		 * back onto the SIDEQ, and we also don't want the flush code
		 * to update pfs_iroot_blocksets until the final flush later.
		 *
		 * XXX at the moment this will likely result in a double-flush
		 * of the iroot chain.
		 */
		debug_hprintf("inum %016llx pinum %016llx chain-sync\n",
		    (long long)ip->meta.inum, (long long)ip->meta.iparent);
		chain_error |= hammer2_inode_chain_sync(ip);

		if (ip == pmp->iroot)
			chain_error |= hammer2_inode_chain_flush(ip, HAMMER2_XOP_INODE_STOP);
		else
			chain_error |= hammer2_inode_chain_flush(ip,
			    HAMMER2_XOP_INODE_STOP | HAMMER2_XOP_FSSYNC);
		if (ip->vp && (ip->flags & (HAMMER2_INODE_MODIFIED |
		    HAMMER2_INODE_RESIZED | HAMMER2_INODE_DIRTYDATA)))
			hammer2_inode_delayed_sideq(ip);
		atomic_clear_int(&ip->flags, HAMMER2_INODE_SYNCQ_PASS2);
		hammer2_inode_unlock(ip); /* unlock+drop */
		/* ip pointer invalid */
		if (vp)
			vput(vp);
		vp = NULL;

		/*
		 * If the inode got dirted after we dropped our locks,
		 * it will have already been moved back to the SIDEQ.
		 */
		hammer2_spin_ex(&pmp->list_spin);
	}
	hammer2_spin_unex(&pmp->list_spin);
	hammer2_pfs_memory_wakeup(pmp, 0);

	if (dorestart || (READ_ONCE(pmp->trans.flags) & HAMMER2_TRANS_RESCAN)) {
		/*
		 * bit 2 is set if something above thinks we might be
		 * looping too hard, try to unclog the frontend
		 * dependency and wait a bit before restarting.
		 *
		 * NOTE: The frontend could be stuck in h2memw, though
		 *	 it isn't supposed to be holding vnode locks
		 *	 in that case.
		 */
		if (dorestart & 2)
			tsleep(&dorestart, 0, "h2syndel", 2);
		debug_hprintf("FILESYSTEM SYNC STAGE 1 RESTART\n");
		dorestart = 1;
		goto restart;
	}
	debug_hprintf("FILESYSTEM SYNC STAGE 2 BEGIN\n");

	hammer2_bioq_sync(pmp);

	/*
	 * We have to flush the PFS root last, even if it does not appear to
	 * be dirty, because all the inodes in the PFS are indexed under it.
	 * The normal flushing of iroot above would only occur if directory
	 * entries under the root were changed.
	 *
	 * Specifying VOLHDR will cause an additionl flush of hmp->spmp
	 * for the media making up the cluster.
	 */
	if ((ip = pmp->iroot) != NULL) {
		hammer2_inode_ref(ip);
		hammer2_mtx_ex(&ip->lock);
		/*
		 * A new name may have arrived after the last queue scan.
		 * Flush its dependencies before committing the root directory
		 * and the inode index that shares its blockset.
		 */
		hammer2_spin_ex(&pmp->list_spin);
		if (chain_error == 0 && (ip->flags & HAMMER2_INODE_SIDEQ)) {
			ip->depend->pass2 = 1;
			hammer2_spin_unex(&pmp->list_spin);
			hammer2_inode_unlock(ip);
			dorestart = 1;
			goto restart;
		}
		hammer2_spin_unex(&pmp->list_spin);
		chain_error |= hammer2_inode_chain_sync(ip);
		error = hammer2_error_to_errno(chain_error);
		if (error == 0)
			error = hammer2_pfs_error(pmp);
		hammer2_pfs_record_error(pmp, error);
		xflags = HAMMER2_XOP_INODE_STOP | HAMMER2_XOP_FSSYNC;
		if (error == 0)
			xflags |= HAMMER2_XOP_VOLHDR;
		chain_error |= hammer2_inode_chain_flush(ip, xflags);
		hammer2_inode_unlock(ip); /* unlock+drop */
	}
	debug_hprintf("FILESYSTEM SYNC STAGE 2 DONE\n");

	hammer2_bioq_sync(pmp);

	hammer2_trans_done(pmp, HAMMER2_TRANS_ISFLUSH);

	if (error == 0)
		error = hammer2_error_to_errno(chain_error);
	if (error == 0)
		error = hammer2_pfs_error(pmp);
	hammer2_pfs_record_error(pmp, error);
	return (error);
}

static int
hammer2_vget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	hammer2_pfs_t *pmp = MPTOPMP(mp);
	hammer2_inode_t *ip;
	hammer2_xop_lookup_t *xop;
	hammer2_tid_t inum;
	int error;

	inum = (hammer2_tid_t)ino & HAMMER2_DIRHASH_USERMSK;

	/* Easy if we already have it cached. */
	ip = hammer2_inode_lookup(pmp, inum);
	if (ip) {
		hammer2_inode_lock(ip, 0);
		if (ip->flags & (HAMMER2_INODE_NOSIDEQ |
		    HAMMER2_INODE_ISUNLINKED)) {
			*vpp = NULL;
			error = ENOENT;
		} else
			error = hammer2_igetv(ip, vpp);
		hammer2_inode_unlock(ip);
		hammer2_inode_drop(ip); /* from lookup */
		return (error);
	}

	/* Otherwise we have to find the inode. */
	xop = hammer2_xop_alloc(pmp->iroot, 0);
	xop->lhc = inum;
	hammer2_xop_start(&xop->head, &hammer2_lookup_desc);
	error = hammer2_xop_collect(&xop->head, 0);
	if (error == 0)
		ip = hammer2_inode_get(pmp, &xop->head, -1, -1);
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);

	if (ip) {
		error = hammer2_igetv(ip, vpp);
		hammer2_inode_unlock(ip);
	} else {
		*vpp = NULL;
		error = ENOENT;
	}

	return (error);
}

static int
hammer2_root(struct mount *mp, struct vnode **vpp)
{
	hammer2_pfs_t *pmp = MPTOPMP(mp);
	hammer2_xop_ipcluster_t *xop;
	const hammer2_inode_meta_t *meta;
	int error = 0;

	if (pmp->iroot == NULL) {
		hprintf("%s has no root inode\n", mp->mnt_stat.f_mntfromname);
		*vpp = NULL;
		return (EINVAL);
	}

	hammer2_inode_lock(pmp->iroot, 0);
	mtx_enter(&pmp->tid_mtx);
	if (pmp->inode_tid == 0) {
		mtx_leave(&pmp->tid_mtx);
		xop = hammer2_xop_alloc(pmp->iroot, HAMMER2_XOP_MODIFYING);
		hammer2_xop_start(&xop->head, &hammer2_ipcluster_desc);
		error = hammer2_xop_collect(&xop->head, 0);
		if (error == 0) {
			meta = &hammer2_xop_gdata(&xop->head)->ipdata.meta;
			pmp->iroot->meta = *meta;
			mtx_enter(&pmp->tid_mtx);
			pmp->inode_tid = MAX(meta->pfs_inum + 1,
			    HAMMER2_INODE_START);
			pmp->modify_tid =
			    xop->head.cluster.focus->bref.modify_tid + 1;
			mtx_leave(&pmp->tid_mtx);
			hammer2_xop_pdata(&xop->head);
		}
		hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
		error = hammer2_error_to_errno(error);
	} else
		mtx_leave(&pmp->tid_mtx);

	*vpp = NULL;
	if (error == 0)
		error = hammer2_igetv(pmp->iroot, vpp);
	hammer2_inode_unlock(pmp->iroot);
	return (error);
}

static int
hammer2_quotactl(struct mount *mp, int cmd, uid_t uid, caddr_t arg,
    struct proc *p)
{
	return (EOPNOTSUPP);
}

static int
hammer2_statfs(struct mount *mp, struct statfs *sbp, struct proc *p)
{
	hammer2_pfs_t *pmp = MPTOPMP(mp);
	hammer2_dev_t *hmp;
	hammer2_chain_t *chain;
	uint64_t adj;
	int i;

	sbp->f_iosize = HAMMER2_PBUFSIZE;
	sbp->f_bsize = HAMMER2_PBUFSIZE;
	sbp->f_ffree = sbp->f_favail = 0;
	sbp->f_files = 0;
	for (i = 0; i < HAMMER2_MAXCLUSTER; i++) {
		chain = hammer2_inode_chain(pmp->iroot, i,
		    HAMMER2_RESOLVE_NEVER | HAMMER2_RESOLVE_SHARED);
		if (chain == NULL)
			continue;
		sbp->f_files = chain->bref.embed.stats.inode_count;
		hmp = chain->hmp;
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);

		hammer2_voldata_lock(hmp);
		sbp->f_blocks = hmp->voldata.allocator_size / sbp->f_bsize;
		sbp->f_bfree = hmp->voldata.allocator_free / sbp->f_bsize;
		adj = hmp->free_reserved / sbp->f_bsize;
		hammer2_voldata_unlock(hmp);
		if (p && p->p_ucred && p->p_ucred->cr_uid != 0) {
			/* Deduct the five percent set aside at mount time. */
			sbp->f_blocks -= MIN(sbp->f_blocks, adj);
			sbp->f_bfree -= MIN(sbp->f_bfree, adj);
		}
		sbp->f_bavail = sbp->f_bfree;
		break;
	}
	copy_statfs_info(sbp, mp);
	return (0);
}

static int
hammer2_fhget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	hammer2_inode_t *ip;
	int error, stale;

	*vpp = NULL;
	if (ino == 1)
		return (hammer2_root(mp, vpp));
	error = hammer2_vget(mp, ino, vpp);
	if (error)
		return (error == ENOENT ? ESTALE : error);
	ip = VTOI(*vpp);
	hammer2_inode_lock(ip, HAMMER2_RESOLVE_SHARED);
	stale = ip->meta.nlinks == 0 || (ip->flags & HAMMER2_INODE_ISUNLINKED);
	hammer2_inode_unlock(ip);
	if (stale) {
		vput(*vpp);
		*vpp = NULL;
		return (ESTALE);
	}
	return (0);
}

/*
 * A new PFS at the same mount point can reuse the inode number.
 * Include part of the PFS UUID. The handle is only four-byte aligned.
 */
static int
hammer2_fhtovp(struct mount *mp, struct fid *fhp, struct vnode **vpp)
{
	hammer2_pfs_t *pmp = MPTOPMP(mp);
	hammer2_tid_t inum;

	if (fhp->fid_len != sizeof(*fhp))
		return (EINVAL);
	if (memcmp(fhp->fid_data + sizeof(inum), &pmp->pfs_clid,
	    sizeof(fhp->fid_data) - sizeof(inum)) != 0)
		return (ESTALE);
	if (vpp == NULL)
		return (0);
	memcpy(&inum, fhp->fid_data, sizeof(inum));
	return (hammer2_fhget(mp, inum & HAMMER2_DIRHASH_USERMSK, vpp));
}

static int
hammer2_vptofh(struct vnode *vp, struct fid *fhp)
{
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_tid_t inum = ip->meta.inum;

	CTASSERT(sizeof(inum) + 8 == sizeof(fhp->fid_data));
	fhp->fid_len = sizeof(*fhp);
	fhp->fid_reserved = 0;
	memcpy(fhp->fid_data, &inum, sizeof(inum));
	memcpy(fhp->fid_data + sizeof(inum), &ip->pmp->pfs_clid,
	    sizeof(fhp->fid_data) - sizeof(inum));
	return (0);
}

static int
hammer2_sysctl(int *name, u_int namelen, void *oldp, size_t *oldlenp,
    void *newp, size_t newlen, struct proc *p)
{
	return (sysctl_bounded_arr(hammer2_vars, nitems(hammer2_vars), name,
	    namelen, oldp, oldlenp, newp, newlen));
}

static int
hammer2_check_export(struct mount *mp, struct mbuf *nam, int *exflagsp,
    struct ucred **credanonp)
{
	struct netcred *np;
	hammer2_pfs_t *pmp = MPTOPMP(mp);

	/*
	 * Get the export permission structure for this <mp, client> tuple.
	 */
	np = vfs_export_lookup(mp, &pmp->pm_export, nam);
	if (np == NULL)
		return (EACCES);

	*exflagsp = np->netc_exflags;
	*credanonp = &np->netc_anon;
	return (0);
}

/*
 * Volume header data locks.
 */
void
hammer2_voldata_lock(hammer2_dev_t *hmp)
{
	hammer2_lk_ex(&hmp->vollk);
}

void
hammer2_voldata_unlock(hammer2_dev_t *hmp)
{
	hammer2_lk_unlock(&hmp->vollk);
}

/*
 * Caller indicates that the volume header is being modified.
 * Flag the related chain and adjust its transaction id.
 *
 * The transaction id is set to voldata.mirror_tid + 1, similar to
 * what hammer2_chain_modify() does.  Be very careful here, volume
 * data can be updated independently of the rest of the filesystem.
 */
void
hammer2_voldata_modify(hammer2_dev_t *hmp)
{
	if ((hmp->vchain.flags & HAMMER2_CHAIN_MODIFIED) == 0) {
		atomic_add_int(&hammer2_count_chain_modified, 1);
		atomic_set_int(&hmp->vchain.flags, HAMMER2_CHAIN_MODIFIED);
		if (hmp->vchain.pmp)
			hammer2_pfs_memory_inc(hmp->vchain.pmp);
		hmp->vchain.bref.mirror_tid = hmp->voldata.mirror_tid + 1;
	}
}

/*
 * Returns 0 if the filesystem has tons of free space.
 * Returns 1 if the filesystem has less than 10% remaining.
 * Returns 2 if the filesystem has less than 2%/5% (user/root) remaining.
 */
int
hammer2_vfs_enospace(hammer2_inode_t *ip, off_t bytes, struct ucred *cred)
{
	hammer2_dev_t *hmp;
	hammer2_pfs_t *pmp = ip->pmp;
	hammer2_off_t free_reserved, free_nominal;
	int i;

	hammer2_lk_ex(&pmp->memory_lock);
	if (pmp->free_ticks == 0 || pmp->free_ticks != getticks()) {
		hammer2_lk_unlock(&pmp->memory_lock);
		free_reserved = HAMMER2_SEGSIZE;
		free_nominal = 0x7FFFFFFFFFFFFFFFLLU;
		for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
			hmp = pmp->pfs_hmps[i];
			if (hmp == NULL)
				continue;
			if (pmp->pfs_types[i] != HAMMER2_PFSTYPE_MASTER &&
			    pmp->pfs_types[i] != HAMMER2_PFSTYPE_SOFT_MASTER)
				continue;
			hammer2_voldata_lock(hmp);
			if (free_nominal > hmp->voldata.allocator_free)
				free_nominal = hmp->voldata.allocator_free;
			if (free_reserved < hmp->free_reserved)
				free_reserved = hmp->free_reserved;
			hammer2_voldata_unlock(hmp);
		}
		hammer2_lk_ex(&pmp->memory_lock);
		pmp->free_reserved = free_reserved;
		pmp->free_nominal = free_nominal;
		pmp->free_ticks = getticks();
	} else {
		free_reserved = pmp->free_reserved;
		free_nominal = pmp->free_nominal;
	}
	hammer2_lk_unlock(&pmp->memory_lock);

	if (cred != NULL && cred != FSCRED && cred->cr_uid != 0) {
		if ((int64_t)(free_nominal - bytes) < (int64_t)free_reserved)
			return (2);
	} else {
		if ((int64_t)(free_nominal - bytes) < (int64_t)free_reserved / 2)
			return (2);
	}

	if ((int64_t)(free_nominal - bytes) < (int64_t)free_reserved * 2)
		return (1);

	return (0);
}

static int
hammer2_iopending(struct mount *mp)
{
	hammer2_pfs_t *pmp = MPTOPMP(mp);
	hammer2_dev_t *hmp;
	hammer2_devvp_t *e;
	int i;

	for (i = 0; i < HAMMER2_MAXCLUSTER; i++) {
		hmp = pmp->pfs_hmps[i];
		if (hmp == NULL)
			continue;
		TAILQ_FOREACH(e, &hmp->devvp_list, entry)
			if (e->devvp && bio_device_iopending(e->devvp))
				return (VFS_IO_PENDING);
	}
	return (VFS_IO_IDLE);
}

const struct vfsops hammer2_vfsops = {
	.vfs_flags = VFS_ROOT_MPSAFE | VFS_STATFS_MPSAFE | VFS_SYNC_MPSAFE |
	    VFS_FH_MPSAFE,
	.vfs_iopending = hammer2_iopending,
	.vfs_fhget = hammer2_fhget,
	.vfs_mount = hammer2_mount,
	.vfs_start = hammer2_start,
	.vfs_unmount = hammer2_unmount,
	.vfs_root = hammer2_root,
	.vfs_quotactl = hammer2_quotactl,
	.vfs_statfs = hammer2_statfs,
	.vfs_sync = hammer2_sync,
	.vfs_vget = hammer2_vget,
	.vfs_fhtovp = hammer2_fhtovp,
	.vfs_vptofh = hammer2_vptofh,
	.vfs_init = hammer2_init,
	.vfs_sysctl = hammer2_sysctl,
	.vfs_checkexp = hammer2_check_export,
};
