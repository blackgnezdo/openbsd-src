/*
 * atascsi/s1_1_110_missing_port: atascsi_lookup_port() and atascsi_probe()
 * of sys/dev/ata/atascsi.c (patch 1.110) never dereference an absent host
 * port.
 *
 * Property: for any target (inside or outside the bus width) and any lun,
 * with any subset of as_host_ports[] absent (NULL):
 *  - atascsi_lookup_port returns NULL unless the target is in range, its
 *    host port exists and lun < ahp_nports, in which case it returns that
 *    host port's ahp_ports[lun];
 *  - atascsi_probe returns ENXIO exactly when the target is out of range
 *    or lun > 0 and (the host port is absent or lun >= ahp_nports), and
 *    calls the adapter's ata_probe only for a port that exists in that
 *    sense (a probe of lun 0 creates the host port, so lun 0 is always
 *    forwarded);
 *  - no NULL dereference (CBMC pointer checks).
 *
 * atascsi.c is included.  Bus of 2 ports; each as_host_ports[] entry is
 * absent or a host port with ahp_nports 1 (plain port) or 3 (stands for
 * the 16 ports of a multiplier) whose LUN slots are each absent or
 * present.  ata_probe is a model reporting no device (ATA_PORT_T_NONE:
 * probe then returns ENODEV through the "unsupported" exit, so the
 * identify path is not entered), ata_free a counter.
 *
 * Not covered: the rest of atascsi_probe (identify, queue depth, the
 * creation of the host port), atascsi_cmd (it only calls lookup_port and
 * handles NULL with atascsi_done(XS_DRIVER_STUFFUP): checked by reading),
 * scsi layer callers (scsi_probe_link).
 */
#include "atascsi.c"
#include "cbmc_harness.h"

#define BUSWIDTH	2

_Bool nondet_bool(void);
unsigned nondet_uint(void);

static struct atascsi as;
static struct scsibus_softc bus;
static struct scsi_link link;
static struct atascsi_host_port *ports[BUSWIDTH];
static int probe_calls, free_calls;

static int
model_ata_probe(void *cookie, int port, int lun)
{
	struct atascsi_host_port *ahp = as.as_host_ports[port];

	probe_calls++;
	__CPROVER_assert(port >= 0 && port < BUSWIDTH,
	    "ata_probe for a port outside the bus");
	__CPROVER_assert(lun == 0 || (ahp != NULL && lun < ahp->ahp_nports),
	    "ata_probe for a LUN of an absent host port");
	return (ATA_PORT_T_NONE);
}

static void
model_ata_free(void *cookie, int port, int lun)
{
	free_calls++;
}

static const struct atascsi_methods methods = {
	.ata_probe = model_ata_probe,
	.ata_free = model_ata_free,
};

static struct atascsi_host_port *
make_host_port(int port)
{
	struct atascsi_host_port *ahp;
	int i;

	if (nondet_bool())
		return (NULL);
	ahp = CBMC_NEW(struct atascsi_host_port);
	ahp->ahp_as = &as;
	ahp->ahp_port = port;
	if (nondet_bool()) {
		ahp->ahp_nports = 1;
		ahp->ahp_ports = CBMC_NEW_ARRAY(struct atascsi_port *, 1);
	} else {
		ahp->ahp_nports = 3;
		ahp->ahp_ports = CBMC_NEW_ARRAY(struct atascsi_port *, 3);
	}
	for (i = 0; i < ahp->ahp_nports; i++)
		if (nondet_bool())
			ahp->ahp_ports[i] = CBMC_NEW(struct atascsi_port);
	return (ahp);
}

int
main(void)
{
	struct atascsi_port *got;
	struct atascsi_host_port *ahp;
	unsigned target = nondet_uint(), lun = nondet_uint();
	int rv, valid_target, valid_lun;

	if (target > BUSWIDTH)
		target = BUSWIDTH;	/* BUSWIDTH: first target outside the bus */
	if (lun > 4)
		lun = 4;		/* 4: outside every ahp_nports */

	as.as_methods = &methods;
	as.as_host_ports = ports;
	ports[0] = make_host_port(0);
	ports[1] = make_host_port(1);
	bus.sb_adapter_softc = &as;
	bus.sb_adapter_buswidth = BUSWIDTH;
	link.bus = &bus;
	link.target = target;
	link.lun = lun;

	valid_target = target < BUSWIDTH;
	ahp = valid_target ? ports[target] : NULL;
	valid_lun = ahp != NULL && lun < ahp->ahp_nports;

	got = atascsi_lookup_port(&link);
	if (!valid_target || !valid_lun)
		__CPROVER_assert(got == NULL, "lookup_port found a LUN that does not exist");
	else
		__CPROVER_assert(got == ahp->ahp_ports[lun],
		    "lookup_port returned the wrong LUN");

	rv = atascsi_probe(&link);
	if (!valid_target || (lun > 0 && !valid_lun)) {
		__CPROVER_assert(rv == ENXIO, "probe of an absent port/LUN not rejected");
		__CPROVER_assert(probe_calls == 0 && free_calls == 0,
		    "adapter called for a rejected probe");
	} else {
		__CPROVER_assert(rv == ENODEV && probe_calls == 1,
		    "probe of an existing port not forwarded to the adapter");
	}
	return (0);
}
