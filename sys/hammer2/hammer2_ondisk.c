/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2022-2023 Tomohiro Kusumi <tkusumi@netbsd.org>
 * Copyright (c) 2011-2022 The DragonFly Project.  All rights reserved.
 * All rights reserved.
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

#include <sys/buf.h>
#include <sys/fcntl.h>
#include <sys/namei.h>
#include <sys/dkio.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/specdev.h>

static int
hammer2_lookup_device(struct mount *mp, const char *path, struct vnode **devvpp,
    struct nameidata *ndp, struct proc *runp, char *fname)
{
	struct vnode *devvp;
	int error;

	KKASSERT(path);
	KKASSERT(*path != '\0');

	/* Resolve DUIDs before adding the device directory. */
	if (disk_map(path, fname, MNAMELEN, DM_OPENBLCK) == -1) {
		if (snprintf(fname, MNAMELEN, "%s%s",
		    path[0] == '/' ? "" : "/dev/", path) >= MNAMELEN)
			return (ENAMETOOLONG);
	}

	NDINIT(ndp, LOOKUP, FOLLOW, UIO_SYSSPACE, fname, runp);
	error = namei(ndp);
	if (error) {
		hprintf("%s namei failed %d\n", path, error);
		return (error);
	}
	devvp = ndp->ni_vp;
	KKASSERT(devvp);

	if (devvp->v_type != VBLK) {
		hprintf("%s not a block device %d\n", path, error);
		vrele(devvp);
		return (ENOTBLK);
	}

	if (major(devvp->v_rdev) >= nblkdev) {
		hprintf("%s major %d >= nblkdev %d\n", path,
		    major(devvp->v_rdev), nblkdev);
		vrele(devvp);
		return (ENXIO);
	}
#if 0
	/*
	 * Disallow multiple mounts of the same device.
	 * Disallow mounting of a device that is currently in use
	 * (except for root, which might share swap device for miniroot).
	 */
	error = vfs_mountedon(devvp);
	if (error) {
		hprintf("%s vfs_mountedon failed %d\n", path, error);
		vrele(devvp);
		return (error);
	}

	if (vcount(devvp) > 1 && devvp != rootvp) {
		hprintf("%s vcount %d > 1\n", path, vcount(devvp));
		vrele(devvp);
		return (EBUSY);
	}
#endif
	*devvpp = devvp;

	return (0);
}

int
hammer2_open_devvp(struct mount *mp, const hammer2_devvp_list_t *devvpl,
    struct proc *runp)
{
	hammer2_devvp_t *e;
	struct vnode *devvp;
	struct ucred *cred = runp ? runp->p_ucred : NOCRED;
	size_t limit;
	int error;

	TAILQ_FOREACH(e, devvpl, entry) {
		devvp = e->devvp;
		KKASSERT(devvp);

		/* Discard aliases from earlier users of this device. */
		vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
		error = vinvalbuf(devvp, V_SAVE, cred, runp, 0, INFSLP);
		VOP_UNLOCK(devvp);
		if (error) {
			hprintf("vinvalbuf failed %d\n", error);
			return (error);
		}

		if (mp->mnt_flag & MNT_RDONLY)
			e->xflags = FREAD;
		else
			e->xflags = FREAD|FWRITE;
		error = VOP_OPEN(devvp, e->xflags, FSCRED, runp);
		if (error) {
			hprintf("VOP_OPEN failed %d\n", error);
			return (error);
		}
		WRITE_ONCE(devvp->v_specmountpoint, mp);

		e->open = 1;
		e->provider = bio_child_get(devvp);
		limit = bio_pageio_maxsize(devvp, HAMMER2_PBUFSIZE);
		if (limit < DEV_BSIZE)
			return (EINVAL);
		/* Split the block into equal, sector-aligned transfers. */
		e->maxio = HAMMER2_PBUFSIZE;
		while (e->maxio > limit)
			e->maxio >>= 1;

		/* Reserve the header pages before the first flush. */
		rw_init(&e->header_lock, "h2header");
		rw_enter_write(&e->header_lock);
		e->header = uvm_pc_backing_alloc_wait(HAMMER2_VOLUME_BYTES,
		    &e->header_lock);
		if (e->header != NULL)
			e->image = uvm_pc_backing_hold(e->header);
		rw_exit_write(&e->header_lock);
		if (e->image == NULL)
			return (ENOMEM);
	}

