/*	$OpenBSD: xicp.c,v 1.5 2022/04/06 18:59:27 naddy Exp $	*/
/*
 * Copyright (c) 2020 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/param.h>
#ifdef MULTIPROCESSOR
#include <sys/atomic.h>
#include <sys/endian.h>
#endif
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/evcount.h>
#include <sys/malloc.h>
#include <sys/queue.h>

#include <machine/bus.h>
#include <machine/cpufunc.h>
#include <machine/fdt.h>
#include <machine/opal.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/fdt.h>

#define XICP_NUM_IRQS	1024
#define XICP_IPI_VECTOR		2

#define XICP_CPPR		0x04
#define XICP_XIRR		0x04
#define  XICP_XIRR_XISR_MASK	0x00ffffff
#define  XICP_XIRR_CPPR_SHIFT	24
#define XICP_MFRR		0x0c

static inline uint8_t
xicp_prio(int ipl)
{
	return ((IPL_IPI - ipl) > 7 ? 0xff : IPL_IPI - ipl);
}

struct intrhand {
	LIST_ENTRY(intrhand)	ih_hash;
	int			(*ih_func)(void *);
	void			*ih_arg;
	int			ih_ipl;
	int			ih_flags;
	uint32_t		ih_girq;
	struct evcount		ih_count;
	const char		*ih_name;
};

struct xicp_softc {
	struct device		sc_dev;
	bus_space_tag_t		sc_iot;
	bus_space_handle_t	sc_ioh;
};

struct xicp_softc *xicp_sc[MAXCPUS];

#ifdef MULTIPROCESSOR
struct xicp_presenter {
	struct xicp_softc	*xp_sc;		/* [I] ICP device */
	bus_space_handle_t	 xp_ioh;	/* [I] register window */
	bus_addr_t		 xp_addr;	/* [I] firmware address */
	bus_size_t		 xp_size;	/* [I] firmware size */
	int			 xp_seen;	/* [I] server claimed */
	int			 xp_bad;	/* [I] invalid or duplicate */
	int			 xp_ready;	/* [I] initialized */
};

static struct xicp_presenter xicp_presenters[MAXCPUS];
#define XICP_LOCAL_IOH(sc)	xicp_presenters[cpu_number()].xp_ioh
#else
#define XICP_LOCAL_IOH(sc)	sc->sc_ioh
#endif

/* Hash table for interrupt handlers. */
#define XICP_GIRQHASH(girq)	(&xicp_girqhashtbl[(girq) & xicp_girqhash])
LIST_HEAD(,intrhand) *xicp_girqhashtbl;
u_long	xicp_girqhash;

static inline void
xicp_write_1(struct xicp_softc *sc, bus_size_t off, uint8_t val)
{
	bus_space_write_1(sc->sc_iot, XICP_LOCAL_IOH(sc), off, val);
}

static inline uint32_t
xicp_read_4(struct xicp_softc *sc, bus_size_t off)
{
	return bus_space_read_4(sc->sc_iot, XICP_LOCAL_IOH(sc), off);
}

static inline void
xicp_write_4(struct xicp_softc *sc, bus_size_t off, uint32_t val)
{
	bus_space_write_4(sc->sc_iot, XICP_LOCAL_IOH(sc), off, val);
}

int	xicp_match(struct device *, void *, void *);
void	xicp_attach(struct device *, struct device *, void *);

const struct cfattach xicp_ca = {
	sizeof (struct xicp_softc), xicp_match, xicp_attach
};

struct cfdriver xicp_cd = {
	NULL, "xicp", DV_DULL
};

void	xicp_exi(struct trapframe *);
void 	*xicp_intr_establish(uint32_t, int, int, struct cpu_info *,
	    int (*)(void *), void *, const char *);
void	xicp_intr_send_ipi(void *);
static int xicp_intr_setlevel(void *, struct cpu_info *, int);
void	xicp_setipl(int);

