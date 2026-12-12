/*	$OpenBSD: nvmevar.h,v 1.33 2026/05/27 15:04:14 jcs Exp $ */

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

#include <sys/mpstorage.h>
#include <sys/sensors.h>
#ifdef NVME_MP_ENABLED
#include <sys/buf.h>
#include <sys/percpu.h>
#include <sys/task.h>
#include <sys/timeout.h>
#endif

#ifdef NVME_MP_ENABLED
/* MP operation requires the frontend's capability checks to succeed. */
#define NVME_NOMPSAFE	0x0002	/* force submission with the kernel lock */
/* limit queues by CPU groups and available resources */
#define NVME_MAX_IO_QUEUES	32
#define NVME_IOQ_ENTRIES	128	/* additionally bounded by CAP.MQES */
#define NVME_IOQ_CCBS		64	/* SCSI data credits per I/O queue */
#endif

#define NVME_IO_Q	1
#define NVME_HIB_Q	2
#define NVME_MAXPHYS	(128 * 1024)

struct nvme_dmamem {
	bus_dmamap_t		ndm_map;
	bus_dma_segment_t	ndm_seg;
	size_t			ndm_size;
	caddr_t			ndm_kva;
};
#define NVME_DMA_MAP(_ndm)	((_ndm)->ndm_map)
#define NVME_DMA_LEN(_ndm)	((_ndm)->ndm_map->dm_segs[0].ds_len)
#define NVME_DMA_DVA(_ndm)	((u_int64_t)(_ndm)->ndm_map->dm_segs[0].ds_addr)
#define NVME_DMA_KVA(_ndm)	((void *)(_ndm)->ndm_kva)

struct nvme_softc;
struct nvme_queue;
#ifdef NVME_MP_ENABLED
/* Allocate interrupt contexts with the softc, before enabling the queues. */
/*
 * Locks used to protect struct members in struct nvme_gate:
 *	g	ng_mtx
 */
struct nvme_gate {
#ifdef MULTIPROCESSOR
	struct mutex		ng_mtx __aligned(CACHELINESIZE);
#else
	struct mutex		ng_mtx;
#endif
	u_int			ng_intr_active;	/* [g] includes callbacks */
	/* DMA setup and SQ submission */
	u_int			ng_submit_active;	/* [g] */
};
#endif

/*
 * Locks used to protect struct members in struct nvme_ccb:
 *	C	set during configuration and stable while in use
 *	q	ccb_home->q_state_mtx while the command is active
 *	x	exclusive access to this transfer
 *
 * Recovery has exclusive access to inactive commands after queues drain.
 */
struct nvme_ccb {
	SIMPLEQ_ENTRY(nvme_ccb)	ccb_entry;

	bus_dmamap_t		ccb_dmamap;

	void			*ccb_cookie;
	void			(*ccb_done)(struct nvme_softc *sc,
				    struct nvme_ccb *);

	bus_addr_t		ccb_prpl_off;
	u_int64_t		ccb_prpl_dva;
	u_int64_t		*ccb_prpl;

	u_int16_t		ccb_id;
	u_int16_t		ccb_cqe_flags;
#ifdef NVME_MP_ENABLED
	/* [C] assigned hardware queue */
	struct nvme_queue	*ccb_home;
	/* link in the assigned queue's CCB list */
	SIMPLEQ_ENTRY(nvme_ccb)	ccb_queue_entry;	/* [C] */
	/* command outstanding on hardware */
	u_int			ccb_active;	/* [q] */
	/* read retained for retry after reset */
	u_int			ccb_replay;	/* [q] */
	u_int			ccb_retries;	/* [q] bounded across resets */
	u_int32_t		ccb_cqe_result;	/* [x] */
	/* distinguishes successive uses of a command ID */
	u_int			ccb_generation;	/* [q] */
	/* milliseconds, set before submission */
	u_int32_t		ccb_timeout;	/* [x] */
	u_int			ccb_deadline;	/* [q] deadline in ticks */
	u_int16_t		ccb_qid;	/* [q] immutable while active */
#endif
};
SIMPLEQ_HEAD(nvme_ccb_list, nvme_ccb);

