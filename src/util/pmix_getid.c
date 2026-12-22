/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2013 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Recover the credentials of the process on the far end of a socket.
 */

#include "src/include/pmix_config.h"
#include "pmix_common.h"
#include "src/include/pmix_socket_errno.h"

#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
/* SO_PEERCRED is what the route below is selected on, so the header
 * that spells it has to be in scope here and not merely reachable
 * through some other include's includes: were it to go missing, this
 * file would quietly compile the getpeereid() route on a platform that
 * wanted the other one, rather than say anything about it */
#include <sys/socket.h>
#ifdef HAVE_SYS_UN_H
#    include <sys/un.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(__FreeBSD__) || defined(__APPLE__)
/* __FreeBSD_version, which the pid lookup below tests; then struct xucred,
 * for LOCAL_PEERCRED */
#    include <sys/param.h>
#    include <sys/ucred.h>
#endif
/* struct kinfo_proc, for a process's start time */
#if defined(__APPLE__)
#    include <sys/sysctl.h>
#elif defined(__FreeBSD__) && defined(HAVE_SYS_SYSCTL_H)
#    include <sys/sysctl.h>
#    include <sys/user.h>
#endif
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif

/* The kernel interfaces pmix_util_getid_tcp() asks. Each platform has
 * its own, and none of them is portable: Linux answers through the
 * socket-diagnostics netlink family, with the text table in
 * /proc/net/tcp{,6} to fall back on, and FreeBSD through its pcblist
 * sysctl, whose records have had their present shape since FreeBSD 12.
 * macOS has no table to ask: its pcblist64 sysctl, which netstat reads,
 * lists a process that is not root only its own connections. There the
 * peer's socket is found among the descriptors of the processes
 * proc_pidinfo() may describe, and its owner is the process holding it. */
#if defined(__linux__) && defined(HAVE_LINUX_NETLINK_H) && \
    defined(HAVE_LINUX_SOCK_DIAG_H) && defined(HAVE_LINUX_INET_DIAG_H)
#    define PMIX_HAVE_SOCK_DIAG 1
#    include <netinet/tcp.h>
#    include <linux/netlink.h>
#    include <linux/sock_diag.h>
#    include <linux/inet_diag.h>
#else
#    define PMIX_HAVE_SOCK_DIAG 0
#endif
#if defined(__linux__)
#    define PMIX_HAVE_PROC_NET_TCP 1
#else
#    define PMIX_HAVE_PROC_NET_TCP 0
#endif
#if defined(__APPLE__)
#    define PMIX_HAVE_LIBPROC 1
#    include <libproc.h>
#    include <sys/proc_info.h>
#    include <sys/sysctl.h>
#else
#    define PMIX_HAVE_LIBPROC 0
#endif
#if defined(__FreeBSD__) && defined(HAVE_SYS_SYSCTL_H) && defined(__FreeBSD_version) && \
    __FreeBSD_version >= 1200000
#    define PMIX_HAVE_XTCPCB 1
#    include <sys/socketvar.h>
#    include <sys/sysctl.h>
#    include <netinet/in_pcb.h>
#    include <netinet/tcp.h>
#    include <netinet/tcp_fsm.h>
#    include <netinet/tcp_var.h>
#else
#    define PMIX_HAVE_XTCPCB 0
#endif

#include "src/include/pmix_globals.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_output.h"

#include "src/util/pmix_getid.h"

/* Which shape of peer credential this platform offers is decided once,
 * here, because SO_PEERCRED on its own does not answer it: the struct
 * getsockopt fills is `struct sockpeercred` on OpenBSD and `struct
 * ucred` elsewhere, and the latter spells its members either uid/gid or
 * cr_uid/cr_gid. Only a build in which configure recognized one of those
 * three shapes can take the getsockopt route.
 *
 * Deciding it in one place is the point. The declarations used to sit
 * behind a bare SO_PEERCRED test while the code reading them sat behind
 * the full condition, so a platform that defines SO_PEERCRED but whose
 * member probe did not fire - a cross-compile, a sysroot, any configure
 * test that failed for reasons of its own - did not fall back to
 * getpeereid() at all. It failed to build: on an incomplete struct
 * ucred, and on two variables nothing went on to use. */
#if defined(SO_PEERCRED) && defined(HAVE_STRUCT_SOCKPEERCRED_UID)
#    define PMIX_HAVE_PEERCRED 1
#    define PMIX_PEERCRED_T    struct sockpeercred
#    define PMIX_PEERCRED_UID  uid
#    define PMIX_PEERCRED_GID  gid
#elif defined(SO_PEERCRED) && defined(HAVE_STRUCT_UCRED_UID)
#    define PMIX_HAVE_PEERCRED 1
#    define PMIX_PEERCRED_T    struct ucred
#    define PMIX_PEERCRED_UID  uid
#    define PMIX_PEERCRED_GID  gid
#elif defined(SO_PEERCRED) && defined(HAVE_STRUCT_UCRED_CR_UID)
#    define PMIX_HAVE_PEERCRED 1
#    define PMIX_PEERCRED_T    struct ucred
#    define PMIX_PEERCRED_UID  cr_uid
#    define PMIX_PEERCRED_GID  cr_gid
#else
#    define PMIX_HAVE_PEERCRED 0
#endif

pmix_status_t pmix_util_getid(int sd, uid_t *uid, gid_t *gid)
{
#if PMIX_HAVE_PEERCRED
    PMIX_PEERCRED_T cred;
    socklen_t crlen = sizeof(cred);

    /* Ignore any credential the peer sent us and ask the kernel about
     * the socket instead. */
    pmix_output_verbose(2, pmix_globals.debug_output,
                        "getid: checking getsockopt for peer credentials");
    if (getsockopt(sd, SOL_SOCKET, SO_PEERCRED, &cred, &crlen) < 0) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: getsockopt SO_PEERCRED failed: %s",
                            strerror(pmix_socket_errno));
        return PMIX_ERR_INVALID_CRED;
    }
    /* getsockopt reports back how much it actually wrote. Anything short
     * of the whole struct leaves the rest of it holding whatever was on
     * the stack, and these two fields are what a caller decides an
     * identity on - so refuse the answer rather than hand back a uid
     * that was never written. */
    if (crlen < sizeof(cred)) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: getsockopt SO_PEERCRED returned %u bytes, expected %u",
                            (unsigned) crlen, (unsigned) sizeof(cred));
        return PMIX_ERR_INVALID_CRED;
    }
    *uid = cred.PMIX_PEERCRED_UID;
    *gid = cred.PMIX_PEERCRED_GID;

#elif defined(HAVE_GETPEEREID)
    pmix_output_verbose(2, pmix_globals.debug_output,
                        "getid: checking getpeereid for peer credentials");
    if (0 != getpeereid(sd, uid, gid)) {
        pmix_output_verbose(2, pmix_globals.debug_output, "getid: getpeereid failed: %s",
                            strerror(pmix_socket_errno));
        return PMIX_ERR_INVALID_CRED;
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(sd, uid, gid);
    return PMIX_ERR_NOT_SUPPORTED;
#endif

    return PMIX_SUCCESS;
}

/* The peer's pid comes with its credentials where the credential struct
 * carries one: Linux's struct ucred and OpenBSD's struct sockpeercred both
 * do. macOS answers it separately, through LOCAL_PEERPID; FreeBSD 13 and
 * later in struct xucred's cr_pid, through LOCAL_PEERCRED; NetBSD in
 * struct unpcbid, through LOCAL_PEEREID. */
#if PMIX_HAVE_PEERCRED && (defined(HAVE_STRUCT_SOCKPEERCRED_UID) || \
                           (defined(__linux__) && defined(HAVE_STRUCT_UCRED_UID)))
#    define PMIX_HAVE_PEERCRED_PID 1
#else
#    define PMIX_HAVE_PEERCRED_PID 0
#endif