#ifdef MULTIPROCESSOR
static int	xicp_prepare_ipi(struct cpu_info *);
static int	xicp_ipi_usable(void *);
static int	xicp_irq_usable(uint32_t);

static struct interrupt_controller xicp_ipi_controller = {
	.ic_send_ipi = xicp_intr_send_ipi,
	.ic_ipi_usable = xicp_ipi_usable,
};

/* Reject overlap with any ICP bank, including unscheduled SMT threads. */
static int
xicp_unique_bank(bus_addr_t addr, bus_size_t size, uint32_t server)
{
	struct fdt_reg reg;
	void *node, *next, *parent;
	char *status, *ranges;
	uint32_t first, count;
	int i, len, found = 0, claims = 0;

	for (node = fdt_find_node("/"); node != NULL; node = next) {
		next = fdt_child_node(node);
		for (parent = node; next == NULL && parent != NULL;
		    parent = fdt_parent_node(parent))
			next = fdt_next_node(parent);

		if (!fdt_is_compatible(node, "ibm,ppc-xicp") &&
		    !fdt_is_compatible(node, "IBM,ppc-xicp"))
			continue;
		if (fdt_node_property(node, "status", &status) ==
		    sizeof("disabled") &&
		    memcmp(status, "disabled", sizeof("disabled")) == 0)
			continue;

		len = fdt_node_property(node, "ibm,interrupt-server-ranges",
		    &ranges);
		for (i = 0; i + 8 <= len; i += 8) {
			first = bemtoh32(ranges + i);
			count = bemtoh32(ranges + i + 4);
			if (server >= first && server - first < count) {
				if (++claims > 1)
					return 0;
			}
		}

		for (i = 0; fdt_get_reg(node, i, &reg) == 0; i++) {
			if ((addr >= reg.addr && addr - reg.addr < reg.size) ||
			    (addr < reg.addr && reg.addr - addr < size)) {
				if (found)
					return 0;
				found = 1;
			}
		}
	}

	return found && claims == 1;
}

/* One reg tuple per interrupt server, in firmware order. */
static void
xicp_map_presenters(struct xicp_softc *sc, struct fdt_attach_args *faa)
{
	struct xicp_presenter *xp;
	struct cpu_info *ci;
	struct fdt_reg *reg;
	CPU_INFO_ITERATOR cii;
	uint32_t range[2], server, index;
	int badrange, len;

	len = OF_getpropintarray(faa->fa_node, "ibm,interrupt-server-ranges",
	    range, sizeof(range));
	if (len < (int)sizeof(range) || range[1] == 0)
		return;

	badrange = len != sizeof(range) ||
	    range[1] - 1 > UINT32_MAX - range[0];

	sc->sc_iot = faa->fa_iot;
	CPU_INFO_FOREACH(cii, ci) {
		if (ci->ci_pir < range[0])
			continue;
		index = ci->ci_pir - range[0];
		if (index >= range[1])
			continue;

		xp = &xicp_presenters[ci->ci_cpuid];
		if (xp->xp_seen)
			xp->xp_bad = 1;
		xp->xp_seen = 1;
		len = OF_getpropintarray(ci->ci_node,
		    "ibm,ppc-interrupt-server#s", &server, sizeof(server));
		if (badrange || range[1] != faa->fa_nreg ||
		    len < (int)sizeof(server) || server != ci->ci_pir)
			xp->xp_bad = 1;
		if (index >= faa->fa_nreg) {
			xp->xp_bad = 1;
			continue;
		}

		reg = &faa->fa_reg[index];
		if (reg->size <= XICP_MFRR)
			xp->xp_bad = 1;
		if (reg->size < XICP_XIRR + sizeof(uint32_t) ||
		    (reg->addr & 3) != 0 || reg->addr > ULONG_MAX - reg->size ||
		    !xicp_unique_bank(reg->addr, reg->size, ci->ci_pir)) {
			xp->xp_bad = 1;
			continue;
		}

		/* A primary at the range base can still handle device IRQs. */
		if (xp->xp_sc != NULL ||
		    (xp->xp_bad && (!CPU_IS_PRIMARY(ci) || index != 0)))
			continue;

		xp->xp_addr = reg->addr;
		xp->xp_size = reg->size;
		if (bus_space_map(sc->sc_iot, reg->addr, reg->size, 0,
		    &xp->xp_ioh) != 0)
			continue;
		xp->xp_sc = sc;
		xicp_sc[ci->ci_cpuid] = sc;
		if (CPU_IS_PRIMARY(ci)) {
			bus_space_write_1(sc->sc_iot, xp->xp_ioh, XICP_CPPR,
			    xicp_prio(ci->ci_cpl));
			membar_sync();
		}
	}
}