	return (0);
}

int
hammer2_close_devvp(const hammer2_devvp_list_t *devvpl, struct proc *runp)
{
	hammer2_devvp_t *e;
	struct vnode *devvp;
	struct ucred *cred = runp ? runp->p_ucred : NOCRED;

	TAILQ_FOREACH(e, devvpl, entry) {
		if (e->open) {
			devvp = e->devvp;
			KKASSERT(devvp);

			if (e->header != NULL) {
				rw_enter_write(&e->header_lock);
				if (e->image != NULL)
					uvm_pc_backing_drop(e->header, 0);
				e->image = NULL;
				uvm_pc_backing_free(e->header, 0);
				e->header = NULL;
				rw_exit_write(&e->header_lock);
			}
			bio_child_put(e->provider);
			e->provider = NULL;
			if (devvp->v_type == VBLK)
				WRITE_ONCE(devvp->v_specmountpoint, NULL);
			vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
			(void)VOP_CLOSE(devvp, e->xflags, cred, runp);
			VOP_UNLOCK(devvp);

			e->open = 0;
		}
	}

	return (0);
}

int
hammer2_init_devvp(struct mount *mp, const char *blkdevs,
    hammer2_devvp_list_t *devvpl, struct nameidata *ndp, struct proc *runp)
{
	hammer2_devvp_t *e;
	struct vnode *devvp;
	char *paths, *p, *path, fname[MNAMELEN];
	size_t len;
	int error = 0;

	KKASSERT(TAILQ_EMPTY(devvpl));
	KKASSERT(blkdevs); /* Could be empty string. */
	len = strlen(blkdevs) + 1;
	paths = p = hmalloc(len, M_TEMP, M_WAITOK);
	memcpy(paths, blkdevs, len);
	while ((path = p) != NULL) {
		if ((p = strchr(path, ':')) != NULL)
			*p++ = '\0';
		if (*path == '\0')
			continue;

		/* Lookup path for device vnode. */
		devvp = NULL;
		error = hammer2_lookup_device(mp, path, &devvp, ndp, runp,
		    fname);
		if (error) {
			KKASSERT(!devvp);
			hprintf("failed to lookup %s %d\n", path, error);
			break;
		}
		KKASSERT(devvp);

		/* Keep device vnode and path. */
		e = hmalloc(sizeof(*e), M_HAMMER2, M_WAITOK | M_ZERO);
		e->devvp = devvp;
		e->path = hstrdup(path);
		e->fname = hstrdup(fname);
		TAILQ_INSERT_TAIL(devvpl, e, entry);
	}
	hfree(paths, M_TEMP, len);

	return (error);
}

void
hammer2_cleanup_devvp(hammer2_devvp_list_t *devvpl)
{
	hammer2_devvp_t *e;

	while (!TAILQ_EMPTY(devvpl)) {
		e = TAILQ_FIRST(devvpl);
		TAILQ_REMOVE(devvpl, e, entry);

		/* Each successful lookup took a reference, even on a shared device. */
		KKASSERT(!e->open && e->devvp != NULL);
		vrele(e->devvp);
		e->devvp = NULL;

		/* Cleanup path. */
		KKASSERT(e->path);
		hstrfree(e->path);
		e->path = NULL;

		/* Cleanup fname. */
		KKASSERT(e->fname);
		hstrfree(e->fname);
		e->fname = NULL;

		hfree(e, M_HAMMER2, sizeof(*e));
	}
}

