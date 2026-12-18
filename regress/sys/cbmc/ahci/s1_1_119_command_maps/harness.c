/*
 * ahci/s1_1_119_command_maps: ahci_port_free() of sys/dev/ic/ahci.c
 * (patch 1.119) destroys the DMA map of every command that has one.
 *
 * Property: after ahci_port_free every bus_dmamap_create'd command map
 * has been destroyed, each exactly once, whether or not its ccb is on
 * the free list (a command still owned by the port, e.g. hung or timed
 * out, is not), and the port is gone from sc_ports[].
 *
 * ahci.c is included.  Port with sc_ncmds = 3 ccbs (an array made by
 * mallocarray, zeroed).  ahci_port_alloc creates maps in order and frees
 * the port on the first failure, so ccbs 0..k-1 have a map, k = 0..3;
 * only k == 3 has an error ccb (ap_ccb_err = last, taken off the free
 * list).  Each created ccb is on the free list (state PUT) or off it
 * (state ONCHIP) arbitrarily; ahci_put_ccb and ahci_get_ccb are real.
 * The maps are CBMC_NEW objects the harness keeps, so a skipped destroy
 * is seen as a leaked map; the bus_dma tag's destroy model flags a map
 * and asserts it was not flagged already.  No DMA memory (rfis, command
 * list, tables, scratch) is attached: ahci_dmamem_free is not reached.
 *
 * Not covered: sc_ncmds other than 3; the port-alloc paths that build
 * the state (assumed: maps in order, ap_ccbs zeroed, ahci.c ~576-613);
 * the DMA memory frees; concurrency with a completing command.
 */
#include "ahci.c"
#include "cbmc_harness.h"

#define NCMDS	3

_Bool nondet_bool(void);
unsigned nondet_uint(void);

static struct ahci_softc sc;
static struct bus_dma_tag dmat;
static int ndestroyed;

void
model_dmamap_destroy(bus_dma_tag_t t, bus_dmamap_t map)
{
	__CPROVER_assert(map->_dm_npages == 0, "bus_dmamap_destroy: map destroyed twice");
	map->_dm_npages = 1;
	ndestroyed++;
}

int
main(void)
{
	struct ahci_port *ap;
	struct ahci_ccb *ccbs;
	bus_dmamap_t maps[NCMDS];
	unsigned k = nondet_uint();
	int i, ncreated;

	if (k > NCMDS)
		k = NCMDS;
	ncreated = k;

	dmat._dmamap_destroy = model_dmamap_destroy;
	sc.sc_dmat = &dmat;
	sc.sc_ncmds = NCMDS;

	ap = CBMC_NEW(struct ahci_port);
	ap->ap_sc = &sc;
	ccbs = CBMC_NEW_ARRAY(struct ahci_ccb, NCMDS);
	ap->ap_ccbs = ccbs;
	TAILQ_INIT(&ap->ap_ccb_free);
	for (i = 0; i < ncreated; i++) {
		maps[i] = CBMC_NEW(struct bus_dmamap);
		ccbs[i].ccb_dmamap = maps[i];
		ccbs[i].ccb_slot = i;
		ccbs[i].ccb_port = ap;
		if (i == NCMDS - 1) {
			/* grab a ccb for use during error recovery */
			ap->ap_ccb_err = &ccbs[i];
			ccbs[i].ccb_xa.state = ATA_S_COMPLETE;
		} else if (nondet_bool()) {
			ccbs[i].ccb_xa.state = ATA_S_PUT;
			TAILQ_INSERT_TAIL(&ap->ap_ccb_free, &ccbs[i],
			    ccb_entry);
		} else {
			ccbs[i].ccb_xa.state = ATA_S_ONCHIP;
		}
	}
	sc.sc_ports[0] = ap;

	ahci_port_free(&sc, 0);

	__CPROVER_assert(sc.sc_ports[0] == NULL, "port still in sc_ports");
	for (i = 0; i < ncreated; i++)
		__CPROVER_assert(maps[i]->_dm_npages == 1,
		    "DMA map of a command leaked: bus_dmamap_destroy skipped");
	__CPROVER_assert(ndestroyed == ncreated, "maps destroyed != maps created");
	return (0);
}
