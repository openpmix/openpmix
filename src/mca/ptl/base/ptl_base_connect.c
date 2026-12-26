/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"
#include "include/pmix_stdint.h"

#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#ifdef HAVE_SYS_UIO_H
#    include <sys/uio.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_SYS_SELECT_H
#    include <sys/select.h>
#endif
#ifdef HAVE_DIRENT_H
#    include <dirent.h>
#endif
#if OAC_HAVE_APPLE && defined(HAVE_SYS_SYSCTL_H)
#    include <sys/sysctl.h>
#endif

#include <limits.h>
#include <poll.h>
#include <sys/time.h>
#include <time.h>

#include "src/client/pmix_client_ops.h"
#include "src/common/pmix_attributes.h"
#include "src/include/pmix_globals.h"
#include "src/include/pmix_socket_errno.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/gds.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_getid.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_strnlen.h"

#include "src/mca/ptl/base/base.h"

pmix_status_t pmix_ptl_base_set_nonblocking(int sd)
{
    int flags;
    /* setup the socket as non-blocking */
    flags = fcntl(sd, F_GETFL, 0);
    if (0 > flags) {
        pmix_output(0, "ptl:base:set_nonblocking: fcntl(F_GETFL) failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
    } else {
        flags |= O_NONBLOCK;
        if (0 > fcntl(sd, F_SETFL, flags)) {
            pmix_output(0, "ptl:base:set_nonblocking: fcntl(F_SETFL) failed: %s (%d)\n",
                        strerror(pmix_socket_errno), pmix_socket_errno);
        }
    }
    return PMIX_SUCCESS;
}

void pmix_ptl_base_own_socket(int sd)
{
    if (PMIX_SUCCESS != pmix_fd_set_cloexec(sd)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:own_socket: could not set socket %d close-on-exec: %s (%d)",
                            sd, strerror(pmix_socket_errno), pmix_socket_errno);
    }
    pmix_ptl_base_set_nosigpipe(sd);
}

void pmix_ptl_base_set_nosigpipe(int sd)
{
#ifdef SO_NOSIGPIPE
    int on = 1;

    if (0 != setsockopt(sd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on))) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:set_nosigpipe: setsockopt(SO_NOSIGPIPE) on socket %d "
                            "failed: %s (%d)",
                            sd, strerror(pmix_socket_errno), pmix_socket_errno);
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(sd);
#endif
}

ssize_t pmix_ptl_base_writev(int sd, struct iovec *iov, int iovcnt)
{
    struct msghdr mh;

    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = iov;
    mh.msg_iovlen = iovcnt;
    return sendmsg(sd, &mh, PMIX_PTL_NOSIGNAL);
}

pmix_status_t pmix_ptl_base_set_blocking(int sd)
{
    int flags;
    /* setup the socket as blocking */
    flags = fcntl(sd, F_GETFL, 0);
    if (0 > flags) {
        pmix_output(0, "ptl:base:set_blocking: fcntl(F_GETFL) failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
    } else {
        flags &= ~(O_NONBLOCK);
        if (0 > fcntl(sd, F_SETFL, flags)) {
            pmix_output(0, "ptl:base:set_blocking: fcntl(F_SETFL) failed: %s (%d)\n",
                        strerror(pmix_socket_errno), pmix_socket_errno);
        }
    }
    return PMIX_SUCCESS;
}

/*
 * A blocking send. Used to send the small amount of connection
 * information that identifies the peers endpoint.
 *
 * Every caller hands this a socket in blocking mode. On such a socket
 * EAGAIN/EWOULDBLOCK is how send() reports that an SO_SNDTIMEO expired -
 * the connecting side sets one for its handshake (bound_sends in
 * ptl_base_fns.c) - so it comes back as PMIX_ERR_TIMEOUT, as in
 * pmix_ptl_base_recv_blocking. A server's replies are sent with no
 * SO_SNDTIMEO and never see it. A socket that is genuinely non-blocking
 * still cycles.
 */
pmix_status_t pmix_ptl_base_send_blocking(int sd, char *ptr, size_t size)
{
    size_t cnt = 0;
    ssize_t retval;
    int flags;

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "send blocking of %" PRIsize_t " bytes to socket %d", size, sd);
    while (cnt < size) {
        retval = send(sd, (char *) ptr + cnt, size - cnt, PMIX_PTL_NOSIGNAL);
        if (0 > retval) {
            if (EAGAIN == pmix_socket_errno || EWOULDBLOCK == pmix_socket_errno) {
                flags = fcntl(sd, F_GETFL, 0);
                if (0 <= flags && 0 == (flags & O_NONBLOCK)) {
                    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                        "blocking_send timed out after %" PRIsize_t
                                        " of %" PRIsize_t " bytes", cnt, size);
                    return PMIX_ERR_TIMEOUT;
                }
                /* just cycle and let it try again */
                pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                    "blocking_send received error %d:%s from remote - cycling",
                                    pmix_socket_errno, strerror(pmix_socket_errno));
                continue;
            }
            if (EINTR != pmix_socket_errno) {
                pmix_output_verbose(
                    8, pmix_ptl_base_framework.framework_output,
                    "ptl:base:peer_send_blocking: send() to socket %d failed: %s (%d)\n", sd,
                    strerror(pmix_socket_errno), pmix_socket_errno);
                return PMIX_ERR_UNREACH;
            }
            continue;
        }
        cnt += retval;
    }

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "blocking send complete to socket %d", sd);
    return PMIX_SUCCESS;
}

/*
 * A blocking recv. Used to receive the small amount of connection
 * information that identifies the peers endpoint.
 *
 * Every caller hands this a socket in blocking mode, and on such a socket
 * EAGAIN/EWOULDBLOCK does not mean "no data yet": it is how recv() reports
 * that an SO_RCVTIMEO expired. That is the only way a caller can bound the
 * wait, so it has to come back as PMIX_ERR_TIMEOUT - retrying it silently
 * turned every receive timeout into an unbounded wait. A socket that is
 * genuinely non-blocking still cycles, as it always did.
 */
pmix_status_t pmix_ptl_base_recv_blocking(int sd, char *data, size_t size)
{
    size_t cnt = 0;
    int flags;

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "waiting for blocking recv of %" PRIsize_t " bytes", size);

    while (cnt < size) {
        ssize_t retval = recv(sd, (char *) data + cnt, size - cnt, MSG_WAITALL);

        /* remote closed connection */
        if (0 == retval) {
            pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                "ptl:base:recv_blocking: remote closed connection");
            return PMIX_ERR_UNREACH;
        }

        /* handle errors */
        if (0 > retval) {
            if (EAGAIN == pmix_socket_errno || EWOULDBLOCK == pmix_socket_errno) {
                flags = fcntl(sd, F_GETFL, 0);
                if (0 <= flags && 0 == (flags & O_NONBLOCK)) {
                    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                        "blocking_recv timed out after %" PRIsize_t
                                        " of %" PRIsize_t " bytes", cnt, size);
                    return PMIX_ERR_TIMEOUT;
                }
                /* just cycle and let it try again */
                pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                    "blocking_recv received error %d:%s from remote - cycling",
                                    pmix_socket_errno, strerror(pmix_socket_errno));
                continue;
            }
            if (EINTR != pmix_socket_errno) {
                /* If we overflow the listen backlog, it's
                   possible that even though we finished the three
                   way handshake, the remote host was unable to
                   transition the connection from half connected
                   (received the initial SYN) to fully connected
                   (in the listen backlog).  We likely won't see
                   the failure until we try to receive, due to
                   timing and the like.  The first thing we'll get
                   in that case is a RST packet, which receive
                   will turn into a connection reset by peer
                   errno.  In that case, leave the socket in
                   CONNECT_ACK and propagate the error up to
                   recv_connect_ack, who will try to establish the
                   connection again */
                pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                    "blocking_recv received error %d:%s from remote - aborting",
                                    pmix_socket_errno, strerror(pmix_socket_errno));
                return PMIX_ERR_UNREACH;
            }
            continue;
        }
        cnt += retval;
    }

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "blocking receive complete from remote");
    return PMIX_SUCCESS;
}

int pmix_ptl_base_connect_wait(void)
{
    return (0 < pmix_ptl_base.connect_wait) ? pmix_ptl_base.connect_wait
                                            : pmix_ptl_base.handshake_wait_time;
}

pmix_status_t pmix_ptl_base_read_timeout(const pmix_info_t *info, size_t ninfo, int *secs,
                                         struct timeval *deadline)
{
    size_t n;

    *secs = 0;
    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_TIMEOUT) &&
            (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, secs, PMIX_INT) ||
             0 > *secs)) {
            *secs = 0;
            return PMIX_ERR_BAD_PARAM;
        }
    }
    pmix_ptl_base_monotime(deadline);
    deadline->tv_sec += *secs;
    return PMIX_SUCCESS;
}

