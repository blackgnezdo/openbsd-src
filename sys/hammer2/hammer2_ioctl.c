/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2022-2023 Tomohiro Kusumi <tkusumi@netbsd.org>
 * Copyright (c) 2011-2022 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@dragonflybsd.org>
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
#include "hammer2_ioctl.h"
#include "hammer2_mount.h"

/* Reject modifying ioctls on a read-only mount. */
static int
hammer2_is_rdonly(const struct mount *mp)
{
	if (mp->mnt_flag & MNT_RDONLY) {
		hprintf("read-only mounted\n");
		return (1);
	}

	return (0);
}

/*
 * Retrieve ondisk version.
 */
static int
hammer2_ioctl_version_get(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_version_t *v = data;
	hammer2_dev_t *hmp = ip->pmp->pfs_hmps[0];

	if (hmp == NULL)
		return (EINVAL);

	if (hmp)
		v->version = hmp->voldata.version;
	else
		v->version = -1;

	return (0);
}

/*
 * Used to scan and retrieve PFS information.  PFS's are directories under
 * the super-root.
 *
 * To scan PFSs pass name_key=0.  The function will scan for the next
 * PFS and set all fields, as well as set name_next to the next key.
 * When no PFSs remain, name_next is set to (hammer2_key_t)-1.
 *
 * To retrieve a particular PFS by key, specify the key but note that
 * the ioctl will return the lowest key >= specified_key, so the caller
 * must verify the key.
 *
 * To retrieve the PFS associated with the file descriptor, pass
 * name_key set to (hammer2_key_t)-1.
 */
static int
hammer2_ioctl_pfs_get(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_pfs_t *pfs = data;
	hammer2_dev_t *hmp = ip->pmp->pfs_hmps[0];
	const hammer2_inode_data_t *ripdata;
	hammer2_chain_t *chain, *parent;
	hammer2_key_t key_next, save_key;
	int error = 0;

	if (hmp == NULL)
		return (EINVAL);

	save_key = pfs->name_key;

	if (save_key == (hammer2_key_t)-1) {
		hammer2_inode_lock(ip->pmp->iroot, 0);
		parent = NULL;
		chain = hammer2_inode_chain(ip->pmp->iroot, 0,
		    HAMMER2_RESOLVE_ALWAYS | HAMMER2_RESOLVE_SHARED);
	} else {
		hammer2_inode_lock(hmp->spmp->iroot, 0);
		parent = hammer2_inode_chain(hmp->spmp->iroot, 0,
		    HAMMER2_RESOLVE_ALWAYS | HAMMER2_RESOLVE_SHARED);
		chain = hammer2_chain_lookup(&parent, &key_next, pfs->name_key,
		    HAMMER2_KEY_MAX, &error, HAMMER2_LOOKUP_SHARED);
	}

	/* Locate next PFS. */
	while (chain) {
		if (chain->error) {
			error |= chain->error;
			break;
		}
		if (chain->bref.type == HAMMER2_BREF_TYPE_INODE)
			break;
		if (parent == NULL) {
			hammer2_chain_unlock(chain);
			hammer2_chain_drop(chain);
			chain = NULL;
			break;
		}
		chain = hammer2_chain_next(&parent, chain, &key_next,
		    HAMMER2_KEY_MAX, &error, HAMMER2_LOOKUP_SHARED);
	}
	error = hammer2_error_to_errno(error);

	/* Load the data being returned by the ioctl. */
	if (chain && chain->error == 0) {
		ripdata = &chain->data->ipdata;
		pfs->name_key = ripdata->meta.name_key;
		pfs->pfs_type = ripdata->meta.pfs_type;
		pfs->pfs_subtype = ripdata->meta.pfs_subtype;
		pfs->pfs_clid = ripdata->meta.pfs_clid;
		pfs->pfs_fsid = ripdata->meta.pfs_fsid;
		KKASSERT(ripdata->meta.name_len < sizeof(pfs->name));
		bcopy(ripdata->filename, pfs->name, ripdata->meta.name_len);
		pfs->name[ripdata->meta.name_len] = 0;
		ripdata = NULL; /* safety */

		/*
		 * Calculate name_next, if any.  We are only accessing
		 * chain->bref so we can ignore chain->error (if the key
		 * is used later it will error then).
		 */
		if (parent == NULL) {
			pfs->name_next = (hammer2_key_t)-1;
		} else {
			chain = hammer2_chain_next(&parent, chain, &key_next,
			    HAMMER2_KEY_MAX, &error, HAMMER2_LOOKUP_SHARED);
			if (chain)
				pfs->name_next = chain->bref.key;
			else
				pfs->name_next = (hammer2_key_t)-1;
		}
	} else {
		pfs->name_next = (hammer2_key_t)-1;
		if (error == 0)
			error = ENOENT;
	}

	if (chain) {
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	}
	if (parent) {
		hammer2_chain_unlock(parent);
		hammer2_chain_drop(parent);
	}

	if (save_key == (hammer2_key_t)-1)
		hammer2_inode_unlock(ip->pmp->iroot);
	else
		hammer2_inode_unlock(hmp->spmp->iroot);

	return (error);
}

