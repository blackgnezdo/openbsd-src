# $OpenBSD$
#
# Copyright (c) 2026 Chris Cappuccio
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

PROGS=		nsstorm mmapmix bench-scope coldread
CFLAGS+=	-pthread -fwrapv
CPPFLAGS+=	-I${.CURDIR}/../../../../sys
LDADD=		-lpthread
DPADD=		${LIBPTHREAD}
WARNINGS=	yes

REGRESS_TARGETS=	run-smoke
CLEANFILES+=	run-bench-local.sh
.if defined(TMPDIR)
REGRESS_TMPDIR?=	${TMPDIR}
.else
REGRESS_TMPDIR?=	/tmp
.endif
COHERENCE?=	auto
BENCH_DIR?=	${.OBJDIR}/bench-run
BENCH_SECONDS?=	10

run-smoke: ${PROGS}
	sh ${.CURDIR:Q}/run-regress.sh ${.OBJDIR:Q} ${REGRESS_TMPDIR:Q} \
	    ${COHERENCE:Q}

bench: ${PROGS}
	cp ${.CURDIR:Q}/run-bench.sh ${.OBJDIR:Q}/run-bench-local.sh
	sh ${.OBJDIR:Q}/run-bench-local.sh ${BENCH_DIR:Q} ${BENCH_SECONDS:Q} \
	    ${COHERENCE:Q}

.PHONY: bench run-smoke

.include <bsd.regress.mk>