void pmix_ptl_base_time_left(const struct timeval *deadline, struct timeval *left)
{
    struct timeval now;

    pmix_ptl_base_monotime(&now);
    left->tv_sec = deadline->tv_sec - now.tv_sec;
    left->tv_usec = deadline->tv_usec - now.tv_usec;
    if (0 > left->tv_usec) {
        left->tv_usec += 1000000;
        --left->tv_sec;
    }
    if (0 > left->tv_sec) {
        left->tv_sec = 0;
        left->tv_usec = 0;
    }
}

bool pmix_ptl_base_connect_left(struct timeval *left)
{
    if (0 < pmix_ptl_base.connect_wait) {
        pmix_ptl_base_time_left(&pmix_ptl_base.connect_deadline, left);
        return true;
    }
    left->tv_sec = pmix_ptl_base.handshake_wait_time;
    left->tv_usec = 0;
    return 0 < pmix_ptl_base.handshake_wait_time;
}

bool pmix_ptl_base_connect_expired(void)
{
    struct timeval left;

    return 0 < pmix_ptl_base.connect_wait && pmix_ptl_base_connect_left(&left) &&
           0 == left.tv_sec && 0 == left.tv_usec;
}

/* `tv` in milliseconds, rounded up, for poll() */
static int poll_ms(const struct timeval *tv)
{
    if (INT_MAX / 1000 - 1 <= tv->tv_sec) {
        return INT_MAX;
    }
    return (int) (tv->tv_sec * 1000 + (tv->tv_usec + 999) / 1000);
}

/* Wait until sd is ready for `events`, or the PMIX_TIMEOUT of the connect
 * being made has passed */
static pmix_status_t connect_ready(int sd, short events)
{
    struct pollfd pfd;
    struct timeval left;
    int n;

    while (!pmix_ptl_base_connect_expired()) {
        (void) pmix_ptl_base_connect_left(&left);
        pfd.fd = sd;
        pfd.events = events;
        pfd.revents = 0;
        n = poll(&pfd, 1, poll_ms(&left));
        if (0 < n) {
            return PMIX_SUCCESS;
        }
        if (0 > n && EINTR != errno && EAGAIN != errno) {
            return PMIX_ERR_UNREACH;
        }
    }
    return PMIX_ERR_TIMEOUT;
}

/* what to make of a recv or send that did nothing */
static bool try_again(void)
{
    return EAGAIN == pmix_socket_errno || EWOULDBLOCK == pmix_socket_errno ||
           EINTR == pmix_socket_errno;
}

