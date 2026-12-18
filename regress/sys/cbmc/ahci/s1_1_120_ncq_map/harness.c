/*
 * ahci/s1_1_120_ncq_map: ahci_port_read_ncq_error() of sys/dev/ic/ahci.c
 * (patch 1.120) unloads the NCQ log DMA map only when it was loaded.
 *
 * Property: bus_dmamap_unload is never called on a map that is not
 * loaded (a failed ahci_load_prdt leaves it unloaded), the map is not
 * left loaded on return, and the error ccb is handed back
 * (ahci_put_err_ccb ran: ap_err_busy == 0, saved command state restored).
 *
 * ahci.c is included; model as in ahci/s1_1_121_ncq_tag: sc_ncmds 4,
 * ahci_pread 0, ahci_poll arbitrary (fails, or writes an arbitrary first
 * log byte and ccb state ERROR/COMPLETE), bus_dma tag whose load may fail
 * and whose unload asserts that the map is loaded.  Only the callee is
 * run; its caller is in s1_1_121_ncq_tag.
 *
 * Not covered: MD busdma (a real unload of an unloaded map is only
 * harmful on iommu/bounce implementations), the tag range check (1.121),
 * the caller.
 */
#include "ahci.c"
#include "cbmc_harness.h"

#define NCMDS	4

unsigned char nondet_uchar(void);
int nondet_int(void);

static struct ahci_softc sc;
static struct bus_dma_tag dmat;
static int map_loaded;
static int dmamap_load_calls;

u_int32_t
model_pread(struct ahci_port *ap, bus_size_t r)
{
	return (0);
}

int
model_port_start(struct ahci_port *ap, int fre_only)
{
	return (0);
}

int
model_poll(struct ahci_ccb *ccb, int timeout, void (*timeout_fn)(void *))
{
	struct ata_log_page_10h *log =
	    (struct ata_log_page_10h *)ccb->ccb_port->ap_err_scratch;
	int rv = nondet_int();

	if (rv != 0)
		return (rv);
	log->err_regs.type = nondet_uchar();
	ccb->ccb_xa.state = nondet_int() ? ATA_S_ERROR : ATA_S_COMPLETE;
	return (0);
}

int
model_dmamap_load(bus_dma_tag_t t, bus_dmamap_t map, void *buf,
    bus_size_t buflen, struct proc *p, int flags)
{
	if (nondet_int())
		return (ENOMEM);
	map_loaded = 1;
	map->dm_mapsize = buflen;
	map->dm_nsegs = 1;
	map->dm_segs[0].ds_len = buflen;
	return (0);
}

void
model_dmamap_unload(bus_dma_tag_t t, bus_dmamap_t map)
{
	__CPROVER_assert(map_loaded, "bus_dmamap_unload of a map that is not loaded");
	map_loaded = 0;
}

void
model_dmamap_sync(bus_dma_tag_t t, bus_dmamap_t map, bus_addr_t off,
    bus_size_t len, int ops)
{
}

int
main(void)
{
	struct ahci_port *ap;
	int err_slot;
	struct ahci_ccb *ccbs;
	int i;

	dmat._dmamap_load = model_dmamap_load;
	dmat._dmamap_unload = model_dmamap_unload;
	dmat._dmamap_sync = model_dmamap_sync;

	sc.sc_dmat = &dmat;
	sc.sc_port_start = model_port_start;
	sc.sc_ncmds = NCMDS;

	ap = CBMC_NEW(struct ahci_port);
	ap->ap_sc = &sc;
	ccbs = CBMC_NEW_ARRAY(struct ahci_ccb, NCMDS);
	ap->ap_ccbs = ccbs;
	for (i = 0; i < NCMDS; i++) {
		ccbs[i].ccb_port = ap;
		ccbs[i].ccb_slot = i;
		ccbs[i].ccb_xa.state = ATA_S_ONCHIP;
		ccbs[i].ccb_dmamap = CBMC_NEW(struct bus_dmamap);
		ccbs[i].ccb_cmd_hdr = CBMC_NEW(struct ahci_cmd_hdr);
		ccbs[i].ccb_cmd_table = CBMC_NEW(struct ahci_cmd_table);
	}
	ap->ap_ccb_err = &ccbs[NCMDS - 1];
	ap->ap_err_scratch = (u_int8_t *)CBMC_NEW(struct ata_log_page_10h);
	ap->ap_sactive = 1;		/* NCQ commands outstanding */
	ap->ap_state = AP_S_NORMAL;
	ap->ap_pmp_ncq_port = nondet_uchar() & 0xf;

	err_slot = -1;
	ahci_port_read_ncq_error(ap, &err_slot, ap->ap_pmp_ncq_port);

	__CPROVER_assert(ap->ap_err_busy == 0, "error ccb not handed back");
	__CPROVER_assert(ap->ap_sactive == 1, "saved NCQ state not restored");

	__CPROVER_assert(!map_loaded, "NCQ log DMA map left loaded");
	return (0);
}