static int
xicp_ipi_usable(void *cookie)
{
	struct xicp_presenter *xp = cookie;
	uintptr_t offset = (uintptr_t)cookie - (uintptr_t)xicp_presenters;

	return intr_ipi_prepare == xicp_prepare_ipi &&
	    offset < sizeof(xicp_presenters) && offset % sizeof(*xp) == 0 &&
	    xp->xp_ready && !xp->xp_bad;
}

static int
xicp_prepare_ipi(struct cpu_info *ci)
{
	struct xicp_presenter *xp = &xicp_presenters[ci->ci_cpuid];

	if (xp->xp_sc == NULL || xp->xp_bad)
		return 0;

	if (!xp->xp_ready) {
		if (!xicp_unique_bank(xp->xp_addr, xp->xp_size, ci->ci_pir)) {
			xp->xp_bad = 1;
			return 0;
		}

		bus_space_write_1(xp->xp_sc->sc_iot, xp->xp_ioh,
		    XICP_MFRR, 0xff);
		bus_space_write_1(xp->xp_sc->sc_iot, xp->xp_ioh, XICP_CPPR,
		    xicp_prio(ci->ci_cpl));
		membar_sync();
		xp->xp_ready = 1;
		intr_ipi_bind(ci, &xicp_ipi_controller, xp);
	}
	return 1;
}

static int
xicp_irq_usable(uint32_t girq)
{
	struct xicp_presenter *xp;
	struct cpu_info *ci;
	CPU_INFO_ITERATOR cii;
	uint16_t server;
	uint8_t priority;

	if (_exi != xicp_exi || _intr_establish != xicp_intr_establish ||
	    _intr_setlevel != xicp_intr_setlevel ||
	    _intr_send_ipi != xicp_intr_send_ipi || _setipl != xicp_setipl ||
	    intr_ipi_prepare != xicp_prepare_ipi ||
	    intr_ipi_usable != xicp_ipi_usable || xicp_girqhashtbl == NULL ||
	    girq == 0 || girq == XICP_IPI_VECTOR ||
	    (girq & ~XICP_XIRR_XISR_MASK) != 0)
		return 0;

	/* The query has no target argument, so qualify every possible CPU. */
	CPU_INFO_FOREACH(cii, ci) {
		if (ci->ci_cpuid >= MAXCPUS || ci->ci_pir > (UINT16_MAX >> 2))
			return 0;
		xp = &xicp_presenters[ci->ci_cpuid];
		if (!xp->xp_seen || xp->xp_sc == NULL ||
		    xicp_sc[ci->ci_cpuid] != xp->xp_sc || !xicp_ipi_usable(xp))
			return 0;
	}

	/*
	 * PHB validates the MSI range and completes the source before ICP EOI.
	 */
	return opal_get_xive(girq, opal_phys(&server),
	    opal_phys(&priority)) == OPAL_SUCCESS;
}
#endif

int
xicp_match(struct device *parent, void *match, void *aux)
{
	struct fdt_attach_args *faa = aux;

	return (OF_is_compatible(faa->fa_node, "ibm,ppc-xicp") ||
	    OF_is_compatible(faa->fa_node, "IBM,ppc-xicp"));
}

