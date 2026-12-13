/*	$OpenBSD: nvme_pci.c,v 1.15 2026/06/30 16:24:33 jcs Exp $ */

/*
 * Copyright (c) 2014 David Gwynne <dlg@openbsd.org>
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
#include <sys/mpstorage.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/queue.h>
#include <sys/mutex.h>

#include <machine/bus.h>
#ifdef NVME_MP_ENABLED
#include <machine/intr.h>
#ifdef __HAVE_MPSTORAGE_CPU_TOPOLOGY
#include <machine/cpu.h>
#include <sys/intrmap.h>
#endif
#endif

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#ifdef NVME_MP_ENABLED
#include <sys/bus_dma.h>
#endif
#include <dev/pci/pcidevs.h>

#include <scsi/scsi_all.h>
#include <scsi/scsiconf.h>

#include <dev/ic/nvmereg.h>
#include <dev/ic/nvmevar.h>

#define NVME_PCI_BAR		0x10

#if defined(NVME_MP_ENABLED) && defined(__HAVE_MPSTORAGE_CPU_TOPOLOGY)
/*
 * Locks used to protect struct members in struct nvme_pci_irq:
 *	C	set during configuration and stable while in use
 */
struct nvme_pci_irq {
	struct nvme_softc	*pi_sc;		/* [C] */
	u_int			pi_index;	/* [C] */
	void			*pi_cookie;	/* [C] */
	char			pi_name[32];	/* [C] */
};
#endif

/*
 * Locks used to protect struct members in struct nvme_pci_softc:
 *	C	set during configuration and stable while in use
 */
struct nvme_pci_softc {
	struct nvme_softc	psc_nvme;
	pci_chipset_tag_t	psc_pc;
#if defined(NVME_MP_ENABLED) && defined(__HAVE_MPSTORAGE_CPU_TOPOLOGY)
	struct pci_attach_args	psc_pa;		/* [C] */
	struct intrmap		*psc_intrmap;	/* [C] */
	bus_space_tag_t		psc_msix_iot;	/* [C] */
	bus_space_handle_t	psc_msix_ioh;	/* [C] */
	/* cached (no config access at detach) */
	bus_size_t		psc_msix_size;	/* [C] */
	struct nvme_pci_irq	psc_irqs[NVME_MAX_IO_QUEUES];
	u_int			psc_cpumap[MAXCPUS];	/* [C] */
#endif
};

int	nvme_pci_match(struct device *, void *, void *);
void	nvme_pci_attach(struct device *, struct device *, void *);
int	nvme_pci_detach(struct device *, int);
int	nvme_pci_activate(struct device *, int);
#ifdef NVME_MP_ENABLED
#ifdef __HAVE_MPSTORAGE_CPU_TOPOLOGY
int	nvme_pci_intr_queue(void *);
int	nvme_pci_msix_map(struct nvme_softc *, struct pci_attach_args *);
void	nvme_pci_msix_mask(struct nvme_softc *, int);
int	nvme_pci_queue_setup(struct nvme_softc *);
void	nvme_pci_queue_teardown(struct nvme_softc *);
void	nvme_pci_mq_release(struct nvme_softc *);
#endif
#endif

const struct cfattach nvme_pci_ca = {
	sizeof(struct nvme_pci_softc),
	nvme_pci_match,
	nvme_pci_attach,
	nvme_pci_detach,
	nvme_pci_activate
};

int
nvme_pci_match(struct device *parent, void *match, void *aux)
{
	struct pci_attach_args *pa = aux;

	if (PCI_CLASS(pa->pa_class) == PCI_CLASS_MASS_STORAGE &&
	    PCI_SUBCLASS(pa->pa_class) == PCI_SUBCLASS_MASS_STORAGE_NVM &&
	    PCI_INTERFACE(pa->pa_class) == PCI_INTERFACE_NVM_NVME)
		return (1);

	if (PCI_VENDOR(pa->pa_id) == PCI_VENDOR_APPLE &&
	    (PCI_PRODUCT(pa->pa_id) == PCI_PRODUCT_APPLE_NVME1 ||
	    PCI_PRODUCT(pa->pa_id) == PCI_PRODUCT_APPLE_NVME2 ||
	    PCI_PRODUCT(pa->pa_id) == PCI_PRODUCT_APPLE_NVME3))
	    	return (1);

	return (0);
}