/*
 * Locks used to protect struct members in struct nvme_queue:
 *	C	set during configuration and stable while in use
 *	i	q_iopool.mtx
 *	q	q_state_mtx
 */
struct nvme_queue {
	struct mutex		q_sq_mtx;
	struct mutex		q_cq_mtx;
	struct nvme_dmamem	*q_sq_dmamem;
	struct nvme_dmamem	*q_cq_dmamem;
	struct nvme_dmamem	*q_nvmmu_dmamem; /* for aplns(4) */
	bus_size_t 		q_sqtdbl; /* submission queue tail doorbell */
	bus_size_t 		q_cqhdbl; /* completion queue head doorbell */
	u_int16_t		q_id;
#ifdef NVME_MP_ENABLED
	/* immutable CQ interrupt vector */
	u_int16_t		q_vector;	/* [C] */
	/* protects the CCB lists and command state */
	struct mutex		q_state_mtx;
	/* fixed home inventory, never active links */
	struct nvme_ccb_list	q_ccbs;		/* [C] */
	struct nvme_ccb_list	q_ccb_free;	/* [q] */
	struct nvme_softc	*q_sc;		/* [C] */
	/* nonzero hardware lane's credit/run queue */
	struct scsi_iopool	q_iopool;	/* [i] */
#endif
	u_int32_t		q_entries;
	u_int32_t		q_sq_tail;
	u_int32_t		q_cq_head;
	u_int16_t		q_cq_phase;
};

struct nvme_namespace {
	struct nvm_identify_namespace *ident;
};

struct nvme_ops {
	void		(*op_enable)(struct nvme_softc *);

	int		(*op_q_alloc)(struct nvme_softc *,
			      struct nvme_queue *);
	void		(*op_q_free)(struct nvme_softc *,
			      struct nvme_queue *);

	uint32_t	(*op_sq_enter)(struct nvme_softc *,
			      struct nvme_queue *, struct nvme_ccb *);
	void		(*op_sq_leave)(struct nvme_softc *,
			      struct nvme_queue *, struct nvme_ccb *);
	uint32_t	(*op_sq_enter_locked)(struct nvme_softc *,
			      struct nvme_queue *, struct nvme_ccb *);
	void		(*op_sq_leave_locked)(struct nvme_softc *,
			      struct nvme_queue *, struct nvme_ccb *);

#ifdef NVME_MP_ENABLED
	int		(*op_fence)(struct nvme_softc *);
	int		(*op_dmamap_ok)(bus_dmamap_t);
	int		(*op_cq_invalidate)(struct nvme_softc *,
			      struct nvme_queue *, struct nvme_ccb *);
	int		(*op_dump_start)(struct nvme_softc *);
	int		(*op_dump_poll)(struct nvme_softc *,
			      struct nvme_queue *, const struct nvme_sqe *);
#endif
	void		(*op_cq_done)(struct nvme_softc *,
			      struct nvme_queue *, struct nvme_ccb *);
};

/*
 * Locks used to protect struct members in struct nvme_softc:
 *	C	set during configuration and stable while in use
 *	K	kernel lock
 *	T	timeout_mutex
 *	a	atomic access
 *	e	exclusive emergency command, with sc_emerg_busy set
 *	m	sc_intr_mtx
 *	r	bufqs_mtx (drain-hook list)
 *	t	task queue interlock
 */
struct nvme_softc {
	struct device		sc_dev;

	const struct nvme_ops	*sc_ops;
	u_int			sc_openings;

	bus_space_tag_t		sc_iot;
	bus_space_handle_t	sc_ioh;
	bus_size_t		sc_ios;
	bus_dma_tag_t		sc_dmat;