/* Header addresses are relative to the partition opened at mount. */
int
hammer2_partition_size(struct vnode *vp, hammer2_off_t *sizep)
{
	struct disklabel dl;
	uint64_t sectors;
	int error, held, part;

	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error)
		return (error);
	held = vfs_kernel_enter();
	if (vp->v_type != VBLK || vp->v_specinfo == NULL) {
		error = ENXIO;
	} else {
		part = DISKPART(vp->v_rdev);
		error = VOP_IOCTL(vp, DIOCGDINFO, &dl, FREAD, FSCRED, curproc);
	}
	if (held)
		KERNEL_UNLOCK();
	VOP_UNLOCK(vp);
	if (error)
		return (error);
	if (part >= MAXPARTITIONS || part >= dl.d_npartitions ||
	    dl.d_secsize == 0 || HAMMER2_PBUFSIZE % dl.d_secsize != 0)
		return (EINVAL);
	sectors = DL_GETPSIZE(&dl.d_partitions[part]);
	if (sectors == 0)
		return (EINVAL);
	if (sectors > INT64_MAX / dl.d_secsize)
		return (EFBIG);
	*sizep = sectors * dl.d_secsize;
	return (0);
}

static int
hammer2_verify_volumes_common(const hammer2_volume_t *volumes,
			      const hammer2_volume_data_t *rootvoldata)
{
	const hammer2_volume_t *vol;
	const char *path;
	char buf[64];
	hammer2_off_t mediasize;
	int i, error;

	/* Check volume header. */
	if (rootvoldata->volu_id != HAMMER2_ROOT_VOLUME) {
		hprintf("volume id %d must be %d\n", rootvoldata->volu_id,
		    HAMMER2_ROOT_VOLUME);
		return (EINVAL);
	}
	uuid_snprintf(buf, sizeof(buf), &rootvoldata->fstype);
	if (strcmp(buf, HAMMER2_UUID_STRING)) {
		hprintf("volume fstype uuid %s must be %s\n", buf,
		    HAMMER2_UUID_STRING);
		return (EINVAL);
	}

	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id == -1)
			continue;
		path = vol->dev->path;

		/* Check volume fields are initialized. */
		if (!vol->dev->devvp) {
			hprintf("%s has NULL devvp\n", path);
			return (EINVAL);
		}
		if (vol->offset == (hammer2_off_t)-1) {
			hprintf("%s has bad offset %016llx\n",
			    path, (long long)vol->offset);
			return (EINVAL);
		}
		if (vol->size == (hammer2_off_t)-1) {
			hprintf("%s has bad size %016llx\n",
			    path, (long long)vol->size);
			return (EINVAL);
		}

		/* Check the volume size against the size of its partition. */
		error = hammer2_partition_size(vol->dev->devvp, &mediasize);
		if (error) {
			hprintf("failed to get %s's media size\n", path);
			return (error);
		}
		if (vol->size > mediasize) {
			hprintf("%s's size %016llx exceeds device size %016llx\n",
			    path, (long long)vol->size, (long long)mediasize);
			return (EINVAL);
		}
		if (vol->size == 0) {
			hprintf("%s has size of 0\n", path);
			return (EINVAL);
		}
	}

	return (0);
}

static int
hammer2_verify_volumes_1(const hammer2_volume_t *volumes,
    const hammer2_volume_data_t *rootvoldata)
{
	const hammer2_volume_t *vol;
	hammer2_off_t off;
	const char *path;
	int i, nvolumes = 0;

	/* Check initialized volume count. */
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id != -1)
			nvolumes++;
	}
	if (nvolumes != 1) {
		hprintf("only 1 volume supported\n");
		return (EINVAL);
	}

	/* Check volume header. */
	if (rootvoldata->nvolumes) {
		hprintf("volume count %d must be 0\n", rootvoldata->nvolumes);
		return (EINVAL);
	}
	if (rootvoldata->total_size) {
		hprintf("total size %016llx must be 0\n",
		    (long long)rootvoldata->total_size);
		return (EINVAL);
	}
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		off = rootvoldata->volu_loff[i];
		if (off) {
			hprintf("volume offset[%d] %016llx must be 0\n",
			    i, (long long)off);
			return (EINVAL);
		}
	}

	/* Check volume. */
	vol = &volumes[HAMMER2_ROOT_VOLUME];
	path = vol->dev->path;
	if (vol->id) {
		hprintf("%s has non zero id %d\n", path, vol->id);
		return (EINVAL);
	}
	if (vol->offset) {
		hprintf("%s has non zero offset %016llx\n",
		    path, (long long)vol->offset);
		return (EINVAL);
	}
	if (vol->size & HAMMER2_VOLUME_ALIGNMASK64) {
		hprintf("%s's size is not %016llx aligned\n",
		    path, (long long)HAMMER2_VOLUME_ALIGN);
		return (EINVAL);
	}

	return (0);
}