pmix_status_t pmix_ptl_base_connect_recv(int sd, char *data, size_t size)
{
    pmix_status_t rc;
    size_t cnt = 0;
    ssize_t n;

    if (0 >= pmix_ptl_base.connect_wait) {
        return pmix_ptl_base_recv_blocking(sd, data, size);
    }
    while (cnt < size) {
        rc = connect_ready(sd, POLLIN);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        n = recv(sd, data + cnt, size - cnt, MSG_DONTWAIT);
        if (0 == n || (0 > n && !try_again())) {
            return PMIX_ERR_UNREACH;
        }
        cnt += (0 < n) ? (size_t) n : 0;
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_ptl_base_connect_send(int sd, char *ptr, size_t size)
{
    pmix_status_t rc;
    size_t cnt = 0;
    ssize_t n;

    if (0 >= pmix_ptl_base.connect_wait) {
        return pmix_ptl_base_send_blocking(sd, ptr, size);
    }
    while (cnt < size) {
        rc = connect_ready(sd, POLLOUT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        n = send(sd, ptr + cnt, size - cnt, PMIX_PTL_NOSIGNAL | MSG_DONTWAIT);
        if (0 > n && !try_again()) {
            return PMIX_ERR_UNREACH;
        }
        cnt += (0 < n) ? (size_t) n : 0;
    }
    return PMIX_SUCCESS;
}

/* connect() bounded by what is left of the caller's PMIX_TIMEOUT, else by
 * ptl_base_handshake_wait_time.
 *
 * A blocking connect() to a host that silently drops the attempt waits out
 * the kernel's own connect timeout - often more than a minute - and the
 * loop below makes up to eleven attempts. Every caller of this function
 * blocks its thread for the duration (a tool attaching from its progress
 * thread uses the event-driven path instead - see ptl_base_fns.c), so give
 * each attempt the same bound the handshake replies get. poll() waits on
 * a descriptor of any number. Returns 0 on success, or -1 with errno set -
 * ETIMEDOUT when the bound expired. With the bound disabled, it is a
 * plain connect(). */
static int bounded_connect(int sd, struct sockaddr *addr, pmix_socklen_t addrlen)
{
    int flags, rc, err, n;
    struct timeval left;
    struct pollfd pfd;
    pmix_socklen_t errlen = sizeof(err);

    if (pmix_ptl_base_connect_left(&left)) {
        flags = fcntl(sd, F_GETFL, 0);
        if (0 <= flags && 0 == fcntl(sd, F_SETFL, flags | O_NONBLOCK)) {
            rc = connect(sd, addr, addrlen);
            if (0 > rc && EINPROGRESS == pmix_socket_errno) {
                do {
                    (void) pmix_ptl_base_connect_left(&left);
                    pfd.fd = sd;
                    pfd.events = POLLOUT;
                    pfd.revents = 0;
                    n = poll(&pfd, 1, poll_ms(&left));
                } while (0 > n && EINTR == pmix_socket_errno);
                if (0 == n) {
                    errno = ETIMEDOUT;
                    rc = -1;
                } else if (0 < n) {
                    /* the attempt finished - find out how */
                    if (0 != getsockopt(sd, SOL_SOCKET, SO_ERROR, (char *) &err, &errlen)) {
                        rc = -1;
                    } else if (0 != err) {
                        errno = err;
                        rc = -1;
                    } else {
                        rc = 0;
                    }
                }
            }
            err = errno;
            /* the caller expects the blocking socket it created */
            (void) fcntl(sd, F_SETFL, flags);
            errno = err;
            return rc;
        }
    }
    return connect(sd, addr, addrlen);
}

pmix_status_t pmix_ptl_base_connect(struct sockaddr_storage *addr,
                                    pmix_socklen_t addrlen, int *fd)
{
    int sd = -1, sd2, err;
    int retries = -1;
    bool connected = false, bounded, out_of_time = false;
    struct timeval start, now, tv, limit;
    struct timespec ts;
    long elapsed_ms;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl_base_connect: attempting to connect to server");
    /* the reason a failure here gives - none yet */
    pmix_ptl_base.last_connect_errno = 0;
    bounded = pmix_ptl_base_connect_left(&limit);
    pmix_ptl_base_monotime(&start);

    /* Create the new socket */
    sd = socket(addr->ss_family, SOCK_STREAM | PMIX_SOCK_CLOEXEC, 0);
    if (0 <= sd) {
        pmix_ptl_base_own_socket(sd);
    }

    while (retries < PMIX_MAX_RETRIES) {
        retries++;
        if (sd < 0) {
            pmix_output(0, "pmix:create_socket: socket() failed: %s (%d)\n",
                        strerror(pmix_socket_errno), pmix_socket_errno);
            sd = socket(addr->ss_family, SOCK_STREAM | PMIX_SOCK_CLOEXEC, 0);
            if (0 <= sd) {
                pmix_ptl_base_own_socket(sd);
            }
            continue;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "pmix_ptl_base_connect: attempting to connect to server on socket %d",
                            sd);
        /* try to connect */
        if (bounded_connect(sd, (struct sockaddr *) addr, addrlen) < 0) {
            pmix_ptl_base.last_connect_errno = pmix_socket_errno;
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "Connect failed: %s (%d)", strerror(pmix_socket_errno),
                                pmix_socket_errno);
            err = pmix_socket_errno;
            if (ETIMEDOUT == err) {
                /* nothing answered for the whole bound - a host that did
                 * not answer this attempt will not answer the next ten */
                break;
            }
            if (PMIX_PTL_CONNECT_BUSY(err) && retries < PMIX_MAX_RETRIES) {
                /* the server is there but busy: give it a moment - within
                 * the connect's bound */
                pmix_ptl_base_connect_backoff(retries + 1, &tv);
                pmix_ptl_base_monotime(&now);
                elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                             (now.tv_usec - start.tv_usec) / 1000L;
                if (bounded && elapsed_ms + tv.tv_sec * 1000L + tv.tv_usec / 1000L >=
                                   limit.tv_sec * 1000L + limit.tv_usec / 1000L) {
                    out_of_time = (0 < pmix_ptl_base.connect_wait);
                    break;
                }
                ts.tv_sec = tv.tv_sec;
                ts.tv_nsec = tv.tv_usec * 1000L;
                while (0 != nanosleep(&ts, &ts) && EINTR == errno) {
                }
            }
            /* get a different socket, but do that BEFORE we release the current
             * one so we don't just get the same socket handed back to us */
            sd2 = socket(addr->ss_family, SOCK_STREAM | PMIX_SOCK_CLOEXEC, 0);
            if (0 <= sd2) {
                pmix_ptl_base_own_socket(sd2);
            }
            CLOSE_THE_SOCKET(sd);
            sd = sd2;
            continue;
        } else {
            /* otherwise, the connect succeeded - so break out of the loop */
            connected = true;
            break;
        }
    }

    /* record success explicitly rather than inferring it from the retry
     * count: a connect that succeeds on the final attempt leaves "retries"
     * at its limit, and testing that would throw away a live socket */
    if (!connected || sd < 0) {
        /* We were unsuccessful in establishing this connection, and are
         * not likely to suddenly become successful */
        if (0 <= sd) {
            CLOSE_THE_SOCKET(sd);
        }
        /* the caller's PMIX_TIMEOUT ran out, which is not to say that there
         * is no server */
        return (out_of_time || pmix_ptl_base_connect_expired()) ? PMIX_ERR_TIMEOUT
                                                                : PMIX_ERR_UNREACH;
    }
    *fd = sd;

    return PMIX_SUCCESS;
}

char *pmix_ptl_base_get_cmd_line(void)
{
    char *p = NULL;

#if OAC_HAVE_APPLE
    int mib[3], argmax, nargs, num;
    size_t size;
    char *procargs = NULL, *cp, *cptr;
    char **stack = NULL;

    /* Get the maximum process arguments size. */
    mib[0] = CTL_KERN;
    mib[1] = KERN_ARGMAX;
    size = sizeof(argmax);

    if (-1 == sysctl(mib, 2, &argmax, &size, NULL, 0)) {
        /* the command line is optional information - say why it is
         * missing only to someone who asked, not on every tool's stderr */
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:get_cmd_line: sysctl(KERN_ARGMAX) failed");
        return NULL;
    }

    /* Allocate space for the arguments. */
    procargs = (char *) malloc(argmax);
    if (NULL == procargs) {
        return NULL;
    }

    /* Make a sysctl() call to get the raw argument space of the process. */
    mib[0] = CTL_KERN;
    mib[1] = KERN_PROCARGS2;
    mib[2] = getpid();

    size = (size_t) argmax;

    if (-1 == sysctl(mib, 3, procargs, &size, NULL, 0)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:get_cmd_line: sysctl(KERN_PROCARGS2) failed");
        free(procargs);
        return NULL;
    }

    memcpy(&nargs, procargs, sizeof(nargs));
    /* this points to the executable path, which is not part of argv - skip
     * over it. (An append used to sit here labeled "the first argv", but
     * it appended the path's terminating NUL: an empty first element, so
     * the joined line always started with a blank. argv[0] is picked up
     * by the loop below.) */
    cp = procargs + sizeof(nargs);
    cp += strlen(cp);
    /* skip any embedded NULLs */
    while (cp < &procargs[size] && '\0' == *cp) {
        ++cp;
    }
    if (cp != &procargs[size]) {
        /* from this point, we have the argv separated by NULLs - split them out */
        cptr = cp;
        num = 0;
        while (cp < &procargs[size] && num < nargs) {
            if ('\0' == *cp) {
                PMIx_Argv_append_nosize(&stack, cptr);
                ++cp; // skip over the NULL
                cptr = cp;
                ++num;
            } else {
                ++cp;
            }
        }
    }

    p = PMIx_Argv_join(stack, ' ');
    PMIx_Argv_free(stack);
    free(procargs);
#else
    /* the whole of /proc/self/cmdline, its arguments separated by NULs,
     * joined with spaces - up to a bound: it is information for the host,
     * and a message carries it */
    const size_t cap = 65536;
    size_t len = 0, i;
    ssize_t got;
    int fd;

    fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (0 > fd) {
        return NULL;
    }
    p = (char *) malloc(cap + 1);
    if (NULL == p) {
        close(fd);
        return NULL;
    }
    while (len < cap) {
        got = read(fd, p + len, cap - len);
        if (0 > got && EINTR == errno) {
            continue;
        }
        if (0 >= got) {
            break;
        }
        len += (size_t) got;
    }
    close(fd);
    /* the last argument's NUL ends the line */
    while (0 < len && '\0' == p[len - 1]) {
        --len;
    }
    if (0 == len) {
        free(p);
        return NULL;
    }
    for (i = 0; i < len; i++) {
        if ('\0' == p[i]) {
            p[i] = ' ';
        }
    }
    p[len] = '\0';
#endif
    return p;
}

static pmix_status_t check_connections(pmix_list_t *connections)
{
    size_t len;
    pmix_connection_t *cn, *cnbase;

    len = pmix_list_get_size(connections);
    if (0 == len) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (1 == len) {
        return PMIX_SUCCESS;
    }
    /* check to see if all the connections are to the same target */
    cnbase = (pmix_connection_t *) pmix_list_get_first(connections);
    PMIX_LIST_FOREACH (cn, connections, pmix_connection_t) {
        if (cn == cnbase) {
            continue;
        }
        if (0 != strcmp(cn->uri, cnbase->uri)) { // contains nspace and rank plus port
            pmix_show_help("help-ptl-base.txt", "too-many-conns", true);
            return PMIX_ERR_UNREACH;
        }
    }
    /* they are all to the same server */
    return PMIX_SUCCESS;
}

/* Pass over the servers a search found whose files say they run as a
 * user this process does not take a server of - before they are counted,
 * so that another user's server beside the one we want is no reason to
 * refuse both */
static void drop_unowned(pmix_list_t *connections)
{
    pmix_connection_t *cn, *next;

    PMIX_LIST_FOREACH_SAFE (cn, next, connections, pmix_connection_t) {
        if (!pmix_ptl_base_search_owner_ok(cn)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:tool: passing over the server %s - its file is owned by "
                                "uid %lu, whose server this process does not take",
                                (NULL == cn->uri) ? "(unknown)" : cn->uri,
                                (unsigned long) cn->owner);
            pmix_list_remove_item(connections, &cn->super);
            PMIX_RELEASE(cn);
        }
    }
}

pmix_status_t pmix_ptl_base_check_found(pmix_list_t *connections)
{
    drop_unowned(connections);
    return check_connections(connections);
}

/* The address to connect to from a server's file: its local transport's
 * when the file names one, else the first line's */
static void take_address(pmix_connection_t *cn, char **suri)
{
    if (NULL != cn->local_uri) {
        *suri = cn->local_uri;
        cn->local_uri = NULL;
        return;
    }
    *suri = cn->uri;
    cn->uri = NULL;
}

static pmix_status_t tryfile(pmix_peer_t *peer, char **nspace,
                             pmix_rank_t *rank, char **suri,
                             bool optional, char *filename)
{
    pmix_list_t connections;
    pmix_status_t rc;
    pmix_connection_t *cn;

    free(pmix_ptl_base.source_file);
    pmix_ptl_base.source_file = strdup(filename);
    /* try to read the file */
    PMIX_CONSTRUCT(&connections, pmix_list_t);
    rc = pmix_ptl_base_parse_uri_file(filename, optional, &connections);
    if (PMIX_SUCCESS == rc) {
        rc = check_connections(&connections);
        if (PMIX_SUCCESS != rc) {
            PMIX_LIST_DESTRUCT(&connections);
            return rc;
        }
        cn = (pmix_connection_t *) pmix_list_get_first(&connections);
        peer->protocol = PMIX_PROTOCOL_V2;
        PMIX_SET_PEER_VERSION(peer, cn->version, 2, 0);
        pmix_ptl_base.server_release_vouched = cn->vouched;
        /* speak a wire format and security mechanism the server accepts */
        rc = pmix_ptl_base_select_compat((struct pmix_peer_t *) peer, cn);
        if (PMIX_SUCCESS != rc) {
            PMIX_LIST_DESTRUCT(&connections);
            return rc;
        }
        *nspace = cn->nspace;
        cn->nspace = NULL;
        *rank = cn->rank;
        take_address(cn, suri);
    }
    PMIX_LIST_DESTRUCT(&connections);
    return rc;
}

/* Take the first of the servers a search found */
static pmix_status_t take_connection(pmix_peer_t *peer, pmix_list_t *connections, char **nspace,
                                     pmix_rank_t *rank, char **suri)
{
    pmix_connection_t *cn;
    pmix_status_t rc;

    cn = (pmix_connection_t *) pmix_list_get_first(connections);
    /* a file found by a search says whose server it is by its owner */
    pmix_ptl_base.rndz_owner_given = cn->owner_known;
    pmix_ptl_base.rndz_owner = cn->owner;
    peer->protocol = PMIX_PROTOCOL_V2;
    PMIX_SET_PEER_VERSION(peer, cn->version, 2, 0);
    pmix_ptl_base.server_release_vouched = cn->vouched;
    /* speak a wire format and security mechanism the server accepts */
    rc = pmix_ptl_base_select_compat((struct pmix_peer_t *) peer, cn);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    *nspace = cn->nspace;
    cn->nspace = NULL;
    *rank = cn->rank;
    take_address(cn, suri);
    return PMIX_SUCCESS;
}

/* The server whose file is `name` in the `kind` directory of the
 * rendezvous tree (<dir>/<host>/<kind>) of the pmix-user directories of
 * the users whose servers we may talk to - and, only with legacy servers
 * on and no server of a user we take found there, the file a server of an
 * earlier release writes, `legacy`, anywhere below the system tmpdir. A
 * server whose file says it is another user's is passed over before the
 * servers found are counted. A NULL name looks only for `legacy` */
static pmix_status_t trysearch(pmix_peer_t *peer, char **nspace,
                               pmix_rank_t *rank, char **suri, const char *kind,
                               const char *name, char *legacy, bool exact,
                               pmix_info_t *iptr, size_t niptr, bool optional)
{
    pmix_list_t connections;
    pmix_status_t rc;
    char **dirs, *kpath;
    size_t n;

    PMIX_CONSTRUCT(&connections, pmix_list_t);
    dirs = (NULL == name) ? NULL : pmix_ptl_base_rndz_dirs(false);
    for (n = 0; NULL != dirs && NULL != dirs[n]; n++) {
        kpath = pmix_ptl_base_rndz_kind_path(dirs[n], kind);
        if (NULL == kpath) {
            continue;
        }
        rc = pmix_ptl_base_df_search_depth(kpath, (char *) name, exact, iptr, niptr, optional,
                                           &connections, 0);
        free(kpath);
        if (PMIX_ERR_NOMEM == rc) {
            PMIx_Argv_free(dirs);
            PMIX_LIST_DESTRUCT(&connections);
            return rc;
        }
    }
    PMIx_Argv_free(dirs);
    drop_unowned(&connections);
    if (0 == pmix_list_get_size(&connections) && NULL != legacy &&
        pmix_ptl_base_legacy_walk()) {
        rc = pmix_ptl_base_df_search(pmix_ptl_base.system_tmpdir, legacy, exact, iptr, niptr,
                                     optional, &connections);
        if (PMIX_ERR_NOMEM == rc) {
            PMIX_LIST_DESTRUCT(&connections);
            return rc;
        }
    }
    rc = pmix_ptl_base_check_found(&connections);
    if (PMIX_SUCCESS == rc) {
        rc = take_connection(peer, &connections, nspace, rank, suri);
    }
    PMIX_LIST_DESTRUCT(&connections);
    return rc;
}

/* A tool told no server to connect to: the session-level servers of its
 * own user on this node, each named by its rendezvous ID in the session
 * directory of the user's rendezvous tree (a file whose server is gone is
 * passed over). One is taken;
 * several are reported, and the tool must say which it wants. With legacy
 * peers on and none found, the name a server of an earlier release
 * writes, wherever below the system tmpdir it wrote it */
static pmix_status_t trysessions(pmix_peer_t *peer, char **nspace, pmix_rank_t *rank,
                                 char **suri, pmix_info_t *iptr, size_t niptr, bool optional)
{
    pmix_list_t connections;
    pmix_connection_t *cn, *first;
    pmix_status_t rc = PMIX_ERR_NOT_FOUND;
    char *dir, *kpath, *prefix = NULL, *list = NULL, *tmp;
    bool several = false;

    PMIX_CONSTRUCT(&connections, pmix_list_t);
    dir = pmix_ptl_base_user_dir(geteuid());
    kpath = pmix_ptl_base_rndz_kind_path(dir, PMIX_PTL_RNDZ_SESSION_DIR);
    free(dir);
    /* every file there is a session server's - the lock directory beside
     * them is passed over, as a directory */
    if (NULL != kpath) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:tool searching %s for session servers", kpath);
        rc = pmix_ptl_base_df_search_depth(kpath, "", false, iptr, niptr, optional,
                                           &connections, 0);
        free(kpath);
    }
    if (PMIX_ERR_NOMEM == rc) {
        PMIX_LIST_DESTRUCT(&connections);
        return rc;
    }
    drop_unowned(&connections);
    if (0 < pmix_list_get_size(&connections)) {
        first = (pmix_connection_t *) pmix_list_get_first(&connections);
        PMIX_LIST_FOREACH (cn, &connections, pmix_connection_t) {
            if (cn != first && 0 != strcmp(cn->uri, first->uri)) {
                several = true;
            }
        }
        if (several) {
            PMIX_LIST_FOREACH (cn, &connections, pmix_connection_t) {
                if (0 > pmix_asprintf(&tmp, "%s  namespace %s\n", (NULL == list) ? "" : list,
                                      (NULL == cn->nspace) ? "(unknown)" : cn->nspace)) {
                    break;
                }
                free(list);
                list = tmp;
            }
            pmix_show_help("help-ptl-base.txt", "too-many-sessions", true,
                           (NULL == list) ? "" : list);
            free(list);
            PMIX_LIST_DESTRUCT(&connections);
            return PMIX_ERR_UNREACH;
        }
        rc = take_connection(peer, &connections, nspace, rank, suri);
        PMIX_LIST_DESTRUCT(&connections);
        return rc;
    }
    PMIX_LIST_DESTRUCT(&connections);
    if (pmix_ptl_base_legacy_walk()) {
        if (0 > pmix_asprintf(&prefix, "pmix.%s.tool", pmix_globals.hostname)) {
            return PMIX_ERR_NOMEM;
        }
        rc = trysearch(peer, nspace, rank, suri, NULL, NULL, prefix, false, iptr, niptr,
                       optional);
        free(prefix);
        return rc;
    }
    return PMIX_ERR_NOT_FOUND;
}