static void
_uuidgen(struct uuid *u)
{
	arc4random_buf(u, sizeof(*u));

	u->clock_seq_hi_and_reserved &= ~(1 << 6);
	u->clock_seq_hi_and_reserved |= (1 << 7);

	u->time_hi_and_version &= ~(1 << 12);
	u->time_hi_and_version &= ~(1 << 13);
	u->time_hi_and_version |= (1 << 14);
	u->time_hi_and_version &= ~(1 << 15);
}

/*
 * Find a specific PFS by name. The caller holds the super-root inode
 * locked across the label scan.
 */
static int
hammer2_pfs_lookup(hammer2_dev_t *hmp, hammer2_ioc_pfs_t *pfs)
{
	const hammer2_inode_data_t *ripdata;
	hammer2_chain_t *chain, *parent;
	hammer2_key_t key_next, lhc;
	size_t len;
	int error;

	parent = hammer2_inode_chain(hmp->spmp->iroot, 0,
	    HAMMER2_RESOLVE_ALWAYS | HAMMER2_RESOLVE_SHARED);
	if (parent == NULL)
		return (EIO);
	len = strlen(pfs->name);
	lhc = hammer2_dirhash(pfs->name, len);
	chain = hammer2_chain_lookup(&parent, &key_next, lhc,
	    lhc + HAMMER2_DIRHASH_LOMASK, &error, HAMMER2_LOOKUP_SHARED);
	while (chain) {
		error |= chain->error;
		if (error)
			break;
		if (chain->bref.type != HAMMER2_BREF_TYPE_INODE) {
			error = HAMMER2_ERROR_BADBREF;
			break;
		}
		if (hammer2_chain_dirent_test(chain, pfs->name, len))
			break;
		chain = hammer2_chain_next(&parent, chain, &key_next,
		    lhc + HAMMER2_DIRHASH_LOMASK, &error,
		    HAMMER2_LOOKUP_SHARED);
	}
	if (error == 0 && chain != NULL) {
		/* Load the data being returned by the ioctl. */
		ripdata = &chain->data->ipdata;
		pfs->name_key = ripdata->meta.name_key;
		pfs->pfs_type = ripdata->meta.pfs_type;
		pfs->pfs_subtype = ripdata->meta.pfs_subtype;
		pfs->pfs_clid = ripdata->meta.pfs_clid;
		pfs->pfs_fsid = ripdata->meta.pfs_fsid;
	} else if (error == 0)
		error = HAMMER2_ERROR_ENOENT;
	hammer2_chain_lookup_done(chain);
	hammer2_chain_lookup_done(parent);
	return (hammer2_error_to_errno(error));
}

static int
hammer2_ioctl_pfs_lookup(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_pfs_t *pfs = data;
	hammer2_dev_t *hmp = ip->pmp->pfs_hmps[0];
	int error;

	if (hmp == NULL)
		return (EINVAL);
	pfs->name[sizeof(pfs->name) - 1] = 0;
	hammer2_inode_lock(hmp->spmp->iroot, HAMMER2_RESOLVE_SHARED);
	error = hammer2_pfs_lookup(hmp, pfs);
	hammer2_inode_unlock(hmp->spmp->iroot);
	return (error);
}

/*
 * The super-root flush transaction excludes other volume commits.
 * Keep the new chain resident until its block reference is installed.
 */
static int
hammer2_pfs_insert(hammer2_inode_t *nip, hammer2_pfs_t *source)
{
	hammer2_pfs_t *spmp = nip->pmp;
	hammer2_dev_t *hmp = spmp->spmp_hmp;
	hammer2_chain_t *parent, *chain, *child;
	hammer2_key_t key = nip->meta.name_key, next;
	hammer2_tid_t mtid;
	int error, error2;

	parent = hammer2_inode_chain(spmp->iroot, 0, HAMMER2_RESOLVE_ALWAYS);
	if (parent == NULL)
		return (EIO);
	chain = hammer2_chain_lookup(&parent, &next, key, key, &error, 0);
	if (chain || error) {
		if (chain)
			error |= chain->error;
		hammer2_chain_lookup_done(chain);
		hammer2_chain_lookup_done(parent);
		return (error ? hammer2_error_to_errno(error) : EEXIST);
	}

	chain = hammer2_inode_chain(nip, 0, HAMMER2_RESOLVE_ALWAYS);
	if (chain == NULL) {
		hammer2_chain_lookup_done(parent);
		return (EIO);
	}
	mtid = hammer2_trans_sub(spmp);
	error = chain->error;
	if (error == 0)
		error = hammer2_chain_modify(chain, mtid, 0, 0);
	if (!error && source) {
		/*
		 * Copy the flushed block reference array and its statistics
		 * together. The snapshot shares the blocks on disk but has
		 * its own root chain.
		 */
		hammer2_spin_ex(&source->blockset_spin);
		chain->data->ipdata.u.blockset = source->pfs_iroot_blocksets[0];
		chain->bref.embed.stats = source->pfs_iroot_brefs[0].embed.stats;
		hammer2_spin_unex(&source->blockset_spin);
		if (chain->bref.modify_tid < nip->meta.pfs_lsnap_tid)
			chain->bref.modify_tid = nip->meta.pfs_lsnap_tid;
	}
	if (error == 0) {
		atomic_set_int(&chain->flags, HAMMER2_CHAIN_PFSBOUNDARY);
		child = chain;
		error = hammer2_chain_create(&parent, &child, NULL, spmp,
		    HAMMER2_METH_DEFAULT, key, 0, HAMMER2_BREF_TYPE_INODE,
		    HAMMER2_INODE_BYTES, mtid, 0, HAMMER2_INSERT_PFSROOT);
	}
	hammer2_chain_lookup_done(parent);
	if (error) {
		hammer2_chain_lookup_done(chain);
		return (hammer2_error_to_errno(error));
	}

	hammer2_chain_ref_hold(chain);
	hammer2_chain_unlock(chain);
	error = hammer2_inode_chain_flush(nip,
	    HAMMER2_XOP_INODE_STOP | HAMMER2_XOP_FSSYNC);
	error = hammer2_error_to_errno(error);
	if (!error)
		error = hammer2_pfs_error(spmp);
	/*
	 * We still have a reference on the chain. Relock it and
	 * associate it with the new PFS if the flush succeeded.
	 */
	hammer2_chain_lock(chain, HAMMER2_RESOLVE_ALWAYS);
	hammer2_chain_drop_unhold(chain);
	if (error == 0) {
		hammer2_pfsalloc(chain, &chain->data->ipdata,
		    (hmp->hflags & HMNT2_LOCAL) ? hmp : NULL);
	} else {
		parent = hammer2_chain_getparent(chain, HAMMER2_RESOLVE_ALWAYS);
		error2 = parent->error;
		if (error2 == 0)
			error2 = hammer2_chain_delete(parent, chain, mtid,
			    HAMMER2_DELETE_PERMANENT);
		hammer2_chain_lookup_done(parent);
		if (error2)
			hammer2_pfs_record_error(spmp,
			    hammer2_error_to_errno(error2));
	}
	hammer2_chain_lookup_done(chain);
	return (error);
}