void
xicp_attach(struct device *parent, struct device *self, void *aux)
{
	struct xicp_softc *sc = (struct xicp_softc *)self;
	struct fdt_attach_args *faa = aux;
#ifdef MULTIPROCESSOR

	/* An active XIVE controller already provides the CPU interrupts. */
	if (intr_irq_usable != NULL && intr_irq_usable != xicp_irq_usable) {
		printf("\n");
		return;
	}
	xicp_map_presenters(sc, faa);
	intr_ipi_prepare = xicp_prepare_ipi;
	intr_ipi_usable = xicp_ipi_usable;
	if (xicp_sc[cpu_number()] == NULL) {
		printf("\n");
		return;
	}
#else
	struct cpu_info *ci;
	CPU_INFO_ITERATOR cii;
	uint32_t ranges[2];

	if (faa->fa_nreg < 1) {
		printf(": no registers\n");
		return;
	}

	ranges[0] = ranges[1] = 0;
	OF_getpropintarray(faa->fa_node, "ibm,interrupt-server-ranges",
	    ranges, sizeof(ranges));
	if (ranges[1] == 0)
		return;

	/*
	 * There is supposed to be one ICP node for each core.  Since
	 * we only support a single thread, we only need to map the
	 * first set of registers.
	 */
	sc->sc_iot = faa->fa_iot;
	if (bus_space_map(sc->sc_iot, faa->fa_reg[0].addr,
	    faa->fa_reg[0].size, 0, &sc->sc_ioh)) {
		printf(": can't map registers\n");
		return;
	}
#endif

	printf("\n");

	/*
	 * Allocate global hash table for interrupt handlers if we
	 * haven't done so already.
	 */
	if (xicp_girqhash == 0) {
		xicp_girqhashtbl = hashinit(XICP_NUM_IRQS,
		    M_DEVBUF, M_WAITOK, &xicp_girqhash);
	}

#ifndef MULTIPROCESSOR
	CPU_INFO_FOREACH(cii, ci) {
		if (ranges[0] == ci->ci_pir)
			xicp_sc[ci->ci_cpuid] = sc;
	}
#endif

	_exi = xicp_exi;
	_intr_establish = xicp_intr_establish;
	_intr_setlevel = xicp_intr_setlevel;
	_intr_send_ipi = xicp_intr_send_ipi;
	_setipl = xicp_setipl;

#ifdef MULTIPROCESSOR
	intr_irq_usable = xicp_irq_usable;
#endif

#ifndef MULTIPROCESSOR
	/* Synchronize hardware state to software state. */
	xicp_write_1(sc, XICP_CPPR, xicp_prio(curcpu()->ci_cpl));
#endif
}

void
xicp_intr_send_ipi(void *cookie)
{
#ifdef MULTIPROCESSOR
	struct xicp_presenter *xp = cookie;

	if (!xicp_ipi_usable(xp))
		return;
	/* Make the reason visible before interrupting the target. */
	membar_sync();
	bus_space_write_1(xp->xp_sc->sc_iot, xp->xp_ioh, XICP_MFRR,
	    xicp_prio(IPL_IPI));
#else
	panic("%s", __func__);
#endif
}

void *
xicp_intr_establish(uint32_t girq, int type, int level, struct cpu_info *ci,
    int (*func)(void *), void *arg, const char *name)
{
	struct intrhand *ih;
	int64_t error;
	uint16_t server;

	if (girq == XICP_IPI_VECTOR)
		return NULL;

	if (ci == NULL)
		ci = cpu_info_primary;

	ih = malloc(sizeof(*ih), M_DEVBUF, M_WAITOK | M_ZERO);
	ih->ih_func = func;
	ih->ih_arg = arg;
	ih->ih_ipl = level & IPL_IRQMASK;
	ih->ih_flags = level & IPL_FLAGMASK;
	ih->ih_girq = girq;
	ih->ih_name = name;
	LIST_INSERT_HEAD(XICP_GIRQHASH(girq), ih, ih_hash);

	if (name != NULL)
		evcount_attach(&ih->ih_count, name, &ih->ih_girq);

	server = ci->ci_pir << 2;
	error = opal_set_xive(girq, server, xicp_prio(level & IPL_IRQMASK));
	if (error != OPAL_SUCCESS) {
		if (name)
			evcount_detach(&ih->ih_count);
		LIST_REMOVE(ih, ih_hash);
		free(ih, M_DEVBUF, sizeof(*ih));
		return NULL;
	}

	return ih;
}