/* Whether nothing accepts connections at the address we would connect to
 * the server `cn` names at, where that is a local socket. Only a refusal to
 * connect says so: a socket we may not reach, or one whose server has a
 * full backlog, may well have a server. Nothing is sent. A server this
 * process has no wire format or security mechanism in common with is not
 * connected to */
static bool nobody_listening(const pmix_connection_t *cn)
{
    /* as take_address has it */
    const char *uri = (NULL != cn->local_uri) ? cn->local_uri : cn->uri;
    struct sockaddr_storage addr;
    pmix_ptl_module_t *transport = NULL;
    size_t len;
    bool none;
    int sd;

    if ((NULL != cn->bfrops && NULL == pmix_bfrops_base_assign_module(cn->bfrops)) ||
        (NULL != cn->psec && NULL == pmix_psec_base_assign_module(cn->psec)) ||
        PMIX_SUCCESS != pmix_ptl_base_uri_to_addr(uri, &addr, &len, &transport) ||
        !transport->local) {
        return false;
    }
    sd = socket(addr.ss_family, SOCK_STREAM, 0);
    if (0 > sd) {
        return false;
    }
    /* a connect to a local socket is answered at once, or - not blocking -
     * is not waited for */
    (void) pmix_fd_set_cloexec(sd);
    if (PMIX_SUCCESS != pmix_ptl_base_set_nonblocking(sd)) {
        close(sd);
        return false;
    }
    none = 0 != connect(sd, (struct sockaddr *) &addr, (socklen_t) len) &&
           (ECONNREFUSED == errno || ENOENT == errno);
    close(sd);
    return none;
}

void pmix_ptl_base_running_first(pmix_list_t *connections)
{
    pmix_connection_t *cn;

    if (2 > pmix_list_get_size(connections)) {
        return;
    }
    PMIX_LIST_FOREACH (cn, connections, pmix_connection_t) {
        if (!cn->gone && !nobody_listening(cn)) {
            pmix_list_remove_item(connections, &cn->super);
            pmix_list_prepend(connections, &cn->super);
            return;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: the server that wrote %s is gone - looking for one that "
                            "is running", (NULL == cn->file) ? "a file" : cn->file);
    }
}

pmix_status_t pmix_ptl_base_find_system(const char *name, pmix_list_t *connections)
{
    pmix_list_t found;
    pmix_connection_t *cn;
    char **dirs, *path;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;

    dirs = pmix_ptl_base_rndz_dirs(true);
    if (pmix_ptl_base_legacy_walk() && !pmix_ptl_base.system_tmpdir_given) {
        PMIx_Argv_append_unique_nosize(&dirs, pmix_ptl_base.system_tmpdir);
    }
    PMIX_CONSTRUCT(&found, pmix_list_t);
    for (n = 0; NULL != dirs && NULL != dirs[n]; n++) {
        if (0 > pmix_asprintf(&path, "%s/%s", dirs[n], name)) {
            rc = PMIX_ERR_NOMEM;
            break;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: looking for a system server at %s", path);
        rc = pmix_ptl_base_parse_rndz_file(path, true, &found);
        free(path);
        if (PMIX_ERR_NOMEM == rc) {
            break;
        }
        rc = PMIX_SUCCESS;
        while (NULL != (cn = (pmix_connection_t *) pmix_list_remove_first(&found))) {
            /* A file at a fixed name is believed only of a server run by
             * root, our own user, or a user ptl_base_server_access names */
            if (!pmix_ptl_base_system_owner_ok(cn)) {
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "ptl:base: %s is owned by uid %lu, whose system server "
                                    "this process does not take",
                                    (NULL == cn->file) ? name : cn->file,
                                    (unsigned long) cn->owner);
                PMIX_RELEASE(cn);
                continue;
            }
            pmix_list_append(connections, &cn->super);
        }
    }
    PMIX_LIST_DESTRUCT(&found);
    PMIx_Argv_free(dirs);
    if (PMIX_SUCCESS == rc) {
        pmix_ptl_base_running_first(connections);
    }
    return rc;
}