void
nvme_pci_attach(struct device *parent, struct device *self, void *aux)
{
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)self;
	struct nvme_softc *sc = &psc->psc_nvme;
	struct pci_attach_args *pa = aux;
	pcireg_t maptype;
	pci_intr_handle_t ih;
	int msi = 1, msix;

	psc->psc_pc = pa->pa_pc;
	sc->sc_dmat = pa->pa_dmat;

	printf(": ");

	maptype = pci_mapreg_type(pa->pa_pc, pa->pa_tag, NVME_PCI_BAR);
	if (pci_mapreg_map(pa, NVME_PCI_BAR, maptype, 0,
	    &sc->sc_iot, &sc->sc_ioh, NULL, &sc->sc_ios, 0) != 0) {
		printf("unable to map registers\n");
		return;
	}

	msix = pci_intr_map_msix(pa, 0, &ih) == 0;
	if (!msix && pci_intr_map_msi(pa, &ih) != 0) {
		if (pci_intr_map(pa, &ih) != 0) {
			printf("unable to map interrupt\n");
			goto unmap;
		}
		msi = 0;
	}

#if defined(NVME_MP_ENABLED) && defined(__HAVE_MPSTORAGE_CPU_TOPOLOGY)
	/*
	 * This driver requires MP-safe DMA and a non-bouncing mapping for every
	 * DMA map it creates. Device flag 0x2 selects the path using the kernel
	 * lock.
	 */
	if (!ISSET(self->dv_cfdata->cf_flags, NVME_NOMPSAFE) &&
	    pci_intr_mpsafe(pa->pa_pc, ih) &&
	    bus_dmatag_mpsafe(sc->sc_dmat, BUS_DMA_64BIT) &&
	    bus_dmatag_nobounce(sc->sc_dmat, BUS_DMA_64BIT) &&
	    (!msix || nvme_pci_msix_map(sc, pa) == 0)) {
		nvme_mpsafe_init(sc);
		if (msix && pci_intr_msix_count(pa) > 1 &&
		    pci_intr_mpsafe_affinity(pa->pa_pc, ih)) {
			psc->psc_pa = *pa;
			psc->psc_intrmap = intrmap_create(self,
			    pci_intr_msix_count(pa), NVME_MAX_IO_QUEUES, 0);
			sc->sc_nioq = intrmap_count(psc->psc_intrmap);
			sc->sc_queue_irq_setup = nvme_pci_queue_setup;
			sc->sc_queue_irq_teardown = nvme_pci_queue_teardown;
		}
		sc->sc_ih = pci_intr_establish_cpu(pa->pa_pc, ih,
		    IPL_BIO | IPL_MPSAFE | IPL_STORAGE, psc->psc_intrmap != NULL ?
		    intrmap_cpu(psc->psc_intrmap, 0) : MPSTORAGE_PRIMARY_CPU,
		    msi ? nvme_intr : nvme_intr_intx, sc, DEVNAME(sc));
		if (sc->sc_ih == NULL) {
			nvme_pci_mq_release(sc);
			sc->sc_mpsafe = 0;
		} else if (msix)
			/* establish unmasks its new route */
			nvme_pci_msix_mask(sc, 1);
	}
#endif
	if (sc->sc_ih == NULL)
		sc->sc_ih = pci_intr_establish(pa->pa_pc, ih, IPL_BIO,
		    msi ? nvme_intr : nvme_intr_intx, sc, DEVNAME(sc));
	if (sc->sc_ih == NULL) {
		printf("unable to establish interrupt\n");
		goto unmap;
	}

	printf("%s, ", pci_intr_string(pa->pa_pc, ih));
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		printf("experimental MP storage completion/dispatch, ");
#endif

	if (PCI_VENDOR(pa->pa_id) == PCI_VENDOR_APPLE &&
	    PCI_PRODUCT(pa->pa_id) == PCI_PRODUCT_APPLE_NVME3)
		/* Apple T2 requires 128-byte submission queue entries */
		sc->sc_sqe_size = 128;

	if (nvme_attach(sc) != 0) {
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe) {
			/*
			 * Attach cleanup has stopped DMA and freed the unused
			 * resources.
			 */
			intr_barrier(sc->sc_ih);
			pci_intr_disestablish(pa->pa_pc, sc->sc_ih);
			sc->sc_ih = NULL;
#ifdef __HAVE_MPSTORAGE_CPU_TOPOLOGY
			nvme_pci_mq_release(sc);
#endif
			nvme_retry_legacy(sc);
			sc->sc_ih = pci_intr_establish(pa->pa_pc, ih, IPL_BIO,
			    msi ? nvme_intr : nvme_intr_intx, sc, DEVNAME(sc));
			if (sc->sc_ih == NULL)
				goto unmap;
			printf("%s: MP resources unavailable, using legacy path\n",
			    DEVNAME(sc));
			if (nvme_attach(sc) == 0)
				return;
		}
