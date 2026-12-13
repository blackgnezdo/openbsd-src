/*	$OpenBSD: nfs_syscalls.c,v 1.130 2025/03/27 23:30:54 tedu Exp $	*/
/*	$NetBSD: nfs_syscalls.c,v 1.19 1996/02/18 11:53:52 fvdl Exp $	*/

/*
 * Copyright (c) 1989, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * Rick Macklem at The University of Guelph.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 *	@(#)nfs_syscalls.c	8.5 (Berkeley) 3/30/95
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/pool.h>
#include <sys/malloc.h>
#include <sys/buf.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/domain.h>
#include <sys/protosw.h>
#include <sys/filedesc.h>
#include <sys/signalvar.h>
#include <sys/kthread.h>
#include <sys/queue.h>

#include <sys/syscallargs.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include <nfs/nfsrvcache.h>
#include <nfs/nfsnode.h>
#include <nfs/nfs_var.h>

/* Global defs. */
extern int nfs_numasync;

#ifdef NFSSERVER
struct pool nfsrv_descript_pl;

/*
 * Acquire the socket lock before nfsrv_mtx. The upcall only schedules
 * work. A worker takes a reference before dropping the mutex and never
 * holds the mutex across a socket operation.
 */
static struct mutex nfsrv_mtx = MUTEX_INITIALIZER(IPL_SOFTNET);
static TAILQ_HEAD(, nfssvc_sock) nfssvc_sockhead =
    TAILQ_HEAD_INITIALIZER(nfssvc_sockhead);
static TAILQ_HEAD(, nfssvc_sock) nfsrv_ready =
    TAILQ_HEAD_INITIALIZER(nfsrv_ready);
static struct nfssvc_sock *nfs_udpsock;
static int nfs_numnfsd;
static int nfsrv_stopping;

static int nfssvc_addsock(struct file *, struct mbuf *);
static int nfssvc_nfsd(struct proc *);
static void nfsrv_slpderef(struct nfssvc_sock *);
static void nfsrv_zapsock(struct nfssvc_sock *);

static int (*const nfsrv3_procs[NFS_NPROCS])(struct nfsrv_descript *,
    struct nfssvc_sock *, struct proc *, struct mbuf **) = {
	nfsrv_null,
	nfsrv_getattr,
	nfsrv_setattr,
	nfsrv_lookup,
	nfsrv3_access,
	nfsrv_readlink,
	nfsrv_read,
	nfsrv_write,
	nfsrv_create,
	nfsrv_mkdir,
	nfsrv_symlink,
	nfsrv_mknod,
	nfsrv_remove,
	nfsrv_rmdir,
	nfsrv_rename,
	nfsrv_link,
	nfsrv_readdir,
	nfsrv_readdirplus,
	nfsrv_statfs,
	nfsrv_fsinfo,
	nfsrv_pathconf,
	nfsrv_commit,
	nfsrv_noop
};
#endif

#ifdef NFSCLIENT
struct proc *nfs_asyncdaemon[NFS_MAXASYNCDAEMON];
int nfs_niothreads = -1;
#endif

void nfssvc_iod(void *);

/*
 * NFS server pseudo system call for the nfsd's
 * Based on the flag value it either:
 * - adds a socket to the selection list
 * - remains in the kernel as an nfsd
 */
int
sys_nfssvc(struct proc *p, void *v, register_t *retval)
{
	int error = 0;
#ifdef NFSSERVER
	struct sys_nfssvc_args /* {
		syscallarg(int) flag;
		syscallarg(caddr_t) argp;
	} */ *uap = v;
	int flags = SCARG(uap, flag);
	struct file *fp;
	struct mbuf *nam;
	struct nfsd_args nfsdarg;
	struct nfsd_srvargs nfsd_srvargs, *nsd = &nfsd_srvargs;
#endif

	/* Must be super user */
	error = suser(p);
	if (error)
		return (error);

#ifndef NFSSERVER
	error = ENOSYS;
#else

	switch (flags) {
	case NFSSVC_ADDSOCK:
		error = copyin(SCARG(uap, argp), &nfsdarg, sizeof(nfsdarg));
		if (error)
			return (error);

		error = getsock(p, nfsdarg.sock, &fp);
		if (error)
			return (error);

		/*
		 * Get the client address for connected sockets.
		 */
		if (nfsdarg.name == NULL || nfsdarg.namelen == 0)
			nam = NULL;
		else {
			error = sockargs(&nam, nfsdarg.name, nfsdarg.namelen,
				MT_SONAME);
			if (error) {
				FRELE(fp, p);
				return (error);
			}
		}
		KERNEL_LOCK();
		error = nfssvc_addsock(fp, nam);
		KERNEL_UNLOCK();
		FRELE(fp, p);
		break;
	case NFSSVC_NFSD:
		error = copyin(SCARG(uap, argp), nsd, sizeof(*nsd));
		if (error)
			return (error);

		error = nfssvc_nfsd(p);
		break;
	default:
		error = EINVAL;
		break;
	}

	if (error == EINTR || error == ERESTART)
		error = 0;
#endif	/* !NFSSERVER */

	return (error);
}