/* A system role's file, `name`: in the system directories a server may
 * write it in (pmix_ptl_base_rndz_dirs) and, only with legacy servers on,
 * at the system tmpdir, where a server of an earlier release writes it.
 * The first whose server is running is taken - or the next, where we have
 * no wire format or security mechanism in common with it. One that is not
 * optional, and found nowhere, is reported */
static pmix_status_t trysystem(pmix_peer_t *peer, char **nspace, pmix_rank_t *rank, char **suri,
                               const char *name, bool optional)
{
    pmix_list_t connections;
    pmix_connection_t *cn;
    pmix_status_t rc;

    PMIX_CONSTRUCT(&connections, pmix_list_t);
    rc = pmix_ptl_base_find_system(name, &connections);
    if (PMIX_SUCCESS != rc) {
        PMIX_LIST_DESTRUCT(&connections);
        return rc;
    }
    rc = PMIX_ERR_UNREACH;
    while (0 < pmix_list_get_size(&connections)) {
        cn = (pmix_connection_t *) pmix_list_get_first(&connections);
        free(pmix_ptl_base.source_file);
        pmix_ptl_base.source_file = (NULL == cn->file) ? NULL : strdup(cn->file);
        rc = take_connection(peer, &connections, nspace, rank, suri);
        if (PMIX_SUCCESS == rc) {
            break;
        }
        pmix_list_remove_item(&connections, &cn->super);
        PMIX_RELEASE(cn);
        pmix_ptl_base_running_first(&connections);
    }
    PMIX_LIST_DESTRUCT(&connections);
    if (PMIX_SUCCESS != rc && !optional) {
        pmix_show_help("help-ptl-base.txt", "file-not-found", true, name,
                       "could not be found in any directory a server writes it in");
        rc = PMIX_ERR_UNREACH;
    }
    return rc;
}

/* A string directive must carry a string. Its value comes from the caller,
 * and one of any other type used to be read out of the union as a pointer
 * - so a PMIX_SERVER_URI, PMIX_TCP_URI, PMIX_TOOL_ATTACHMENT_FILE,
 * PMIX_SERVER_NSPACE or PMIX_CONNECTION_ORDER holding a bool took
 * PMIx_tool_init down with SIGSEGV. Same screen as the tool directives in
 * pmix_tool.c; used by pmix_ptl_base_check_connect_directives. */
static bool is_string_value(const pmix_info_t *info)
{
    if (PMIX_STRING != info->value.type || NULL == info->value.data.string) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return false;
    }
    return true;
}

/* Queue an info for the connect-ack. The caddy borrows it - the caddy has
 * no destructor - so the info must outlive the list. */
static pmix_status_t add_info(pmix_list_t *list, pmix_info_t *info)
{
    pmix_info_caddy_t *kv;

    kv = PMIX_NEW(pmix_info_caddy_t);
    if (NULL == kv) {
        return PMIX_ERR_NOMEM;
    }
    kv->info = info;
    pmix_list_append(list, &kv->super);
    return PMIX_SUCCESS;
}

/* Check the directives pmix_ptl_base_connect_to_peer consumes, acting on
 * none of them. A malformed one is an error in the call rather than a
 * failure to connect - no connection could have been attempted with it -
 * so it must be reported as PMIX_ERR_BAD_PARAM whatever the caller says
 * about the connection being optional. That is why this is separate from
 * connect_to_peer: its status alone cannot say whether anything was
 * attempted, because a server that refuses a tool may answer
 * PMIX_ERR_BAD_PARAM too (the host's tool_connected status is sent to the
 * tool verbatim), and PMIx_tool_init has to honor "optional" for that.
 *
 * Covers every value connect_to_peer would otherwise have to refuse: the
 * type of each directive, a connection order entry that is not one of the
 * connection targets, a PMIX_TIMEOUT that is not a count of seconds, two
 * different servers named by nspace, and a URI that does not parse -
 * including its address, which is checked the way
 * pmix_ptl_base_setup_connection will read it. No name resolution
 * happens there, so this never blocks. A "file:" URI is not opened: what
 * the file says is the server's word, not the caller's. */
pmix_status_t pmix_ptl_base_check_connect_directives(const pmix_info_t info[], size_t ninfo)
{
    size_t n, m, len;
    char **order;
    const char *str, *server_nspace = NULL;
    char *uri_nspace = NULL, *suri = NULL;
    pmix_rank_t rank;
    pid_t pid;
    uint32_t sessid;
    int ival;
    struct sockaddr_storage addr;
    pmix_status_t rc;
    pmix_ptl_uid_list_t uids = PMIX_PTL_UID_LIST_STATIC_INIT;

    if (NULL == info) {
        return PMIX_SUCCESS;
    }
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECTION_ORDER)) {
            if (!is_string_value(&info[n])) {
                return PMIX_ERR_BAD_PARAM;
            }
            /* "" and "," split to NULL - no preference, which is fine */
            order = PMIx_Argv_split(info[n].value.data.string, ',');
            for (m = 0; NULL != order && NULL != order[m]; m++) {
                /* Each entry names an attribute, which lookup turns into its
                 * string value - and hands back unchanged when it knows no
                 * such name. So the test is whether the result is one of the
                 * connection targets connect_to_peer acts on. This used to be
                 * "did lookup return NULL", which it never does: a misspelled
                 * entry, an unrelated attribute, or one with a space after
                 * its comma was silently skipped, and the requested order
                 * quietly became a different one. */
                str = pmix_attributes_lookup(order[m]);
                if (0 != strcmp(str, PMIX_CONNECT_SYSTEM_FIRST) &&
                    0 != strcmp(str, PMIX_CONNECT_TO_SYSTEM) &&
                    0 != strcmp(str, PMIX_CONNECT_TO_SCHEDULER) &&
                    0 != strcmp(str, PMIX_CONNECT_TO_SYS_CONTROLLER)) {
                    pmix_show_help("help-ptl-base.txt", "unknown-attribute", true,
                                   order[m], PMIX_CONNECTION_ORDER);
                    PMIx_Argv_free(order);
                    return PMIX_ERR_BAD_PARAM;
                }
            }
            PMIx_Argv_free(order);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_PIDINFO)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &pid, PMIX_PID)) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_RNDZ_ID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &sessid, PMIX_UINT32)) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_UID)) {
            /* one uid, or a list of them */
            rc = pmix_ptl_base_uid_list_parse(&info[n].value, &uids);
            pmix_ptl_base_uid_list_clear(&uids);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_MAX_RETRIES) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_RETRY_DELAY)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &ival, PMIX_INT)) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TIMEOUT)) {
            /* a count of seconds, read as connect_to_peer reads it */
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &ival, PMIX_INT) ||
                0 > ival) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_NSPACE)) {
            if (!is_string_value(&info[n])) {
                return PMIX_ERR_BAD_PARAM;
            }
            str = info[n].value.data.string;
            /* our own nspace is ignored, exactly as connect_to_peer does */
            if (0 == strcmp(pmix_globals.myid.nspace, str)) {
                continue;
            }
            if (NULL != server_nspace && 0 != strcmp(server_nspace, str)) {
                /* two different servers - we cannot know which one to use */
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                return PMIX_ERR_BAD_PARAM;
            }
            server_nspace = str;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TOOL_ATTACHMENT_FILE) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_SERVER_TMPDIR) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_SYSTEM_TMPDIR) ||
                   (PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer) &&
                    PMIX_CHECK_KEY(&info[n], PMIX_LAUNCHER_RENDEZVOUS_FILE))) {
            if (!is_string_value(&info[n])) {
                return PMIX_ERR_BAD_PARAM;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_URI) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_SERVER_URI)) {
            if (!is_string_value(&info[n])) {
                return PMIX_ERR_BAD_PARAM;
            }
            str = info[n].value.data.string;
            if (0 == strncmp(str, "file:", 5)) {
                continue;
            }
            rc = pmix_ptl_base_parse_uri(str, &uri_nspace, &rank, &suri);
            if (PMIX_SUCCESS != rc) {
                /* parse_uri's own copies failed */
                return (PMIX_ERR_NOMEM == rc) ? rc : PMIX_ERR_BAD_PARAM;
            }
#if !PMIX_ENABLE_LEGACY_SUPPORT
            /* no transport here reads a TCP address, so none can say it is
             * malformed: the connect refuses a TCP URI given alone, as
             * every build does, and honors "optional" for it */
            if (pmix_ptl_base_is_tcp_uri(suri)) {
                free(uri_nspace);
                uri_nspace = NULL;
                free(suri);
                suri = NULL;
                continue;
            }
#endif
            rc = pmix_ptl_base_setup_connection(suri, &addr, &len);
            free(uri_nspace);
            uri_nspace = NULL;
            free(suri);
            suri = NULL;
            if (PMIX_SUCCESS != rc) {
                return (PMIX_ERR_NOMEM == rc) ? rc : PMIX_ERR_BAD_PARAM;
            }
        }
    }
    return PMIX_SUCCESS;
}

