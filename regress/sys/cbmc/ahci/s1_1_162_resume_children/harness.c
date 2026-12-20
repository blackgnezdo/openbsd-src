/*
 * ahci/s1_1_162_resume_children: the concern of review 1.162, stated as a
 * property of the DVACT_RESUME arm of ahci_activate() in sys/dev/ic/ahci.c.
 *
 * Property: when the initialization of one port fails on resume, the
 * controller's children (the scsibus of the healthy ports and their sd)
 * are still resumed: config_activate_children is called.  Without that a
 * healthy disk behind the same controller never gets its resume action
 * (sd.c SSS_START) and, since the controller now returns an error,
 * config_activate_children/config_suspend_all (subr_autoconf.c) stop
 * resuming the later siblings.  Model as in s1_1_162_resume_port_init.
 *
 * Expected result VERIFIED with the fixup 74638893643 (it resumes the
 * children as stock did).  The series1 version of 1.162 skipped them
 * ("if (rv == 0) rv = config_activate_children()") and is VIOLATED here:
 * mutant_hunk_skip_children.
 *
 * Not covered: subr_autoconf.c behaviour, sd/scsibus resume.
 */
#include "ahci.c"
#include "cbmc_harness.h"

int nondet_int(void);

static int init_failed[AHCI_MAX_PORTS];
static int children_calls;
static int children_rv;
static int init_calls[AHCI_MAX_PORTS];
static int printf_calls;

int
model_port_init(struct ahci_softc *sc, u_int port)
{
	int rc = nondet_int();

	__CPROVER_assert(port < 2, "ahci_port_init only on a populated port");
	init_calls[port]++;
	init_failed[port] = (rc != 0);
	return (rc);
}

int
model_printf(const char *fmt, ...)
{
	printf_calls++;
	return (0);
}

int
model_activate_children(struct device *self, int act)
{
	children_calls++;
	children_rv = nondet_int();
	return (children_rv);
}

int
main(void)
{
	static struct ahci_softc sc;
	struct ahci_port *ap0, *ap1;
	int rv, anyfail;
	u_int32_t st0, st1;


	ap0 = CBMC_NEW(struct ahci_port);
	ap1 = CBMC_NEW(struct ahci_port);
	/* any state a port can be in when the system suspended */
	ap0->ap_state = nondet_uint() % 5;
	ap1->ap_state = nondet_uint() % 5;
	ap0->ap_sc = &sc;
	ap1->ap_sc = &sc;
	st0 = ap0->ap_state;
	st1 = ap1->ap_state;
	sc.sc_ports[0] = ap0;
	sc.sc_ports[1] = ap1;

	rv = ahci_activate(&sc.sc_dev, DVACT_RESUME);

	anyfail = init_failed[0] || init_failed[1];
	__CPROVER_assert(children_calls == 1,
	    "children not resumed after a port init failure");
	return (0);
}