static int
hammer2_verify_volumes_2(const hammer2_volume_t *volumes,
    const hammer2_volume_data_t *rootvoldata)
{
	const hammer2_volume_t *vol, *pvol;
	hammer2_off_t off, total_size = 0;
	const char *path;
	int i, nvolumes = 0;

	/* Check initialized volume count and total size. */
	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		if (vol->id != -1) {
			nvolumes++;
			if (total_size + vol->size < total_size) {
				hprintf("sum of volume sizes overflowed\n");
				return (EINVAL);
			}
			total_size += vol->size;
		}
	}

	/* Check volume header. */
	if (rootvoldata->nvolumes == 0 ||
	    rootvoldata->nvolumes > HAMMER2_MAX_VOLUMES) {
		hprintf("bad multi-volume count %d\n", rootvoldata->nvolumes);
		return (EINVAL);
	}
	if (rootvoldata->nvolumes != nvolumes) {
		hprintf("volume header requires %d devices, %d specified\n",
		    rootvoldata->nvolumes, nvolumes);
		return (EINVAL);
	}
	if (rootvoldata->total_size != total_size) {
		hprintf("total size %016llx does not equal sum of volumes "
		    "%016llx\n",
		    (long long)rootvoldata->total_size, (long long)total_size);
		return (EINVAL);
	}
	for (i = 0; i < nvolumes; ++i) {
		off = rootvoldata->volu_loff[i];
		if (off == (hammer2_off_t)-1) {
			hprintf("volume offset[%d] %016llx must not be -1\n",
			    i, (long long)off);
			return (EINVAL);
		}
		vol = &volumes[i];
		if (vol->id != i) {
			if (vol->id == -1) {
				hprintf("volume id %d missing\n", i);
			} else {
				path = vol->dev->path;
				hprintf("%s has inconsistent id %d, expected %d\n",
				    path, vol->id, i);
			}
			return (EINVAL);
		}
	}
	for (i = nvolumes; i < HAMMER2_MAX_VOLUMES; ++i) {
		off = rootvoldata->volu_loff[i];
		if (off != (hammer2_off_t)-1) {
			hprintf("volume offset[%d] %016llx must be -1\n",
			    i, (long long)off);
			return (EINVAL);
		}
		if (volumes[i].id != -1) {
			path = volumes[i].dev->path;
			hprintf("%s has unexpected id %d beyond count %d\n",
			    path, volumes[i].id, nvolumes);
			return (EINVAL);
		}
	}

	/* Check volumes. */
	for (i = 0; i < nvolumes; ++i) {
		vol = &volumes[i];
		path = vol->dev->path;
		/* Check offset. */
		if (vol->offset & HAMMER2_FREEMAP_LEVEL1_MASK) {
			hprintf("%s's offset %016llx not %016llx aligned\n",
			    path, (long long)vol->offset,
			    (long long)HAMMER2_FREEMAP_LEVEL1_SIZE);
			return (EINVAL);
		}
		/* Check vs previous volume. */
		if (i) {
			pvol = &volumes[i - 1];
			if (vol->offset < pvol->offset ||
			    vol->offset - pvol->offset != pvol->size) {
				hprintf("%s has inconsistent offset %016llx\n",
				    path, (long long)vol->offset);
				return (EINVAL);
			}
		} else { /* first */
			if (vol->offset) {
				hprintf("%s has non zero offset %016llx\n",
				    path, (long long)vol->offset);
				return (EINVAL);
			}
		}
		/* Check size for non-last and last volumes. */
		if (i != rootvoldata->nvolumes - 1) {
			if (vol->size < HAMMER2_FREEMAP_LEVEL1_SIZE) {
				hprintf("%s's size must be >= %016llx\n",
				    path,
				    (long long)HAMMER2_FREEMAP_LEVEL1_SIZE);
				return (EINVAL);
			}
			if (vol->size & HAMMER2_FREEMAP_LEVEL1_MASK) {
				hprintf("%s's size is not %016llx aligned\n",
				    path,
				    (long long)HAMMER2_FREEMAP_LEVEL1_SIZE);
				return (EINVAL);
			}
		} else { /* last */
			if (vol->size & HAMMER2_VOLUME_ALIGNMASK64) {
				hprintf("%s's size is not %016llx aligned\n",
				    path, (long long)HAMMER2_VOLUME_ALIGN);
				return (EINVAL);
			}
		}
	}

	return (0);
}