	void			*sc_ih;
#ifdef NVME_MP_ENABLED
	/* Frontend capabilities are set before establishing the interrupt. */
	/* [C] single fixed I/O queue */
	u_int			sc_fixed_qentries;
	struct mutex		*sc_db_mtx;	/* [C] both ANS doorbells */
	struct nvme_dmamem	*sc_data_mem;	/* [C] sole ANS data CCB */
	int			sc_mpsafe;	/* [C] */
	/*
	 * Keep the queue array stable while it can accept commands. sc_q
	 * aliases sc_ioq[0].
	 */
	u_int			sc_nioq;	/* [C] */
	/* negotiated before final CCB allocation */
	u_int			sc_ioq_entries;	/* [C] */
	struct nvme_queue	*sc_ioq[NVME_MAX_IO_QUEUES];	/* [C] */
	u_int32_t		sc_intr_mask;	/* [C] */
	/* [C] */
	void			(*sc_intr_mask_fn)(struct nvme_softc *, int);
	const u_int		*sc_cpumap;	/* [C] */
	u_int			sc_cpumap_count;	/* [C] */
	/* [C] */
	int			(*sc_queue_irq_setup)(struct nvme_softc *);
	/* [C] */
	void			(*sc_queue_irq_teardown)(struct nvme_softc *);
	/* interrupt and control state */
	struct mutex		sc_intr_mtx;
	/* writers hold sc_intr_mtx */
	u_int			sc_intr_enabled;	/* [a] */
	/* Each gate uses its own ng_mtx. */
	struct nvme_gate		sc_gate[NVME_MAX_IO_QUEUES];
	/* fixed while the queues can accept commands */
	u_int			sc_ccb_sharded;	/* [C] */
	/* [m] command pools blocked */
	u_int			sc_pool_blocked;
	u_int			sc_nccbs;	/* [C] */
	/* rejects commands on a dead controller */
	int			sc_dead;	/* [K] */
	/* [K] suspends runtime polling */
	int			sc_quiescing;
	/* stops normal SCSI submission */
	int			sc_stopping;	/* [K] */
	/* includes the completion callback */
	u_int			sc_poll_active;	/* [m] */
	/* reserved controller command */
	struct nvme_ccb		*sc_admin_ccb;	/* [C] */
	/* reserved asynchronous event command */
	struct nvme_ccb		*sc_aer_ccb;	/* [C] */
	/* 4 KiB DMA buffer for the AER task */
	struct nvme_dmamem	*sc_aer_mem;	/* [C] */
	struct task		sc_aer_task;	/* [t] */
	/* asynchronous event reporting enabled */
	u_int			sc_aer_enabled;	/* [m] */
	u_int			sc_aer_pending;	/* [m] task queued or running */
	/* submit through callback */
	u_int			sc_aer_outstanding;	/* [m] */
	u_int			sc_aer_event_valid;	/* [m] */
	u_int			sc_aer_flags;	/* [m] */
	u_int32_t		sc_aer_result;	/* [m] */
	/* invalidated by reset */
	u_int			sc_aer_configured;	/* [K] */
	/* SMART bits already reported (until reset) */
	u_int			sc_aer_suppressed;	/* [K] */
	u_int			sc_aer_failed;	/* [K] */
	/* namespace geometry changed */
	u_int			sc_topology_stale;	/* [a] */
	u_int32_t		sc_version;	/* [C] */
	struct bufq_drainhook	sc_drainhook;	/* [r] */
	/* process-context bufq drain until thaw */
	u_int			sc_frozen;	/* [K] */
	struct timeout		sc_watchdog;	/* [T] */
	struct task		sc_recovery_task;	/* [t] */
	u_int			sc_watchdog_enabled;	/* [m] */
	/* [m] queued or running */
	u_int			sc_recovery_pending;
	/* not queue membership */
	u_int			sc_recovery_reasons;	/* [m] */
	/* serializes reset and Abort */
	u_int			sc_recovering;	/* [K] */
	/* [K] controller is detaching */
	u_int			sc_detaching;
	/* control operations, including waiters */
	u_int			sc_lifecycle_users;	/* [K] */
	/* one activate/freeze operation */
	u_int			sc_lifecycle_active;	/* [K] */
	/* deactivation in progress */
	u_int			sc_deactivate_active;	/* [K] */
	/* includes child deactivation */
	u_int			sc_deactivate_done;	/* [K] */
	/* includes user copies */
	u_int			sc_control_active;	/* [K] */
	/* pre-created, no runtime user */
	struct nvme_queue	*sc_emerg_q;	/* [C] */
	struct nvme_dmamem	*sc_emerg_mem;	/* [C] */
	struct nvme_dmamem	*sc_emerg_prpl;	/* [C] */
	/* Emergency callers may also read it with other CPUs stopped. */
	u_int			sc_emerg_ready;	/* [K] */
	/* panic or dump path has taken control */
	u_int			sc_emergency;	/* [a] */
	/* reject nested dump/flush */
	u_int			sc_emerg_busy;	/* [a] */
	/* retain timed-out DMA forever */
	u_int			sc_emerg_failed;	/* [e] */
#endif

