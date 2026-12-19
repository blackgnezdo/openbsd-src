/*
 * Shared helpers for the series1 (S1) runtime checks.  Plain OpenBSD C.
 * Every check program prints exactly one line
 *     S1CHK <id> OK|BUG|SKIP <detail>
 * and exits 0 (the verdict is in the line, not in the exit status).
 * Details must not contain the words that upcrun.py treats as a fault.
 */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/disklabel.h>
#include <dev/vndioctl.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
s1chk(const char *id, const char *verdict, const char *fmt, ...)
{
	va_list ap;

	printf("S1CHK %s %s ", id, verdict);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
}

/* progress detail, shown in the suite log (lines starting with INFO) */
static void
s1info(const char *fmt, ...)
{
	va_list ap;

	printf("INFO ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
}

/* VNDIOCSET on /dev/rvnd<unit>c; key may be NULL.  Returns 0 or errno. */
static int
s1_vnd_set(int unit, const char *file, const unsigned char *key, int keylen)
{
	struct vnd_ioctl vio;
	char dev[64];
	int fd, e;

	snprintf(dev, sizeof dev, "/dev/rvnd%dc", unit);
	if ((fd = open(dev, O_RDONLY)) == -1)
		return errno;
	memset(&vio, 0, sizeof vio);
	vio.vnd_file = (char *)file;
	vio.vnd_type = DTYPE_VND;
	vio.vnd_secsize = DEV_BSIZE;
	vio.vnd_nsectors = 100;
	vio.vnd_ntracks = 1;
	vio.vnd_key = (u_char *)key;
	vio.vnd_keylen = key ? keylen : 0;
	e = ioctl(fd, VNDIOCSET, &vio) == -1 ? errno : 0;
	close(fd);
	return e;
}

static int
s1_vnd_clr(int unit)
{
	struct vnd_ioctl vio;
	char dev[64];
	int fd, e;

	snprintf(dev, sizeof dev, "/dev/rvnd%dc", unit);
	if ((fd = open(dev, O_RDONLY)) == -1)
		return errno;
	memset(&vio, 0, sizeof vio);
	e = ioctl(fd, VNDIOCCLR, &vio) == -1 ? errno : 0;
	close(fd);
	return e;
}