pmix_status_t pmix_util_getpid(int sd, pid_t *pid)
{
#if PMIX_HAVE_PEERCRED_PID
    PMIX_PEERCRED_T cred;
    socklen_t crlen = sizeof(cred);

    if (getsockopt(sd, SOL_SOCKET, SO_PEERCRED, &cred, &crlen) < 0 ||
        crlen < sizeof(cred)) {
        return PMIX_ERR_NOT_FOUND;
    }
    /* a socket with no peer process behind it - TCP among them - reports
     * no pid */
    if (0 >= cred.pid) {
        return PMIX_ERR_NOT_FOUND;
    }
    *pid = cred.pid;
    return PMIX_SUCCESS;
#elif defined(LOCAL_PEERPID) && defined(SOL_LOCAL)
    pid_t p;
    socklen_t len = sizeof(p);

    if (getsockopt(sd, SOL_LOCAL, LOCAL_PEERPID, &p, &len) < 0 ||
        len < sizeof(p) || 0 >= p) {
        return PMIX_ERR_NOT_FOUND;
    }
    *pid = p;
    return PMIX_SUCCESS;
#elif defined(__FreeBSD__) && defined(LOCAL_PEERCRED) && defined(__FreeBSD_version) && \
    1300000 <= __FreeBSD_version
    struct xucred xu;
    socklen_t len = sizeof(xu);

    memset(&xu, 0, sizeof(xu));
    if (getsockopt(sd, SOL_LOCAL, LOCAL_PEERCRED, &xu, &len) < 0 || len < sizeof(xu) ||
        XUCRED_VERSION != xu.cr_version || 0 >= xu.cr_pid) {
        return PMIX_ERR_NOT_FOUND;
    }
    *pid = xu.cr_pid;
    return PMIX_SUCCESS;
#elif defined(__NetBSD__) && defined(LOCAL_PEEREID)
    struct unpcbid id;
    socklen_t len = sizeof(id);

    /* NetBSD takes local-socket options at level 0 */
    if (getsockopt(sd, 0, LOCAL_PEEREID, &id, &len) < 0 || len < sizeof(id) ||
        0 >= id.unp_pid) {
        return PMIX_ERR_NOT_FOUND;
    }
    *pid = id.unp_pid;
    return PMIX_SUCCESS;
#else
    PMIX_HIDE_UNUSED_PARAMS(sd, pid);
    return PMIX_ERR_NOT_SUPPORTED;
#endif
}

/* The peer's groups. Linux reports its supplementary groups through
 * SO_PEERGROUPS (4.13 and later), which answers ERANGE, with the length it
 * needs, for a buffer too small. macOS and FreeBSD report the groups in
 * struct xucred, through LOCAL_PEERCRED: at most 16 of them, the
 * effective gid first. */
#if defined(SO_PEERGROUPS)
#    define PMIX_HAVE_PEERGROUPS 1
#elif (defined(__APPLE__) || defined(__FreeBSD__)) && defined(LOCAL_PEERCRED) && \
    defined(SOL_LOCAL) && defined(XUCRED_VERSION)
#    define PMIX_HAVE_XUCRED_GROUPS 1
#endif
#ifndef PMIX_HAVE_PEERGROUPS
#    define PMIX_HAVE_PEERGROUPS 0
#endif
#ifndef PMIX_HAVE_XUCRED_GROUPS
#    define PMIX_HAVE_XUCRED_GROUPS 0
#endif

/* the most groups taken from the kernel for one peer */
#define PMIX_GETGROUPS_MAX 65536

bool pmix_util_getgroups_test_unavailable = false;

/* The id the kernel reports for one not mapped into this process's user
 * namespace, from /proc/sys/kernel/overflowuid or overflowgid: 65534 where
 * the file says nothing */
static uint32_t read_overflow(const char *path)
{
    uint32_t id = 65534;
    unsigned long v;
    FILE *fp;

    fp = pmix_fd_fopen_cloexec(path, "r");
    if (NULL != fp) {
        if (1 == fscanf(fp, "%lu", &v) && UINT32_MAX >= v) {
            id = (uint32_t) v;
        }
        fclose(fp);
    }
    return id;
}

uint32_t pmix_util_overflow_uid(void)
{
    static bool done = false;
    static uint32_t uid = 65534;

    if (!done) {
        uid = read_overflow("/proc/sys/kernel/overflowuid");
        done = true;
    }
    return uid;
}

uint32_t pmix_util_overflow_gid(void)
{
    static bool done = false;
    static uint32_t gid = 65534;

    if (!done) {
        gid = read_overflow("/proc/sys/kernel/overflowgid");
        done = true;
    }
    return gid;
}

#if PMIX_HAVE_PEERGROUPS
/* Leave the overflow gid out of a peer's group list in a user namespace
 * whose gid_map is not the identity: there the kernel reports every group
 * not mapped into the namespace as that gid, as pmix_ptl_base_judge_server
 * treats the overflow ids */
static void drop_unmapped(gid_t *gids, size_t *ngids)
{
    gid_t ovf = (gid_t) pmix_util_overflow_gid();
    size_t n, m = 0;

    if (pmix_util_id_map_is_identity("/proc/self/gid_map")) {
        return;
    }
    for (n = 0; n < *ngids; n++) {
        if (ovf == gids[n]) {
            continue;
        }
        gids[m++] = gids[n];
    }
    *ngids = m;
}
#endif

pmix_status_t pmix_util_getgroups(int sd, gid_t **gids, size_t *ngids)
{
    *gids = NULL;
    *ngids = 0;
    if (pmix_util_getgroups_test_unavailable) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
#if PMIX_HAVE_PEERGROUPS
    {
        socklen_t len = 64 * sizeof(gid_t), got;
        gid_t *buf = NULL, *tmp;
        int tries;

        for (tries = 0; tries < 4; tries++) {
            tmp = (gid_t *) realloc(buf, len);
            if (NULL == tmp) {
                free(buf);
                return PMIX_ERR_NOMEM;
            }
            buf = tmp;
            got = len;
            if (0 == getsockopt(sd, SOL_SOCKET, SO_PEERGROUPS, buf, &got)) {
                if (got > len || 0 != got % sizeof(gid_t)) {
                    break;
                }
                *gids = buf;
                *ngids = got / sizeof(gid_t);
                drop_unmapped(*gids, ngids);
                return PMIX_SUCCESS;
            }
            /* a buffer too small is answered with the length needed */
            if (ERANGE != pmix_socket_errno || got <= len ||
                PMIX_GETGROUPS_MAX * sizeof(gid_t) < (size_t) got) {
                pmix_output_verbose(2, pmix_globals.debug_output,
                                    "getid: getsockopt SO_PEERGROUPS failed: %s",
                                    strerror(pmix_socket_errno));
                break;
            }
            len = got;
        }
        free(buf);
        return PMIX_ERR_NOT_FOUND;
    }
#elif PMIX_HAVE_XUCRED_GROUPS
    {
        struct xucred xu;
        socklen_t len = sizeof(xu);
        gid_t *buf;
        int n;

        memset(&xu, 0, sizeof(xu));
        if (getsockopt(sd, SOL_LOCAL, LOCAL_PEERCRED, &xu, &len) < 0 || len < sizeof(xu) ||
            XUCRED_VERSION != xu.cr_version || 0 >= xu.cr_ngroups ||
            sizeof(xu.cr_groups) / sizeof(xu.cr_groups[0]) < (size_t) xu.cr_ngroups) {
            return PMIX_ERR_NOT_FOUND;
        }
        buf = (gid_t *) malloc((size_t) xu.cr_ngroups * sizeof(gid_t));
        if (NULL == buf) {
            return PMIX_ERR_NOMEM;
        }
        for (n = 0; n < xu.cr_ngroups; n++) {
            buf[n] = xu.cr_groups[n];
        }
        *gids = buf;
        *ngids = (size_t) xu.cr_ngroups;
        return PMIX_SUCCESS;
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(sd);
    return PMIX_ERR_NOT_SUPPORTED;
#endif
}

/* ------------------------------------------------------------------ *
 * pmix_util_getid_tcp()
 *
 * A TCP socket carries no credentials of its own - SO_PEERCRED on one
 * answers with success and an overflow uid on Linux, and getpeereid()
 * refuses it outright - so the peer's identity has to be looked up
 * instead. The kernel records the uid that created every socket, and
 * the peer's socket is findable by the four values that identify the
 * connection: its own address and port, which are our peer address, and
 * its remote address and port, which are ours.
 *
 * Two rules apply to the entry that is used:
 *
 * - It must be ESTABLISHED. An entry in TIME_WAIT or FIN_WAIT carries no
 *   owner, and the kernel reports uid 0 for it.
 * - It must match all four values. Linux's exact lookup falls back to a
 *   listening socket when no connection matches.
 * ------------------------------------------------------------------ */

typedef struct {
    int family;                     /* AF_INET or AF_INET6, after unmapping */
    struct in_addr peer4, local4;   /* valid for AF_INET */
    struct in6_addr peer6, local6;  /* always valid: v4-mapped for AF_INET */
    uint16_t peer_port, local_port; /* network byte order */
} tcp_tuple_t;

static void map_v4(struct in6_addr *dst, const struct in_addr *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->s6_addr[10] = 0xff;
    dst->s6_addr[11] = 0xff;
    memcpy(&dst->s6_addr[12], src, sizeof(*src));
}

/* the connection's four values, with an IPv4-mapped IPv6 pair - what a
 * dual-stack listener reports for an IPv4 peer - unwrapped to IPv4 */
static pmix_status_t get_tuple(int sd, tcp_tuple_t *t)
{
    struct sockaddr_storage local, peer;
    socklen_t llen = sizeof(local), plen = sizeof(peer);
    const struct sockaddr_in6 *l6, *p6;
    const struct sockaddr_in *l4, *p4;

    memset(t, 0, sizeof(*t));
    if (0 > sd) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 != getsockname(sd, (struct sockaddr *) &local, &llen) ||
        0 != getpeername(sd, (struct sockaddr *) &peer, &plen) ||
        local.ss_family != peer.ss_family) {
        return PMIX_ERR_BAD_PARAM;
    }

    if (AF_INET == local.ss_family) {
        l4 = (const struct sockaddr_in *) &local;
        p4 = (const struct sockaddr_in *) &peer;
        t->family = AF_INET;
        t->local4 = l4->sin_addr;
        t->peer4 = p4->sin_addr;
        t->local_port = l4->sin_port;
        t->peer_port = p4->sin_port;
        map_v4(&t->local6, &t->local4);
        map_v4(&t->peer6, &t->peer4);
        return PMIX_SUCCESS;
    }

    if (AF_INET6 == local.ss_family) {
        l6 = (const struct sockaddr_in6 *) &local;
        p6 = (const struct sockaddr_in6 *) &peer;
        t->local6 = l6->sin6_addr;
        t->peer6 = p6->sin6_addr;
        t->local_port = l6->sin6_port;
        t->peer_port = p6->sin6_port;
        if (IN6_IS_ADDR_V4MAPPED(&t->local6) && IN6_IS_ADDR_V4MAPPED(&t->peer6)) {
            t->family = AF_INET;
            memcpy(&t->local4, &t->local6.s6_addr[12], sizeof(t->local4));
            memcpy(&t->peer4, &t->peer6.s6_addr[12], sizeof(t->peer4));
        } else {
            t->family = AF_INET6;
        }
        return PMIX_SUCCESS;
    }

    /* AF_UNIX and anything else is not ours to answer */
    return PMIX_ERR_BAD_PARAM;
}