	u_int			sc_rdy_to;
	size_t			sc_mps;
	size_t			sc_mdts;
	u_int			sc_max_prpl;
	u_int			sc_dstrd;
	u_int			sc_sqe_size;

	struct nvm_identify_controller
				sc_identify;

	u_int			sc_nn;
	struct nvme_namespace	*sc_namespaces;

	struct nvme_queue	*sc_admin_q;
	struct nvme_queue	*sc_q;
	struct nvme_queue	*sc_hib_q;

	struct mutex		sc_ccb_mtx;
	struct nvme_ccb		*sc_ccbs;
	struct nvme_ccb_list	sc_ccb_list;
	struct nvme_dmamem	*sc_ccb_prpls;
	struct scsi_iopool	sc_iopool;
	struct rwlock		sc_lock;
	struct scsibus_softc	*sc_scsibus;

	struct sensor_task	*sc_sensor_task;	/* [K] */
	struct ksensordev	sc_sensordev;
	struct ksensor		sc_temp_sensor;
	struct ksensor		sc_spare_sensor;
	struct ksensor		sc_usage_sensor;
#ifdef NVME_MP_ENABLED
	/* One transfer per CCB. Retained until that CCB allocation is freed. */
	struct scsi_xfer		*sc_xfers;	/* [C] */
#endif
};

#define DEVNAME(_sc) ((_sc)->sc_dev.dv_xname)

int	nvme_attach(struct nvme_softc *);
int	nvme_activate(struct nvme_softc *, int);
int	nvme_intr(void *);
int	nvme_intr_intx(void *);
#ifdef NVME_MP_ENABLED
int	nvme_enable(struct nvme_softc *);
int	nvme_disable(struct nvme_softc *);
int	nvme_emergency_shutdown(struct nvme_softc *);
int	nvme_q_reset(struct nvme_softc *, struct nvme_queue *);
void	nvme_retry_legacy(struct nvme_softc *);
void	nvme_mpsafe_init(struct nvme_softc *);
int	nvme_intr_queue(struct nvme_softc *, u_int);
int	nvme_mpsafe_deactivate(struct nvme_softc *);
int	nvme_mpsafe_detach(struct nvme_softc *, int);
void	nvme_mpsafe_free(struct nvme_softc *);
#endif

#define nvme_read4(_s, _r) \
	bus_space_read_4((_s)->sc_iot, (_s)->sc_ioh, (_r))
#define nvme_write4(_s, _r, _v) \
	bus_space_write_4((_s)->sc_iot, (_s)->sc_ioh, (_r), (_v))

u_int64_t
	nvme_read8(struct nvme_softc *, bus_size_t);
void	nvme_write8(struct nvme_softc *, bus_size_t, u_int64_t);

#define nvme_barrier(_s, _r, _l, _f) \
	bus_space_barrier((_s)->sc_iot, (_s)->sc_ioh, (_r), (_l), (_f))

struct nvme_dmamem *
	nvme_dmamem_alloc(struct nvme_softc *, size_t);
void	nvme_dmamem_free(struct nvme_softc *, struct nvme_dmamem *);
void	nvme_dmamem_sync(struct nvme_softc *, struct nvme_dmamem *, int);
