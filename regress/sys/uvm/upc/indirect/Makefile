# $OpenBSD$

PROG=	indirect-image
SRCS=	image.c
NOMAN=
UPCSRC?= ${.CURDIR}/../../../../..
CPPFLAGS+=	-I${UPCSRC:Q}/sys
REGRESS_TARGETS=	run-order run-image
REGRESS_ROOT_TARGETS=	run-image
UPC_KERNEL_TARGETS=	run-image
.include "../upc.mk"
CLEANFILES+=	order order.inc order.inc.tmp

order.inc: ${UPCSRC}/sys/ufs/ufs/ufs_bmap.c ${UPCSRC}/sys/ufs/ffs/ffs_page_vnops.c ${.CURDIR}/extract.sh
	sh ${.CURDIR}/extract.sh ${UPCSRC:Q}/sys > ${.TARGET}.tmp && mv ${.TARGET}.tmp ${.TARGET}

order: ${.CURDIR}/order.c order.inc
	${CC} ${CFLAGS} -I. -o ${.TARGET} ${.CURDIR}/order.c

run-order: order
	./order

run-image: ${PROG}
	${SUDO} sh ${.CURDIR}/run-image.sh ./${PROG}

.include <bsd.regress.mk>