#endif
		/* error printed by nvme_attach() */
		goto disestablish;
	}

	return;

disestablish:
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		intr_barrier(sc->sc_ih);
#endif
	pci_intr_disestablish(pa->pa_pc, sc->sc_ih);
	sc->sc_ih = NULL;
#if defined(NVME_MP_ENABLED) && defined(__HAVE_MPSTORAGE_CPU_TOPOLOGY)
	nvme_pci_mq_release(sc);
#endif

unmap:
	bus_space_unmap(sc->sc_iot, sc->sc_ioh, sc->sc_ios);
	sc->sc_ios = 0;
}

#if defined(NVME_MP_ENABLED) && defined(__HAVE_MPSTORAGE_CPU_TOPOLOGY)
/* PCI configuration reads and resource mapping run during attach. */
int
nvme_pci_msix_map(struct nvme_softc *sc, struct pci_attach_args *pa)
{
#ifdef __HAVE_PCI_MSIX
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)sc;
	u_int count = pci_intr_msix_count(pa);

	if (count == 0 || pci_msix_table_map(pa->pa_pc, pa->pa_tag,
	    pa->pa_memt, &psc->psc_msix_ioh) != 0)
		return (1);
	psc->psc_msix_iot = pa->pa_memt;
	psc->psc_msix_size = count * 16;
	sc->sc_intr_mask_fn = nvme_pci_msix_mask;
	return (0);
#else
	return (1);
#endif
}

/*
 * No mapping, allocation, PCI configuration lock or runtime mutex here: the
 * same retained MMIO mapping is usable after stopped-CPU emergency takeover.
 */
void
nvme_pci_msix_mask(struct nvme_softc *sc, int mask)
{
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)sc;
	u_int i, count;
	u_int32_t control;

	KASSERT(psc->psc_msix_size != 0 && sc->sc_nioq > 0 &&
	    sc->sc_nioq <= psc->psc_msix_size / 16);

	count = mask ? psc->psc_msix_size / 16 : sc->sc_nioq;
	for (i = 0; i < count; i++) {
		control = bus_space_read_4(psc->psc_msix_iot,
		    psc->psc_msix_ioh, PCI_MSIX_VC(i));
		if (mask)
			control |= PCI_MSIX_VC_MASK;
		else
			control &= ~PCI_MSIX_VC_MASK;
		bus_space_write_4(psc->psc_msix_iot, psc->psc_msix_ioh,
		    PCI_MSIX_VC(i), control);
	}
	bus_space_barrier(psc->psc_msix_iot, psc->psc_msix_ioh,
	    0, psc->psc_msix_size, BUS_SPACE_BARRIER_WRITE);

	/*
	 * Interrupt entry is enabled or disabled after posted writes have
	 * drained.
	 */
	(void)bus_space_read_4(psc->psc_msix_iot, psc->psc_msix_ioh,
	    PCI_MSIX_VC(count - 1));
}

int
nvme_pci_intr_queue(void *arg)
{
	struct nvme_pci_irq *irq = arg;

	return (nvme_intr_queue(irq->pi_sc, irq->pi_index));
}

