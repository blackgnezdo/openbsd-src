/*
 * ahci/s1_1_162_resume_port_init: the DVACT_RESUME arm of ahci_activate()
 * in sys/dev/ic/ahci.c (patch 1.162) reports and records port
 * initialization failures (series1 1.162 with the fixup 74638893643).
 *
 * Properties: (1) for every populated port whose ahci_port_init() fails on
 * resume, ap_state becomes AP_S_FATAL_ERROR (so ahci_ata_cmd rejects
 * later commands, "ap_state == AP_S_FATAL_ERROR" -> failcmd); (2) a port
 * whose init succeeds keeps its state, whatever it was; (3) every
 * populated port is initialized exactly once and an unpopulated one never
 * (a failure does not stop the loop); (4) each failed port is reported
 * once on the console (printf is a counting model); (5) the children are
 * resumed once and ahci_activate returns what they returned, whether or
 * not a port failed.  Rechecked 2026-12-20 after 1.121 (399ac1cefc4):
 * ahci_activate and ahci_port_init are unchanged by it.
 *
 * ahci.c is included.  Ports 0 and 1 of a softc are populated (the rest
 * are NULL, as for empty ports: ahci_port_alloc frees a port without a
 * device).  ahci_port_init is a model with an arbitrary result per call;
 * config_activate_children is a model that counts its calls and returns
 * an arbitrary value; register access (ahci_read/write/pread/pwrite) is
 * nobody.
 *
 * Not said: that a failed port can recover (AP_S_FATAL_ERROR is never
 * cleared in ahci.c, so a disk that comes back stays dead until reboot);
 * that the sd on a failed port copes with the rejected commands (sd.c).
 *
 * Not covered: the order of the GHC writes against the port loop and the
 * children (ahci_write is nobody); the register writes; the real ahci_port_init (only its
 * result matters here); DVACT_POWERDOWN and other actions; port
 * multipliers.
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
	__CPROVER_assert(!init_failed[0] || ap0->ap_state == AP_S_FATAL_ERROR,
	    "port 0 failed to initialize on resume but is not fatal");
	__CPROVER_assert(!init_failed[1] || ap1->ap_state == AP_S_FATAL_ERROR,
	    "port 1 failed to initialize on resume but is not fatal");
	__CPROVER_assert(init_failed[0] || ap0->ap_state == st0,
	    "healthy port 0 changed state");
	__CPROVER_assert(init_failed[1] || ap1->ap_state == st1,
	    "healthy port 1 changed state");
	__CPROVER_assert(init_calls[0] == 1 && init_calls[1] == 1,
	    "every populated port is initialized once, whatever the others do");
	__CPROVER_assert(printf_calls == init_failed[0] + init_failed[1],
	    "each port that failed to resume is reported once on the console");
	__CPROVER_assert(children_calls == 1 && rv == children_rv,
	    "resume reaches the children whether or not a port failed");
	return (0);
}
