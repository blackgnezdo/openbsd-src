/*
 * Stand-in for the arm64 machine/fdt.h (the harness is built with the
 * amd64 headers): only what ahci_fdt.c needs.
 */
#ifndef CBMC_STANDIN_FDT_H
#define CBMC_STANDIN_FDT_H
#include <machine/bus.h>

struct fdt_reg;

struct fdt_attach_args {
	const char		*fa_name;
	int			 fa_node;
	bus_space_tag_t		 fa_iot;
	bus_dma_tag_t		 fa_dmat;
	struct fdt_reg		*fa_reg;
	int			 fa_nreg;
	uint32_t		*fa_intr;
	int			 fa_nintr;
	int			 fa_acells;
	int			 fa_scells;
};

#define fdt_intr_establish arm_intr_establish_fdt
#define fdt_intr_disestablish arm_intr_disestablish_fdt
#endif