/*
 * Create a new PFS under the super-root. A snapshot and an empty PFS
 * share the same label space. Fill in the new PFS before linking its
 * inode into the super-root.
 */
static int
hammer2_pfs_create(hammer2_dev_t *hmp, hammer2_ioc_pfs_t *pfs,
    hammer2_pfs_t *source, hammer2_tid_t mtid)
{
	hammer2_pfs_t *spmp = hmp->spmp, *pmp;
	hammer2_inode_t *nip;
	int error;

	hammer2_trans_init(spmp, HAMMER2_TRANS_ISFLUSH);
	hammer2_inode_lock(spmp->iroot, 0);
	error = hammer2_pfs_error(spmp);
	if (error)
		goto done;
	error = hammer2_pfs_lookup(hmp, pfs);
	if (!error)
		error = EEXIST;
	if (error != ENOENT)
		goto done;

	/* Each cluster on this port contains one PFS. */
	if (!(hmp->hflags & HMNT2_LOCAL)) {
		TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
			if (pmp->force_local == NULL &&
			    bcmp(&pmp->pfs_clid, &pfs->pfs_clid,
			    sizeof(pfs->pfs_clid)) == 0) {
				error = EEXIST;
				goto done;
			}
		}
	}

	nip = hammer2_inode_create_pfs(spmp, pfs->name, strlen(pfs->name),
	    &error);
	if (nip == NULL) {
		error = error ? hammer2_error_to_errno(error) : EIO;
		goto done;
	}
	atomic_set_int(&nip->flags, HAMMER2_INODE_NOSIDEQ);
	hammer2_inode_modify(nip);
	nip->meta.pfs_type = pfs->pfs_type;
	nip->meta.pfs_subtype = pfs->pfs_subtype;
	nip->meta.pfs_clid = pfs->pfs_clid;
	nip->meta.pfs_fsid = pfs->pfs_fsid;
	nip->meta.op_flags |= HAMMER2_OPFLAG_PFSROOT;
	if (source) {
		mtx_enter(&source->tid_mtx);
		nip->meta.pfs_inum = source->inode_tid + 1;
		mtx_leave(&source->tid_mtx);
		/*
		 * Set pfs_lsnap_tid in the snapshot as well as in the
		 * source. Even with checksums disabled, modifying shared
		 * data must force a copy-on-write.
		 */
		nip->meta.pfs_lsnap_tid = mtid;
	} else {
		/*
		 * Set the default compression and checksum algorithms.
		 * These can be changed later.
		 */
		nip->meta.comp_algo = HAMMER2_ENC_ALGO(HAMMER2_COMP_DEFAULT);
		nip->meta.check_algo = HAMMER2_ENC_ALGO(HAMMER2_CHECK_DEFAULT);
		/*
		 * Do not compress files in the boot PFS. The boot loader
		 * must be able to read them without decompressing them.
		 */
		if (strcmp(pfs->name, "boot") == 0 ||
		    strcmp(pfs->name, "BOOT") == 0)
			nip->meta.comp_algo =
			    HAMMER2_ENC_ALGO(HAMMER2_COMP_AUTOZERO);
	}

	error = hammer2_error_to_errno(hammer2_inode_chain_sync(nip));
	if (error == 0)
		error = hammer2_pfs_insert(nip, source);
	hammer2_inode_unlock(nip);
done:
	hammer2_inode_unlock(spmp->iroot);
	hammer2_trans_done(spmp, HAMMER2_TRANS_ISFLUSH | HAMMER2_TRANS_SIDEQ);
	return (error);
}