#ifdef NFSSERVER
/* The next server must wait for the last worker to finish cleanup. */
static void
nfsrv_wait(void)
{
	MUTEX_ASSERT_LOCKED(&nfsrv_mtx);
	while (nfsrv_stopping)
		msleep_nsec(&nfsrv_stopping, &nfsrv_mtx, PSOCK, "nfsinit",
		    INFSLP);
}

static void
nfsrv_enqueue(struct nfssvc_sock *slp)
{
	MUTEX_ASSERT_LOCKED(&nfsrv_mtx);
	if (!ISSET(slp->ns_flag, SLP_VALID) ||
	    ISSET(slp->ns_flag, SLP_QUEUED))
		return;
	if (ISSET(slp->ns_flag, SLP_RECEIVING)) {
		SET(slp->ns_flag, SLP_PENDING);
		return;
	}
	SET(slp->ns_flag, SLP_QUEUED);
	TAILQ_INSERT_TAIL(&nfsrv_ready, slp, ns_ready);
	wakeup_one(&nfsrv_ready);
}

static void
nfsrv_rcv(struct socket *so, caddr_t arg, int waitflag)
{
	struct nfssvc_sock *slp;

	/*
	 * UDP can call us without the socket lock. Look up the current
	 * socket under the mutex and ignore a wakeup for an old socket.
	 */
	mtx_enter(&nfsrv_mtx);
	if (so->so_type == SOCK_DGRAM)
		slp = nfs_udpsock;
	else
		slp = (struct nfssvc_sock *)arg;
	if (slp != NULL && slp->ns_so == so)
		nfsrv_enqueue(slp);
	mtx_leave(&nfsrv_mtx);
}

