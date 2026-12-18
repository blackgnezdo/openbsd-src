/*
 * ahci/s1_1_221_fdt_detach: ahci_fdt_detach() of sys/dev/fdt/ahci_fdt.c
 * (patch 1.221) keeps the controller registers mapped when the core
 * detach fails.
 *
 * Property: the registers are unmapped only after ahci_detach() returned
 * 0, exactly once; when ahci_detach() fails ahci_fdt_detach returns that
 * error and the registers stay mapped; when it succeeds it returns 0 and
 * the registers are unmapped.
 *
 * ahci_fdt.c is included (built against a stand-in machine/fdt.h in
 * inc/, since the harness uses the amd64 headers).  A controller
 * whose registers are mapped; ahci_detach is a model with any int result,
 * bus_space_unmap a model that asserts the registers are mapped and
 * clears the flag.
 *
 * Not covered: ahci_fdt_attach (OF/clock/phy calls), the interrupt and
 * clocks that detach does not release (not new, see the review), the
 * activate path, what the core does when detach fails.
 */
#include "ahci_fdt.c"
#include "cbmc_harness.h"

int nondet_int(void);

static int regs_mapped, detach_rv;

int
model_ahci_detach(struct ahci_softc *sc, int flags)
{
	detach_rv = nondet_int();
	return (detach_rv);
}

void
model_unmap(bus_space_tag_t t, bus_space_handle_t h, bus_size_t s)
{
	__CPROVER_assert(regs_mapped, "unmap of registers that are not mapped");
	regs_mapped = 0;
}

int
main(void)
{
	static struct ahci_softc sc;
	int rv;

	regs_mapped = 1;
	rv = ahci_fdt_detach(&sc.sc_dev, nondet_int());

	if (detach_rv != 0) {
		__CPROVER_assert(rv == detach_rv, "core detach error not returned");
		__CPROVER_assert(regs_mapped,
		    "core detach failed but the registers were unmapped");
	} else {
		__CPROVER_assert(rv == 0 && !regs_mapped,
		    "core detach succeeded but the registers stay mapped");
	}
	return (0);
}
