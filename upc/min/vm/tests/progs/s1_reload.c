/*
 * 1.176 and 1.208: mount -u -o reload of a read-only FFS after the device
 * was rewritten underneath it (what fsck does for a read-only root).
 *
 * usage:
 *   s1_reload names MNT DIR OLD NEW RAWDEV IMAGE
 *       1.176.  MNT is a read-only FFS holding DIR/OLD.  DIR and DIR/OLD are
 *       held open so their vnodes stay active, DIR/NEW is looked up (negative
 *       cache entry) and DIR/OLD is looked up (positive entry).  IMAGE, the
 *       same filesystem after "mv DIR/OLD DIR/NEW", is copied over RAWDEV, then
 *       the filesystem is reloaded and both names are looked up again.
 *         stock: stale entries: NEW is still ENOENT, OLD is still found
 *         patched: cache_purge() per reloaded vnode: NEW found, OLD gone
 *   s1_reload geom MNT RAWDEV IMAGE
 *       1.208.  IMAGE holds a filesystem with a different block size, copied
 *       over RAWDEV; reload must refuse it with EINVAL.
 *         stock: reload accepted (verdict BUG; the mount is left alone)
 */
#include "s1_common.h"
#include <sys/mount.h>

static int
copyimg(const char *img, const char *raw)
{
	char *buf = malloc(65536);
	int in, out;
	ssize_t n;
	off_t off = 0;

	if (buf == NULL || (in = open(img, O_RDONLY)) == -1 ||
	    (out = open(raw, O_WRONLY)) == -1)
		return -1;
	while ((n = read(in, buf, 65536)) > 0) {
		if (pwrite(out, buf, n, off) != n)
			return -1;
		off += n;
	}
	close(in);
	close(out);
	return n < 0 ? -1 : 0;
}

static int
reload(const char *mnt)
{
	struct statfs sf;
	struct ufs_args args;

	if (statfs(mnt, &sf) == -1)
		return errno;
	memset(&args, 0, sizeof args);
	if (mount(MOUNT_FFS, mnt, (int)sf.f_flags | MNT_UPDATE | MNT_RELOAD,
	    &args) == -1)
		return errno;
	return 0;
}

int
main(int argc, char **argv)
{
	struct stat sb;
	char po[PATH_MAX], pn[PATH_MAX];
	int fdd, fdo, e, so, sn;

	if (argc == 8 && strcmp(argv[1], "names") == 0) {
		snprintf(po, sizeof po, "%s/%s", argv[3], argv[4]);
		snprintf(pn, sizeof pn, "%s/%s", argv[3], argv[5]);
		if ((fdd = open(argv[3], O_RDONLY)) == -1 ||
		    (fdo = open(po, O_RDONLY)) == -1) {
			s1chk("1.176", "SKIP", "open: %s", strerror(errno));
			return 0;
		}
		if (stat(pn, &sb) != -1 || errno != ENOENT ||
		    stat(po, &sb) == -1) {
			s1chk("1.176", "SKIP", "initial lookups: new %s, old %s",
			    pn, po);
			return 0;
		}
		if (copyimg(argv[7], argv[6]) == -1) {
			s1chk("1.176", "SKIP", "copying the image over %s: %s",
			    argv[6], strerror(errno));
			return 0;
		}
		if ((e = reload(argv[2])) != 0) {
			s1chk("1.176", "SKIP", "reload: %s", strerror(e));
			return 0;
		}
		sn = stat(pn, &sb) == 0 ? 0 : errno;
		so = stat(po, &sb) == 0 ? 0 : errno;
		s1info("after reload: lookup of the new name %s, of the old name %s",
		    sn ? strerror(sn) : "found", so ? strerror(so) : "found");
		if (sn == 0 && so == ENOENT)
			s1chk("1.176", "OK", "after reload the new name is found and the old name is gone");
		else
			s1chk("1.176", "BUG", "stale names after reload: new name %s, old name %s",
			    sn ? strerror(sn) : "found", so ? strerror(so) : "found");
		close(fdd);
		close(fdo);
		return 0;
	}
	if (argc == 5 && strcmp(argv[1], "geom") == 0) {
		if (copyimg(argv[4], argv[3]) == -1) {
			s1chk("1.208", "SKIP", "copying the image over %s: %s",
			    argv[3], strerror(errno));
			return 0;
		}
		e = reload(argv[2]);
		s1info("reload of a filesystem with another block size: %s",
		    e ? strerror(e) : "accepted");
		if (e == 0)
			s1chk("1.208", "BUG", "reload accepted a superblock with different geometry");
		else if (e == EINVAL)
			s1chk("1.208", "OK", "reload refused a different geometry with EINVAL");
		else
			s1chk("1.208", "SKIP", "reload: %s", strerror(e));
		return 0;
	}
	errx(1, "usage: s1_reload names MNT DIR OLD NEW RAWDEV IMAGE | geom MNT RAWDEV IMAGE");
}