#if PMIX_HAVE_SOCK_DIAG || PMIX_HAVE_PROC_NET_TCP
/* Why a table could not be read, from errno: the process has run out of
 * descriptors or memory - which says nothing of whether the platform has
 * a table, and passes - or it has none to offer */
static pmix_status_t lookup_failed(void)
{
    if (EMFILE == errno || ENFILE == errno || ENOMEM == errno || ENOBUFS == errno) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    return PMIX_ERR_NOT_SUPPORTED;
}
#endif

#if PMIX_HAVE_SOCK_DIAG
/* compare a 16-byte address field of a diag message against one of
 * ours: an AF_INET entry carries its address in the first four bytes, an
 * AF_INET6 one - including an IPv6 socket connected over IPv4, which is
 * reported with mapped addresses - in all sixteen */
static bool diag_addr_matches(int family, const __be32 *field, const tcp_tuple_t *t,
                              bool peer)
{
    if (AF_INET == family) {
        return AF_INET == t->family &&
               0 == memcmp(field, peer ? &t->peer4 : &t->local4, sizeof(struct in_addr));
    }
    return 0 == memcmp(field, peer ? &t->peer6 : &t->local6, sizeof(struct in6_addr));
}

static pmix_status_t lookup_sock_diag(const tcp_tuple_t *t, uid_t *uid, unsigned long *ino)
{
    struct sockaddr_nl sa;
    struct {
        struct nlmsghdr nlh;
        struct inet_diag_req_v2 req;
    } msg;
    union {
        struct nlmsghdr nlh;
        char buf[8192];
    } rsp;
    struct nlmsghdr *nlh;
    struct nlmsgerr *err;
    struct inet_diag_msg *r;
    ssize_t n;
    size_t off;
    int nl;
    pmix_status_t rc = PMIX_ERR_NOT_FOUND;

    nl = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
    if (0 > nl) {
        return lookup_failed();
    }
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;

    /* an exact lookup, not a dump: the kernel finds the one socket whose
     * own end is the peer's address and port and whose far end is ours */
    memset(&msg, 0, sizeof(msg));
    msg.nlh.nlmsg_len = sizeof(msg);
    msg.nlh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
    msg.nlh.nlmsg_flags = NLM_F_REQUEST;
    msg.nlh.nlmsg_seq = 1;
    msg.req.sdiag_family = t->family;
    msg.req.sdiag_protocol = IPPROTO_TCP;
    msg.req.idiag_states = ~0U;
    msg.req.id.idiag_sport = t->peer_port;
    msg.req.id.idiag_dport = t->local_port;
    if (AF_INET == t->family) {
        memcpy(msg.req.id.idiag_src, &t->peer4, sizeof(t->peer4));
        memcpy(msg.req.id.idiag_dst, &t->local4, sizeof(t->local4));
    } else {
        memcpy(msg.req.id.idiag_src, &t->peer6, sizeof(t->peer6));
        memcpy(msg.req.id.idiag_dst, &t->local6, sizeof(t->local6));
    }
    msg.req.id.idiag_cookie[0] = INET_DIAG_NOCOOKIE;
    msg.req.id.idiag_cookie[1] = INET_DIAG_NOCOOKIE;

    if ((ssize_t) sizeof(msg) != sendto(nl, &msg, sizeof(msg), 0,
                                        (struct sockaddr *) &sa, sizeof(sa))) {
        rc = lookup_failed();
        close(nl);
        return rc;
    }
    /* the kernel answers a request to itself before sendto() returns, so
     * the reply is already queued - never wait for one that is not */
    n = recv(nl, &rsp, sizeof(rsp), MSG_DONTWAIT);
    if (0 >= n) {
        rc = (0 > n) ? lookup_failed() : PMIX_ERR_NOT_SUPPORTED;
        close(nl);
        return rc;
    }
    close(nl);

    /* walked by hand rather than with NLMSG_OK/NLMSG_NEXT, whose mix of
     * signed and unsigned lengths does not survive -Wsign-compare */
    for (off = 0; off + sizeof(struct nlmsghdr) <= (size_t) n;
         off += NLMSG_ALIGN(nlh->nlmsg_len)) {
        nlh = (struct nlmsghdr *) (rsp.buf + off);
        if (nlh->nlmsg_len < sizeof(struct nlmsghdr) || off + nlh->nlmsg_len > (size_t) n) {
            break;
        }
        if (1 != nlh->nlmsg_seq) {
            continue;
        }
        if (NLMSG_ERROR == nlh->nlmsg_type) {
            if (nlh->nlmsg_len < NLMSG_LENGTH(sizeof(*err))) {
                return PMIX_ERR_NOT_SUPPORTED;
            }
            err = (struct nlmsgerr *) NLMSG_DATA(nlh);
            /* ENOENT means no such connection - or no TCP handler to
             * ask, which the kernel answers the same way, so the caller
             * confirms it elsewhere. Any other error - the request
             * filtered by a seccomp policy, say - says only that this
             * route is closed */
            return (-ENOENT == err->error) ? PMIX_ERR_NOT_FOUND : PMIX_ERR_NOT_SUPPORTED;
        }
        if (SOCK_DIAG_BY_FAMILY != nlh->nlmsg_type ||
            nlh->nlmsg_len < NLMSG_LENGTH(sizeof(*r))) {
            continue;
        }
        r = (struct inet_diag_msg *) NLMSG_DATA(nlh);
        /* a connection the server has not yet accepted is in the table
         * with no socket - inode 0 - and the listener's owner: not yet
         * the server's own end, so not yet an answer */
        if (TCP_ESTABLISHED != r->idiag_state || 0 == r->idiag_inode ||
            r->id.idiag_sport != t->peer_port ||
            r->id.idiag_dport != t->local_port ||
            !diag_addr_matches(r->idiag_family, r->id.idiag_src, t, true) ||
            !diag_addr_matches(r->idiag_family, r->id.idiag_dst, t, false)) {
            continue;
        }
        *uid = (uid_t) r->idiag_uid;
        *ino = (unsigned long) r->idiag_inode;
        rc = PMIX_SUCCESS;
        break;
    }
    return rc;
}
#endif /* PMIX_HAVE_SOCK_DIAG */