/* Locate the server the directives name and connect to it.
 *
 * With cbfunc NULL this is the blocking connect every caller once used,
 * and it returns the outcome. With cbfunc set, everything up to having a
 * URI to connect to is still done here - that is reading files, not
 * waiting on a peer - but the connection itself is handed to the
 * event-driven path, and PMIX_OPERATION_IN_PROGRESS means cbfunc now owns
 * the outcome. */
static pmix_status_t do_connect(struct pmix_peer_t *pr,
                                pmix_info_t *info, size_t ninfo,
                                char **suriout,
                                pmix_ptl_connect_nb_cbfunc_t cbfunc, void *cbdata)
{
    char *suri = NULL, *evar, *localuri = NULL;
    char *filename, *nspace = NULL, treename[32];
    char **order = NULL;
    const char* tmp;
    char *str;
    pmix_rank_t rank = PMIX_RANK_WILDCARD;
    char *p = NULL, *server_nspace = NULL, *rendfile = NULL;
    int rc;
    size_t n, m;
    pid_t pid = 0;
    uint32_t sessid = 0;
    bool sessid_given = false;
    pmix_list_t ilist;
    pmix_info_caddy_t *kv;
    pmix_info_t *iptr = NULL, mypidinfo, mycmdlineinfo, launcher, sysctrlr, scheduler;
    pmix_info_t realuid, effectiveuid, realgid, effectivegid;
    size_t niptr = 0;
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    bool optional = false, first;
    bool cmdline_loaded = false;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: connecting to server");

    *suriout = NULL;
    /* Refuse a malformed directive before acting on any of them. Every
     * value the loop below reads has been vetted here, so the loop only
     * has to consume them - and nothing has been changed yet if one is
     * bad, not even the pmix_ptl_base globals the loop overwrites. */
    rc = pmix_ptl_base_check_connect_directives(info, ninfo);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* what was believed of a server we found before is not this one's -
     * nor is the URI an earlier connect was given */
    pmix_ptl_base.server_release_vouched = false;
    free(pmix_ptl_base.uri);
    pmix_ptl_base.uri = NULL;
    free(pmix_ptl_base.source_file);
    pmix_ptl_base.source_file = NULL;
    free(pmix_ptl_base.source_uri);
    pmix_ptl_base.source_uri = NULL;
    pmix_ptl_base.rndz_owner_given = false;
    pmix_ptl_base.rndz_pid = 0;
    pmix_ptl_base_uid_list_clear(&pmix_ptl_base.server_uids);

    /* check any provided directives
     * to see where they want us to connect to */
    PMIX_CONSTRUCT(&ilist, pmix_list_t);
    if (NULL != info) {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_TO_SYSTEM)) {
                if (PMIX_INFO_TRUE(&info[n])) {
                    if (NULL != order) {
                        // overrides all prior specs
                        PMIx_Argv_free(order);
                        order = NULL;
                    }
                    PMIx_Argv_append_nosize(&order, PMIX_CONNECT_TO_SYSTEM);
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_SYSTEM_FIRST)) {
                /* try the system-level */
                if (PMIX_INFO_TRUE(&info[n])) {
                    PMIx_Argv_prepend_nosize(&order, PMIX_CONNECT_SYSTEM_FIRST);
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_TO_SCHEDULER)) {
                /* find the scheduler */
                if (PMIX_INFO_TRUE(&info[n])) {
                    PMIx_Argv_append_nosize(&order, PMIX_CONNECT_TO_SCHEDULER);
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_TO_SYS_CONTROLLER)) {
                /* find the system controller */
                if (PMIX_INFO_TRUE(&info[n])) {
                    PMIx_Argv_append_nosize(&order, PMIX_CONNECT_TO_SYS_CONTROLLER);
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECTION_ORDER)) {
                if (NULL != order) {
                    // overrides all prior specs
                    PMIx_Argv_free(order);
                    order = NULL;
                }
                order = PMIx_Argv_split(info[n].value.data.string, ',');
                /* an empty list - "" or "," - splits to NULL. That names no
                 * preference, so leave the order cleared (this attribute
                 * overrides every prior spec) rather than indexing the NULL
                 * below */
                if (NULL == order) {
                    continue;
                }
                // the strings will just be the name of the attribute, so we
                // must convert them to the attribute values
                for (m=0; NULL != order[m]; m++) {
                    /* every entry was vetted as a connection target by
                     * pmix_ptl_base_check_connect_directives */
                    /* copy before freeing: a name that is not a reserved
                     * attribute's - an attribute string given in place of
                     * its name - is looked up as itself, so the result can
                     * be the very string being replaced */
                    tmp = pmix_attributes_lookup(order[m]);
                    str = (NULL == tmp) ? NULL : strdup(tmp);
                    free(order[m]);
                    order[m] = str;
                    if (NULL == order[m]) {
                        /* a NULL here would end the argv early - silently
                         * dropping the rest of the requested order and
                         * leaking the strings after it */
                        for (++m; NULL != order[m]; m++) {
                            free(order[m]);
                        }
                        free(order);
                        order = NULL;
                        rc = PMIX_ERR_NOMEM;
                        goto badinput;
                    }
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_PIDINFO)) {
                /* read as a number, as the validator did */
                rc = PMIx_Value_get_number(&info[n].value, &pid, PMIX_PID);
                if (PMIX_SUCCESS != rc) {
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_RNDZ_ID)) {
                /* the rendezvous ID of the session-level server we want */
                rc = PMIx_Value_get_number(&info[n].value, &sessid, PMIX_UINT32);
                if (PMIX_SUCCESS != rc) {
                    goto badinput;
                }
                sessid_given = true;

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_UID)) {
                /* the uids the server must run as - one of them, checked
                 * against what the kernel reports once connected */
                rc = pmix_ptl_base_uid_list_parse(&info[n].value, &pmix_ptl_base.server_uids);
                if (PMIX_SUCCESS != rc) {
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_NSPACE)) {
                // if this is my nspace, then ignore it
                if (0 == strcmp(pmix_globals.myid.nspace, info[n].value.data.string)) {
                    continue;
                }
                if (NULL != server_nspace) {
                    /* they included it more than once */
                    if (0 == strcmp(server_nspace, info[n].value.data.string)) {
                        /* same value, so ignore it */
                        continue;
                    }
                    /* otherwise, we don't know which one to use */
                    rc = PMIX_ERR_BAD_PARAM;
                    goto badinput;
                }
                server_nspace = strdup(info[n].value.data.string);
                if (NULL == server_nspace) {
                    rc = PMIX_ERR_NOMEM;
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_TOOL_ATTACHMENT_FILE)) {
                if (NULL != rendfile) {
                    free(rendfile);
                }
                /* a failed copy here would not fail anything later - it
                 * would drop the file they named and send us off to
                 * discover, and possibly attach to, some other server */
                rendfile = strdup(info[n].value.data.string);
                if (NULL == rendfile) {
                    rc = PMIX_ERR_NOMEM;
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_TOOL_CONNECT_OPTIONAL)) {
                optional = PMIX_INFO_TRUE(&info[n]);

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_URI)
                       || PMIX_CHECK_KEY(&info[n], PMIX_SERVER_URI)) {
                if (NULL != pmix_ptl_base.uri) {
                    free(pmix_ptl_base.uri);
                }
                /* as for the attachment file: losing this copy would not
                 * fail, it would discover some other server instead */
                pmix_ptl_base.uri = strdup(info[n].value.data.string);
                if (NULL == pmix_ptl_base.uri) {
                    rc = PMIX_ERR_NOMEM;
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_TMPDIR)) {
                if (NULL != pmix_ptl_base.session_tmpdir) {
                    free(pmix_ptl_base.session_tmpdir);
                }
                pmix_ptl_base.session_tmpdir = strdup(info[n].value.data.string);
                if (NULL == pmix_ptl_base.session_tmpdir) {
                    rc = PMIX_ERR_NOMEM;
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_SYSTEM_TMPDIR)) {
                if (NULL != pmix_ptl_base.system_tmpdir) {
                    free(pmix_ptl_base.system_tmpdir);
                }
                pmix_ptl_base.system_tmpdir = strdup(info[n].value.data.string);
                pmix_ptl_base.system_tmpdir_given = true;
                if (NULL == pmix_ptl_base.system_tmpdir) {
                    rc = PMIX_ERR_NOMEM;
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_MAX_RETRIES)) {
                rc = PMIx_Value_get_number(&info[n].value, &pmix_ptl_base.max_retries, PMIX_INT);
                if (PMIX_SUCCESS != rc) {
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_TIMEOUT)) {
                /* the bound on this connect: a positive count of seconds.
                 * Zero leaves ptl_base_handshake_wait_time in force */
                rc = pmix_ptl_base_read_timeout(&info[n], 1, &pmix_ptl_base.connect_wait,
                                                &pmix_ptl_base.connect_deadline);
                if (PMIX_SUCCESS != rc) {
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_CONNECT_RETRY_DELAY)) {
                rc = PMIx_Value_get_number(&info[n].value, &pmix_ptl_base.wait_to_connect, PMIX_INT);
                if (PMIX_SUCCESS != rc) {
                    goto badinput;
                }

            } else {
                /* need to pass this to server */
                rc = add_info(&ilist, &info[n]);
                if (PMIX_SUCCESS != rc) {
                    goto badinput;
                }
            }
        }
    }

    /* add some info to the array - some of this is duplicative, but we
     * need to add it in the array because some peer cases failed to
     * include it, and we now need it for all cases */

    /* add our pid to the array */
    PMIX_INFO_LOAD(&mypidinfo, PMIX_PROC_PID, &pmix_globals.pid, PMIX_PID);
    rc = add_info(&ilist, &mypidinfo);
    if (PMIX_SUCCESS != rc) {
        goto badinput;
    }

    /* add our real uid */
    PMIX_INFO_LOAD(&realuid, PMIX_REALUID, &pmix_globals.realuid, PMIX_UINT32);
    rc = add_info(&ilist, &realuid);
    if (PMIX_SUCCESS != rc) {
        goto badinput;
    }

    /* add our effective uid */
    PMIX_INFO_LOAD(&effectiveuid, PMIX_USERID, &pmix_globals.uid, PMIX_UINT32);
    rc = add_info(&ilist, &effectiveuid);
    if (PMIX_SUCCESS != rc) {
        goto badinput;
    }

    /* add our real gid */
    PMIX_INFO_LOAD(&realgid, PMIX_REALGID, &pmix_globals.realgid, PMIX_UINT32);
    rc = add_info(&ilist, &realgid);
    if (PMIX_SUCCESS != rc) {
        goto badinput;
    }

    /* add our effective gid */
    PMIX_INFO_LOAD(&effectivegid, PMIX_GRPID, &pmix_globals.gid, PMIX_UINT32);
    rc = add_info(&ilist, &effectivegid);
    if (PMIX_SUCCESS != rc) {
        goto badinput;
    }

    /* if I am a launcher, tell them so */
    if (PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        PMIX_INFO_LOAD(&launcher, PMIX_LAUNCHER, NULL, PMIX_BOOL);
        rc = add_info(&ilist, &launcher);
        if (PMIX_SUCCESS != rc) {
            goto badinput;
        }
    }

    /* if I am a system controller, tell them so */
    if (PMIX_PEER_IS_SYS_CTRLR(pmix_globals.mypeer)) {
        PMIX_INFO_LOAD(&sysctrlr, PMIX_SERVER_SYS_CONTROLLER, NULL, PMIX_BOOL);
        rc = add_info(&ilist, &sysctrlr);
        if (PMIX_SUCCESS != rc) {
            goto badinput;
        }
    }

    /* if I am a scheduler, tell them so */
    if (PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer)) {
        PMIX_INFO_LOAD(&scheduler, PMIX_SERVER_SCHEDULER, NULL, PMIX_BOOL);
        rc = add_info(&ilist, &scheduler);
        if (PMIX_SUCCESS != rc) {
            goto badinput;
        }
    }

    /* add our cmd line to the array */
    p = pmix_ptl_base_get_cmd_line();
    if (NULL != p) {
        /* pass it along */
        PMIX_INFO_LOAD(&mycmdlineinfo, PMIX_CMD_LINE, p, PMIX_STRING);
        free(p);
        rc = add_info(&ilist, &mycmdlineinfo);
        if (PMIX_SUCCESS != rc) {
            PMIX_INFO_DESTRUCT(&mycmdlineinfo);
            goto badinput;
        }
        cmdline_loaded = true;
    }

    /* if we need to pass anything, setup an array */
    if (0 < (niptr = pmix_list_get_size(&ilist))) {
        PMIX_INFO_CREATE(iptr, niptr);
        if (NULL == iptr) {
            niptr = 0;
            PMIX_LIST_DESTRUCT(&ilist);
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        n = 0;
        while (NULL != (kv = (pmix_info_caddy_t *) pmix_list_remove_first(&ilist))) {
            PMIX_INFO_XFER(&iptr[n], kv->info);
            PMIX_RELEASE(kv);
            ++n;
        }
    }
    PMIX_LIST_DESTRUCT(&ilist);

    /* mark that we are using the V2 protocol */
    pmix_globals.mypeer->protocol = PMIX_PROTOCOL_V2;
    /* if we were given a URI, then look no further */
    if (NULL != pmix_ptl_base.uri) {
        /* if the string starts with "file:", then they are pointing
         * us to a file we need to read to get the URI itself */
        if (0 == strncmp(pmix_ptl_base.uri, "file:", 5)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:tool:tool getting connection info from %s", pmix_ptl_base.uri);
            rc = tryfile(peer, &nspace, &rank, &suri, optional, &pmix_ptl_base.uri[5]);
            if (PMIX_SUCCESS != rc) {
                goto cleanup;
            }
            goto complete;
        }
        /* Extract the server's nspace and rank with the same parser every
         * other route uses. This used to split "nspace.rank" at the FIRST
         * '.', so an nspace that itself contains one - Slurm's
         * "slurm.pmix.<jobid>.<stepid>", say - connected to the right
         * address but recorded the server as "slurm", rank 0. The rank is
         * whatever follows the LAST '.'. */
        rc = pmix_ptl_base_parse_uri(pmix_ptl_base.uri, &nspace, &rank, &suri);
        if (PMIX_SUCCESS != rc) {
            rc = PMIX_ERR_BAD_PARAM;
            goto cleanup;
        }
        /* A TCP address alone names no server we can connect to: one of
         * this release takes us on its local socket, and one of an
         * earlier release needs the version its file gives. Refused
         * before any connection is made */
        if (pmix_ptl_base_is_tcp_uri(suri)) {
            pmix_show_help("help-ptl-base.txt", "tcp-uri-alone", true, pmix_ptl_base.uri);
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto cleanup;
        }
        /* a URI passed directly - by the caller, or as the launcher's
         * PMIX_LAUNCHER_RNDZ_URI - is the caller's word for the server,
         * as a file it names is */
        pmix_ptl_base.server_release_vouched = true;
        goto complete;
    }

    /* if they gave us a rendezvous file, use it */
    if (NULL != rendfile) {
        rc = tryfile(peer, &nspace, &rank, &suri, optional, rendfile);
        if (PMIX_SUCCESS != rc) {
            /* they gave us a specific rendfile and we couldn't read it,
             * so we have no URI to connect to - whether or not the
             * attempt was optional, there is nothing further to try */
            goto cleanup;
        }
        goto complete;
    }

    if (NULL != order) {
        // cycle thru the requested order
        for (n=0; NULL != order[n]; n++) {
            if (0 == strcmp(order[n], PMIX_CONNECT_SYSTEM_FIRST) ||
                0 == strcmp(order[n], PMIX_CONNECT_TO_SYSTEM)) {
                if (0 > pmix_asprintf(&filename, "pmix.sys.%s", pmix_globals.hostname)) {
                    rc = PMIX_ERR_NOMEM;
                    goto cleanup;
                }
                /* the system server first is always optional: we fall back
                 * to the other servers */
                first = (0 == strcmp(order[n], PMIX_CONNECT_SYSTEM_FIRST));
                rc = trysystem(peer, &nspace, &rank, &suri, filename, first || optional);
                free(filename);
                if (PMIX_SUCCESS == rc) {
                    PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
                    goto complete;
                }
                if (!first && !optional) {
                    goto cleanup;
                }

            } else if (0 == strcmp(order[n], PMIX_CONNECT_TO_SCHEDULER)) {
                if (0 > pmix_asprintf(&filename, "pmix.sched.%s", pmix_globals.hostname)) {
                    rc = PMIX_ERR_NOMEM;
                    goto cleanup;
                }
                rc = trysystem(peer, &nspace, &rank, &suri, filename, optional);
                free(filename);
                if (PMIX_SUCCESS == rc) {
                    PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SCHEDULER);
                    goto complete;
                }
                if (!optional) {
                    // not optional, so report error
                    goto cleanup;
                }

            } else if (0 == strcmp(order[n], PMIX_CONNECT_TO_SYS_CONTROLLER)) {
                if (0 > pmix_asprintf(&filename, "pmix.sysctrlr.%s", pmix_globals.hostname)) {
                    rc = PMIX_ERR_NOMEM;
                    goto cleanup;
                }
                rc = trysystem(peer, &nspace, &rank, &suri, filename, optional);
                free(filename);
                if (PMIX_SUCCESS == rc) {
                    PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SYS_CTRLR);
                    goto complete;
                }
                if (!optional) {
                    // not optional, so report error
                    goto cleanup;
                }
            }
        }
    }

    /* if they gave us a pid, then look for it */
    if (0 != pid) {
        /* <host>/pid/<pid>, or a legacy server's pmix.<host>.tool.<pid> */
        snprintf(treename, sizeof(treename), "%d", pid);
        if (0 > pmix_asprintf(&filename, "pmix.%s.tool.%d", pmix_globals.hostname, pid)) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:tool searching for given session server of pid %s",
                            treename);
        /* the server we take must be that process, where the kernel says */
        pmix_ptl_base.rndz_pid = pid;
        rc = trysearch(peer, &nspace, &rank, &suri, PMIX_PTL_RNDZ_PID_DIR, treename, filename,
                       true, iptr, niptr, optional);
        free(filename);
        if (PMIX_SUCCESS != rc) {
            /* since they gave us a specific pid and we couldn't
             * connect to it, return an error */
            goto cleanup;
        }
        PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
        goto complete;
    }

    /* if they gave us an nspace, then look for it */
    if (NULL != server_nspace) {
        if (0 > pmix_asprintf(&filename, "pmix.%s.tool.%s", pmix_globals.hostname, server_nspace)) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:tool searching for given nspace server %s", server_nspace);
        /* <host>/ns/<namespace> - which no server writes for a namespace
         * that cannot name a file - or a legacy server's
         * pmix.<host>.tool.<namespace> */
        rc = trysearch(peer, &nspace, &rank, &suri, PMIX_PTL_RNDZ_NSPACE_DIR,
                       pmix_ptl_base_rndz_name_ok(server_nspace) ? server_nspace : NULL,
                       filename, true, iptr, niptr, optional);
        free(filename);
        if (PMIX_SUCCESS != rc) {
            /* since they gave us a specific nspace and we couldn't
             * connect to it, return an error */
            goto cleanup;
        }
        PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
        goto complete;
    }

    /* if they gave a session-level server's rendezvous ID, look for it */
    if (sessid_given) {
        snprintf(treename, sizeof(treename), "%lu", (unsigned long) sessid);
        if (0 > pmix_asprintf(&filename, "pmix.%s.session.%lu", pmix_globals.hostname,
                              (unsigned long) sessid)) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:tool searching for given session's server %s", treename);
        rc = trysearch(peer, &nspace, &rank, &suri, PMIX_PTL_RNDZ_SESSION_DIR, treename,
                       filename, true, iptr, niptr, optional);
        free(filename);
        if (PMIX_SUCCESS != rc) {
            /* they named the server and we couldn't connect to it, so
             * return an error */
            goto cleanup;
        }
        PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
        goto complete;
    }

    /* see if we are a client of some server */
    evar = NULL;
    rc = pmix_ptl_base_set_peer(peer, &evar);
    if (PMIX_SUCCESS == rc) {
        /* a tool on a client's rank only if it has the rank - one with the
         * server's address but no namespace and rank in its environment
         * asks the host for an identity */
        if ('\0' != pmix_globals.myid.nspace[0] && PMIX_RANK_IS_VALID(pmix_globals.myid.rank)) {
            PMIX_SET_PEER_TYPE(pmix_globals.mypeer, PMIX_PROC_CLIENT_TOOL);
        }
        /* the server's local transport, when it named one - with who the
         * kernel must say the server is */
        rc = pmix_ptl_base_use_local_env(evar, &localuri);
        if (PMIX_SUCCESS == rc) {
            evar = localuri;
        } else if (PMIX_ERR_NOT_FOUND != rc) {
            goto cleanup;
        }
        rc = pmix_ptl_base_parse_uri(evar, &nspace, &rank, &suri);
        free(localuri);
        localuri = NULL;
        if (PMIX_SUCCESS != rc) {
            goto cleanup;
        }
        goto complete;
    } else if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) ||
               PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        /* we aren't a client and were told no server: the session-level
         * servers of our own user on this node - the one, or none if there
         * are several, as we would not know which was meant */
        rc = trysessions(peer, &nspace, &rank, &suri, iptr, niptr, optional);
        if (PMIX_SUCCESS == rc) {
            PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
            goto complete;
        }
        if (!optional) {
            goto cleanup;
        }
    }
    rc = PMIX_ERR_UNREACH;
    goto cleanup;