static int
xicp_intr_setlevel(void *cookie, struct cpu_info *ci, int level)
{
	struct intrhand *ih = cookie;
	int ipl = level & IPL_IRQMASK;

	if (opal_set_xive(ih->ih_girq, ci->ci_pir << 2,
	    xicp_prio(ipl)) != OPAL_SUCCESS)
		return EIO;

	ih->ih_ipl = ipl;
	ih->ih_flags = level & IPL_FLAGMASK;
	return 0;
}

void
xicp_setipl(int new)
{
	struct xicp_softc *sc = xicp_sc[cpu_number()];
	struct cpu_info *ci = curcpu();
	uint8_t oldprio = xicp_prio(ci->ci_cpl);
	uint8_t newprio = xicp_prio(new);
	u_long msr;

	msr = intr_disable();
	ci->ci_cpl = new;
	if (newprio != oldprio)
		xicp_write_1(sc, XICP_CPPR, newprio);
	intr_restore(msr);
}

void
xicp_exi(struct trapframe *frame)
{
	struct xicp_softc *sc = xicp_sc[cpu_number()];
	struct cpu_info *ci = curcpu();
	struct intrhand *ih;
	uint32_t xirr, xisr;
	int handled, old;

	KASSERT(sc);

	old = ci->ci_cpl;

	while (1) {
		xirr = xicp_read_4(sc, XICP_XIRR);
		xisr = xirr & XICP_XIRR_XISR_MASK;

		if (xisr == 0) {
			/*
			 * An empty accepting read can reset hardware CPPR
			 * to 0xff. Restore it even though ci_cpl is unchanged.
			 */
			xicp_write_1(sc, XICP_CPPR, xicp_prio(old));
			sync();
			break;
		}

#ifdef MULTIPROCESSOR
		if (xisr == XICP_IPI_VECTOR) {
			if (!xicp_presenters[ci->ci_cpuid].xp_ready) {
				xicp_write_4(sc, XICP_XIRR, xirr);
				return;
			}
			ci->ci_cpl = IPL_IPI;
			/* Clear the interrupt before consuming its reasons. */
			xicp_write_1(sc, XICP_MFRR, 0xff);
			membar_sync();
			intr_enable();
			cpu_intr(ci);
			intr_disable();
			membar_sync();
			xicp_write_4(sc, XICP_XIRR, xirr);
			ci->ci_cpl = old;
			continue;
		}
#endif
		/* Lookup the interrupt handle in the has table. */
		LIST_FOREACH(ih, XICP_GIRQHASH(xisr), ih_hash) {
			if (ih->ih_girq == xisr)
				break;
		}

		if (ih != NULL) {
#ifdef MULTIPROCESSOR
			int need_lock;

			if (ih->ih_flags & IPL_MPSAFE)
				need_lock = 0;
			else
				need_lock = (ih->ih_ipl < IPL_SCHED);

			if (need_lock)
				KERNEL_LOCK();
#endif
			ci->ci_cpl = ih->ih_ipl;
			xicp_write_1(sc, XICP_CPPR, xicp_prio(ih->ih_ipl));

			intr_enable();
			handled = ih->ih_func(ih->ih_arg);
			intr_disable();
			if (handled)
				ih->ih_count.ec_count++;
#ifdef MULTIPROCESSOR
			if (need_lock)
				KERNEL_UNLOCK();
#endif
		}

		/* Signal EOI. */
		xicp_write_4(sc, XICP_XIRR, xirr);
		ci->ci_cpl = old;
	}
}