#if PMIX_HAVE_PROC_NET_TCP
/* /proc/net/tcp prints each address as the raw network-order word(s) read
 * as host integers, "%08X" apiece, and each port in host order */
static bool proc_addr_matches(const char *hex, const void *addr, size_t len)
{
    uint32_t words[4];
    char chunk[9];
    size_t i, nwords = len / sizeof(uint32_t);

    if (strlen(hex) != 8 * nwords) {
        return false;
    }
    for (i = 0; i < nwords; i++) {
        memcpy(chunk, hex + 8 * i, 8);
        chunk[8] = '\0';
        words[i] = (uint32_t) strtoul(chunk, NULL, 16);
    }
    return 0 == memcmp(words, addr, len);
}

static pmix_status_t scan_proc_net(const char *path, bool v6, const tcp_tuple_t *t, uid_t *uid,
                                   unsigned long *ino)
{
    char line[1024], laddr[33], raddr[33];
    unsigned int lport, rport, st;
    unsigned long owner, inode;
    const void *pa, *la;
    size_t alen;
    FILE *fp;
    int fd;
    pmix_status_t rc = PMIX_ERR_NOT_FOUND;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (0 > fd) {
        return lookup_failed();
    }
    fp = fdopen(fd, "r");
    if (NULL == fp) {
        rc = lookup_failed();
        close(fd);
        return rc;
    }
    if (v6) {
        pa = &t->peer6;
        la = &t->local6;
        alen = sizeof(struct in6_addr);
    } else {
        pa = &t->peer4;
        la = &t->local4;
        alen = sizeof(struct in_addr);
    }

    while (NULL != fgets(line, sizeof(line), fp)) {
        if (NULL == strchr(line, '\n') && !feof(fp)) {
            /* longer than any real entry - skip the rest of it so the
             * next read starts on a line boundary */
            int c;
            while (EOF != (c = fgetc(fp)) && '\n' != c) {
                continue;
            }
            continue;
        }
        if (7 != sscanf(line,
                        " %*u: %32[0-9A-Fa-f]:%x %32[0-9A-Fa-f]:%x %x %*x:%*x %*x:%*x %*x %lu %*d %lu",
                        laddr, &lport, raddr, &rport, &st, &owner, &inode)) {
            continue; /* the header, or something we do not recognize */
        }
        /* inode 0: not yet accepted - see lookup_sock_diag */
        if (0x01 != st || 0 == inode ||             /* TCP_ESTABLISHED */
            lport != ntohs(t->peer_port) || rport != ntohs(t->local_port) ||
            !proc_addr_matches(laddr, pa, alen) || !proc_addr_matches(raddr, la, alen)) {
            continue;
        }
        *uid = (uid_t) owner;
        *ino = inode;
        rc = PMIX_SUCCESS;
        break;
    }
    fclose(fp);
    return rc;
}

static pmix_status_t lookup_proc_net(const tcp_tuple_t *t, uid_t *uid, unsigned long *ino)
{
    pmix_status_t rc;
    bool answered = false;

    /* an IPv4 connection may be held by an AF_INET socket, listed in
     * tcp, or by an AF_INET6 one using mapped addresses, listed in tcp6 */
    if (AF_INET == t->family) {
        rc = scan_proc_net("/proc/net/tcp", false, t, uid, ino);
        if (PMIX_SUCCESS == rc) {
            return rc;
        }
        if (PMIX_ERR_OUT_OF_RESOURCE == rc) {
            return rc;
        }
        answered = (PMIX_ERR_NOT_FOUND == rc);
    }
    rc = scan_proc_net("/proc/net/tcp6", true, t, uid, ino);
    if (PMIX_SUCCESS == rc || PMIX_ERR_OUT_OF_RESOURCE == rc) {
        return rc;
    }
    /* a table that was read and did not list the connection is an
     * answer; a table that could not be read is not */
    if (answered || PMIX_ERR_NOT_FOUND == rc) {
        return PMIX_ERR_NOT_FOUND;
    }
    return PMIX_ERR_NOT_SUPPORTED;
}
#endif /* PMIX_HAVE_PROC_NET_TCP */

#if PMIX_HAVE_XTCPCB
/* read the whole of a pcblist sysctl into *bufp. The table can grow
 * between asking its size and reading it, so ask for headroom and try
 * again if that was not enough. A table that keeps outgrowing it is
 * there to read, just not now - PMIX_ERR_OUT_OF_RESOURCE, never "no
 * table" */
static pmix_status_t read_pcblist(const char *name, char **bufp, size_t *lenp)
{
    size_t len = 0;
    char *buf;
    int tries;

    for (tries = 0; tries < 5; tries++) {
        if (0 != sysctlbyname(name, NULL, &len, NULL, 0)) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
        len += len / 8 + 4096;
        buf = (char *) malloc(len);
        if (NULL == buf) {
            return PMIX_ERR_NOMEM;
        }
        if (0 == sysctlbyname(name, buf, &len, NULL, 0)) {
            *bufp = buf;
            *lenp = len;
            return PMIX_SUCCESS;
        }
        free(buf);
        if (ENOMEM != errno) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
    }
    return PMIX_ERR_OUT_OF_RESOURCE;
}
#endif

/* The most descriptors one search for the process holding a connection
 * reads, 0 for no limit - which it is but in a server taking legacy
 * peers. A search is given a count of what is left (NULL: no limit), and
 * spends one for each descriptor it looks at */
size_t pmix_util_tcp_search_max_fds = 0;

#if PMIX_HAVE_LIBPROC || (defined(__linux__) && PMIX_ENABLE_LEGACY_CLIENTS)
static bool spend_fd(size_t *left)
{
    if (NULL == left) {
        return true;
    }
    if (0 == *left) {
        return false;
    }
    --*left;
    return true;
}
#endif

#if PMIX_HAVE_LIBPROC
/* Whether a socket proc_pidfdinfo() describes is the far end of the
 * connection: its own address and port are our peer's, its foreign ones
 * ours */
static bool fdinfo_matches(const struct socket_fdinfo *si, const tcp_tuple_t *t)
{
    const struct in_sockinfo *in;

    if (SOCKINFO_TCP != si->psi.soi_kind ||
        TSI_S_ESTABLISHED != si->psi.soi_proto.pri_tcp.tcpsi_state) {
        return false;
    }
    in = &si->psi.soi_proto.pri_tcp.tcpsi_ini;
    if ((uint16_t) in->insi_lport != t->peer_port || (uint16_t) in->insi_fport != t->local_port) {
        return false;
    }
    /* an IPv6 socket connected over IPv4 is flagged IPv4, and keeps its
     * addresses where an IPv4 one does */
    if (INI_IPV4 & in->insi_vflag) {
        return AF_INET == t->family &&
               in->insi_laddr.ina_46.i46a_addr4.s_addr == t->peer4.s_addr &&
               in->insi_faddr.ina_46.i46a_addr4.s_addr == t->local4.s_addr;
    }
    if (INI_IPV6 & in->insi_vflag) {
        return 0 == memcmp(&in->insi_laddr.ina_6, &t->peer6, sizeof(t->peer6)) &&
               0 == memcmp(&in->insi_faddr.ina_6, &t->local6, sizeof(t->local6));
    }
    return false;
}

/* Whether `pid` holds the far end of the connection: SUCCESS, NOT_FOUND,
 * NO_PERMISSIONS when its descriptors cannot be listed - another user's
 * process, to one that is not root - or RESOURCE_BUSY when the search
 * has no descriptors left to look at (`left`) */
static pmix_status_t pid_holds_tuple(pid_t pid, const tcp_tuple_t *t, size_t *left)
{
    struct proc_fdinfo *fds;
    struct socket_fdinfo si;
    int size, n, nfds;
    pmix_status_t rc = PMIX_ERR_NOT_FOUND;

    /* a process with no descriptors answers 0 and leaves errno alone */
    errno = 0;
    size = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (0 >= size) {
        return (EPERM == errno || EACCES == errno) ? PMIX_ERR_NO_PERMISSIONS
                                                   : PMIX_ERR_NOT_FOUND;
    }
    /* room for descriptors opened since */
    size += 32 * (int) sizeof(struct proc_fdinfo);
    fds = (struct proc_fdinfo *) malloc((size_t) size);
    if (NULL == fds) {
        return PMIX_ERR_NOMEM;
    }
    errno = 0;
    size = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, size);
    if (0 >= size) {
        free(fds);
        return (EPERM == errno || EACCES == errno) ? PMIX_ERR_NO_PERMISSIONS
                                                   : PMIX_ERR_NOT_FOUND;
    }
    nfds = size / (int) sizeof(struct proc_fdinfo);
    for (n = 0; n < nfds; n++) {
        if (!spend_fd(left)) {
            rc = PMIX_ERR_RESOURCE_BUSY;
            break;
        }
        if (PROX_FDTYPE_SOCKET != fds[n].proc_fdtype) {
            continue;
        }
        if ((int) sizeof(si) != proc_pidfdinfo(pid, fds[n].proc_fd, PROC_PIDFDSOCKETINFO, &si,
                                               (int) sizeof(si))) {
            continue;
        }
        if (fdinfo_matches(&si, t)) {
            rc = PMIX_SUCCESS;
            break;
        }
    }
    free(fds);
    return rc;
}