static int
hammer2_verify_volumes(const hammer2_volume_t *volumes,
    const hammer2_volume_data_t *rootvoldata)
{
	int error;

	error = hammer2_verify_volumes_common(volumes, rootvoldata);
	if (error)
		return (error);

	if (rootvoldata->version >= HAMMER2_VOL_VERSION_MULTI_VOLUMES)
		return (hammer2_verify_volumes_2(volumes, rootvoldata));
	else
		return (hammer2_verify_volumes_1(volumes, rootvoldata));
}

int
hammer2_barrier(hammer2_devvp_t *e)
{
	struct vnode *vp = e->devvp;
	int error, force = 1, held;

	if (e->provider != NULL && e->provider->bp_ops->bpo_sync != NULL) {
		held = vfs_kernel_enter();
		error = bio_provider_sync(e->provider);
		if (held)
			KERNEL_UNLOCK();
		return (error);
	}

	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error)
		return (error);
	held = vfs_kernel_enter();
	error = VOP_IOCTL(vp, DIOCCACHESYNC, &force, FWRITE, FSCRED, curproc);
	if (held)
		KERNEL_UNLOCK();
	VOP_UNLOCK(vp);
	return (error);
}

/*
 * The super-root flush transaction serializes writes to the header pages.
 * Clear a newly added copy before extending the volume into its zone.
 */
int
hammer2_write_volume_header(hammer2_dev_t *hmp, int zone,
    const hammer2_volume_data_t *vd)
{
	hammer2_devvp_t *e = hmp->volumes[HAMMER2_ROOT_VOLUME].dev;
	daddr_t blkno;

	KKASSERT(READ_ONCE(hmp->spmp->trans.flags) & HAMMER2_TRANS_ISFLUSH);
	KKASSERT(zone >= 0 && zone < HAMMER2_NUM_VOLHDRS);
	blkno = (off_t)zone * HAMMER2_ZONE_BYTES64 / DEV_BSIZE;
	if (vd == NULL)
		memset(e->image, 0, HAMMER2_VOLUME_BYTES);
	else
		*e->image = *vd;
	return (uvm_pc_backing_io(e->header, e->devvp, blkno, 1,
	    e->provider, e->maxio));
}

/*
 * Select the newest valid header while the device is private to mount.
 * Return its zone number or a negative error on failure.
 *
 * There are up to four copies of the volume header. Syncs rotate
 * between them so there is no single master. We cannot trust volu_size
 * until we have found a valid header, so use the partition size to
 * bound the search.
 */