/* Add a socket to the list for servicing by nfsds. */
static int
nfssvc_addsock(struct file *fp, struct mbuf *mynam)
{
	struct mbuf *m;
	struct nfssvc_sock *slp;
	struct socket *so = fp->f_data;
	int error, siz;

	/*
	 * Allow only IPv4 UDP and TCP sockets.
	 */
	if (so->so_proto->pr_domain->dom_family != AF_INET ||
	    (so->so_type != SOCK_DGRAM && so->so_type != SOCK_STREAM)) {
		m_freem(mynam);
		return (EINVAL);
	}

	if (so->so_type == SOCK_STREAM)
		siz = NFS_MAXPACKET + sizeof (u_long);
	else
		siz = NFS_MAXPACKET;
	solock_shared(so);
	error = soreserve(so, siz, siz); 
	sounlock_shared(so);
	if (error) {
		m_freem(mynam);
		return (error);
	}

	/*
	 * Set protocol specific options { for now TCP only } and
	 * reserve some space. For datagram sockets, this can get called
	 * repeatedly for the same socket, but that isn't harmful.
	 */
	if (so->so_type == SOCK_STREAM) {
		MGET(m, M_WAIT, MT_SOOPTS);
		*mtod(m, int32_t *) = 1;
		m->m_len = sizeof(int32_t);
		sosetopt(so, SOL_SOCKET, SO_KEEPALIVE, m);
		m_freem(m);
	}
	if (so->so_proto->pr_domain->dom_family == AF_INET &&
	    so->so_proto->pr_protocol == IPPROTO_TCP) {
		MGET(m, M_WAIT, MT_SOOPTS);
		*mtod(m, int32_t *) = 1;
		m->m_len = sizeof(int32_t);
		sosetopt(so, IPPROTO_TCP, TCP_NODELAY, m);
		m_freem(m);
	}
	solock_shared(so);
	mtx_enter(&so->so_rcv.sb_mtx);
	so->so_rcv.sb_flags &= ~SB_NOINTR;
	so->so_rcv.sb_timeo_nsecs = INFSLP;
	mtx_leave(&so->so_rcv.sb_mtx);
	mtx_enter(&so->so_snd.sb_mtx);
	so->so_snd.sb_flags &= ~SB_NOINTR;
	so->so_snd.sb_timeo_nsecs = INFSLP;
	mtx_leave(&so->so_snd.sb_mtx);
	sounlock_shared(so);

	slp = malloc(sizeof(*slp), M_NFSSVC, M_WAITOK | M_ZERO);
	FREF(fp);
	slp->ns_so = so;
	slp->ns_nam = mynam;
	slp->ns_fp = fp;

	/* Publish the upcall and the socket together. */
retry:
	solock(so);
	mtx_enter(&nfsrv_mtx);
	if (nfsrv_stopping) {
		mtx_leave(&nfsrv_mtx);
		sounlock(so);
		mtx_enter(&nfsrv_mtx);
		nfsrv_wait();
		mtx_leave(&nfsrv_mtx);
		goto retry;
	}
	if (so->so_upcall != NULL ||
	    (so->so_type == SOCK_DGRAM && nfs_udpsock != NULL)) {
		mtx_leave(&nfsrv_mtx);
		sounlock(so);
		FRELE(fp, NULL);
		m_freem(mynam);
		free(slp, M_NFSSVC, sizeof(*slp));
		return (EPERM);
	}
	if (so->so_type == SOCK_DGRAM) {
		nfs_udpsock = slp;
		so->so_upcallarg = NULL;
	} else
		so->so_upcallarg = (caddr_t)slp;
	TAILQ_INSERT_TAIL(&nfssvc_sockhead, slp, ns_chain);
	so->so_upcall = nfsrv_rcv;
	slp->ns_flag = SLP_VALID;
	nfsrv_enqueue(slp);
	mtx_leave(&nfsrv_mtx);
	sounlock(so);
	return (0);
}

static inline int
nfssvc_checknam(struct mbuf *nam)
{
	struct sockaddr_in *sin;

	if (nam == NULL ||
	    in_nam2sin(nam, &sin) != 0 ||
	    ntohs(sin->sin_port) >= IPPORT_RESERVED) {
		return -1;
	}
	return 0;
}

/*
 * Only one worker receives from a socket at a time. If a signal
 * interrupts a waiter, wake another worker for any queued socket.
 */
static int
nfsrv_getslp(struct nfssvc_sock **slpp)
{
	struct nfssvc_sock *slp;
	int error;

	mtx_enter(&nfsrv_mtx);
	while ((slp = TAILQ_FIRST(&nfsrv_ready)) == NULL) {
		error = msleep_nsec(&nfsrv_ready, &nfsrv_mtx, PSOCK | PCATCH,
		    "nfsd", INFSLP);
		if (error) {
			if (!TAILQ_EMPTY(&nfsrv_ready))
				wakeup_one(&nfsrv_ready);
			mtx_leave(&nfsrv_mtx);
			return (error);
		}
	}
	TAILQ_REMOVE(&nfsrv_ready, slp, ns_ready);
	CLR(slp->ns_flag, SLP_QUEUED);
	SET(slp->ns_flag, SLP_RECEIVING);
	slp->ns_sref++;
	mtx_leave(&nfsrv_mtx);
	*slpp = slp;
	return (0);
}

static struct mbuf *
nfsrv_record(struct nfssvc_sock *slp)
{
	struct socket *so = slp->ns_so;
	struct mbuf *m;
	int error, more, valid;

	error = nfsrv_receive(slp, &m);
	if (error && error != EWOULDBLOCK && so->so_type == SOCK_STREAM) {
		nfsrv_zapsock(slp);
		return (NULL);
	}

	/*
	 * Pass the receive side on before dispatching this request. Include
	 * an upcall that arrived while we were outside the mutex.
	 */
	more = slp->ns_rec != NULL || READ_ONCE(so->so_rcv.sb_cc) != 0 ||
	    (so->so_type == SOCK_STREAM &&
	    ISSET(READ_ONCE(so->so_rcv.sb_state), SS_CANTRCVMORE));
	mtx_enter(&nfsrv_mtx);
	valid = ISSET(slp->ns_flag, SLP_VALID);
	CLR(slp->ns_flag, SLP_RECEIVING);
	if (more || ISSET(slp->ns_flag, SLP_PENDING)) {
		CLR(slp->ns_flag, SLP_PENDING);
		nfsrv_enqueue(slp);
	}
	mtx_leave(&nfsrv_mtx);
	if (!valid) {
		m_freem(m);
		return (NULL);
	}
	return (m);
}