/* The pids proc_listpids() gives for `type` and `typeinfo`, in an array
 * the caller frees. The list can grow between asking its size and
 * reading it, so ask for some headroom */
static pmix_status_t list_pids(uint32_t type, uint32_t typeinfo, pid_t **pids, int *npids)
{
    int size;

    *pids = NULL;
    *npids = 0;
    size = proc_listpids(type, typeinfo, NULL, 0);
    if (0 >= size) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    size += 64 * (int) sizeof(pid_t);
    *pids = (pid_t *) malloc((size_t) size);
    if (NULL == *pids) {
        return PMIX_ERR_NOMEM;
    }
    size = proc_listpids(type, typeinfo, *pids, size);
    if (0 >= size) {
        free(*pids);
        *pids = NULL;
        return PMIX_ERR_NOT_SUPPORTED;
    }
    *npids = size / (int) sizeof(pid_t);
    return PMIX_SUCCESS;
}

/* The owner of the connection's far end: the user the process holding
 * it runs as. The pcblist64 sysctl names the uid that created a socket,
 * but lists a process that is not root only its own sockets, and
 * proc_pidfdinfo() gives a socket's vst_uid as 0. So every process this
 * one may describe is searched, which is its own user's unless it runs
 * as root. A socket held by processes of more than one user - one passed
 * to another through a local socket, say - names none of them.
 *
 * The same search names the process holding it, for
 * pmix_util_getpid_tcp(): `claimed` if it is one of the holders, else the
 * only one, else - more than one, none of them claimed - none (*holder
 * is 0). `holder` may be NULL */
static pmix_status_t lookup_libproc(const tcp_tuple_t *t, pid_t claimed, uid_t *uid,
                                    pid_t *holder, size_t *left)
{
    struct proc_bsdshortinfo bsd;
    pid_t *pids, first = 0;
    int n, npids, nheld = 0;
    uid_t found = (uid_t) -1;
    bool denied = false, claimed_holds = false;
    pmix_status_t rc;

    rc = list_pids(PROC_ALL_PIDS, 0, &pids, &npids);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    for (n = 0; n < npids; n++) {
        if (0 >= pids[n]) {
            continue;
        }
        rc = pid_holds_tuple(pids[n], t, left);
        if (PMIX_ERR_NOMEM == rc || PMIX_ERR_RESOURCE_BUSY == rc) {
            free(pids);
            return rc;
        }
        if (PMIX_ERR_NO_PERMISSIONS == rc) {
            denied = true;
            continue;
        }
        if (PMIX_SUCCESS != rc) {
            continue;
        }
        if ((int) sizeof(bsd) != proc_pidinfo(pids[n], PROC_PIDT_SHORTBSDINFO, 0, &bsd,
                                              (int) sizeof(bsd))) {
            continue; /* it has gone since */
        }
        if (bsd.pbsi_uid != bsd.pbsi_ruid) {
            /* a set-user-id program, which runs as a user other than the
             * one that started it: the socket it holds may be anyone's, so
             * it names no owner */
            free(pids);
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "getid: a set-user-id process holds the socket of the tcp peer");
            return PMIX_ERR_NOT_FOUND;
        }
        if (0 < nheld && found != bsd.pbsi_uid) {
            free(pids);
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "getid: processes of more than one user hold the socket of "
                                "the tcp peer");
            return PMIX_ERR_NOT_FOUND;
        }
        found = bsd.pbsi_uid;
        if (0 == nheld) {
            first = pids[n];
        }
        if (pids[n] == claimed) {
            claimed_holds = true;
        }
        ++nheld;
    }
    free(pids);
    if (0 == nheld) {
        if (denied) {
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "getid: no process this one may describe holds the socket of "
                                "the tcp peer");
        }
        return PMIX_ERR_NOT_FOUND;
    }
    *uid = found;
    if (NULL != holder) {
        *holder = claimed_holds ? claimed : ((1 == nheld) ? first : 0);
    }
    return PMIX_SUCCESS;
}
#endif /* PMIX_HAVE_LIBPROC */

#if PMIX_HAVE_XTCPCB
static bool xtcpcb_matches(const struct xtcpcb *tp, const tcp_tuple_t *t)
{
    const struct xinpcb *inp = &tp->xt_inp;

    if (IPPROTO_TCP != inp->xi_socket.xso_protocol ||
        TCPS_ESTABLISHED != tp->t_state ||
        inp->inp_lport != t->peer_port || inp->inp_fport != t->local_port) {
        return false;
    }
    /* as on macOS, an IPv6 socket connected over IPv4 is flagged IPv4 and
     * keeps the addresses where an IPv4 one does */
    if (INP_IPV4 & inp->inp_vflag) {
        return AF_INET == t->family && inp->inp_laddr.s_addr == t->peer4.s_addr &&
               inp->inp_faddr.s_addr == t->local4.s_addr;
    }
    if (INP_IPV6 & inp->inp_vflag) {
        return 0 == memcmp(&inp->in6p_laddr, &t->peer6, sizeof(t->peer6)) &&
               0 == memcmp(&inp->in6p_faddr, &t->local6, sizeof(t->local6));
    }
    return false;
}

static pmix_status_t lookup_xtcpcb(const tcp_tuple_t *t, uid_t *uid)
{
    struct xinpgen gen;
    struct xtcpcb tp;
    ksize_t reclen;
    size_t len = 0, off;
    char *buf = NULL;
    pmix_status_t rc;

    rc = read_pcblist("net.inet.tcp.pcblist", &buf, &len);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    rc = PMIX_ERR_NOT_FOUND;

    /* the same framing as macOS - a leading xinpgen, one xtcpcb per
     * connection, a trailing xinpgen - but each record opens with a
     * 64-bit length. Copied out for the same reason: no alignment is
     * promised. A non-root reader is shown every user's connections
     * unless security.bsd.see_other_uids is off, and then another
     * user's peer is not found */
    if (len < sizeof(gen)) {
        free(buf);
        return PMIX_ERR_NOT_SUPPORTED;
    }
    memcpy(&gen, buf, sizeof(gen));
    for (off = gen.xig_len; off + sizeof(reclen) <= len; off += reclen) {
        memcpy(&reclen, buf + off, sizeof(reclen));
        if (reclen <= sizeof(struct xinpgen)) {
            break; /* the trailer */
        }
        if (reclen < sizeof(tp) || reclen > len - off) {
            rc = PMIX_ERR_NOT_SUPPORTED; /* not a layout we understand */
            break;
        }
        memcpy(&tp, buf + off, sizeof(tp));
        if (xtcpcb_matches(&tp, t)) {
            *uid = tp.xt_inp.xi_socket.so_uid;
            rc = PMIX_SUCCESS;
            break;
        }
    }
    free(buf);
    return rc;
}
#endif /* PMIX_HAVE_XTCPCB */

bool pmix_util_getid_test_no_tcp_table = false;
int pmix_util_getid_test_unlisted = 0;
uid_t pmix_util_getid_test_owner = (uid_t) -1;

/* The owner of the connection's far end, from whichever table this
 * platform keeps - and, on Linux, the inode of its socket, which
 * pmix_util_getpid_tcp() looks for among the processes' descriptors. On
 * macOS the search that finds the owner finds the process holding the
 * socket too, and names it in *holder (see lookup_libproc()); elsewhere
 * *holder is 0. `holder` may be NULL */
