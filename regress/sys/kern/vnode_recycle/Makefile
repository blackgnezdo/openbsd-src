# $OpenBSD$

PROG=	vnode_recycle
LDADD=	-lutil
DPADD=	${LIBUTIL}
WARNINGS=	yes

VNODE_RECYCLE_DIR?=	${.OBJDIR}
REGRESS_TARGETS=		run-regress-vnode_recycle
REGRESS_ROOT_TARGETS=	${REGRESS_TARGETS}

run-regress-vnode_recycle: ${PROG}
	${SUDO} ./${PROG} ${VNODE_RECYCLE_DIR:Q}

.include <bsd.regress.mk>