complete:
    /* the token the rank in our environment was given, if it is this
     * server's - however we came to it */
    if (NULL != nspace) {
        rc = pmix_ptl_base_add_token(&iptr, &niptr, nspace, rank);
        if (PMIX_SUCCESS != rc) {
            goto cleanup;
        }
    }
    if (NULL != cbfunc) {
        rc = pmix_ptl_base_start_connection(peer, nspace, rank, suri, iptr, niptr,
                                            cbfunc, cbdata);
        if (PMIX_SUCCESS == rc) {
            /* all three belong to the connection now */
            nspace = NULL;
            suri = NULL;
            iptr = NULL;
            niptr = 0;
            rc = PMIX_OPERATION_IN_PROGRESS;
        }
        goto cleanup;
    }

    pmix_ptl_base.server_named = false;
    rc = pmix_ptl_base_make_connection(peer, suri, iptr, niptr);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "tool_peer_try_connect: Connection across to server succeeded");

    /* the server's name is the one it sent, where it sent one - not the
     * one in the URI or file that led us to it, as the event-driven
     * connect records too */
    if (pmix_ptl_base.server_named && NULL != peer->info && NULL != peer->info->pname.nspace) {
        rc = pmix_ptl_base_complete_connection(peer, peer->info->pname.nspace,
                                               peer->info->pname.rank);
    } else {
        rc = pmix_ptl_base_complete_connection(peer, nspace, rank);
    }

