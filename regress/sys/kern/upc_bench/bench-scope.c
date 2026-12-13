/* $OpenBSD$ */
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

/* Determine which file caching mode the caller is exercising. */
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/ffs_extern.h>

#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/*
 * ffs_vget_held selects ffs_page_vops whenever UPC is compiled. The FFS leaf
 * exists only in that configuration. The NFS leaf checks kernel support,
 * but its value selects FUTURE mounts, not the mode of this mounted path.
 */

static int
missing_node(void)
{

	return errno == ENOENT || errno == ENOTDIR || errno == EOPNOTSUPP;
}

static int
vfs_type(const char *name)
{
	struct vfsconf conf;
	int mib[4] = { CTL_VFS, VFS_GENERIC, VFS_MAXTYPENUM, 0 };
	int i, maximum;
	size_t len;

	len = sizeof(maximum);
	if (sysctl(mib, 3, &maximum, &len, NULL, 0) == -1) {
		if (missing_node())
			return -1;
		err(1, "VFS_MAXTYPENUM");
	}
	if (len != sizeof(maximum) || maximum < 0 || maximum > 65536)
		errx(1, "invalid VFS_MAXTYPENUM result");

	mib[2] = VFS_CONF;
	for (i = 0; i <= maximum; i++) {
		mib[3] = i;
		len = sizeof(conf);
		if (sysctl(mib, 4, &conf, &len, NULL, 0) == -1) {
			if (missing_node())
				continue;
			err(1, "VFS_CONF %d", i);
		}
		if (len != sizeof(conf) ||
		    memchr(conf.vfc_name, '\0', sizeof(conf.vfc_name)) == NULL)
			errx(1, "invalid VFS_CONF result");
		if (strcmp(conf.vfc_name, name) == 0)
			return conf.vfc_typenum;
	}
	return -1;
}

static int
upc_present(const char *fs, int leaf)
{
	int mib[3] = { CTL_VFS, 0, leaf };
	int value, type;
	size_t len = sizeof(value);

	if ((type = vfs_type(fs)) == -1)
		return -1;

	mib[1] = type;
	if (sysctl(mib, 3, &value, &len, NULL, 0) == -1) {
		if (missing_node())
			return 0;
		err(1, "%s UPC capability query", fs);
	}
	if (len != sizeof(value) || (value != 0 && value != 1))
		errx(1, "unexpected %s UPC capability result", fs);
	return 1;
}

int
main(int argc, char **argv)
{
	struct statfs st;
	const char *decision, *reason, *mode;
	int physical, nfs, present;

	if (argc != 3)
		errx(1, "usage: bench-scope directory "
		    "auto|upc-ffs|nfs-logical|nfs-buffer");
	mode = argv[2];
	if (strcmp(mode, "auto") != 0 && strcmp(mode, "upc-ffs") != 0 &&
	    strcmp(mode, "nfs-logical") != 0 && strcmp(mode, "nfs-buffer") != 0)
		errx(1, "unknown coherence policy: %s", mode);

	if (statfs(argv[1], &st) == -1)
		err(1, "statfs %s", argv[1]);
	physical = strcmp(st.f_fstypename, "ffs") == 0 ||
	    strcmp(st.f_fstypename, "mfs") == 0;
	nfs = strcmp(st.f_fstypename, "nfs") == 0;
	if (strcmp(mode, "upc-ffs") == 0 && !physical)
		errx(1, "upc-ffs requires FFS or MFS, found %s", st.f_fstypename);
	if ((strcmp(mode, "nfs-logical") == 0 ||
	    strcmp(mode, "nfs-buffer") == 0) && !nfs)
		errx(1, "%s requires NFS, found %s", mode, st.f_fstypename);

	decision = "skip";
	reason = "outside-upc-contract";
	if (physical) {
		present = upc_present(st.f_fstypename, FFS_FSYNC_FLUSH);
		if (present != 1 && strcmp(mode, "upc-ffs") == 0)
			errx(1, "upc-ffs requires an observable UPC capability");
		if (present == 1) {
			decision = "required";
			reason = "upc-ffs";
		} else if (present == 0)
			reason = "stock-ffs";
		else
			reason = "kernel-capability-unavailable";
	} else if (nfs) {
		present = upc_present("nfs", NFS_UPCENABLE);
		if (strcmp(mode, "nfs-logical") == 0) {
			if (present != 1)
				errx(1, "nfs-logical requires an observable UPC capability");
			decision = "required";
			reason = "nfs-logical-asserted-at-mount";
		} else if (present == 0 || strcmp(mode, "nfs-buffer") == 0)
			reason = "stock-nfs-buffer";
		else if (present < 0)
			reason = "kernel-capability-unavailable";
		else
			reason = "nfs-mount-mode-unverified";
	}

	printf("fs=%s decision=%s reason=%s\n", st.f_fstypename,
	    decision, reason);
	return 0;
}
