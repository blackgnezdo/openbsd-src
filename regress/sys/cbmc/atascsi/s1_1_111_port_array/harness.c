/*
 * atascsi/s1_1_111_port_array: atascsi_free() of sys/dev/ata/atascsi.c
 * (patch 1.111) frees the host port's LUN array together with the host
 * port, and nothing else is left behind.
 *
 * Property: a host port built as atascsi_probe builds it (ahp, ahp_ports
 * array of ahp_nports slots, one atascsi_port per LUN), detached LUN by
 * LUN in order 0..ahp_nports-1 as scsi_detach_target does, is completely
 * released: after the last LUN as_host_ports[port] is NULL, earlier LUNs
 * leave the host port in place, and --memory-leak-check finds no
 * unreleased object (ahp_ports leaked before the patch).  free(9)'s size
 * check also holds for the freed array (the size argument must match the
 * mallocarray size).
 *
 * atascsi.c is included.  ahp_nports is 1 (plain port) or 3 (stands for
 * the 16 ports of a multiplier); ata_free is a counter.  The objects are
 * made by the harness and freed only by the code under test; the
 * scaffolding (atascsi, bus, link, as_host_ports array) is static.
 *
 * Not covered: atascsi_probe itself building the objects (they are built
 * here as probe does, atascsi.c ~268-296: "malloc ahp, mallocarray ahp_ports
 * with ahp_nports entries"); detach in another order (the code relies on
 * the order, pre-existing, review note); LUN 1..n whose port was never
 * probed (their slot is NULL here, free(NULL) is accepted: modelled as
 * absent LUNs).
 */
#include "atascsi.c"
#include "cbmc_harness.h"

_Bool nondet_bool(void);

static struct atascsi as;
static struct scsibus_softc bus;
static struct scsi_link link;
static struct atascsi_host_port *ports[1];
static int free_calls;

static void
model_ata_free(void *cookie, int port, int lun)
{
	free_calls++;
}

static const struct atascsi_methods methods = {
	.ata_free = model_ata_free,
};

int
main(void)
{
	struct atascsi_host_port *ahp;
	int i, n;

	ahp = CBMC_NEW(struct atascsi_host_port);
	ahp->ahp_as = &as;
	ahp->ahp_port = 0;
	if (nondet_bool()) {
		n = ahp->ahp_nports = 1;
		ahp->ahp_ports = CBMC_NEW_ARRAY(struct atascsi_port *, 1);
	} else {
		n = ahp->ahp_nports = 3;
		ahp->ahp_ports = CBMC_NEW_ARRAY(struct atascsi_port *, 3);
	}
	for (i = 0; i < n; i++)
		ahp->ahp_ports[i] = CBMC_NEW(struct atascsi_port);

	as.as_methods = &methods;
	as.as_host_ports = ports;
	ports[0] = ahp;
	bus.sb_adapter_softc = &as;
	bus.sb_adapter_buswidth = 1;
	link.bus = &bus;
	link.target = 0;

	for (i = 0; i < n; i++) {
		link.lun = i;
		atascsi_free(&link);
		if (i < n - 1)
			__CPROVER_assert(ports[0] == ahp,
			    "host port released before its last LUN");
	}
	__CPROVER_assert(ports[0] == NULL, "host port still registered");
	__CPROVER_assert(free_calls == n, "adapter not told about every LUN");
	return (0);
}
