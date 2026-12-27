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
/* SO_PEERCRED is what the route below is selected on, so the header
 * that spells it has to be in scope here and not merely reachable
 * through some other include's includes: were it to go missing, this
 * file would quietly compile the getpeereid() route on a platform that
 * wanted the other one, rather than say anything about it */
#include <sys/socket.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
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

/* ------------------------------------------------------------------ *
 * pmix_util_getid_tcp()
 *
 * A TCP socket carries no credentials of its own - SO_PEERCRED on one
 * answers with success and an overflow uid on Linux, and getpeereid()
 * refuses it outright - so the peer's identity has to be looked up
 * instead. The kernel records the uid that created every socket (macOS
 * does not show it to everyone - see lookup_libproc()), and the peer's
 * socket is findable by the four values that identify the connection:
 * its own address and port, which are our peer address, and its remote
 * address and port, which are ours.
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

static pmix_status_t lookup_sock_diag(const tcp_tuple_t *t, uid_t *uid)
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
        if (TCP_ESTABLISHED != r->idiag_state ||
            r->id.idiag_sport != t->peer_port ||
            r->id.idiag_dport != t->local_port ||
            !diag_addr_matches(r->idiag_family, r->id.idiag_src, t, true) ||
            !diag_addr_matches(r->idiag_family, r->id.idiag_dst, t, false)) {
            continue;
        }
        *uid = (uid_t) r->idiag_uid;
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

static pmix_status_t scan_proc_net(const char *path, bool v6, const tcp_tuple_t *t, uid_t *uid)
{
    char line[1024], laddr[33], raddr[33];
    unsigned int lport, rport, st;
    unsigned long owner;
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
        if (6 != sscanf(line, " %*u: %32[0-9A-Fa-f]:%x %32[0-9A-Fa-f]:%x %x %*x:%*x %*x:%*x %*x %lu",
                        laddr, &lport, raddr, &rport, &st, &owner)) {
            continue; /* the header, or something we do not recognize */
        }
        if (0x01 != st ||                           /* TCP_ESTABLISHED */
            lport != ntohs(t->peer_port) || rport != ntohs(t->local_port) ||
            !proc_addr_matches(laddr, pa, alen) || !proc_addr_matches(raddr, la, alen)) {
            continue;
        }
        *uid = (uid_t) owner;
        rc = PMIX_SUCCESS;
        break;
    }
    fclose(fp);
    return rc;
}

static pmix_status_t lookup_proc_net(const tcp_tuple_t *t, uid_t *uid)
{
    pmix_status_t rc;
    bool answered = false;

    /* an IPv4 connection may be held by an AF_INET socket, listed in
     * tcp, or by an AF_INET6 one using mapped addresses, listed in tcp6 */
    if (AF_INET == t->family) {
        rc = scan_proc_net("/proc/net/tcp", false, t, uid);
        if (PMIX_SUCCESS == rc) {
            return rc;
        }
        if (PMIX_ERR_OUT_OF_RESOURCE == rc) {
            return rc;
        }
        answered = (PMIX_ERR_NOT_FOUND == rc);
    }
    rc = scan_proc_net("/proc/net/tcp6", true, t, uid);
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
 * or NO_PERMISSIONS when its descriptors cannot be listed - another
 * user's process, to one that is not root */
static pmix_status_t pid_holds_tuple(pid_t pid, const tcp_tuple_t *t)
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
 * to another through a local socket, say - names none of them. */
static pmix_status_t lookup_libproc(const tcp_tuple_t *t, uid_t *uid)
{
    struct proc_bsdshortinfo bsd;
    pid_t *pids;
    int n, npids;
    uid_t found = (uid_t) -1;
    bool denied = false, held = false;
    pmix_status_t rc;

    rc = list_pids(PROC_ALL_PIDS, 0, &pids, &npids);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    for (n = 0; n < npids; n++) {
        if (0 >= pids[n]) {
            continue;
        }
        rc = pid_holds_tuple(pids[n], t);
        if (PMIX_ERR_NOMEM == rc) {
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
        if (held && found != bsd.pbsi_uid) {
            free(pids);
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "getid: processes of more than one user hold the socket of "
                                "the tcp peer");
            return PMIX_ERR_NOT_FOUND;
        }
        found = bsd.pbsi_uid;
        held = true;
    }
    free(pids);
    if (!held) {
        if (denied) {
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "getid: no process this one may describe holds the socket of "
                                "the tcp peer");
        }
        return PMIX_ERR_NOT_FOUND;
    }
    *uid = found;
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

    /* a leading xinpgen, one xtcpcb per connection, and a trailing
     * xinpgen - each record opening with its own 64-bit length. Copy each
     * record out rather than cast into the buffer: nothing promises its
     * alignment. A non-root reader is shown every user's connections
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

pmix_status_t pmix_util_getid_tcp(int sd, uid_t *uid)
{
    tcp_tuple_t t;
    pmix_status_t rc;
    uid_t owner = (uid_t) -1;

    rc = get_tuple(sd, &t);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

#if PMIX_HAVE_SOCK_DIAG
    rc = lookup_sock_diag(&t, &owner);
    if (PMIX_ERR_NOT_SUPPORTED == rc) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "getid: sock_diag unavailable - scanning /proc/net");
        rc = lookup_proc_net(&t, &owner);
    } else if (PMIX_ERR_NOT_FOUND == rc &&
               PMIX_SUCCESS == lookup_proc_net(&t, &owner)) {
        /* a kernel whose TCP diag handler is a module it cannot load
         * answers every request "no such connection" - /proc/net still
         * lists it. A table that does not either, or cannot be read,
         * leaves the answer as it was */
        rc = PMIX_SUCCESS;
    }
#elif PMIX_HAVE_PROC_NET_TCP
    rc = lookup_proc_net(&t, &owner);
#elif PMIX_HAVE_LIBPROC
    rc = lookup_libproc(&t, &owner);
#elif PMIX_HAVE_XTCPCB
    rc = lookup_xtcpcb(&t, &owner);
#else
    rc = PMIX_ERR_NOT_SUPPORTED;
#endif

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

/* Open a /proc file for reading, not to be inherited by a child */
static FILE *open_proc_file(const char *path)
{
    FILE *fp;
    int fd;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (0 > fd) {
        return NULL;
    }
    fp = fdopen(fd, "r");
    if (NULL == fp) {
        close(fd);
    }
    return fp;
}

/* The id the kernel reports for one not mapped into this process's user
 * namespace, from /proc/sys/kernel/overflowuid: 65534 where the file says
 * nothing */
static uint32_t read_overflow(const char *path)
{
    uint32_t id = 65534;
    unsigned long v;
    FILE *fp;

    fp = open_proc_file(path);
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

pmix_status_t pmix_util_id_to_parent(const char *mapfile, uint32_t id, uint32_t *out)
{
    unsigned long inside, outside, count;
    char line[256];
    FILE *fp;
    pmix_status_t rc = PMIX_ERR_NOT_FOUND;

    fp = open_proc_file(mapfile);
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