static int
hammer2_ioctl_pfs_create(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_pfs_t *pfs = data;
	hammer2_dev_t *hmp = ip->pmp->pfs_hmps[0];
	int error;

	if (hmp == NULL || pfs->name[0] == 0)
		return (EINVAL);
	pfs->name[sizeof(pfs->name) - 1] = 0;
	if (hammer2_is_rdonly(ip->pmp->mp))
		return (EROFS);
	if (pfs->pfs_type != HAMMER2_PFSTYPE_MASTER)
		return (EOPNOTSUPP);
	error = hammer2_pfs_create(hmp, pfs, NULL, 0);
	if (error == 0)
		error = hammer2_pfs_commit(ip->pmp);
	return (error);
}

/*
 * Destroy an existing PFS under the super-root.
 */
static int
hammer2_ioctl_pfs_delete(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_pfs_t *pfs = data;
	hammer2_dev_t *hmp;
	hammer2_pfs_t *spmp, *pmp;
	hammer2_xop_unlink_t *xop;
	hammer2_inode_t *dip;
	int error, i;

	/*
	 * The PFS should be probed, so we should be able to
	 * locate it.  We only delete the PFS from the
	 * specific H2 block device (hmp), not all of
	 * them.  We must remove the PFS from the cluster
	 * before we can destroy it.
	 */
	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	if (pfs->name[0] == 0)
		return (EINVAL);
	pfs->name[sizeof(pfs->name) - 1] = 0;

	if (hammer2_is_rdonly(ip->pmp->mp))
		return (EROFS);

	TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
		for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
			if (pmp->pfs_hmps[i] != hmp)
				continue;
			if (pmp->pfs_names[i] &&
			    strcmp(pmp->pfs_names[i], pfs->name) == 0)
				break;
		}
		if (i != HAMMER2_MAXCLUSTER)
			break;
	}

	if (pmp == NULL)
		return (ENOENT);
	if (pmp->mp)
		return (EBUSY);

	/*
	 * Ok, we found the pmp and we have the index.  Permanently remove
	 * the PFS from the cluster.
	 */
	debug_hprintf("FOUND PFS %s CLINDEX %d\n", pfs->name, i);
	hammer2_pfsdealloc(pmp, i, 1);

	/*
	 * Now destroy the PFS under its device using the per-device
	 * super-root.
	 */
	spmp = hmp->spmp;
	dip = spmp->iroot;
	hammer2_trans_init(spmp, 0);
	hammer2_inode_lock(dip, 0);

	xop = hammer2_xop_alloc(dip, HAMMER2_XOP_MODIFYING);
	hammer2_xop_setname(&xop->head, pfs->name, strlen(pfs->name));
	xop->isdir = 2;
	xop->dopermanent = H2DOPERM_PERMANENT | H2DOPERM_FORCE;
	hammer2_xop_start(&xop->head, &hammer2_unlink_desc);
	error = hammer2_xop_collect(&xop->head, 0);
	error = hammer2_error_to_errno(error);
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);

	hammer2_inode_unlock(dip);
	hammer2_trans_done(spmp, HAMMER2_TRANS_SIDEQ);

	return (error);
}

static int
hammer2_ioctl_pfs_snapshot(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_pfs_t *pfs = data;
	hammer2_pfs_t *pmp = ip->pmp;
	hammer2_dev_t *hmp = pmp->pfs_hmps[0];
	hammer2_tid_t mtid;
	int error;

	if (hmp == NULL || pfs->name[0] == 0)
		return (EINVAL);
	pfs->name[sizeof(pfs->name) - 1] = 0;
	if (hammer2_is_rdonly(pmp->mp))
		return (EROFS);
	error = hammer2_pfs_error(pmp);
	if (error)
		return (error);

	ip = pmp->iroot;
	hammer2_lk_ex(&hmp->bulklk);
	/*
	 * NOSYNC is for testing file system consistency. It skips the
	 * source sync and the final commit. In either case create the
	 * snapshot in a flush transaction.
	 *
	 * Force copy-on-write while the source is being flushed. The
	 * saved root can include writes that race the start of the sync.
	 * Keep this conservative limit on disk until the next commit.
	 */
	if (!(pfs->pfs_flags & HAMMER2_PFSFLAGS_NOSYNC)) {
		hammer2_trans_init(pmp, 0);
		hammer2_inode_lock(ip, 0);
		hammer2_inode_modify(ip);
		mtx_enter(&pmp->tid_mtx);
		ip->meta.pfs_lsnap_tid = (hammer2_tid_t)-1;
		mtx_leave(&pmp->tid_mtx);
		hammer2_inode_unlock(ip);
		hammer2_trans_done(pmp, HAMMER2_TRANS_SIDEQ);
		error = hammer2_sync(pmp->mp, MNT_WAIT, 0, NULL, NULL);
	}
	hammer2_trans_init(pmp, HAMMER2_TRANS_ISFLUSH);
	hammer2_inode_lock(ip, 0);
	hammer2_inode_modify(ip);
	mtid = hammer2_trans_sub(pmp);
	mtx_enter(&pmp->tid_mtx);
	ip->meta.pfs_lsnap_tid = mtid;
	mtx_leave(&pmp->tid_mtx);
	hammer2_inode_unlock(ip);

	if (error == 0) {
		/*
		 * Create the snapshot under the super-root. Give it a
		 * unique file system ID and a separate cluster ID.
		 */
		pfs->pfs_type = HAMMER2_PFSTYPE_MASTER;
		pfs->pfs_subtype = HAMMER2_PFSSUBTYPE_SNAPSHOT;
		_uuidgen(&pfs->pfs_fsid);
		_uuidgen(&pfs->pfs_clid);
		error = hammer2_pfs_create(hmp, pfs, pmp, mtid);
	}
	hammer2_trans_done(pmp, HAMMER2_TRANS_ISFLUSH | HAMMER2_TRANS_SIDEQ);
	if (error == 0 && !(pfs->pfs_flags & HAMMER2_PFSFLAGS_NOSYNC))
		error = hammer2_pfs_commit(pmp);
	hammer2_lk_unlock(&hmp->bulklk);
	return (error);
}

