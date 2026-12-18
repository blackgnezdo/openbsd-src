/*
 * 1.150: nfs_sysctl(NFS_NFSSTATS) must set *oldlenp to the size copied out.
 *
 * usage: s1_150
 *
 * The nfs filesystem type number is looked up through VFS_GENERIC/VFS_CONF
 * (the way sysctl(8) does it).  The size of struct nfsstats is learned with
 * a NULL oldp, then the sysctl is read with a buffer twice that big.
 *   stock: oldlen comes back as the buffer size
 *   patched: oldlen is sizeof(struct nfsstats)
 */
#include "s1_common.h"
#include <sys/mount.h>

#define NFS_NFSSTATS	1	/* sys/nfs/nfs.h */

int
main(void)
{
	struct vfsconf vfc;
	int mib[4], maxtype, i, typenum = -1;
	size_t len, sz, big;
	char *buf;

	mib[0] = CTL_VFS;
	mib[1] = VFS_GENERIC;
	mib[2] = VFS_MAXTYPENUM;
	len = sizeof maxtype;
	if (sysctl(mib, 3, &maxtype, &len, NULL, 0) == -1) {
		s1chk("1.150", "SKIP", "VFS_MAXTYPENUM: %s", strerror(errno));
		return 0;
	}
	for (i = 0; i <= maxtype; i++) {
		mib[2] = VFS_CONF;
		mib[3] = i;
		len = sizeof vfc;
		if (sysctl(mib, 4, &vfc, &len, NULL, 0) == -1)
			continue;
		if (strcmp(vfc.vfc_name, "nfs") == 0) {
			typenum = vfc.vfc_typenum;
			break;
		}
	}
	if (typenum == -1) {
		s1chk("1.150", "SKIP", "no nfs filesystem type in this kernel");
		return 0;
	}
	mib[0] = CTL_VFS;
	mib[1] = typenum;
	mib[2] = NFS_NFSSTATS;
	len = 0;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) == -1 || len == 0) {
		s1chk("1.150", "SKIP", "size query: %s", strerror(errno));
		return 0;
	}
	sz = len;
	big = 2 * sz;
	if ((buf = calloc(1, big)) == NULL)
		err(1, "calloc");
	len = big;
	if (sysctl(mib, 3, buf, &len, NULL, 0) == -1) {
		s1chk("1.150", "SKIP", "read: %s", strerror(errno));
		return 0;
	}
	s1info("sizeof nfsstats %zu, buffer %zu, oldlen returned %zu", sz, big, len);
	if (len == sz)
		s1chk("1.150", "OK", "oldlen is %zu, the size of struct nfsstats (buffer was %zu)",
		    len, big);
	else if (len == big)
		s1chk("1.150", "BUG", "oldlen is the buffer size %zu, struct nfsstats is %zu",
		    len, sz);
	else
		s1chk("1.150", "SKIP", "oldlen %zu (struct %zu, buffer %zu)", len, sz, big);
	return 0;
}