static void
nfsrv_dispatch(struct nfsrv_descript *nd, struct nfssvc_sock *slp,
    struct proc *p, struct mbuf **mreq)
{
	int error;

	*mreq = NULL;
	nd->nd_nam = nd->nd_nam2 ? nd->nd_nam2 : slp->ns_nam;
	/*
	 * Unless this is a null request (server ping), make sure that
	 * the client is using a reserved source port.
	 */
	if (nd->nd_procnum != 0 && nfssvc_checknam(nd->nd_nam) == -1)
		return;
	if (nfsrv_getcache(nd, slp, mreq) != RC_DOIT)
		return;

	KASSERT(p->p_vfs_admitted == NULL);
	nd->nd_mount = NULL;
	nd->nd_exerror = 0;
	error = (*(nfsrv3_procs[nd->nd_procnum]))(nd, slp, p, mreq);
	if (nd->nd_mount != NULL) {
		KASSERT(p->p_vfs_admitted == nd->nd_mount);
		p->p_vfs_admitted = NULL;
		vfs_mount_read_leave(nd->nd_mount);
		nd->nd_mount = NULL;
	}
	if (error || *mreq == NULL) {
		NFSSTAT_INC(srv_errs);
		nfsrv_updatecache(nd, 0, *mreq);
		m_freem(*mreq);
		*mreq = NULL;
		return;
	}
	NFSSTAT_INC(srvrpccnt[nd->nd_procnum]);
	nfsrv_updatecache(nd, 1, *mreq);
}

/*
 * sosend() takes the send buffer lock and submits a prebuilt chain
 * atomically. Include the TCP record marker in the same chain.
 */
static int
nfsrv_reply(struct nfssvc_sock *slp, struct mbuf *nam, struct mbuf *m)
{
	struct socket *so = slp->ns_so;
	struct mbuf *n;
	int error, siz = 0;

	for (n = m; n != NULL; n = n->m_next)
		siz += n->m_len;
	if (siz <= 0 || siz > NFS_MAXPACKET)
		panic("bad nfs svc reply, siz = %i", siz);
	m->m_pkthdr.len = siz;
	m->m_pkthdr.ph_ifidx = 0;
	if (so->so_type == SOCK_STREAM) {
		M_PREPEND(m, NFSX_UNSIGNED, M_WAIT);
		*mtod(m, u_int32_t *) = htonl(0x80000000 | siz);
	}

	error = nfs_send(so, nam, m, NULL);
	if (error == EPIPE)
		nfsrv_zapsock(slp);
	return (error);
}

static int
nfssvc_nfsd(struct proc *p)
{
	struct nfssvc_sock *slp;
	struct nfsrv_descript *nd;
	struct mbuf *m, *mreq;
	int error;

	mtx_enter(&nfsrv_mtx);
	nfsrv_wait();
	nfs_numnfsd++;
	mtx_leave(&nfsrv_mtx);

	for (;;) {
		/* A steady stream of requests can keep us from sleeping. */
		if ((READ_ONCE(p->p_siglist) | READ_ONCE(p->p_p->ps_siglist))
		    & ~p->p_sigmask) {
			error = EINTR;
			break;
		}
		error = nfsrv_getslp(&slp);
		if (error)
			break;
		m = nfsrv_record(slp);
		if (m == NULL || nfsrv_dorec(m, &nd) != 0) {
			nfsrv_slpderef(slp);
			continue;
		}
		nfsrv_dispatch(nd, slp, p, &mreq);
		crfree(nd->nd_cr);
		m_freem(nd->nd_mrep);
		if (mreq != NULL)
			error = nfsrv_reply(slp, nd->nd_nam2, mreq);
		m_freem(nd->nd_nam2);
		pool_put(&nfsrv_descript_pl, nd);
		nfsrv_slpderef(slp);
		if (error == EINTR || error == ERESTART)
			break;
	}

	mtx_enter(&nfsrv_mtx);
	if (--nfs_numnfsd == 0) {
		nfsrv_stopping = 1;
		mtx_leave(&nfsrv_mtx);
		nfsrv_init(1);
		mtx_enter(&nfsrv_mtx);
		nfsrv_stopping = 0;
		wakeup(&nfsrv_stopping);
	}
	mtx_leave(&nfsrv_mtx);
	return (error);
}