/*
 * Retrieve the raw inode structure, non-inclusive of node-specific data.
 */
static int
hammer2_ioctl_inode_get(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_inode_t *ino = data;

	hammer2_inode_lock(ip, HAMMER2_RESOLVE_SHARED);

	ino->data_count = hammer2_inode_data_count(ip);
	ino->inode_count = hammer2_inode_inode_count(ip);
	bzero(&ino->ip_data, sizeof(ino->ip_data));
	ino->ip_data.meta = ip->meta;

	hammer2_inode_unlock(ip);

	return (0);
}

/*
 * Set various parameters in an inode which cannot be set through
 * normal filesystem VNOPS.
 */
static int
hammer2_ioctl_inode_set(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_inode_t *ino = data;

	if (hammer2_is_rdonly(ip->pmp->mp))
		return (EROFS);

	hammer2_trans_init(ip->pmp, 0);
	hammer2_inode_lock(ip, 0);

	if ((ino->flags & HAMMER2IOC_INODE_FLAG_CHECK) &&
	    ip->meta.check_algo != ino->ip_data.meta.check_algo) {
		hammer2_inode_modify(ip);
		WRITE_ONCE(ip->meta.check_algo, ino->ip_data.meta.check_algo);
	}
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_COMP) &&
	    ip->meta.comp_algo != ino->ip_data.meta.comp_algo) {
		hammer2_inode_modify(ip);
		WRITE_ONCE(ip->meta.comp_algo, ino->ip_data.meta.comp_algo);
	}

	/* Ignore these flags for now... */
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_IQUOTA) &&
	    ip->meta.inode_quota != ino->ip_data.meta.inode_quota) {
		hammer2_inode_modify(ip);
		ip->meta.inode_quota = ino->ip_data.meta.inode_quota;
	}
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_DQUOTA) &&
	    ip->meta.data_quota != ino->ip_data.meta.data_quota) {
		hammer2_inode_modify(ip);
		ip->meta.data_quota = ino->ip_data.meta.data_quota;
	}
	if ((ino->flags & HAMMER2IOC_INODE_FLAG_COPIES) &&
	    ip->meta.ncopies != ino->ip_data.meta.ncopies) {
		hammer2_inode_modify(ip);
		ip->meta.ncopies = ino->ip_data.meta.ncopies;
	}

	hammer2_inode_unlock(ip);
	hammer2_trans_done(ip->pmp, HAMMER2_TRANS_SIDEQ);

	return (0);
}

/*
 * Recursively dump chains of a given inode.
 */
static int
hammer2_ioctl_debug_dump(hammer2_inode_t *ip, unsigned int flags __unused)
{
#ifdef HAMMER2_INVARIANTS
	hammer2_chain_t *chain;
	int i;

	for (i = 0; i < ip->cluster.nchains; ++i) {
		chain = ip->cluster.array[i].chain;
		if (chain) {
			hprintf("cluster #%d\n", i);
			hammer2_dump_chain(chain, 0, 0, -1, 'i');
		}
	}

	return (0);
#else
	return (EOPNOTSUPP);
#endif
}

/*
 * Turn on or off emergency mode on a filesystem.
 */
static int
hammer2_ioctl_emerg_mode(hammer2_inode_t *ip, u_int mode)
{
	hammer2_pfs_t *pmp = ip->pmp;
	hammer2_dev_t *hmp;
	int i;

	if (mode) {
		hprintf("WARNING: Emergency mode enabled\n");
		atomic_set_int(&pmp->flags, HAMMER2_PMPF_EMERG);
	} else {
		hprintf("WARNING: Emergency mode disabled\n");
		atomic_clear_int(&pmp->flags, HAMMER2_PMPF_EMERG);
	}

	for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
		hmp = pmp->pfs_hmps[i];
		if (hmp == NULL)
			continue;
		if (mode)
			atomic_set_int(&hmp->hflags, HMNT2_EMERG);
		else
			atomic_clear_int(&hmp->hflags, HMNT2_EMERG);
	}

	return (0);
}

/*
 * Do a bulkfree scan on media related to the PFS.  This routine will
 * flush all PFSs associated with the media before doing the bulkfree
 * scan.
 *
 * This version can only run on non-clustered media.  A new ioctl or a
 * temporary mount of @LOCAL will be needed to run on clustered media.
 */