static int
hammer2_read_volume_header(hammer2_devvp_t *e, hammer2_volume_data_t *voldata)
{
	hammer2_volume_data_t *vd = e->image;
	hammer2_crc32_t crc0, crc1;
	const char *path = e->path;
	hammer2_off_t blkoff, mediasize;
	daddr_t blkno;
	int i, error, zone = -1;

	error = hammer2_partition_size(e->devvp, &mediasize);
	if (error) {
		hprintf("%s: failed to get media size\n", path);
		return (-error);
	}
	for (i = 0; i < HAMMER2_NUM_VOLHDRS; ++i) {
		blkoff = (off_t)i * HAMMER2_ZONE_BYTES64;
		if (blkoff + HAMMER2_VOLUME_BYTES > mediasize)
			break;
		blkno = blkoff / DEV_BSIZE;
		if (uvm_pc_backing_io(e->header, e->devvp, blkno, 0,
		    e->provider, e->maxio))
			continue;

		/* Verify the volume header magic and byte order. */
		if ((vd->magic != HAMMER2_VOLUME_ID_HBO) &&
		    (vd->magic != HAMMER2_VOLUME_ID_ABO)) {
			hprintf("%s #%d: bad magic\n", path, i);
			continue;
		}
		if (vd->magic == HAMMER2_VOLUME_ID_ABO) {
			hprintf("%s #%d: reverse-endian filesystem detected\n",
			    path, i);
			continue;
		}

		/* Verify all three checksums before comparing generations. */
		crc0 = vd->icrc_sects[HAMMER2_VOL_ICRC_SECT0];
		crc1 = hammer2_icrc32((char *)vd + HAMMER2_VOLUME_ICRC0_OFF,
		    HAMMER2_VOLUME_ICRC0_SIZE);
		if (crc0 != crc1) {
			hprintf("%s #%d: volume header crc mismatch sect0 "
			    "%08x/%08x\n",
			    path, i, crc0, crc1);
			continue;
		}
		crc0 = vd->icrc_sects[HAMMER2_VOL_ICRC_SECT1];
		crc1 = hammer2_icrc32((char *)vd + HAMMER2_VOLUME_ICRC1_OFF,
		    HAMMER2_VOLUME_ICRC1_SIZE);
		if (crc0 != crc1) {
			hprintf("%s #%d: volume header crc mismatch sect1 "
			    "%08x/%08x\n",
			    path, i, crc0, crc1);
			continue;
		}
		crc0 = vd->icrc_volheader;
		crc1 = hammer2_icrc32((char *)vd + HAMMER2_VOLUME_ICRCVH_OFF,
		    HAMMER2_VOLUME_ICRCVH_SIZE);
		if (crc0 != crc1) {
			hprintf("%s #%d: volume header crc mismatch vh "
			    "%08x/%08x\n",
			    path, i, crc0, crc1);
			continue;
		}

		if (zone == -1 || voldata->mirror_tid < vd->mirror_tid) {
			*voldata = *vd;
			zone = i;
		}
	}

	if (zone == -1) {
		hprintf("%s has no valid volume headers\n", path);
		return (-EINVAL);
	}
	return (zone);
}

/* XXX sys/kern/kern_uuid.c */
#ifndef DEBUG
struct _uuid_private {
	struct {
		uint32_t low;
		uint16_t mid;
		uint16_t hi;
	} time;
	uint16_t seq;
	uint16_t node[_UUID_NODE_LEN>>1];
};

int
uuid_snprintf(char *buf, size_t sz, const struct uuid *uuid)
{
	const struct _uuid_private *id;
	int cnt;

	id = (const struct _uuid_private *)uuid;
	cnt = snprintf(buf, sz, "%08x-%04x-%04x-%04x-%04x%04x%04x",
	    id->time.low, id->time.mid, id->time.hi, betoh16(id->seq),
	    betoh16(id->node[0]), betoh16(id->node[1]), betoh16(id->node[2]));
	return (cnt);
}
#endif

static void
hammer2_print_uuid_mismatch(struct uuid *uuid1, struct uuid *uuid2,
    const char *id)
{
	char buf1[64], buf2[64];

	uuid_snprintf(buf1, sizeof(buf1), uuid1);
	uuid_snprintf(buf2, sizeof(buf2), uuid2);

	hprintf("volume %s uuid mismatch %s vs %s\n", id, buf1, buf2);
}