static pmix_status_t tcp_owner(const tcp_tuple_t *t, pid_t claimed, uid_t *owner,
                               unsigned long *ino, pid_t *holder, size_t *left)
{
    pmix_status_t rc;

    *ino = 0;
    if (NULL != holder) {
        *holder = 0;
    }
    if (0 < pmix_util_getid_test_unlisted) {
        --pmix_util_getid_test_unlisted;
        return PMIX_ERR_NOT_FOUND;
    }
    if (pmix_util_getid_test_no_tcp_table) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
#if PMIX_HAVE_SOCK_DIAG
    rc = lookup_sock_diag(t, owner, ino);
    if (PMIX_ERR_NOT_SUPPORTED == rc) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: sock_diag unavailable - scanning /proc/net");
        rc = lookup_proc_net(t, owner, ino);
    } else if (PMIX_ERR_NOT_FOUND == rc) {
        /* a kernel whose TCP diag handler is a module it cannot load
         * answers every request "no such connection" - /proc/net still
         * lists it. One that does not list it either confirms the
         * answer. One that cannot be read - /proc mounted with
         * hidepid, or kept from a container - leaves "no such
         * connection" unconfirmed, and so no answer at all: there is
         * no table to ask */
        pmix_status_t prc = lookup_proc_net(t, owner, ino);

        if (PMIX_SUCCESS == prc) {
            rc = PMIX_SUCCESS;
        } else if (PMIX_ERR_NOT_SUPPORTED == prc) {
            rc = PMIX_ERR_NOT_SUPPORTED;
        }
    }
#elif PMIX_HAVE_PROC_NET_TCP
    rc = lookup_proc_net(t, owner, ino);
#elif PMIX_HAVE_LIBPROC
    rc = lookup_libproc(t, claimed, owner, holder, left);
#elif PMIX_HAVE_XTCPCB
    rc = lookup_xtcpcb(t, owner);
#else
    PMIX_HIDE_UNUSED_PARAMS(t, owner);
    rc = PMIX_ERR_NOT_SUPPORTED;
#endif
#if !PMIX_HAVE_LIBPROC
    PMIX_HIDE_UNUSED_PARAMS(claimed, left);
#endif
    return rc;
}

/* a search's count of descriptors left, in *left: NULL for no limit */
static size_t *search_budget(size_t *left)
{
    *left = pmix_util_tcp_search_max_fds;
    return (0 == *left) ? NULL : left;
}

pmix_status_t pmix_util_getid_tcp(int sd, uid_t *uid)
{
    tcp_tuple_t t;
    pmix_status_t rc;
    uid_t owner = (uid_t) -1;
    unsigned long ino;
    size_t left;

    rc = get_tuple(sd, &t);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    rc = tcp_owner(&t, 0, &owner, &ino, NULL, search_budget(&left));
    if (PMIX_SUCCESS == rc && (uid_t) -1 != pmix_util_getid_test_owner) {
        owner = pmix_util_getid_test_owner;
    }
    if (PMIX_SUCCESS == rc) {
        *uid = owner;
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: tcp peer of socket %d is owned by uid %lu", sd,
                            (unsigned long) owner);
    } else {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: owner of tcp peer of socket %d unknown: %s", sd,
                            PMIx_Error_string(rc));
    }
    return rc;
}

/* ------------------------------------------------------------------ *
 * When a process started
 * ------------------------------------------------------------------ */

uint64_t pmix_util_proc_start_test_shift = 0;

#if defined(__linux__)
/* The start time in /proc/<pid>/stat - the 22nd field, in clock ticks
 * since boot. The second field, the command name in parentheses, may
 * hold spaces and parentheses of its own, so the fields are counted from
 * the last ')' */
static pmix_status_t read_proc_start(pid_t pid, uint64_t *start)
{
    char path[64], buf[2048], *p, *end;
    unsigned long long v;
    ssize_t n;
    int fd, field;

    snprintf(path, sizeof(path), "/proc/%ld/stat", (long) pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (0 > fd) {
        if (ENOENT == errno || ESRCH == errno) {
            return PMIX_ERR_NOT_FOUND;
        }
        if (EACCES == errno || EPERM == errno) {
            return PMIX_ERR_NO_PERMISSIONS;
        }
        return (EMFILE == errno || ENFILE == errno || ENOMEM == errno)
                   ? PMIX_ERR_OUT_OF_RESOURCE
                   : PMIX_ERR_NOT_FOUND;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (0 >= n) {
        /* a process that has gone since the open reads as empty */
        return PMIX_ERR_NOT_FOUND;
    }
    buf[n] = '\0';
    p = strrchr(buf, ')');
    if (NULL == p) {
        return PMIX_ERR_NOT_FOUND;
    }
    /* the third field, the state, follows ") " */
    ++p;
    for (field = 3; field < 22; field++) {
        while (' ' == *p) {
            ++p;
        }
        while ('\0' != *p && ' ' != *p) {
            ++p;
        }
        if ('\0' == *p) {
            return PMIX_ERR_NOT_FOUND;
        }
    }
    errno = 0;
    v = strtoull(p, &end, 10);
    if (0 != errno || end == p) {
        return PMIX_ERR_NOT_FOUND;
    }
    *start = (uint64_t) v;
    return PMIX_SUCCESS;
}
#elif defined(__APPLE__) || (defined(__FreeBSD__) && defined(HAVE_SYS_SYSCTL_H))
/* The start time in the process's kinfo_proc, which the KERN_PROC_PID
 * sysctl returns for any process, whoever runs it - in microseconds. macOS
 * keeps the time of day the process started. FreeBSD keeps the time since
 * boot, and reports it added to the time of day the system booted, which
 * moves whenever the clock is set: that is taken off again, read in the
 * same call */
static pmix_status_t read_proc_start(pid_t pid, uint64_t *start)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int) pid};
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    struct timeval tv;

    memset(&kp, 0, sizeof(kp));
    if (0 != sysctl(mib, 4, &kp, &len, NULL, 0)) {
        if (ESRCH == errno) {
            return PMIX_ERR_NOT_FOUND;
        }
        if (EPERM == errno || EACCES == errno) {
            return PMIX_ERR_NO_PERMISSIONS;
        }
        return (ENOMEM == errno) ? PMIX_ERR_OUT_OF_RESOURCE : PMIX_ERR_NOT_FOUND;
    }
    /* no such process: the sysctl succeeds and returns nothing */
    if (sizeof(kp) != len) {
        return PMIX_ERR_NOT_FOUND;
    }
#    if defined(__APPLE__)
    tv = kp.kp_proc.p_starttime;
    if (0 == tv.tv_sec && 0 == tv.tv_usec) {
        return PMIX_ERR_NOT_FOUND;
    }
    *start = (uint64_t) tv.tv_sec * 1000000u + (uint64_t) tv.tv_usec;
#    else
    {
        int bmib[2] = {CTL_KERN, KERN_BOOTTIME};
        struct timeval boot;
        size_t blen = sizeof(boot);
        int64_t us;

        tv = kp.ki_start;
        /* a process swapped out reports none */
        if (0 == tv.tv_sec && 0 == tv.tv_usec) {
            return PMIX_ERR_NOT_FOUND;
        }
        if (0 != sysctl(bmib, 2, &boot, &blen, NULL, 0) || sizeof(boot) != blen) {
            return PMIX_ERR_NOT_FOUND;
        }
        /* exact, unless the clock was set between the two reads */
        us = ((int64_t) tv.tv_sec - (int64_t) boot.tv_sec) * 1000000 +
             ((int64_t) tv.tv_usec - (int64_t) boot.tv_usec);
        *start = (uint64_t) us;
    }
#    endif
    return PMIX_SUCCESS;
}
#endif

pmix_status_t pmix_util_proc_start(pid_t pid, uint64_t *start)
{
#if defined(__linux__) || defined(__APPLE__) || \
    (defined(__FreeBSD__) && defined(HAVE_SYS_SYSCTL_H))
    pmix_status_t rc;

    if (0 >= pid || NULL == start) {
        return PMIX_ERR_BAD_PARAM;
    }
    rc = read_proc_start(pid, start);
    if (PMIX_SUCCESS == rc) {
        *start += pmix_util_proc_start_test_shift;
    }
    return rc;
#else
    PMIX_HIDE_UNUSED_PARAMS(pid, start);
    return PMIX_ERR_NOT_SUPPORTED;
#endif
}

#if PMIX_ENABLE_LEGACY_CLIENTS
/* ------------------------------------------------------------------ *
 * pmix_util_getpid_tcp() and pmix_util_proc_getenv()
 *
 * A server that takes clients of earlier releases has nothing but their
 * word for which process is at the far end of a TCP connection: no
 * release before v7.0 presents a connection token, and TCP carries no
 * pid. These two let it ask the kernel instead - which process holds the
 * socket, and what that process's environment was when it started - so
 * it can require the token its host put there.
 *
 * Neither is cheap. The pid is found by looking through the descriptors
 * of the processes the connection's owner runs, starting with the one
 * the peer named, and the environment is read whole. Both are done once
 * per connection of an earlier release, and for nothing else.
 *
 * Linux finds the socket's inode in the TCP table and looks for it in
 * /proc/<pid>/fd; macOS matches the connection's addresses and ports
 * against each socket proc_pidfdinfo() describes. Elsewhere there is no
 * answer. Either way the server can see only the processes it may
 * inspect: its own user's, or every one if it runs as root.
 * ------------------------------------------------------------------ */