static int
hammer2_ioctl_bulkfree_scan(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_bulkfree_t *bfi = data;
	hammer2_dev_t *hmp;
	hammer2_pfs_t *pmp;
	hammer2_chain_t *vchain;
	int error = 0, didsnap, etmp, i;

	ip = ip->pmp->iroot;

	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);
	if (bfi == NULL)
		return (EINVAL);

	if (hammer2_is_rdonly(ip->pmp->mp))
		return (EROFS);

	/*
	 * Bulkfree has to be serialized to guarantee at least one sync
	 * inbetween bulkfrees.
	 */
	hammer2_lk_ex(&hmp->bflk);

	/* Sync all mounts related to the media. */
	hammer2_lk_ex(&hammer2_mntlk);
	TAILQ_FOREACH(pmp, &hammer2_pfslist, mntentry) {
		for (i = 0; i < HAMMER2_MAXCLUSTER; ++i) {
			if (pmp->pfs_hmps[i] != hmp)
				continue;
			etmp = hammer2_vfs_sync_pmp(pmp, MNT_WAIT);
			if (etmp && (error == 0 || error == ENOSPC))
				error = etmp;
			break;
		}
	}
	hammer2_lk_unlock(&hammer2_mntlk);

	if (error && error != ENOSPC)
		goto failed;

	/*
	 * If we have an ENOSPC error we have to bulkfree on the live
	 * topology.  Otherwise we can bulkfree on a snapshot.
	 */
	if (error) {
		hprintf("WARNING: bulkfree forced to use live topology due to "
		    "ENOSPC\n");
		vchain = &hmp->vchain;
		hammer2_chain_ref(vchain);
		didsnap = 0;
	} else {
		vchain = hammer2_chain_bulksnap(hmp);
		didsnap = 1;
	}

	/*
	 * Normal bulkfree operations do not require a transaction because
	 * they operate on a snapshot, and so can run concurrently with
	 * any operation except another bulkfree.
	 *
	 * If we are running bulkfree on the live topology we have to be
	 * in a FLUSH transaction.
	 */
	if (didsnap == 0)
		hammer2_trans_init(hmp->spmp, HAMMER2_TRANS_ISFLUSH);
	error = hammer2_bulkfree_pass(hmp, vchain, bfi);
	if (didsnap) {
		hammer2_chain_bulkdrop(vchain);
	} else {
		hammer2_chain_drop(vchain);
		hammer2_trans_done(hmp->spmp, HAMMER2_TRANS_ISFLUSH |
		    HAMMER2_TRANS_SIDEQ);
	}
	error = hammer2_error_to_errno(error);

failed:
	hammer2_lk_unlock(&hmp->bflk);
	return (error);
}

/*
 * Unconditionally delete meta-data in a hammer2 filesystem.
 */
static int
hammer2_ioctl_destroy(hammer2_inode_t *ip, void *data)
{
#ifdef HAMMER2_INVARIANTS
	hammer2_ioc_destroy_t *iocd = data;
	hammer2_pfs_t *pmp = ip->pmp;
	int error;

	if (pmp->rdonly)
		return (EROFS);
	if (hammer2_is_rdonly(ip->pmp->mp))
		return (EROFS);

	switch (iocd->cmd) {
	case HAMMER2_DELETE_FILE:
		/*
		 * Destroy a bad directory entry by name.  Caller must
		 * pass the directory as fd.
		 */
		{
		hammer2_xop_unlink_t *xop;

		if (iocd->path[sizeof(iocd->path)-1]) {
			error = EINVAL;
			break;
		}
		if (ip->meta.type != HAMMER2_OBJTYPE_DIRECTORY) {
			error = EINVAL;
			break;
		}
		hammer2_trans_init(pmp, 0);
		hammer2_inode_lock(ip, 0);

		xop = hammer2_xop_alloc(ip, HAMMER2_XOP_MODIFYING);
		hammer2_xop_setname(&xop->head, iocd->path, strlen(iocd->path));
		xop->isdir = -1;
		xop->dopermanent =
		    H2DOPERM_PERMANENT | H2DOPERM_FORCE | H2DOPERM_IGNINO;
		hammer2_xop_start(&xop->head, &hammer2_unlink_desc);
		error = hammer2_xop_collect(&xop->head, 0);
		error = hammer2_error_to_errno(error);
		hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);

		hammer2_inode_unlock(ip);
		hammer2_trans_done(pmp, HAMMER2_TRANS_SIDEQ);
		}
		break;
	case HAMMER2_DELETE_INUM:
		/* Destroy a bad inode by inode number. */
		{
		hammer2_xop_lookup_t *xop;

		if (iocd->inum < 1) {
			error = EINVAL;
			break;
		}
		hammer2_trans_init(pmp, 0);

		xop = hammer2_xop_alloc(pmp->iroot, HAMMER2_XOP_MODIFYING);
		xop->lhc = iocd->inum;
		hammer2_xop_start(&xop->head, &hammer2_delete_desc);
		error = hammer2_xop_collect(&xop->head, 0);
		error = hammer2_error_to_errno(error);
		hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);

		hammer2_trans_done(pmp, HAMMER2_TRANS_SIDEQ);
		}
		break;
	default:
		error = EINVAL;
		break;
	}

	return (error);
