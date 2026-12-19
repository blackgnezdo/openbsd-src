/*
 * atascsi/s1_1_112_nosleep: atascsi_cmd() -> atascsi_disk_cmd() in
 * sys/dev/ata/atascsi.c (patch 1.112) must pass SCSI_NOSLEEP on to the
 * controller as ATA_F_NOWAIT: ahci_load_prdt() and sili_load_prdt() map
 * the data with BUS_DMA_NOWAIT when the flag is set and BUS_DMA_WAITOK
 * otherwise (ahci.c, sili.c), and a request that arrives from interrupt
 * context (the SCSI layer's xsh handlers always use SCSI_NOSLEEP) must
 * not sleep in the map load.
 *
 * atascsi.c is included.  One disk port on a one-port bus, behind the
 * adapter's ata_cmd method, which is a model standing for the controller
 * driver: it records the transfer it gets and checks its flags.  The
 * request is a read or write of any of the 6/10/12/16-byte forms with
 * arbitrary scsi_xfer flags (NOSLEEP, POLL, DATA_IN/OUT), an arbitrary
 * decoded lba and sector count (scsi_cmd_rw_decode is a model), and an
 * arbitrary NCQ capability and tag.
 *
 * Property: whenever the transfer reaches the controller, ATA_F_NOWAIT is
 * set exactly when the request had SCSI_NOSLEEP; the read/write
 * direction and ATA_F_POLL (for SCSI_POLL) are intact.
 *
 * Not covered: the controller's use of the flag (ahci_load_prdt's
 * bus_dmamap_load call); the ATAPI, passthrough and the other disk
 * commands (they do not call ata_exec with a data map from this
 * function, review note on ATAPI/passthrough); requests that atascsi
 * rejects before ata_exec (bad lba or count: not forwarded).
 */
#include "atascsi.c"
#include "cbmc_harness.h"

_Bool nondet_bool(void);
unsigned nondet_uint(void);
unsigned long long nondet_ulonglong(void);
unsigned char nondet_uchar(void);

static struct atascsi as;
static struct scsibus_softc bus;
static struct scsi_link link;
static struct atascsi_host_port *ports[1];
static struct scsi_xfer xs;
static struct ata_xfer xa;
static int g_cmds;

void
model_rw_decode(struct scsi_generic *cmd, u_int64_t *lba, u_int32_t *count)
{
	*lba = nondet_ulonglong();
	*count = nondet_uint();
}

static void
model_ata_cmd(struct ata_xfer *x)
{
	g_cmds++;
	__CPROVER_assert(x == &xa, "the transfer is the request's");
	__CPROVER_assert(!!(x->flags & ATA_F_NOWAIT) ==
	    !!(xs.flags & SCSI_NOSLEEP),
	    "ATA_F_NOWAIT is set exactly when the request cannot sleep");
	__CPROVER_assert(!!(x->flags & ATA_F_POLL) == !!(xs.flags & SCSI_POLL),
	    "ATA_F_POLL follows SCSI_POLL");
	__CPROVER_assert((x->flags & (ATA_F_READ | ATA_F_WRITE)) != 0 &&
	    (x->flags & (ATA_F_READ | ATA_F_WRITE)) !=
	    (ATA_F_READ | ATA_F_WRITE), "one data direction");
}

static const struct atascsi_methods methods = {
	.ata_cmd = model_ata_cmd,
};

int
main(void)
{
	static struct atascsi_host_port ahp;
	static struct atascsi_port *aps[1];
	static struct atascsi_port ap;
	static struct ata_fis_h2d fis;
	static const unsigned char ops[] = {
	    READ_COMMAND, READ_10, READ_12, READ_16,
	    WRITE_COMMAND, WRITE_10, WRITE_12, WRITE_16 };

	ap.ap_type = ATA_PORT_T_DISK;
	ap.ap_features = nondet_bool() ? ATA_PORT_F_NCQ : 0;
	ap.ap_ncqdepth = nondet_uchar();
	aps[0] = &ap;
	ahp.ahp_as = &as;
	ahp.ahp_nports = 1;
	ahp.ahp_ports = aps;
	ports[0] = &ahp;
	as.as_methods = &methods;
	as.as_host_ports = ports;
	bus.sb_adapter_softc = &as;
	bus.sb_adapter_buswidth = 1;
	link.bus = &bus;
	link.target = 0;
	link.lun = 0;

	xa.fis = &fis;
	xa.tag = nondet_uchar();
	xs.sc_link = &link;
	xs.io = &xa;
	xs.cmd.opcode = ops[nondet_uint() % 8];
	xs.flags = nondet_uint() & (SCSI_NOSLEEP | SCSI_POLL);
	xs.timeout = nondet_uint();

	atascsi_cmd(&xs);
	return (0);
}