/* Core has negotiated and allocated the complete queue set, still closed. */
int
nvme_pci_queue_setup(struct nvme_softc *sc)
{
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)sc;
	struct pci_attach_args *pa = &psc->psc_pa;
	struct nvme_pci_irq *irq;

	pci_intr_handle_t ih;
	u_int i, cpuid;

	KASSERT(!sc->sc_intr_enabled && sc->sc_nioq > 0 &&
	    sc->sc_nioq <= intrmap_count(psc->psc_intrmap));
	for (i = 0; i < nitems(psc->psc_cpumap); i++)
		psc->psc_cpumap[i] = i % sc->sc_nioq;
	for (i = 0; i < sc->sc_nioq; i++) {
		cpuid = intrmap_cpu(psc->psc_intrmap, i)->ci_cpuid;
		KASSERT(cpuid < nitems(psc->psc_cpumap));
		psc->psc_cpumap[cpuid] = i;
	}
	for (i = 1; i < sc->sc_nioq; i++) {
		irq = &psc->psc_irqs[i];
		irq->pi_sc = sc;
		irq->pi_index = i;
		snprintf(irq->pi_name, sizeof(irq->pi_name), "%s:%u",
		    DEVNAME(sc), i);
		if (pci_intr_map_msix(pa, i, &ih) != 0 ||
		    !pci_intr_mpsafe(pa->pa_pc, ih) ||
		    !pci_intr_mpsafe_affinity(pa->pa_pc, ih))
			goto fail;
		irq->pi_cookie = pci_intr_establish_cpu(pa->pa_pc, ih,
		    IPL_BIO | IPL_MPSAFE | IPL_STORAGE,
		    intrmap_cpu(psc->psc_intrmap, i),
		    nvme_pci_intr_queue, irq, irq->pi_name);
		if (irq->pi_cookie == NULL)
			goto fail;
	}
	nvme_pci_msix_mask(sc, 1); /* establishment unmasks each new route */
	/*
	 * Interrupts and submitters are enabled under the interrupt-start
	 * mutex.
	 */
	sc->sc_cpumap = psc->psc_cpumap;
	sc->sc_cpumap_count = nitems(psc->psc_cpumap);
	printf("%s: %u I/O queue%s\n", DEVNAME(sc), sc->sc_nioq,
	    sc->sc_nioq == 1 ? "" : "s");
	return (0);

fail:
	nvme_pci_queue_teardown(sc);
	return (1); /* finish attach cleanup before retrying with one queue */
}

void
nvme_pci_queue_teardown(struct nvme_softc *sc)
{
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)sc;
	struct nvme_pci_irq *irq;
	u_int i;

	KASSERT(!sc->sc_intr_enabled);

	for (i = 1; i < NVME_MAX_IO_QUEUES; i++) {
		irq = &psc->psc_irqs[i];
		if (irq->pi_cookie == NULL)
			continue;
		intr_barrier(irq->pi_cookie);
		pci_intr_disestablish(psc->psc_pc, irq->pi_cookie);
		irq->pi_cookie = NULL;
	}
	sc->sc_cpumap = NULL;
	sc->sc_cpumap_count = 0;
}

void
nvme_pci_mq_release(struct nvme_softc *sc)
{
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)sc;

	nvme_pci_queue_teardown(sc);
	if (psc->psc_intrmap != NULL) {
		intrmap_destroy(psc->psc_intrmap);
		psc->psc_intrmap = NULL;
	}
	sc->sc_intr_mask_fn = NULL;
	if (psc->psc_msix_size != 0) {
		pci_msix_table_unmap_size(psc->psc_msix_iot, psc->psc_msix_ioh,
		    psc->psc_msix_size);
		psc->psc_msix_size = 0;
	}
	sc->sc_queue_irq_setup = NULL;
	sc->sc_queue_irq_teardown = NULL;
	sc->sc_nioq = 1;
	sc->sc_intr_mask = 1;
}
#endif


int
nvme_pci_detach(struct device *self, int flags)
{
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)self;
	struct nvme_softc *sc = &psc->psc_nvme;
	int error;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		error = nvme_mpsafe_detach(sc, flags);
		if (error != 0)
			return (error);
		if (sc->sc_ih != NULL) {
			intr_barrier(sc->sc_ih);
			pci_intr_disestablish(psc->psc_pc, sc->sc_ih);
			sc->sc_ih = NULL;
		}
		nvme_mpsafe_free(sc);
#ifdef __HAVE_MPSTORAGE_CPU_TOPOLOGY
		nvme_pci_mq_release(sc);
#endif
		if (sc->sc_ios != 0) {
			bus_space_unmap(sc->sc_iot, sc->sc_ioh, sc->sc_ios);
			sc->sc_ios = 0;
		}
		return (0);
	}
#endif
	error = config_detach_children(self, flags);
	if (error != 0)
		return (error);
	/*
	 * PCI attach can fail before nvme_attach() initializes the SCSI I/O
	 * pool.
	 */
	if (timeout_initialized(&sc->sc_iopool.retry_tmo))
		scsi_iopool_destroy(&sc->sc_iopool);
	return (0);
}

int
nvme_pci_activate(struct device *self, int act)
{
	struct nvme_pci_softc *psc = (struct nvme_pci_softc *)self;

#ifdef NVME_MP_ENABLED
	/*
	 * Outstanding page I/O must complete before child detach can drain its
	 * references.
	 */
	if (psc->psc_nvme.sc_mpsafe && act == DVACT_DEACTIVATE)
		return (nvme_mpsafe_deactivate(&psc->psc_nvme));
#endif
	return (nvme_activate(&psc->psc_nvme, act));
}
