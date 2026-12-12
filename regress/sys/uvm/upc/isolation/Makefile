# $OpenBSD$

PROGS=		isolation vscsidisk cluster snapshot growth
WARNINGS=	yes
REGRESS_TARGETS=	run-regress-isolation run-regress-cluster
REGRESS_TARGETS+=	run-regress-snapshot run-regress-syncwrite
REGRESS_ROOT_TARGETS=	${REGRESS_TARGETS}
UPC_KERNEL_TARGETS=	${REGRESS_TARGETS}
.include "../upc.mk"
.if !exists(/dev/vscsi0)
REGRESS_SKIP_TARGETS+=	${REGRESS_TARGETS}
.endif

_UPC_PAGESIZE!=		getconf PAGESIZE
# Physical clusters require a direct map without virtual cache aliases.
.if ${_UPC_PAGESIZE} != 4096 || \
    (${MACHINE_ARCH} != "amd64" && ${MACHINE_ARCH} != "m88k" && \
    ${MACHINE_ARCH} != "powerpc")
REGRESS_SKIP_TARGETS+=	run-regress-cluster run-regress-snapshot
.endif
run-regress-syncwrite: isolation growth vscsidisk
	${SUDO} sh ${.CURDIR:Q}/isolation.sh ${.OBJDIR:Q} ordinary

run-regress-snapshot: snapshot vscsidisk
	${SUDO} sh ${.CURDIR:Q}/isolation.sh ${.OBJDIR:Q} snapshot

run-regress-cluster: cluster vscsidisk
	${SUDO} sh ${.CURDIR:Q}/isolation.sh ${.OBJDIR:Q} cluster
	${SUDO} sh ${.CURDIR:Q}/isolation.sh ${.OBJDIR:Q} cluster-rewrite

run-regress-isolation: isolation vscsidisk
	${SUDO} sh ${.CURDIR:Q}/isolation.sh ${.OBJDIR:Q}

.include <bsd.regress.mk>
