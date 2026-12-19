/*
 * dev/s1_1_123_missing_bus: the firmware topology event handlers of
 * sys/dev/pci/mfii.c (patch 1.123) must not use a SCSI bus, or the
 * physical drive state, that attach did not set up.
 *
 * mfii.c is included.  Three states, each a separate scenario:
 *  0: the real mfii_syspd fails (mfii_mgmt, hence mfii_dev_handles_update,
 *     returns an error): it frees sc->sc_pd and returns 1;
 *  1: sc_pd exists but config_found attached no bus (pd_scsibus NULL);
 *  2: the LD bus did not attach (sc_scsibus NULL).
 * Then one real handler runs: for states 0 and 1 one of
 * mfii_aen_pd_insert, mfii_aen_pd_remove, mfii_aen_pd_state_change with
 * zeroed event arguments (and for state 1/2 after a mgmt that fails or
 * not); for state 2 mfii_aen_ld_update, with a configuration that
 * would attach logical disk target 1.  scsi_probe_target, scsi_activate
 * and scsi_detach_target are models that assert the bus is not NULL
 * (the kernel functions dereference it).  A freed sc_pd is caught by
 * CBMC's pointer check.
 *
 * Property: with the bus missing no handler dereferences the freed or
 * NULL sc_pd, and none calls the scsi functions on a NULL bus.
 *
 * Not covered: the rest of the aen task (mfii_aen, event decoding), the
 * sensors (mfii_init_ld_sensor is a no-op model), other event argument
 * values, concurrency of the task with attach, the case where the bus
 * exists (the handlers' normal work).
 */
#include "cbmc_harness.h"
#include "mfii.c"

static struct mfii_softc g_sc;

int
model_mgmt(struct mfii_softc *sc, uint32_t opc, const union mfi_mbox *mbox,
    void *buf, size_t len, int flags)
{
	return (EIO);
}

int
model_get_cfg(struct mfii_softc *sc)
{
	struct mfi_conf *cfg = CBMC_NEW(struct mfi_conf);
	struct mfi_ld_cfg *ld = CBMC_NEW_ARRAY(struct mfi_ld_cfg, 1);

	cfg->mfc_no_ld = 1;
	ld[0].mlc_prop.mlp_ld.mld_target = 1;
	sc->sc_cfg = cfg;
	sc->sc_ld_cfg = ld;
	return (0);
}

void
model_noop(struct mfii_softc *sc, int ld)
{
}

int
model_probe(struct scsibus_softc *sb, int target)
{
	__CPROVER_assert(sb != NULL, "scsi_probe_target gets a bus");
	return (0);
}

int
model_activate(struct scsibus_softc *sb, int target, int lun, int how)
{
	__CPROVER_assert(sb != NULL, "scsi_activate gets a bus");
	return (0);
}

int
model_detach(struct scsibus_softc *sb, int target, int flags)
{
	__CPROVER_assert(sb != NULL, "scsi_detach_target gets a bus");
	return (0);
}

static void
pd_handler(int which)
{
	struct mfi_evtarg_pd_address *a = CBMC_NEW(struct mfi_evtarg_pd_address);
	struct mfi_evtarg_pd_state *s = CBMC_NEW(struct mfi_evtarg_pd_state);

	switch (which) {
	case 0:
		mfii_aen_pd_insert(&g_sc, a);
		break;
	case 1:
		mfii_aen_pd_remove(&g_sc, a);
		break;
	default:
		mfii_aen_pd_state_change(&g_sc, s);
		break;
	}
}

int
main(void)
{
	int which = nondet_uint() & 3;

	memset(g_sc.sc_target_lds, -1, sizeof(g_sc.sc_target_lds));
	switch (nondet_uint() & 3) {
	case 0:
		__CPROVER_assert(mfii_syspd(&g_sc) == 1, "the syspd attach failed");
		pd_handler(which);
		break;
	case 1:
		g_sc.sc_pd = CBMC_NEW(struct mfii_pd_softc);
		pd_handler(which);
		break;
	default:
		mfii_aen_ld_update(&g_sc);
		break;
	}
	return (0);
}