#    if defined(__linux__)
#        include <dirent.h>
#        include <sys/stat.h>
#        define PMIX_HAVE_PROC_FD 1
#    else
#        define PMIX_HAVE_PROC_FD 0
#    endif

/* the most a process's environment is read to: larger than any a kernel
 * starts a process with by default */
#    define PMIX_PROC_ENV_MAX (16 * 1024 * 1024)

#    if PMIX_HAVE_PROC_FD
/* Whether `pid` holds the socket whose inode is `ino`: SUCCESS, NOT_FOUND,
 * NO_PERMISSIONS when its descriptors cannot be read - another user's
 * process, or one made non-dumpable - or RESOURCE_BUSY when the search
 * has no descriptors left to look at (`left`) */
static pmix_status_t pid_holds_inode(pid_t pid, unsigned long ino, size_t *left)
{
    char path[64], link[64], want[64];
    struct dirent *ent;
    DIR *dir;
    ssize_t n;
    pmix_status_t rc = PMIX_ERR_NOT_FOUND;

    snprintf(path, sizeof(path), "/proc/%ld/fd", (long) pid);
    dir = opendir(path);
    if (NULL == dir) {
        if (EACCES == errno || EPERM == errno) {
            return PMIX_ERR_NO_PERMISSIONS;
        }
        if (EMFILE == errno || ENFILE == errno || ENOMEM == errno) {
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        return PMIX_ERR_NOT_FOUND; /* gone */
    }
    snprintf(want, sizeof(want), "socket:[%lu]", ino);
    while (NULL != (ent = readdir(dir))) {
        if ('.' == ent->d_name[0]) {
            continue;
        }
        if (!spend_fd(left)) {
            rc = PMIX_ERR_RESOURCE_BUSY;
            break;
        }
        /* a descriptor's number - a name that does not fit is none */
        if (sizeof(path) <= (size_t) snprintf(path, sizeof(path), "/proc/%ld/fd/%s", (long) pid,
                                              ent->d_name)) {
            continue;
        }
        n = readlink(path, link, sizeof(link) - 1);
        if (0 >= n) {
            continue;
        }
        link[n] = '\0';
        if (0 == strcmp(link, want)) {
            rc = PMIX_SUCCESS;
            break;
        }
    }
    closedir(dir);
    return rc;
}

/* The real uid recorded for `pid` on the first field of the Uid: line of
 * /proc/<pid>/status, which root may read even when the process is
 * non-dumpable. Returns false if the file cannot be read or no Uid: line
 * is found. */
static bool proc_real_uid(pid_t pid, uid_t *ruid)
{
    char path[64], line[256];
    FILE *fp;
    bool found = false;

    snprintf(path, sizeof(path), "/proc/%ld/status", (long) pid);
    fp = pmix_fd_fopen_cloexec(path, "r");
    if (NULL == fp) {
        return false;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        unsigned long r;
        if (0 == strncmp(line, "Uid:", 4)) {
            if (1 == sscanf(line + 4, "%lu", &r)) {
                *ruid = (uid_t) r;
                found = true;
            }
            break;
        }
    }
    fclose(fp);
    return found;
}

/* Whether `pid` may be a process of `uid`: /proc/<pid> is owned by the
 * process's euid. The kernel instead owns it by root when the process is
 * non-dumpable, whose descriptors only root may look at; a process of
 * `uid` that is non-dumpable is then indistinguishable by that ownership
 * from a process actually running as root. When the server is root and
 * so can tell them apart, read the status to confirm the process is in
 * fact `uid`'s - its real uid is `uid` - before treating it as one, so a
 * process merely running as root is not taken for the connection's. */
static bool may_hold(pid_t pid, uid_t uid)
{
    char path[64];
    struct stat st;
    uid_t ruid;

    snprintf(path, sizeof(path), "/proc/%ld", (long) pid);
    if (0 != stat(path, &st)) {
        return false;
    }
    if (st.st_uid == uid) {
        return true;
    }
    if (0 == st.st_uid && 0 == geteuid()) {
        return proc_real_uid(pid, &ruid) && ruid == uid;
    }
    return false;
}

static pmix_status_t find_holder(const tcp_tuple_t *t, uid_t owner, unsigned long ino,
                                 pid_t claimed, pid_t *pid, size_t *left)
{
    struct dirent *ent;
    DIR *dir;
    char *end;
    long val;
    pid_t found = 0, cand;
    bool denied = false, twice = false;
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(t);
    if (0 == ino) {
        return PMIX_ERR_NOT_FOUND;
    }
    /* the process the peer named, first: in this pid namespace it is the
     * one, and nothing else has to be looked at */
    if (0 < claimed && may_hold(claimed, owner)) {
        rc = pid_holds_inode(claimed, ino, left);
        if (PMIX_SUCCESS == rc) {
            *pid = claimed;
            return PMIX_SUCCESS;
        }
        if (PMIX_ERR_OUT_OF_RESOURCE == rc || PMIX_ERR_RESOURCE_BUSY == rc) {
            return rc;
        }
        denied = (PMIX_ERR_NO_PERMISSIONS == rc);
    }
    /* then every process of the connection's owner */
    dir = opendir("/proc");
    if (NULL == dir) {
        return (EMFILE == errno || ENFILE == errno || ENOMEM == errno)
                   ? PMIX_ERR_OUT_OF_RESOURCE : PMIX_ERR_NOT_SUPPORTED;
    }
    while (NULL != (ent = readdir(dir))) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') {
            continue;
        }
        errno = 0;
        val = strtol(ent->d_name, &end, 10);
        if (0 != errno || '\0' != *end || 0 >= val) {
            continue;
        }
        cand = (pid_t) val;
        if (cand == claimed || !may_hold(cand, owner)) {
            continue;
        }
        rc = pid_holds_inode(cand, ino, left);
        if (PMIX_SUCCESS == rc) {
            if (0 != found) {
                twice = true;
                break;
            }
            found = cand;
        } else if (PMIX_ERR_NO_PERMISSIONS == rc) {
            denied = true;
        } else if (PMIX_ERR_OUT_OF_RESOURCE == rc || PMIX_ERR_RESOURCE_BUSY == rc) {
            closedir(dir);
            return rc;
        }
    }
    closedir(dir);
    if (twice) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: more than one process holds the socket of the tcp peer");
        return PMIX_ERR_NOT_FOUND;
    }
    if (0 != found) {
        *pid = found;
        return PMIX_SUCCESS;
    }
    return denied ? PMIX_ERR_NO_PERMISSIONS : PMIX_ERR_NOT_FOUND;
}
#    endif

bool pmix_util_getpid_test_denied = false;

pmix_status_t pmix_util_getpid_tcp(int sd, pid_t claimed, pid_t *pid)
{
    tcp_tuple_t t;
    pmix_status_t rc;
    uid_t owner = (uid_t) -1;
    unsigned long ino = 0;
    pid_t holder = 0;
    size_t left, *lp = search_budget(&left);

    rc = get_tuple(sd, &t);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    if (pmix_util_getpid_test_denied) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    rc = tcp_owner(&t, claimed, &owner, &ino, &holder, lp);
    if (PMIX_SUCCESS == rc) {
#    if PMIX_HAVE_PROC_FD
        PMIX_HIDE_UNUSED_PARAMS(holder);
        rc = find_holder(&t, owner, ino, claimed, pid, lp);
#    elif PMIX_HAVE_LIBPROC
        /* the search for the owner found it */
        if (0 < holder) {
            *pid = holder;
        } else {
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "getid: more than one process holds the socket of the tcp peer");
            rc = PMIX_ERR_NOT_FOUND;
        }
#    else
        PMIX_HIDE_UNUSED_PARAMS(pid, holder);
        rc = PMIX_ERR_NOT_SUPPORTED;
#    endif
    }
    if (PMIX_SUCCESS == rc) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: tcp peer of socket %d is pid %ld (it named pid %ld)", sd,
                            (long) *pid, (long) claimed);
    } else {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: pid of tcp peer of socket %d unknown: %s", sd,
                            PMIx_Error_string(rc));
    }
    return rc;
}

