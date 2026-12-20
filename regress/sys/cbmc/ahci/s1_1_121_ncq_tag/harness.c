/*
 * ahci/s1_1_121_ncq_tag: ahci_port_read_ncq_error() of sys/dev/ic/ahci.c
 * (patch 1.121) together with its caller, ahci_port_intr().
 *
 * Property: whatever tag the device puts in the NCQ error log (page 10h),
 * the caller never indexes ap_ccbs[] with a slot that is not one of the
 * sc_ncmds - 1 data commands (the last entry is the error ccb), and the
 * log entry is never copied into a ccb outside that range.
 *
 * ahci.c is included.  Port, softc and the register file are modelled:
 * ahci_pread returns 0 (the port was idled before the call, see the
 * KASSERTs of ahci_get_err_ccb: SACT/CI == 0 and CMD.CR == 0), ahci_pwrite,
 * sc_port_start (succeeds) and ahci_port_stop have no effect.  The device is
 * ahci_poll: it either fails (nonzero, or ccb state ATA_S_ERROR) or has
 * written an arbitrary first byte of the log (err_regs.type, which holds
 * the NOTQUEUED bit and the 5-bit tag).  bus_dmamap_load of the DMA tag
 * may fail (NOWAIT); bus_dmamap_load/unload keep a loaded flag and
 * unload asserts that the map is loaded (patch 1.120, same function).
 * sc_ncmds is 4, standing for any controller with CAP.NCS < 32; tags are
 * 0..31, so tags 3 (the error ccb) and 4..31 (past the array) occur.
 *
 * Caller model: the lines of ahci_port_intr() after the recovery
 * (err_slot preset to -1 as a poison value, "if
 * (ahci_port_read_ncq_error(ap, &err_slot, ...)) goto failall;" as in the
 * version sent to hackers@ on 2026-12-19, and the ccb lookup and state
 * test) are copied into
 * caller_ncq_recovery(); the rest of ahci_port_intr is not run.
 *
 * Not covered: the rest of ahci_port_intr, real register behaviour,
 * concurrent interrupts, PMP ports other than the pmp_port argument,
 * sc_ncmds other than 4, the DMA scratch being touched by the device
 * after the poll.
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

/* The part of ahci_port_intr() that handles an NCQ error, copied. */
static void
caller_ncq_recovery(struct ahci_port *ap, u_int32_t ci_saved)
{
	struct ahci_ccb *ccb;
	int err_slot = -1;	/* ap_sactive != 0: "Must extract error from log page" */

	if (ahci_port_read_ncq_error(ap, &err_slot, ap->ap_pmp_ncq_port))
		return;		/* goto failall */

	__CPROVER_assert(err_slot >= 0,
	    "a zero return from ahci_port_read_ncq_error sets the slot");
	__CPROVER_assert(err_slot < (int)ap->ap_sc->sc_ncmds - 1,
	    "ahci_port_intr indexes ap_ccbs with a tag outside the data commands");
	ccb = &ap->ap_ccbs[err_slot];
	if (ccb->ccb_xa.state != ATA_S_ONCHIP) {
		return;		/* goto failall */
	}
}

int
main(void)
{
	struct ahci_port *ap;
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

	caller_ncq_recovery(ap, 1);

	__CPROVER_assert(!map_loaded, "NCQ log DMA map left loaded");
	return (0);
}
