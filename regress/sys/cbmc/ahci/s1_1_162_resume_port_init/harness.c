/*
 * ahci/s1_1_162_resume_port_init: the DVACT_RESUME arm of ahci_activate()
 * in sys/dev/ic/ahci.c (patch 1.162) reports and records port
 * initialization failures.
 *
 * Property: for every populated port whose ahci_port_init() fails on
 * resume, ap_state becomes AP_S_FATAL_ERROR (so ahci_ata_cmd rejects
 * later commands, ahci.c ~2840) and ahci_activate returns nonzero; a port
 * whose init succeeds keeps its state; when every port initializes,
 * ahci_activate returns what the children's resume returned.
 *
 * ahci.c is included.  Ports 0 and 1 of a softc are populated (the rest
 * are NULL, as for empty ports: ahci_port_alloc frees a port without a
 * device).  ahci_port_init is a model with an arbitrary result per call;
 * config_activate_children is a model that counts its calls and returns
 * an arbitrary value; register access (ahci_read/write/pread/pwrite) is
 * nobody.
 *
 * What this does NOT say (see s1_1_162_resume_children, the concern of
 * the review): that the other ports' children still resume.  The model
 * cannot show the system-wide effect of a nonzero return (config_suspend_all
 * and config_activate_children, subr_autoconf.c, stop at the first
 * failing device): those functions are not compiled here.
 *
 * Not covered: the register writes; the real ahci_port_init (only its
 * result matters here); DVACT_POWERDOWN and other actions; port
 * multipliers.
 */
#include "ahci.c"
#include "cbmc_harness.h"

int nondet_int(void);

static int init_failed[AHCI_MAX_PORTS];
static int children_calls;
static int children_rv;

int
model_port_init(struct ahci_softc *sc, u_int port)
{
	int rc = nondet_int();

	init_failed[port] = (rc != 0);
	return (rc);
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

	ap0 = CBMC_NEW(struct ahci_port);
	ap1 = CBMC_NEW(struct ahci_port);
	ap0->ap_state = AP_S_NORMAL;
	ap1->ap_state = AP_S_NORMAL;
	sc.sc_ports[0] = ap0;
	sc.sc_ports[1] = ap1;

	rv = ahci_activate(&sc.sc_dev, DVACT_RESUME);

	anyfail = init_failed[0] || init_failed[1];
	__CPROVER_assert(!init_failed[0] || ap0->ap_state == AP_S_FATAL_ERROR,
	    "port 0 failed to initialize on resume but is not fatal");
	__CPROVER_assert(!init_failed[1] || ap1->ap_state == AP_S_FATAL_ERROR,
	    "port 1 failed to initialize on resume but is not fatal");
	__CPROVER_assert(init_failed[0] || ap0->ap_state == AP_S_NORMAL,
	    "healthy port 0 changed state");
	__CPROVER_assert(init_failed[1] || ap1->ap_state == AP_S_NORMAL,
	    "healthy port 1 changed state");
	__CPROVER_assert(!anyfail || rv != 0,
	    "port init failure on resume not reported");
	__CPROVER_assert(anyfail || (children_calls == 1 && rv == children_rv),
	    "healthy resume does not return the children's result");
	return (0);
}
