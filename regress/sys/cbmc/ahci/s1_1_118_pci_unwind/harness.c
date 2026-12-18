/*
 * ahci/s1_1_118_pci_unwind: ahci_pci_attach() and ahci_pci_detach() of
 * sys/dev/pci/ahci_pci.c (patch 1.118) release the PCI resources in a
 * safe order and only when the core allows it.
 *
 * Property, tracked with two flags (interrupt handler established,
 * registers mapped) kept by models of the PCI/bus functions:
 *  - the registers are never unmapped while the interrupt handler is
 *    established (ahci_intr would run on unmapped registers);
 *  - an interrupt handler is only disestablished when established, and
 *    the registers only unmapped when mapped (no double release);
 *  - after an attach whose ahci_attach() failed neither resource is held;
 *  - a detach with nothing held returns 0 and does nothing; a detach whose
 *    ahci_detach() fails returns that error and keeps both resources; a
 *    detach whose ahci_detach() succeeds releases both and returns 0.
 *
 * ahci_pci.c is included.  The core ahci_attach and ahci_detach are
 * models with an arbitrary result (ahci_attach 0 or 1, ahci_detach any
 * int); the quirk table lookup returns no entry; pci_intr_map_msi,
 * pci_intr_map, pci_mapreg_map and pci_intr_establish may each fail.
 * Sequence: one attach, then one detach with arbitrary flags.
 *
 * Not covered: the quirk attach hooks; the contents of ahci_attach (the
 * interrupt may fire while it runs); ahci_pci_activate; MSI vector
 * accounting; real bus_space/PCI behaviour.
 */
#include "ahci_pci.c"
#include "cbmc_harness.h"

int nondet_int(void);
_Bool nondet_bool(void);

static int intr_est, regs_mapped;
static void *intr_cookie;
static int attach_rv, detach_rv, detach_calls;

const struct ahci_device *
model_lookup(struct pci_attach_args *pa)
{
	return (NULL);
}

int
model_intr_map_msi(struct pci_attach_args *pa, pci_intr_handle_t *ihp)
{
	return (nondet_bool() ? 1 : 0);
}

int
model_intr_map(struct pci_attach_args *pa, pci_intr_handle_t *ihp)
{
	return (nondet_bool() ? 1 : 0);
}

int
model_mapreg_map(struct pci_attach_args *pa, int reg, pcireg_t type,
    int flags, bus_space_tag_t *tagp, bus_space_handle_t *handlep,
    bus_addr_t *basep, bus_size_t *sizep, bus_size_t maxsize)
{
	if (nondet_bool())
		return (1);
	__CPROVER_assert(!regs_mapped, "registers mapped twice");
	regs_mapped = 1;
	*sizep = 0x1000;
	return (0);
}

void *
model_intr_establish(pci_chipset_tag_t pc, pci_intr_handle_t ih, int level,
    int (*func)(void *), void *arg, const char *name)
{
	if (nondet_bool())
		return (NULL);
	__CPROVER_assert(!intr_est, "interrupt established twice");
	intr_est = 1;
	intr_cookie = CBMC_NEW(int);
	return (intr_cookie);
}

void
model_intr_disestablish(pci_chipset_tag_t pc, void *cookie)
{
	__CPROVER_assert(intr_est && cookie == intr_cookie,
	    "disestablish of an interrupt handler that is not established");
	intr_est = 0;
}

void
model_unmap(bus_space_tag_t t, bus_space_handle_t h, bus_size_t s)
{
	__CPROVER_assert(regs_mapped, "unmap of registers that are not mapped");
	__CPROVER_assert(!intr_est,
	    "registers unmapped while the interrupt handler is established");
	regs_mapped = 0;
}

int
model_ahci_attach(struct ahci_softc *sc)
{
	attach_rv = nondet_bool() ? 1 : 0;
	return (attach_rv);
}

int
model_ahci_detach(struct ahci_softc *sc, int flags)
{
	detach_rv = nondet_int();
	detach_calls++;
	return (detach_rv);
}

int
main(void)
{
	static struct ahci_pci_softc psc;
	static struct pci_attach_args pa;
	struct ahci_softc *sc = &psc.psc_ahci;
	int held, rv;

	ahci_pci_attach(NULL, (struct device *)&psc, &pa);

	__CPROVER_assert((sc->sc_ih != NULL) == (intr_est != 0),
	    "sc_ih does not follow the established interrupt");
	if (attach_rv != 0 && detach_calls == 0 && (intr_est || regs_mapped)) {
		/* ahci_attach failed (it was reached): nothing may be held */
		__CPROVER_assert(!intr_est && !regs_mapped,
		    "failed attach leaves a resource held");
	}

	held = intr_est && regs_mapped;
	rv = ahci_pci_detach((struct device *)&psc, nondet_int());

	if (!held) {
		__CPROVER_assert(rv == 0 && detach_calls == 0,
		    "detach with nothing attached does work or fails");
	} else if (detach_rv != 0) {
		__CPROVER_assert(rv == detach_rv, "detach error not returned");
		__CPROVER_assert(intr_est && regs_mapped,
		    "detach failed but resources were released");
	} else {
		__CPROVER_assert(rv == 0 && !intr_est && !regs_mapped,
		    "detach succeeded but resources are held");
	}
	return (0);
}
