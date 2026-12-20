/*
 * Shared helpers for the S3 vnd checks (1.24, 1.143, 1.144): stall the
 * loopback NFS server for a few seconds with pf so that the NFS client, and
 * with it a vnd whose backing file is on that mount, sleeps in the kernel.
 * Plain OpenBSD C.
 */
#include "s1_common.h"
#include <sys/dkio.h>

#define S3_PFBLOCK \
    "echo 'block drop quick proto { udp tcp } to port 2049' | pfctl -f - >/dev/null 2>&1; pfctl -e >/dev/null 2>&1"
#define S3_PFUNBLOCK "pfctl -d >/dev/null 2>&1"

static void
s3_block(void)
{
	(void)system(S3_PFBLOCK);
}

static void
s3_unblock(void)
{
	(void)system(S3_PFUNBLOCK);
}

/* a child that lifts the block after SECS seconds */
static pid_t
s3_timer(int secs)
{
	pid_t p = fork();

	if (p == 0) {
		sleep(secs);
		s3_unblock();
		_exit(0);
	}
	return p;
}

/* state shared between the parent and its sleeping children */
struct s3sh {
	volatile int done;
	volatile int rc;
	volatile int en;
	char file[1024];
};

static struct s3sh *
s3_shared(void)
{
	void *m = mmap(NULL, sizeof(struct s3sh), PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_SHARED, -1, 0);

	if (m == MAP_FAILED)
		err(1, "mmap shared");
	memset(m, 0, sizeof(struct s3sh));
	return m;
}

/* wait up to SECS seconds for *DONE to become non-zero; returns *DONE */
static int
s3_waitdone(volatile int *done, int secs)
{
	int i;

	for (i = 0; i < secs * 10 && !*done; i++)
		usleep(100000);
	return *done;
}
