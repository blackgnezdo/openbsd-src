# $OpenBSD$

PROG=	msync_file
LDADD=	-lfuse
DPADD=	${LIBFUSE}
WARNINGS=yes
REGRESS_TARGETS=	run-regress-msync_file
REGRESS_ROOT_TARGETS=	${REGRESS_TARGETS}

run-regress-msync_file: ${PROG}
	${SUDO} sh ${.CURDIR}/run.sh ${.OBJDIR}/${PROG}

.include <bsd.regress.mk>
