/*
 * nfsupc [0|1]: print, or set, vfs.nfs.upcenable through sysctl(2).
 * The guest's sysctl(8) predates the UPC headers and does not know the name.
 */
#include <sys/types.h>
#include <sys/time.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <nfs/rpcv2.h>
#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
main(int argc, char **argv)
{
	struct vfsconf vfc;
	int mib[4], i, old, new;
	size_t len;

	for (i = 0; ; i++) {
		mib[0] = CTL_VFS; mib[1] = VFS_GENERIC; mib[2] = VFS_CONF; mib[3] = i;
		len = sizeof(vfc);
		if (sysctl(mib, 4, &vfc, &len, NULL, 0) == -1) {
			if (i > 64)
				errx(1, "nfs not in vfsconf");
			continue;
		}
		if (strcmp(vfc.vfc_name, MOUNT_NFS) == 0)
			break;
	}
	mib[0] = CTL_VFS; mib[1] = vfc.vfc_typenum; mib[2] = NFS_UPCENABLE;
	len = sizeof(old);
	if (argc > 1) {
		new = atoi(argv[1]);
		if (sysctl(mib, 3, &old, &len, &new, sizeof(new)) == -1)
			err(1, "set vfs.nfs.upcenable");
		printf("vfs.nfs.upcenable: %d -> %d\n", old, new);
	} else {
		if (sysctl(mib, 3, &old, &len, NULL, 0) == -1)
			err(1, "get vfs.nfs.upcenable");
		printf("vfs.nfs.upcenable=%d\n", old);
	}
	return 0;
}
