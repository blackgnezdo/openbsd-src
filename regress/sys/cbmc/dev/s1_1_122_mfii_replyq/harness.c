/*
 * dev/s1_1_122_mfii_replyq: the firmware command limit handling of
 * mfii_attach() in sys/dev/pci/mfii.c (patch 1.122).
 *
 * mfii.c is included and the real mfii_attach runs, on a static softc,
 * with the hardware reads modelled as arbitrary: OSP3 (scratchpad 3)
 * and the firmware state word are arbitrary 32 bit values (OSP2, the chain
 * frame size, is fixed at 0: only the sgl count, not under test, depends on it), so the
 * firmware command limit (low 16 bits of OSP3, or of the state word when
 * that is 0) is any value 0..65535.  The device is found (mfii_find_iop
 * returns the 3.5 iop), mfii_transition_firmware succeeds, register
 * writes have no effect, pci_mapreg_map and the interrupt mapping may
 * fail (those paths return from attach).  mfii_dmamem_alloc is a model
 * that records what it is asked for: the first allocation (sense memory)
 * succeeds with a dummy object, the second (the reply post queue) checks
 * the queue depth the code chose and fails, so that attach unwinds
 * through free_sense (mfii_dmamem_free is a no-op model); every later allocation is out of reach.
 *
 * Properties: when attach allocates anything, the firmware limit was
 * at least 2, sc_max_cmds is between 1 and 1023 and is min(limit, 1024)
 * - 1; at the reply post queue allocation the depth is a multiple of 16,
 * covers every command slot (>= sc_max_cmds + 1) and fits the 16 bit
 * field mfii_initialise_firmware programs (htole16(depth), <= 0xffff);
 * a limit below 2 allocates nothing.
 *
 * Not covered: the rest of attach after the reply queue (the
 * initialisation frame itself, ccb arrays, interrupts), the register
 * layout of the other iop variants, mfii_transition_firmware failing,
 * the sgl computation beyond the loop bound.
 */
#include "cbmc_harness.h"
#include "mfii.c"

static struct mfii_softc g_sc;
static int g_allocs;
static u_int g_scpad3, g_scpad2, g_state;
static u_int g_fw;

const struct mfii_iop *
model_find_iop(struct pci_attach_args *pa)
{
	return (&mfii_iop_35);
}

u_int32_t
model_read(struct mfii_softc *sc, bus_size_t r)
{
	if (r == MFII_OSP3)
		return (g_scpad3);
	if (r == MFII_OSP2)
		return (g_scpad2);
	return (g_state);
}

u_int32_t
model_fw_state(struct mfii_softc *sc)
{
	return (g_state);
}

struct mfii_dmamem *
model_dmamem_alloc(struct mfii_softc *sc, size_t size)
{
	static struct mfii_dmamem dummy;

	g_allocs++;
	__CPROVER_assert(g_fw >= 2,
	    "mfii_attach allocates only for a firmware limit of at least 2");
	__CPROVER_assert(sc->sc_max_cmds >= 1 && sc->sc_max_cmds <= 1023 &&
	    sc->sc_max_cmds == (g_fw < 1024 ? g_fw : 1024) - 1,
	    "sc_max_cmds is min(limit, 1024) - 1 and at least 1");
	if (g_allocs == 1)
		return (&dummy);
	/* the reply post queue */
	__CPROVER_assert(sc->sc_reply_postq_depth % 16 == 0 &&
	    sc->sc_reply_postq_depth >= sc->sc_max_cmds + 1 &&
	    sc->sc_reply_postq_depth <= 0xffff &&
	    size == sc->sc_reply_postq_depth * sizeof(struct mpii_reply_descr),
	    "reply queue depth: multiple of 16, covers all commands, fits 16 bits");
	return (NULL);
}

void
model_dmamem_free(struct mfii_softc *sc, struct mfii_dmamem *m)
{
}

int
main(void)
{
	static struct pci_attach_args pa;

	g_scpad3 = nondet_uint();
	g_scpad2 = 0;	/* chain size field 0: sgl loop stays short */
	g_state = nondet_uint();
	g_fw = g_scpad3 & MFI_STATE_MAXCMD_MASK;
	if (g_fw == 0)
		g_fw = g_state & MFI_STATE_MAXCMD_MASK;

	mfii_attach(NULL, &g_sc.sc_dev, &pa);

	if (g_fw < 2)
		__CPROVER_assert(g_allocs == 0,
		    "a firmware limit below 2 allocates nothing");
	return (0);
}