#else
	return (EOPNOTSUPP);
#endif
}

/*
 * Grow a filesystem into its partition size.
 */
static int
hammer2_ioctl_growfs(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_growfs_t *grow = data;
	hammer2_dev_t *hmp;
	hammer2_off_t size, delta;
	hammer2_tid_t mtid;
	int i, error;

	grow->modified = 0;
	hmp = ip->pmp->pfs_hmps[0];
	if (hmp == NULL)
		return (EINVAL);

	if (hammer2_is_rdonly(ip->pmp->mp))
		return (EROFS);
	error = hammer2_pfs_error(ip->pmp);
	if (error)
		return (error);

	if (hmp->nvolumes > 1) {
		hprintf("growfs currently unsupported with multiple volumes\n");
		return (EOPNOTSUPP);
	}
	KKASSERT(hmp->total_size == hmp->voldata.volu_size);

	/* Limit growth to the size of the selected partition. */
	error = hammer2_partition_size(hmp->devvp, &size);
	if (error) {
		hprintf("failed to get partition size\n");
		return (error);
	}
	hprintf("growfs partition-auto to %016llx\n", (long long)size);

	/* Expand to devvp size unless specified. */
	if (grow->size == 0) {
		grow->size = size;
	} else if (grow->size > size) {
		hprintf("growfs size %016llx exceeds device size %016llx\n",
		    (long long)grow->size, (long long)size);
		return (EINVAL);
	}

	/*
	 * This is typically ~8MB alignment to avoid edge cases accessing
	 * reserved blocks at the base of each 2GB zone.
	 */
	grow->size &= ~HAMMER2_VOLUME_ALIGNMASK64;

	/* Maximum allowed size is 2^63. */
	if (grow->size > 0x7FFFFFFFFFFFFFFFLU) {
		hprintf("growfs failure, limit is 2^63 - 1 bytes\n");
		return (EINVAL);
	}

	/* We can't shrink a filesystem. */
	if (grow->size < hmp->voldata.volu_size) {
		hprintf("growfs failure, would shrink from %016llx to %016llx\n",
		    (long long)hmp->voldata.volu_size, (long long)grow->size);
		return (EINVAL);
	}

	delta = grow->size - hmp->voldata.volu_size;
	if (delta == 0) {
		hprintf("growfs - size did not change\n");
		return (0);
	}

	/*
	 * Clear any new volume header backups that we extend into.
	 * Skip volume headers that are already part of the file system.
	 * Serialize use of the header pages with volume commits.
	 */
	hammer2_trans_init(hmp->spmp, HAMMER2_TRANS_ISFLUSH);
	for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
		if (i * HAMMER2_ZONE_BYTES64 < hmp->voldata.volu_size)
			continue;
		if (i * HAMMER2_ZONE_BYTES64 >= grow->size)
			break;
		hprintf("growfs - clear volhdr %d\n", i);
		error = hammer2_write_volume_header(hmp, i, NULL);
		if (error) {
			hammer2_trans_done(hmp->spmp, HAMMER2_TRANS_ISFLUSH);
			hprintf("I/O error %d\n", error);
			return (error);
		}
	}

	mtid = hammer2_trans_sub(hmp->spmp);

	hprintf("growfs - expand by %016llx to %016llx mtid %016llx\n",
	    (long long)delta, (long long)grow->size, (long long)mtid);

	hammer2_voldata_lock(hmp);
	hammer2_voldata_modify(hmp);

	/*
	 * NOTE: Just adjusting total_size for a single-volume filesystem
	 *	 or for the last volume in a multi-volume filesystem, is
	 *	 fine.  But we can't grow any other partition in a multi-volume
	 *	 filesystem.  For now we just punt (at the top) on any
	 *	 multi-volume filesystem.
	 */
	hmp->voldata.volu_size = grow->size;
	/*
	 * Only version 2 (multi-volume) filesystems keep total_size in the
	 * volume header.  On older ones it must stay 0, or the next mount
	 * refuses the filesystem (hammer2_verify_volumes_1()).
	 */
	if (hmp->voldata.version >= HAMMER2_VOL_VERSION_MULTI_VOLUMES)
		hmp->voldata.total_size += delta;
	hmp->voldata.allocator_size += delta;
	hmp->voldata.allocator_free += delta;
	/* Map the new range before the freemap can allocate from it. */
	WRITE_ONCE(hmp->volumes[0].size, hmp->volumes[0].size + delta);
	membar_producer();
	WRITE_ONCE(hmp->total_size, hmp->total_size + delta);

	hammer2_voldata_unlock(hmp);

	hammer2_trans_done(hmp->spmp,
	    HAMMER2_TRANS_ISFLUSH | HAMMER2_TRANS_SIDEQ);
	grow->modified = 1;

	/*
	 * Flush the mess right here and now.  We could just let the
	 * filesystem syncer do it, but this was a sensitive operation
	 * so don't take any chances.
	 */
	return (hammer2_sync(ip->pmp->mp, MNT_WAIT, 0, NULL, NULL));
}

/*
 * Get a list of volumes.
 */