/*
 * Shut down a server socket. Remove it from the lists and clear
 * SLP_VALID before dropping the mutex so no new worker can take it.
 * The caller keeps the socket referenced until we detach the upcall.
 *
 * The socket lock does not drain a UDP upcall. Clear nfs_udpsock
 * under the mutex that protects its use in nfsrv_rcv().
 */
static void
nfsrv_zapsock(struct nfssvc_sock *slp)
{
	struct socket *so = slp->ns_so;

	mtx_enter(&nfsrv_mtx);
	if (!ISSET(slp->ns_flag, SLP_VALID)) {
		mtx_leave(&nfsrv_mtx);
		return;
	}
	if (ISSET(slp->ns_flag, SLP_QUEUED))
		TAILQ_REMOVE(&nfsrv_ready, slp, ns_ready);
	TAILQ_REMOVE(&nfssvc_sockhead, slp, ns_chain);
	if (nfs_udpsock == slp)
		nfs_udpsock = NULL;
	slp->ns_flag = 0;
	mtx_leave(&nfsrv_mtx);

	KERNEL_LOCK();
	soshutdown(so, SHUT_RDWR);
	solock(so);
	so->so_upcall = NULL;
	so->so_upcallarg = NULL;
	sounlock(so);
	KERNEL_UNLOCK();
}

/*
 * Drop a reference to the server socket. Free it only when it is
 * no longer valid and the last worker has finished. The file and
 * address must outlive every receive, dispatch and send.
 */
static void
nfsrv_slpderef(struct nfssvc_sock *slp)
{
	mtx_enter(&nfsrv_mtx);
	KASSERT(slp->ns_sref != 0);
	if (--slp->ns_sref != 0 || ISSET(slp->ns_flag, SLP_VALID)) {
		mtx_leave(&nfsrv_mtx);
		return;
	}
	mtx_leave(&nfsrv_mtx);

	KERNEL_LOCK();
	FRELE(slp->ns_fp, NULL);
	KERNEL_UNLOCK();
	m_freem(slp->ns_nam);
	m_freem(slp->ns_raw);
	m_freem(slp->ns_frag);
	m_purge(slp->ns_rec);
	free(slp, M_NFSSVC, sizeof(*slp));
}

/*
 * Initialize the request pool at startup. When the last nfsd exits,
 * keep new nfsds and socket additions waiting until all sockets and
 * cached replies from the previous server have been discarded.
 */
void
nfsrv_init(int terminating)
{
	struct nfssvc_sock *slp;

	if (!terminating) {
		pool_init(&nfsrv_descript_pl, sizeof(struct nfsrv_descript),
		    0, IPL_NONE, PR_WAITOK, "ndscpl", NULL);
		return;
	}

	mtx_enter(&nfsrv_mtx);
	KASSERT(nfsrv_stopping && nfs_numnfsd == 0);
	while ((slp = TAILQ_FIRST(&nfssvc_sockhead)) != NULL) {
		KASSERT(slp->ns_sref == 0);
		slp->ns_sref++;
		mtx_leave(&nfsrv_mtx);
		nfsrv_zapsock(slp);
		nfsrv_slpderef(slp);
		mtx_enter(&nfsrv_mtx);
	}
	mtx_leave(&nfsrv_mtx);
	nfsrv_cleancache();
}
#endif /* NFSSERVER */

#ifdef NFSCLIENT
/*
 * Asynchronous I/O threads for client nfs.
 * They do read-ahead and write-behind operations on the block I/O cache.
 * Never returns unless it fails or gets killed.
 */