cleanup:
    /* an identity we were told to expect was for this connect alone, as
     * was its bound */
    pmix_ptl_base.server_expect_given = false;
    pmix_ptl_base.server_expect_userns = PMIX_PTL_USERNS_UNSTATED;
    pmix_ptl_base.connect_wait = 0;
    pmix_ptl_base.server_named = false;
    pmix_ptl_base.server_release_vouched = false;
    pmix_ptl_base.rndz_owner_given = false;
    pmix_ptl_base.rndz_pid = 0;
    pmix_ptl_base_uid_list_clear(&pmix_ptl_base.server_uids);
    *suriout = suri;
    if (NULL != nspace) {
        free(nspace);
    }
    if (NULL != iptr) {
        pmix_ptl_base_wipe_token_info(iptr, niptr);
        PMIX_INFO_FREE(iptr, niptr);
    }
    if (NULL != order) {
        PMIx_Argv_free(order);
    }
    /* the command line was xfer'd into iptr, so release our local copy */
    if (cmdline_loaded) {
        PMIX_INFO_DESTRUCT(&mycmdlineinfo);
    }
    if (NULL != rendfile) {
        free(rendfile);
    }
    if (NULL != server_nspace) {
        free(server_nspace);
    }
    return rc;

badinput:
    /* a directive we could not use, or could not keep, before anything had
     * been built from the array - only the loop's own state to give back */
    pmix_ptl_base.connect_wait = 0;
    if (NULL != server_nspace) {
        free(server_nspace);
    }
    if (NULL != rendfile) {
        free(rendfile);
    }
    PMIx_Argv_free(order);
    PMIX_LIST_DESTRUCT(&ilist);
    return rc;
}

pmix_status_t pmix_ptl_base_connect_to_peer(struct pmix_peer_t *pr,
                                            pmix_info_t *info, size_t ninfo,
                                            char **suriout)
{
    return do_connect(pr, info, ninfo, suriout, NULL, NULL);
}

pmix_status_t pmix_ptl_base_connect_to_peer_nb(struct pmix_peer_t *pr,
                                               pmix_info_t *info, size_t ninfo,
                                               pmix_ptl_connect_nb_cbfunc_t cbfunc,
                                               void *cbdata)
{
    pmix_status_t rc;
    char *suri = NULL;

    if (NULL == cbfunc) {
        return PMIX_ERR_BAD_PARAM;
    }
    rc = do_connect(pr, info, ninfo, &suri, cbfunc, cbdata);
    if (PMIX_OPERATION_IN_PROGRESS == rc) {
        /* the connection owns everything, including the URI - the
         * callback will be handed it */
        return PMIX_SUCCESS;
    }
    /* nothing was started, so nobody else will free what we located */
    free(suri);
    return (PMIX_SUCCESS == rc) ? PMIX_ERROR : rc;
}
