/*	$OpenBSD: nfs_srvcache.c,v 1.33 2026/11/08 08:42:55 miod Exp $	*/
/*	$NetBSD: nfs_srvcache.c,v 1.12 1996/02/18 11:53:49 fvdl Exp $	*/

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
 *	@(#)nfs_srvcache.c	8.3 (Berkeley) 3/30/95
 */

/*
 * Reference: Chet Juszczak, "Improving the Performance and Correctness
 *		of an NFS Server", in Proc. Winter 1989 USENIX Conference,
 *		pages 53-63. San Diego, February 1989.
 */
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/systm.h>
#include <sys/mbuf.h>
#include <sys/malloc.h>
#include <sys/socket.h>
#include <sys/queue.h>
#include <sys/rwlock.h>

#include <crypto/siphash.h>

#include <netinet/in.h>
#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include <nfs/nfsrvcache.h>
#include <nfs/nfs_var.h>

extern const int nfsv2_procid[NFS_NPROCS];
/* The lock protects both lists and all entries, including saved replies. */
static struct rwlock nfsrv_cache_lock = RWLOCK_INITIALIZER("nfsrc");
static long numnfsrvcache, desirednfsrvcache = NFSRVCACHESIZ;

static struct nfsrvcache *nfsrv_lookupcache(struct nfsrv_descript *);

static LIST_HEAD(nfsrvhash, nfsrvcache) *nfsrvhashtbl;
static SIPHASH_KEY nfsrvhashkey;
static TAILQ_HEAD(nfsrvlru, nfsrvcache) nfsrvlruhead =
    TAILQ_HEAD_INITIALIZER(nfsrvlruhead);
static u_long nfsrvhash;
#define	NFSRCHASH(xid) \
    (&nfsrvhashtbl[SipHash24(&nfsrvhashkey, &(xid), sizeof(xid)) & nfsrvhash])

/* Array that defines which nfs rpc's are nonidempotent */
static const int nonidempotent[NFS_NPROCS] = {
	0, 0, 1, 0, 0, 0, 0, 1,
	1, 1, 1, 1, 1, 1, 1, 1,
	0, 0, 0, 0, 0, 0, 0
};

/* True iff the rpc reply is an nfs status ONLY! */
static const int nfsv2_repstat[NFS_NPROCS] = {
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 1, 1, 1, 1, 0, 1,
	0, 0
};

static void
nfsrv_cleanentry(struct nfsrvcache *rp)
{
	rw_assert_wrlock(&nfsrv_cache_lock);
	if (rp->rc_flag & RC_REPMBUF)
		m_freem(rp->rc_reply);
	rp->rc_flag = 0;
}

/* Initialize the server request cache list */
void
nfsrv_initcache(void)
{

	nfsrvhashtbl = hashinit(desirednfsrvcache, M_NFSD, M_WAITOK, &nfsrvhash);
	arc4random_buf(&nfsrvhashkey, sizeof(nfsrvhashkey));
}

/*
 * Look for the request in the cache. Do not cache requests on reliable
 * transports. Move a matching entry to the end of the LRU list.
 *
 * Return RC_DROPIT if the request is in progress. If it has completed,
 * return RC_REPLY with the saved reply or RC_DOIT to run it again when
 * no reply was saved.
 *
 * On a miss, allocate an entry or reuse the oldest completed entry.
 * Mark the entry in progress before returning RC_DOIT for a datagram.
 * If all entries are busy, return RC_DROPIT and let the client retransmit
 * instead of waiting for another RPC while holding the cache lock.
 */
int
nfsrv_getcache(struct nfsrv_descript *nd, struct nfssvc_sock *slp,
    struct mbuf **repp)
{
	struct nfsrvcache *rp;
	struct sockaddr_in *sin;
	int ret, status;

	if (nd->nd_nam2 == NULL)
		return RC_DOIT;

	rw_enter_write(&nfsrv_cache_lock);
	rp = nfsrv_lookupcache(nd);
	if (rp != NULL) {
		TAILQ_REMOVE(&nfsrvlruhead, rp, rc_lru);
		TAILQ_INSERT_TAIL(&nfsrvlruhead, rp, rc_lru);
		if (rp->rc_state == RC_INPROG) {
			NFSSTAT_INC(srvcache_inproghits);
			ret = RC_DROPIT;
		} else if (rp->rc_flag & RC_REPSTATUS) {
			NFSSTAT_INC(srvcache_nonidemdonehits);
			status = rp->rc_status;
			rw_exit_write(&nfsrv_cache_lock);
			nfs_rephead(0, nd, slp, status, repp, NULL);
			return RC_REPLY;
		} else if (rp->rc_flag & RC_REPMBUF) {
			NFSSTAT_INC(srvcache_nonidemdonehits);
			*repp = m_copym(rp->rc_reply, 0, M_COPYALL, M_WAIT);
			ret = RC_REPLY;
		} else {
			NFSSTAT_INC(srvcache_idemdonehits);
			rp->rc_state = RC_INPROG;
			ret = RC_DOIT;
		}
		rw_exit_write(&nfsrv_cache_lock);
		return ret;
	}

	NFSSTAT_INC(srvcache_misses);
	if (numnfsrvcache < desirednfsrvcache) {
		rp = malloc(sizeof(*rp), M_NFSD, M_WAITOK | M_ZERO);
		numnfsrvcache++;
	} else {
		TAILQ_FOREACH(rp, &nfsrvlruhead, rc_lru) {
			if (rp->rc_state == RC_DONE)
				break;
		}
		if (rp == NULL) {
			rw_exit_write(&nfsrv_cache_lock);
			return RC_DROPIT;
		}
		LIST_REMOVE(rp, rc_hash);
		TAILQ_REMOVE(&nfsrvlruhead, rp, rc_lru);
		nfsrv_cleanentry(rp);
	}

	/* The server accepts only IPv4 datagram sockets. */
	sin = mtod(nd->nd_nam, struct sockaddr_in *);
	rp->rc_inetaddr = sin->sin_addr.s_addr;
	rp->rc_state = RC_INPROG;
	rp->rc_xid = nd->nd_retxid;
	rp->rc_proc = nd->nd_procnum;
	TAILQ_INSERT_TAIL(&nfsrvlruhead, rp, rc_lru);
	LIST_INSERT_HEAD(NFSRCHASH(nd->nd_retxid), rp, rc_hash);
	rw_exit_write(&nfsrv_cache_lock);
	return RC_DOIT;
}

/*
 * Save a valid reply for a non-idempotent RPC before marking the
 * request complete. Some NFSv2 replies need only the status. For
 * the others, make a private copy of the reply before taking the lock.
 */
void
nfsrv_updatecache(struct nfsrv_descript *nd, int repvalid,
    struct mbuf *repmbuf)
{
	struct nfsrvcache *rp;
	struct mbuf *reply = NULL;
	int status = 0;

	if (nd->nd_nam2 == NULL)
		return;

	if (repvalid && nonidempotent[nd->nd_procnum]) {
		if (!(nd->nd_flag & ND_NFSV3) &&
		    nfsv2_repstat[nfsv2_procid[nd->nd_procnum]])
			status = 1;
		else
			reply = m_copym(repmbuf, 0, M_COPYALL, M_WAIT);
	}

	rw_enter_write(&nfsrv_cache_lock);
	rp = nfsrv_lookupcache(nd);
	KASSERT(rp != NULL && rp->rc_state == RC_INPROG);
	if (status) {
		rp->rc_status = nd->nd_repstat;
		rp->rc_flag = RC_REPSTATUS;
	} else if (reply != NULL) {
		rp->rc_reply = reply;
		rp->rc_flag = RC_REPMBUF;
	}
	rp->rc_state = RC_DONE;
	rw_exit_write(&nfsrv_cache_lock);
}

/* The last worker drains the cache before a new server can start. */
void
nfsrv_cleancache(void)
{
	struct nfsrvcache *rp;

	rw_enter_write(&nfsrv_cache_lock);
	while ((rp = TAILQ_FIRST(&nfsrvlruhead)) != NULL) {
		KASSERT(rp->rc_state == RC_DONE);
		LIST_REMOVE(rp, rc_hash);
		TAILQ_REMOVE(&nfsrvlruhead, rp, rc_lru);
		nfsrv_cleanentry(rp);
		free(rp, M_NFSD, sizeof(*rp));
	}
	numnfsrvcache = 0;
	rw_exit_write(&nfsrv_cache_lock);
}

static struct nfsrvcache *
nfsrv_lookupcache(struct nfsrv_descript *nd)
{
	struct nfsrvcache *rp;
	struct sockaddr_in *sin;

	rw_assert_wrlock(&nfsrv_cache_lock);
	sin = mtod(nd->nd_nam, struct sockaddr_in *);
	LIST_FOREACH(rp, NFSRCHASH(nd->nd_retxid), rc_hash) {
		if (nd->nd_retxid == rp->rc_xid &&
		    nd->nd_procnum == rp->rc_proc &&
		    sin->sin_addr.s_addr == rp->rc_inetaddr)
			return rp;
	}
	return NULL;
}
