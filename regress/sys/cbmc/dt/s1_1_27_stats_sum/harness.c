/*
 * dt/s1_1_27_stats_sum: dt_ioctl_get_stats() (patch 1.27) reports the sum
 * over all CPUs of the skipped-tick and recursion counters, and of the
 * read/drop counters.
 *
 * dt_dev.c is included (struct dt_softc is private to it).  The softc is
 * a static object; ncpusfound is 1..3 and the per-CPU counters of the
 * first ncpusfound CPUs are arbitrary 32 bit values.  Properties: each
 * dtst_ field equals the sum of the per-CPU counters (64 bit sum, no
 * overflow possible with three 32 bit terms), the call returns 0.
 * Not covered: concurrent updates of the counters, ncpusfound > 3
 * (each CPU is the same code), the other ioctls.
 */
/* MAXCPUS is 1 without MULTIPROCESSOR; the sum needs more than one CPU. */
#define MULTIPROCESSOR 1
#include "cbmc_harness.h"
#include "dt_dev.c"

static struct dt_softc sc;

int
main(void)
{
	struct dtioc_stat st;
	uint64_t rd = 0, dr = 0, sk = 0, rc = 0;
	int i, error;

	ncpusfound = 1 + (int)(nondet_uint() % 3);
	for (i = 0; i < 3; i++) {
		sc.ds_cpu[i].dc_dropevt = nondet_uint();
		sc.ds_cpu[i].dc_skiptick = nondet_uint();
		sc.ds_cpu[i].dc_recurevt = nondet_uint();
		sc.ds_cpu[i].dc_readevt = nondet_uint();
		if (i < ncpusfound) {
			rd += sc.ds_cpu[i].dc_readevt;
			dr += sc.ds_cpu[i].dc_dropevt;
			sk += sc.ds_cpu[i].dc_skiptick;
			rc += sc.ds_cpu[i].dc_recurevt;
		}
	}
	memset(&st, 0xa5, sizeof(st));

	error = dt_ioctl_get_stats(&sc, &st);

	__CPROVER_assert(error == 0, "dt_ioctl_get_stats: returns 0");
	__CPROVER_assert(st.dtst_readevt == rd, "dt stats: readevt is the sum over CPUs");
	__CPROVER_assert(st.dtst_dropevt == dr, "dt stats: dropevt is the sum over CPUs");
	__CPROVER_assert(st.dtst_skiptick == sk, "dt stats: skiptick is the sum over CPUs");
	__CPROVER_assert(st.dtst_recurevt == rc, "dt stats: recurevt is the sum over CPUs");
	return 0;
}
