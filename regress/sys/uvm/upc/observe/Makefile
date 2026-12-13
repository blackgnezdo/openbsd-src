# $OpenBSD$

PROG=		observe
WARNINGS=	yes
TMPDIR?=	/tmp
REGRESS_TARGETS=	run-regress-wired
REGRESS_ROOT_TARGETS=	${REGRESS_TARGETS}
UPC_KERNEL_TARGETS=	${REGRESS_TARGETS}
.include "../upc.mk"

run-regress-wired: observe
	${SUDO} ${.OBJDIR}/observe wired ${TMPDIR}

.include <bsd.regress.mk>