int
hammer2_init_volumes(const hammer2_devvp_list_t *devvpl,
    hammer2_volume_t *volumes, hammer2_volume_data_t *rootvoldata,
    int *rootvolzone, struct vnode **rootvoldevvp)
{
	hammer2_volume_data_t *voldata;
	hammer2_volume_t *vol;
	hammer2_devvp_t *e;
	struct vnode *devvp;
	struct uuid fsid, fstype;
	const char *path;
	int i, zone, error = 0, v = -1, nvolumes = 0;

	for (i = 0; i < HAMMER2_MAX_VOLUMES; ++i) {
		vol = &volumes[i];
		vol->dev = NULL;
		vol->id = -1;
		vol->offset = (hammer2_off_t)-1;
		vol->size = (hammer2_off_t)-1;
	}

	voldata = hmalloc(sizeof(*voldata), M_HAMMER2, M_WAITOK | M_ZERO);
	bzero(&fsid, sizeof(fsid));
	bzero(&fstype, sizeof(fstype));
	bzero(rootvoldata, sizeof(*rootvoldata));

	TAILQ_FOREACH(e, devvpl, entry) {
		devvp = e->devvp;
		path = e->path;
		KKASSERT(devvp);

		/* Zone zero is a valid result. */
		error = hammer2_read_volume_header(e, voldata);
		if (error < 0) {
			hprintf("failed to read %s's volume header\n", path);
			error = -error;
			goto done;
		}
		zone = error;
		error = 0; /* Reset error. */

		/* Check volume ID. */
		if (voldata->volu_id >= HAMMER2_MAX_VOLUMES) {
			hprintf("%s has bad volume id %d\n",
			    path, voldata->volu_id);
			error = EINVAL;
			goto done;
		}
		vol = &volumes[voldata->volu_id];
		if (vol->id != -1) {
			hprintf("volume id %d already initialized\n",
			    voldata->volu_id);
			error = EINVAL;
			goto done;
		}

		/* All headers must have the same version, nvolumes and uuid. */
		if (v == -1) {
			v = voldata->version;
			nvolumes = voldata->nvolumes;
			fsid = voldata->fsid;
			fstype = voldata->fstype;
		} else {
			if (v != (int)voldata->version) {
				hprintf("volume version mismatch %d vs %d\n",
				    v, (int)voldata->version);
				error = ENXIO;
				goto done;
			}
			if (nvolumes != voldata->nvolumes) {
				hprintf("volume count mismatch %d vs %d\n",
				    nvolumes, voldata->nvolumes);
				error = ENXIO;
				goto done;
			}
			if (bcmp(&fsid, &voldata->fsid, sizeof(fsid))) {
				hammer2_print_uuid_mismatch(&fsid,
				    &voldata->fsid, "fsid");
				error = ENXIO;
				goto done;
			}
			if (bcmp(&fstype, &voldata->fstype, sizeof(fstype))) {
				hammer2_print_uuid_mismatch(&fstype,
				    &voldata->fstype, "fstype");
				error = ENXIO;
				goto done;
			}
		}
		if (v < HAMMER2_VOL_VERSION_MIN ||
		    v > HAMMER2_VOL_VERSION_WIP) {
			hprintf("bad volume version %d\n", v);
			error = EINVAL;
			goto done;
		}

		/* All per-volume tests passed. */
		vol->dev = e;
		vol->id = voldata->volu_id;
		vol->offset = voldata->volu_loff[vol->id];
		vol->size = voldata->volu_size;
		if (vol->id == HAMMER2_ROOT_VOLUME) {
			bcopy(voldata, rootvoldata, sizeof(*rootvoldata));
			*rootvolzone = zone;
			KKASSERT(*rootvoldevvp == NULL);
			*rootvoldevvp = devvp;
		}
		debug_hprintf("\"%s\" zone %d id %d offset %016llx size "
		    "%016llx\n",
		    path, zone, vol->id, (long long)vol->offset,
		    (long long)vol->size);
	}
done:
	if (error == 0) {
		if (!rootvoldata->version) {
			hprintf("root volume not found\n");
			error = EINVAL;
		}
		if (error == 0)
			error = hammer2_verify_volumes(volumes, rootvoldata);
	}
	hfree(voldata, M_HAMMER2, sizeof(*voldata));

	return (error);
}

hammer2_volume_t*
hammer2_get_volume(hammer2_dev_t *hmp, hammer2_off_t offset)
{
	hammer2_volume_t *vol, *ret = NULL;
	int i;

	offset &= ~HAMMER2_OFF_MASK_RADIX;

	/* locking is unneeded until volume-add support */
	//hammer2_voldata_lock(hmp);
	/* Do binary search if users really use this many supported volumes. */
	for (i = 0; i < hmp->nvolumes; ++i) {
		vol = &hmp->volumes[i];
		if (vol->id == -1 || vol->dev == NULL)
			continue;
		if (offset >= vol->offset &&
		    offset - vol->offset < vol->size) {
			ret = vol;
			break;
		}
	}
	//hammer2_voldata_unlock(hmp);

	if (!ret)
		hpanic("no volume for offset %016llx", (long long)offset);

	KKASSERT(ret);
	KKASSERT(ret->dev);
	KKASSERT(ret->dev->devvp);
	KKASSERT(ret->dev->path);

	return (ret);
}
