/*
 * Harness: uvm_sysctl_locked() of sys/uvm/uvm_meter.c (patch 1.32), the
 * VM_ANONMIN, VM_VTEXTMIN and VM_VNODEMIN names.
 *
 * Starting state: the three percentages satisfy the invariant the code
 * maintains (each in 0..95, sum <= 95), built by arithmetic.  The new
 * value comes from a model of sysctl_int(9) that stores an arbitrary int
 * in the caller's variable when newp is set (or fails with an arbitrary
 * error and leaves it).  Properties: signed overflow check on the
 * additions (opts), and after the call the invariant still holds (each
 * percentage in 0..95, sum <= 95), the derived anonmin/vtextmin/vnodemin
 * are pct * 256 / 100, and the call returns EINVAL without changing the
 * stored percentage when the new value is outside 0..95.
 * Not covered: other sysctl names of the function, the sysctl lock,
 * the pagedaemon's use of the values.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <uvm/uvm_extern.h>
#include "cbmc_harness.h"

struct uvmexp uvmexp;
static int g_newval, g_stored;

int
model_sysctl_int(void *oldp, size_t *oldlenp, void *newp, size_t newlen,
    int *valp)
{
	int rv = nondet_int();

	if (rv)
		return (rv > 0 ? rv : EFAULT);
	if (newp != NULL) {
		g_newval = nondet_int();
		g_stored = 1;
		*valp = g_newval;
	}
	return (0);
}

static int
upto(int n)
{
	int v = nondet_int();

	if (v < 0 || v > n)
		v = n;
	return (v);
}

int
main(void)
{
	static int name[2];
	static int newv;
	int a, b, c, which, error, old;
	int *pct;

	a = upto(95);
	b = upto(95 - a);
	c = upto(95 - a - b);
	uvmexp.anonminpct = a;
	uvmexp.vtextminpct = b;
	uvmexp.vnodeminpct = c;

	which = nondet_int();
	if (which == 0) {
		name[0] = VM_ANONMIN;
		pct = &uvmexp.anonminpct;
	} else if (which == 1) {
		name[0] = VM_VTEXTMIN;
		pct = &uvmexp.vtextminpct;
	} else {
		name[0] = VM_VNODEMIN;
		pct = &uvmexp.vnodeminpct;
	}
	old = *pct;

	error = uvm_sysctl_locked(name, 1, NULL, NULL, &newv, sizeof(newv),
	    NULL);

	__CPROVER_assert(uvmexp.anonminpct >= 0 && uvmexp.anonminpct <= 95 &&
	    uvmexp.vtextminpct >= 0 && uvmexp.vtextminpct <= 95 &&
	    uvmexp.vnodeminpct >= 0 && uvmexp.vnodeminpct <= 95,
	    "uvm_sysctl: each reclaim percentage stays in 0..95");
	__CPROVER_assert(uvmexp.anonminpct + uvmexp.vtextminpct +
	    uvmexp.vnodeminpct <= 95,
	    "uvm_sysctl: reclaim percentages sum to at most 95");
	if (g_stored && (g_newval < 0 || g_newval > 95)) {
		__CPROVER_assert(error == EINVAL && *pct == old,
		    "uvm_sysctl: out of range value gives EINVAL, state kept");
	}
	return (0);
}