void
nfssvc_iod(void *arg)
{
	struct proc *p = curproc;
	struct buf *bp, *nbp;
	struct buf_walk walk;
	int i, myiod;
	struct vnode *vp;
	int error = 0, s, bufcount;
	int64_t numbufs = bufcache_numbufs();

	bufcount = MIN(256, bcstats.kvaslots / 8);
	bufcount = MIN(bufcount, numbufs / 8);

	/* Assign my position or return error if too many already running. */
	myiod = -1;
	for (i = 0; i < NFS_MAXASYNCDAEMON; i++) {
		if (nfs_asyncdaemon[i] == NULL) {
			myiod = i;
			break;
		}
	}
	if (myiod == -1)
		kthread_exit(EBUSY);

	nfs_asyncdaemon[myiod] = p;
	nfs_numasync++;

	/* Upper limit on how many bufs we'll queue up for this iod. */
	if (nfs_bufqmax > bcstats.kvaslots / 4) {
		nfs_bufqmax = bcstats.kvaslots / 4;
		bufcount = 0;
	} 
	if (nfs_bufqmax > numbufs / 4) {
		nfs_bufqmax = numbufs / 4;
		bufcount = 0;
	}

	nfs_bufqmax += bufcount;
	wakeup(&nfs_bufqlen); /* wake up anyone waiting for room to enqueue IO */

	/* Just loop around doin our stuff until SIGKILL. */
	for (;;) {
	    while (TAILQ_FIRST(&nfs_bufq) == NULL && error == 0) {
		    error = tsleep_nsec(&nfs_bufq,
			PWAIT | PCATCH, "nfsidl", INFSLP);
	    }
	    while ((bp = TAILQ_FIRST(&nfs_bufq)) != NULL) {
		/* Take one off the front of the list */
		TAILQ_REMOVE(&nfs_bufq, bp, b_freelist);
		nfs_bufqlen--;
		wakeup_one(&nfs_bufqlen);
		if (bp->b_flags & B_READ)
		    (void) nfs_doio(bp, NULL);
		else do {
		    /*
		     * Look for a delayed write for the same vnode, so I can do 
		     * it now. We must grab it before calling nfs_doio() to
		     * avoid any risk of the vnode getting vclean()'d while
		     * we are doing the write rpc.
		     */
		    vp = bp->b_vp;
		    s = splbio();
		    buf_walk_init(&walk, vp, BUF_VLIST_DIRTY);
		    while (buf_walk_next(&walk, &nbp)) {
			if (nbp == NULL)
			    continue;
			if ((nbp->b_flags &
			    (B_DELWRI|B_NEEDCOMMIT|B_NOCACHE)) != B_DELWRI) {
			    buf_unclaim(nbp);
			    continue;
			}
			nbp->b_flags |= B_ASYNC;
			bufcache_take(nbp);
			buf_acquire(nbp);
			break;
		    }
		    buf_walk_done(&walk);
		    /*
		     * For the delayed write, do the first part of nfs_bwrite()
		     * up to, but not including nfs_strategy().
		     */
		    if (nbp) {
			nbp->b_flags &= ~(B_READ|B_DONE|B_ERROR);
			nbp->b_error = 0;
			nbp->b_wb_error = 0;
			buf_undirty(nbp);
			vstartio(nbp->b_vp);
		    }
		    splx(s);

		    (void) nfs_doio(bp, NULL);
		} while ((bp = nbp) != NULL);
	    }
	    if (error) {
		nfs_asyncdaemon[myiod] = NULL;
		nfs_numasync--;
		nfs_bufqmax -= bufcount;
		kthread_exit(error);
	    }
	}
}

void
nfs_getset_niothreads(int set)
{
	int i, have, start;
	
	for (have = 0, i = 0; i < NFS_MAXASYNCDAEMON; i++)
		if (nfs_asyncdaemon[i] != NULL)
			have++;

	if (set) {
		/* clamp to sane range */
		nfs_niothreads = max(0, min(nfs_niothreads, NFS_MAXASYNCDAEMON));

		start = nfs_niothreads - have;

		while (start > 0) {
			kthread_create(nfssvc_iod, NULL, NULL, "nfsio");
			start--;
		}

		for (i = 0; (start < 0) && (i < NFS_MAXASYNCDAEMON); i++)
			if (nfs_asyncdaemon[i] != NULL) {
				psignal(nfs_asyncdaemon[i], SIGKILL);
				start++;
			}
	} else {
		if (nfs_niothreads >= 0)
			nfs_niothreads = have;
	}
}
#endif /* NFSCLIENT */