static int
hammer2_ioctl_volume_list(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_volume_list_t *vollist = data;
	hammer2_ioc_volume_t entry;
	hammer2_volume_t *vol;
	hammer2_dev_t *hmp = ip->pmp->pfs_hmps[0];
	int i, error = 0, cnt = 0;

	if (hmp == NULL)
		return (EINVAL);

	for (i = 0; i < hmp->nvolumes; ++i) {
		if (cnt >= vollist->nvolumes)
			break;
		vol = &hmp->volumes[i];
		bzero(&entry, sizeof(entry));
		/* Copy hammer2_volume_t fields. */
		entry.id = vol->id;
		bcopy(vol->dev->path, entry.path, sizeof(entry.path));
		entry.offset = vol->offset;
		entry.size = READ_ONCE(vol->size);
		error = copyout(&entry, &vollist->volumes[cnt], sizeof(entry));
		if (error)
			return (error);
		cnt++;
	}
	vollist->nvolumes = cnt;
	vollist->version = hmp->voldata.version;
	bcopy(ip->pmp->pfs_names[0], vollist->pfs_name,
	    sizeof(vollist->pfs_name));

	return (error);
}

/*
 * Get a list of volumes (version 2).
 */
static int
hammer2_ioctl_volume_list2(hammer2_inode_t *ip, void *data)
{
	hammer2_ioc_volume_list2_t *vollist = data;
	hammer2_ioc_volume2_t *entry;
	hammer2_volume_t *vol;
	hammer2_dev_t *hmp = ip->pmp->pfs_hmps[0];
	int i, error = 0, cnt = 0;

	if (hmp == NULL)
		return (EINVAL);

	for (i = 0; i < hmp->nvolumes; ++i) {
		if (cnt >= vollist->nvolumes)
			break;
		vol = &hmp->volumes[i];
		entry = &vollist->volumes[cnt];
		/* Copy hammer2_volume_t fields. */
		entry->id = vol->id;
		bcopy(vol->dev->path, entry->path, sizeof(entry->path));
		entry->offset = vol->offset;
		entry->size = READ_ONCE(vol->size);
		cnt++;
	}
	vollist->nvolumes = cnt;
	vollist->version = hmp->voldata.version;
	bcopy(ip->pmp->pfs_names[0], vollist->pfs_name,
	    sizeof(vollist->pfs_name));

	return (error);
}

int
hammer2_ioctl_impl(struct vnode *vp, unsigned long com, void *data,
    int fflag, struct ucred *cred)
{
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_dev_t *hmp;
	int error;

	switch (com) {
	case HAMMER2IOC_VERSION_GET:
		error = hammer2_ioctl_version_get(ip, data);
		break;
	case HAMMER2IOC_PFS_GET:
		error = hammer2_ioctl_pfs_get(ip, data);
		break;
	case HAMMER2IOC_PFS_LOOKUP:
		error = hammer2_ioctl_pfs_lookup(ip, data);
		break;
	case HAMMER2IOC_PFS_CREATE:
		hammer2_lk_ex(&hammer2_mntlk);
		error = hammer2_ioctl_pfs_create(ip, data);
		hammer2_lk_unlock(&hammer2_mntlk);
		break;
	case HAMMER2IOC_PFS_DELETE:
		hammer2_lk_ex(&hammer2_mntlk);
		error = hammer2_ioctl_pfs_delete(ip, data);
		hammer2_lk_unlock(&hammer2_mntlk);
		break;
	case HAMMER2IOC_PFS_SNAPSHOT:
		hammer2_lk_ex(&hammer2_mntlk);
		error = hammer2_ioctl_pfs_snapshot(ip, data);
		hammer2_lk_unlock(&hammer2_mntlk);
		break;
	case HAMMER2IOC_INODE_GET:
		error = hammer2_ioctl_inode_get(ip, data);
		break;
	case HAMMER2IOC_INODE_SET:
		error = hammer2_ioctl_inode_set(ip, data);
		break;
	case HAMMER2IOC_DEBUG_DUMP:
		error = hammer2_ioctl_debug_dump(ip, *(unsigned int *)data);
		break;
	case HAMMER2IOC_EMERG_MODE:
		error = hammer2_ioctl_emerg_mode(ip, *(unsigned int *)data);
		break;
	case HAMMER2IOC_BULKFREE_SCAN:
		error = hammer2_ioctl_bulkfree_scan(ip, data);
		break;
	case HAMMER2IOC_DESTROY:
		error = hammer2_ioctl_destroy(ip, data);
		break;
	case HAMMER2IOC_GROWFS:
		hmp = ip->pmp->pfs_hmps[0];
		if (hmp == NULL)
			return (EINVAL);
		/* Keep the size fixed during a bulkfree scan. */
		hammer2_lk_ex(&hmp->bflk);
		hammer2_lk_ex(&hammer2_mntlk);
		error = hammer2_ioctl_growfs(ip, data);
		hammer2_lk_unlock(&hammer2_mntlk);
		hammer2_lk_unlock(&hmp->bflk);
		break;
	case HAMMER2IOC_VOLUME_LIST:
		error = hammer2_ioctl_volume_list(ip, data);
		break;
	case HAMMER2IOC_VOLUME_LIST2:
		error = hammer2_ioctl_volume_list2(ip, data);
		break;
	default:
		error = EOPNOTSUPP;
		break;
	}

	return (error);
}
