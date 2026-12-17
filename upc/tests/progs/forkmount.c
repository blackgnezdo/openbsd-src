/*
 * forkmount: fork(2) racing mount(2) over the forking process's current
 * directory.  After mount(2) returns, checkdirs() must have moved every
 * process whose cwd was the covered directory to the root of the new
 * filesystem, including children whose fork was in progress.  A child
 * that copied the covered directory and reached allprocess only after the
 * walk keeps it ("stale").
 *
 *   forkmount [-t secs] [-f forkers] [-c churners] [-n fds] [-v] DEV DIR
 *
 * DEV is an FFS block device (mounted read-only, repeatedly), DIR an empty
 * directory on another filesystem.  Rounds, while time remains:
 *   1. the main thread chdirs to DIR (uncovered) and records its identity;
 *   2. forker threads fork continuously; churn threads mmap/touch/munmap
 *      anonymous memory, contending the vm_map lock that uvmspace_fork()
 *      takes, so forks sleep inside process_new();
 *   3. after a random 0-2 ms the main thread mounts DEV on DIR, records the
 *      new root's identity and publishes phase MOUNTED;
 *   4. forking goes on 1-3 ms, then stops; every child waits for MOUNTED,
 *      stats ".", classifies it (covered = stale, new root = ok, other)
 *      and exits; the main thread checks its own cwd too;
 *   5. all children reaped, chdir("/"), unmount(DIR).
 * -n opens that many extra descriptors first: with fd_lastfile >= NDFILE
 * (20) fdcopy() allocates a larger table (a sleep inside fdcopy).
 *
 * Two independent checks of a child's cwd: stat(".") against the covered
 * directory's and the new root's identity, and a lookup of the file
 * COVERED, which forkmount creates in DIR before the first mount (a
 * component lookup in the covered directory finds it; the new root has
 * none).  "stale" counts children either check puts on the covered
 * directory; stale_stat and stale_marker say which.
 *
 * Exit 0 and "OK forkmount" if no process kept the covered directory;
 * "FAIL forkmount stale=N" otherwise.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { PH_IDLE, PH_FORKING, PH_MOUNTED, PH_STOP };

struct shared {
	volatile int	phase;
	volatile int	round;
	volatile int	mounted;	/* round whose mount succeeded */
	volatile dev_t	cov_dev, new_dev;
	volatile ino_t	cov_ino, new_ino;
	volatile unsigned long stale, ok, other, nomount, staterr;
	volatile unsigned long stale_stat, stale_marker;
};

static struct shared *sh;
static volatile int quit;
static volatile unsigned long nforks, forkerr, forks_in_round;
static volatile int inflight;	/* forkers inside fork() */
static int verbose;

static void
msleep_us(long us)
{
	struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };

	nanosleep(&ts, NULL);
}

/* In the child: only async-signal-safe calls. */
static void
child(void)
{
	struct stat st;
	int i, covs, covm;

	for (i = 0; sh->phase < PH_MOUNTED; i++) {
		if (i > 5000) {		/* 5 s */
			__sync_fetch_and_add(&sh->nomount, 1);
			_exit(0);
		}
		msleep_us(1000);
	}
	__sync_synchronize();
	if (sh->mounted != sh->round) {
		__sync_fetch_and_add(&sh->nomount, 1);
		_exit(0);
	}
	if (stat(".", &st) == -1) {
		__sync_fetch_and_add(&sh->staterr, 1);
		_exit(0);
	}
	covs = st.st_dev == sh->cov_dev && st.st_ino == sh->cov_ino;
	covm = access("COVERED", F_OK) == 0;
	if (covs)
		__sync_fetch_and_add(&sh->stale_stat, 1);
	if (covm)
		__sync_fetch_and_add(&sh->stale_marker, 1);
	if (covs || covm)
		__sync_fetch_and_add(&sh->stale, 1);
	else if (st.st_dev == sh->new_dev && st.st_ino == sh->new_ino)
		__sync_fetch_and_add(&sh->ok, 1);
	else
		__sync_fetch_and_add(&sh->other, 1);
	_exit(0);
}

static void *
forker(void *arg)
{
	pid_t pid;

	(void)arg;
	while (!quit) {
		if (sh->phase != PH_FORKING && sh->phase != PH_MOUNTED) {
			msleep_us(100);
			continue;
		}
		__sync_fetch_and_add(&inflight, 1);
		if (sh->phase != PH_FORKING && sh->phase != PH_MOUNTED) {
			__sync_fetch_and_sub(&inflight, 1);
			continue;
		}
		pid = fork();
		if (pid == 0)
			child();
		__sync_fetch_and_sub(&inflight, 1);
		if (pid == -1) {
			__sync_fetch_and_add(&forkerr, 1);
			msleep_us(1000);
			continue;
		}
		__sync_fetch_and_add(&nforks, 1);
		__sync_fetch_and_add(&forks_in_round, 1);
	}
	return NULL;
}

static void *
churner(void *arg)
{
	size_t len = 64 * 1024, i;
	char *p;

	(void)arg;
	while (!quit) {
		p = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED)
			continue;
		for (i = 0; i < len; i += 4096)
			p[i] = 1;
		munmap(p, len);
	}
	return NULL;
}