pmix_status_t pmix_util_pid_holds_tcp(int sd, pid_t pid)
{
    tcp_tuple_t t;
    pmix_status_t rc;
    size_t left, *lp = search_budget(&left);

    if (0 >= pid) {
        return PMIX_ERR_BAD_PARAM;
    }
    rc = get_tuple(sd, &t);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
#    if PMIX_HAVE_PROC_FD
    {
        uid_t owner = (uid_t) -1;
        unsigned long ino = 0;

        rc = tcp_owner(&t, 0, &owner, &ino, NULL, lp);
        if (PMIX_SUCCESS == rc) {
            rc = (0 == ino) ? PMIX_ERR_NOT_FOUND : pid_holds_inode(pid, ino, lp);
        }
    }
#    elif PMIX_HAVE_LIBPROC
    rc = pid_holds_tuple(pid, &t, lp);
#    else
    PMIX_HIDE_UNUSED_PARAMS(lp);
    rc = PMIX_ERR_NOT_SUPPORTED;
#    endif
    return rc;
}

#    if PMIX_HAVE_PROC_FD || PMIX_HAVE_LIBPROC
/* Look for "name=" in a block of NUL-separated "NAME=VALUE" strings */
static pmix_status_t env_lookup(const char *env, size_t len, const char *name, char **value)
{
    size_t off, nlen = strlen(name), elen;
    const char *e;

    for (off = 0; off < len; off += elen + 1) {
        e = env + off;
        elen = strnlen(e, len - off);
        if (elen > nlen && '=' == e[nlen] && 0 == strncmp(e, name, nlen)) {
            *value = strndup(e + nlen + 1, elen - nlen - 1);
            return (NULL == *value) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
        }
    }
    return PMIX_ERR_NOT_FOUND;
}

/* zero a buffer that held another process's environment, before it is
 * freed */
static void wipe_free(char *buf, size_t len)
{
    volatile char *v = (volatile char *) buf;
    size_t n;

    if (NULL == buf) {
        return;
    }
    for (n = 0; n < len; n++) {
        v[n] = 0;
    }
    free(buf);
}

bool pmix_util_proc_getenv_test_current = false;
#    endif

pmix_status_t pmix_util_proc_getenv(pid_t pid, const char *name, char **value)
{
    char *buf = NULL;
    size_t len = 0;
    pmix_status_t rc = PMIX_ERR_NOT_SUPPORTED;

    if (0 >= pid || NULL == name || '\0' == name[0] || NULL == value) {
        return PMIX_ERR_BAD_PARAM;
    }
    *value = NULL;
    if (pmix_util_proc_getenv_test_current && getpid() == pid) {
        const char *cur = getenv(name);

        if (NULL == cur) {
            return PMIX_ERR_NOT_FOUND;
        }
        *value = strdup(cur);
        return (NULL == *value) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
    }
#    if PMIX_HAVE_PROC_FD
    {
        char path[64], *grown;
        size_t cap = 65536;
        ssize_t n;
        int fd;

        snprintf(path, sizeof(path), "/proc/%ld/environ", (long) pid);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (0 > fd) {
            return (EACCES == errno || EPERM == errno) ? PMIX_ERR_NO_PERMISSIONS
                                                       : PMIX_ERR_NOT_FOUND;
        }
        buf = (char *) malloc(cap);
        if (NULL == buf) {
            close(fd);
            return PMIX_ERR_NOMEM;
        }
        for (;;) {
            if (len == cap) {
                if (PMIX_PROC_ENV_MAX <= cap) {
                    break; /* read no further */
                }
                grown = (char *) malloc(2 * cap);
                if (NULL == grown) {
                    close(fd);
                    wipe_free(buf, cap);
                    return PMIX_ERR_NOMEM;
                }
                memcpy(grown, buf, len);
                wipe_free(buf, cap);
                buf = grown;
                cap *= 2;
            }
            n = read(fd, buf + len, cap - len);
            if (0 > n) {
                if (EINTR == errno) {
                    continue;
                }
                rc = (EACCES == errno || EPERM == errno) ? PMIX_ERR_NO_PERMISSIONS
                                                         : PMIX_ERR_NOT_FOUND;
                close(fd);
                wipe_free(buf, cap);
                return rc;
            }
            if (0 == n) {
                break;
            }
            len += (size_t) n;
        }
        close(fd);
        rc = env_lookup(buf, len, name, value);
        wipe_free(buf, cap);
        return rc;
    }
#    elif PMIX_HAVE_LIBPROC
    {
        int mib[3], argmax, argc;
        size_t size, off;

        mib[0] = CTL_KERN;
        mib[1] = KERN_ARGMAX;
        size = sizeof(argmax);
        if (0 != sysctl(mib, 2, &argmax, &size, NULL, 0) || 0 >= argmax) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
        len = (size_t) argmax;
        if (PMIX_PROC_ENV_MAX < len) {
            len = PMIX_PROC_ENV_MAX;
        }
        buf = (char *) calloc(1, len);
        if (NULL == buf) {
            return PMIX_ERR_NOMEM;
        }
        mib[1] = KERN_PROCARGS2;
        mib[2] = (int) pid;
        size = len;
        if (0 != sysctl(mib, 3, buf, &size, NULL, 0)) {
            rc = (EPERM == errno || EACCES == errno) ? PMIX_ERR_NO_PERMISSIONS
                                                     : PMIX_ERR_NOT_FOUND;
            wipe_free(buf, len);
            return rc;
        }
        /* argc, the executable's path, the NULs padding it, argc
         * arguments, and then the environment. An empty first argument
         * cannot be told from the padding, and is taken for it: the
         * arguments are then counted one string late, and the first
         * variable of the environment is passed over as the last of them */
        if (size < sizeof(argc)) {
            wipe_free(buf, len);
            return PMIX_ERR_NOT_FOUND;
        }
        memcpy(&argc, buf, sizeof(argc));
        off = sizeof(argc);
        off += strnlen(buf + off, size - off);
        while (off < size && '\0' == buf[off]) {
            ++off;
        }
        for (; 0 < argc && off < size; argc--) {
            off += strnlen(buf + off, size - off) + 1;
        }
        rc = (off < size) ? env_lookup(buf + off, size - off, name, value) : PMIX_ERR_NOT_FOUND;
        wipe_free(buf, len);
        return rc;
    }
#    else
    PMIX_HIDE_UNUSED_PARAMS(buf, len, rc);
    return PMIX_ERR_NOT_SUPPORTED;
#    endif
}
#endif /* PMIX_ENABLE_LEGACY_CLIENTS */

pmix_status_t pmix_util_id_to_parent(const char *mapfile, uint32_t id, uint32_t *out)
{
    unsigned long inside, outside, count;
    char line[256];
    FILE *fp;
    pmix_status_t rc = PMIX_ERR_NOT_FOUND;

    fp = pmix_fd_fopen_cloexec(mapfile, "r");
    if (NULL == fp) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        if (3 != sscanf(line, "%lu %lu %lu", &inside, &outside, &count)) {
            continue;
        }
        if ((unsigned long) id >= inside && (unsigned long) id - inside < count) {
            *out = (uint32_t) (outside + ((unsigned long) id - inside));
            rc = PMIX_SUCCESS;
            break;
        }
    }
    fclose(fp);
    return rc;
}

bool pmix_util_id_from_outside(const char *mapfile, uint32_t id, uint32_t overflow)
{
    uint32_t parent;

    return overflow == id && PMIX_ERR_NOT_FOUND == pmix_util_id_to_parent(mapfile, id, &parent);
}

bool pmix_util_id_map_is_identity(const char *mapfile)
{
    unsigned long inside, outside, count;
    char line[256];
    FILE *fp;
    int nlines = 0;
    bool whole = false;

    fp = pmix_fd_fopen_cloexec(mapfile, "r");
    if (NULL == fp) {
        return true;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        if (3 != sscanf(line, "%lu %lu %lu", &inside, &outside, &count)) {
            continue;
        }
        ++nlines;
        whole = (0 == inside && 0 == outside && 4294967295UL == count);
    }
    fclose(fp);
    return (1 == nlines && whole);
}

bool pmix_util_userns_id(uint64_t *dev, uint64_t *ino)
{
#if defined(__linux__)
    struct stat st;

    if (0 == stat("/proc/self/ns/user", &st)) {
        *dev = (uint64_t) st.st_dev;
        *ino = (uint64_t) st.st_ino;
        return true;
    }
#endif
    PMIX_HIDE_UNUSED_PARAMS(dev, ino);
    return false;
}
