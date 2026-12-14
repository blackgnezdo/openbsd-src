/*
 * wmesg: every thread's full sleep message.  ps(1) shows p_wmesg from
 * kinfo_proc, which is cut to KI_WMESGLEN - 1 = 7 characters, so
 * flt_noram1 and flt_noram3 both read "flt_nor".  This reads the
 * thread's struct proc through kvm (needs kern.allowkmem=1) and follows
 * p_wmesg to the whole string.
 *
 *   wmesg            pid tid comm wmesg, one line per sleeping thread
 *   wmesg -c W ...   only the count per named wmesg, plus "other"
 */
#define __need_process
#include <sys/types.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <err.h>
#include <fcntl.h>
#include <kvm.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char *argv[])
{
	char errbuf[_POSIX2_LINE_MAX], msg[64];
	struct kinfo_proc *kp;
	kvm_t *kd;
	int i, j, n, cflag = 0, *cnt = NULL, other = 0, nn = 0;
	char **name = NULL;

	if (argc > 1 && strcmp(argv[1], "-c") == 0) {
		cflag = 1;
		name = argv + 2;
		nn = argc - 2;
		if ((cnt = calloc(nn + 1, sizeof(*cnt))) == NULL)
			err(1, NULL);
	}
	kd = kvm_openfiles(NULL, NULL, NULL, O_RDONLY, errbuf);
	if (kd == NULL)
		errx(1, "kvm_openfiles: %s", errbuf);
	kp = kvm_getprocs(kd, KERN_PROC_KTHREAD | KERN_PROC_SHOW_THREADS,
	    0, sizeof(*kp), &n);
	if (kp == NULL)
		errx(1, "kvm_getprocs: %s", kvm_geterr(kd));
	for (i = 0; i < n; i++) {
		u_int64_t wp = 0;

		if (kp[i].p_tid == -1 || kp[i].p_wmesg[0] == '\0')
			continue;	/* process entry, or not asleep */
		if (kvm_read(kd, kp[i].p_paddr + offsetof(struct proc,
		    p_wmesg), &wp, sizeof(void *)) != sizeof(void *) ||
		    wp == 0 ||
		    kvm_read(kd, wp, msg, sizeof(msg) - 1) <= 0)
			strlcpy(msg, kp[i].p_wmesg, sizeof(msg));
		msg[sizeof(msg) - 1] = '\0';
		if (!cflag) {
			printf("%d %d %s %s\n", kp[i].p_pid, kp[i].p_tid,
			    kp[i].p_comm, msg);
			continue;
		}
		for (j = 0; j < nn; j++)
			if (strcmp(msg, name[j]) == 0)
				break;
		if (j < nn)
			cnt[j]++;
		else
			other++;
	}
	if (cflag) {
		for (j = 0; j < nn; j++)
			printf("%s=%d ", name[j], cnt[j]);
		printf("other=%d\n", other);
	}
	return 0;
}