int
main(int argc, char *argv[])
{
	int secs = 600, nforkers = 4, nchurn = 2, nfds = 0, c, i;
	unsigned long rounds = 0, pstale = 0, busy = 0, mfail = 0;
	unsigned long minforks = (unsigned long)-1, maxforks = 0;
	struct ufs_args ua;
	struct stat st;
	pthread_t *th;
	time_t end;
	char *dev, *dir;

	while ((c = getopt(argc, argv, "c:f:n:t:v")) != -1) {
		switch (c) {
		case 'c': nchurn = atoi(optarg); break;
		case 'f': nforkers = atoi(optarg); break;
		case 'n': nfds = atoi(optarg); break;
		case 't': secs = atoi(optarg); break;
		case 'v': verbose = 1; break;
		default:
			fprintf(stderr, "usage: forkmount [-t secs] [-f forkers] "
			    "[-c churners] [-n fds] [-v] DEV DIR\n");
			return 2;
		}
	}
	if (argc - optind != 2) {
		fprintf(stderr, "forkmount: DEV DIR\n");
		return 2;
	}
	dev = argv[optind];
	dir = argv[optind + 1];

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANON, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	memset((void *)sh, 0, sizeof(*sh));
	for (i = 0; i < nfds; i++)
		if (open("/dev/null", O_RDONLY) == -1) {
			perror("open /dev/null");
			return 2;
		}
	srandom(getpid());
	if (chdir(dir) == -1 || (i = open("COVERED", O_WRONLY | O_CREAT,
	    0644)) == -1) {
		perror("create DIR/COVERED");
		return 2;
	}
	close(i);
	if (chdir("/") == -1)
		return 2;

	th = calloc(nforkers + nchurn, sizeof(*th));
	for (i = 0; i < nforkers; i++)
		pthread_create(&th[i], NULL, forker, NULL);
	for (i = 0; i < nchurn; i++)
		pthread_create(&th[nforkers + i], NULL, churner, NULL);

	printf("INFO forkmount forkers=%d churners=%d extra_fds=%d secs=%d "
	    "dev=%s dir=%s\n", nforkers, nchurn, nfds, secs, dev, dir);
	fflush(stdout);
	end = time(NULL) + secs;
	while (time(NULL) < end) {
		if (chdir(dir) == -1 || stat(".", &st) == -1) {
			perror("chdir/stat dir");
			break;
		}
		sh->cov_dev = st.st_dev;
		sh->cov_ino = st.st_ino;
		sh->round++;
		forks_in_round = 0;
		__sync_synchronize();
		sh->phase = PH_FORKING;

		msleep_us(random() % 2000);
		memset(&ua, 0, sizeof(ua));
		ua.fspec = dev;
		if (mount(MOUNT_FFS, dir, MNT_RDONLY, &ua) == -1) {
			mfail++;
			if (mfail < 5)
				printf("INFO mount: %s\n", strerror(errno));
			sh->phase = PH_STOP;
			msleep_us(10000);
		} else {
			if (stat(dir, &st) == -1) {
				perror("stat new root");
				st.st_dev = 0;
				st.st_ino = 0;
			}
			sh->new_dev = st.st_dev;
			sh->new_ino = st.st_ino;
			sh->mounted = sh->round;
			__sync_synchronize();
			sh->phase = PH_MOUNTED;

			msleep_us(1000 + random() % 2000);
			/* the mounting process's own cwd */
			if ((stat(".", &st) == 0 && st.st_dev == sh->cov_dev &&
			    st.st_ino == sh->cov_ino) ||
			    access("COVERED", F_OK) == 0) {
				pstale++;
				printf("FAIL parent cwd stale in round %d\n",
				    sh->round);
			}
		}
		sh->phase = PH_STOP;
		__sync_synchronize();
		/* forkers may be in fork(); wait until all have returned */
		while (inflight > 0)
			msleep_us(100);
		while (waitpid(-1, NULL, 0) > 0 || errno == EINTR)
			;
		if (forks_in_round < minforks)
			minforks = forks_in_round;
		if (forks_in_round > maxforks)
			maxforks = forks_in_round;
		if (chdir("/") == -1)
			perror("chdir /");
		while (unmount(dir, 0) == -1) {
			if (errno == EINVAL)	/* not mounted */
				break;
			busy++;
			if (busy % 100 == 1)
				printf("INFO unmount: %s\n", strerror(errno));
			msleep_us(10000);
			if (busy > 1000) {
				unmount(dir, MNT_FORCE);
				break;
			}
		}
		sh->phase = PH_IDLE;
		rounds++;
		if (verbose && rounds % 1000 == 0)
			printf("INFO round %lu forks %lu stale %lu ok %lu\n",
			    rounds, nforks, sh->stale, sh->ok);
		if (mfail > 20)
			break;
	}
	quit = 1;
	for (i = 0; i < nforkers + nchurn; i++)
		pthread_join(th[i], NULL);
	while (waitpid(-1, NULL, 0) > 0 || errno == EINTR)
		;
	unmount(dir, 0);

	printf("INFO rounds=%lu forks=%lu forkerr=%lu forks_per_round=%lu..%lu "
	    "ok=%lu stale=%lu (stat %lu marker %lu) other=%lu nomount=%lu "
	    "staterr=%lu parent_stale=%lu unmount_busy=%lu mount_fail=%lu\n",
	    rounds, nforks, forkerr, minforks == (unsigned long)-1 ? 0 :
	    minforks, maxforks, sh->ok, sh->stale, sh->stale_stat,
	    sh->stale_marker, sh->other, sh->nomount,
	    sh->staterr, pstale, busy, mfail);
	if (rounds == 0 || mfail > 20 || sh->ok == 0) {
		printf("FAIL forkmount no valid rounds (mount_fail=%lu)\n",
		    mfail);
		return 1;
	}
	if (sh->stale || pstale || sh->other) {
		printf("FAIL forkmount stale=%lu parent_stale=%lu other=%lu\n",
		    sh->stale, pstale, sh->other);
		return 1;
	}
	printf("OK forkmount rounds=%lu children=%lu stale=0\n", rounds,
	    sh->ok);
	return 0;
}
