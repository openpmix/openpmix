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
 * Copyright (c) 2021-2024 Nanook Consulting  All rights reserved.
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
    if ((flags = fcntl(sd, F_GETFL, 0)) < 0) {
        pmix_output(0, "ptl:base:set_nonblocking: fcntl(F_GETFL) failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
    } else {
        flags |= O_NONBLOCK;
        if (fcntl(sd, F_SETFL, flags) < 0)
            pmix_output(0, "ptl:base:set_nonblocking: fcntl(F_SETFL) failed: %s (%d)\n",
                        strerror(pmix_socket_errno), pmix_socket_errno);
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_ptl_base_set_blocking(int sd)
{
    int flags;
    /* setup the socket as non-blocking */
    if ((flags = fcntl(sd, F_GETFL, 0)) < 0) {
        pmix_output(0, "ptl:base:set_blocking: fcntl(F_GETFL) failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
    } else {
        flags &= ~(O_NONBLOCK);
        if (fcntl(sd, F_SETFL, flags) < 0)
            pmix_output(0, "ptl:base:set_blocking: fcntl(F_SETFL) failed: %s (%d)\n",
                        strerror(pmix_socket_errno), pmix_socket_errno);
    }
    return PMIX_SUCCESS;
}

/*
 * A blocking send. Used to send the small amount of connection
 * information that identifies the peers endpoint.
 *
 * On a socket in blocking mode, EAGAIN/EWOULDBLOCK is how send() reports
 * that an SO_SNDTIMEO expired - the connecting side sets one for its
 * handshake (bound_sends in ptl_base_fns.c) - so it comes back as
 * PMIX_ERR_TIMEOUT. A server's replies are sent with no SO_SNDTIMEO and
 * never see it. A socket that is genuinely non-blocking still cycles.
 */
pmix_status_t pmix_ptl_base_send_blocking(int sd, char *ptr, size_t size)
{
    size_t cnt = 0;
    int retval;
    int flags;

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "send blocking of %" PRIsize_t " bytes to socket %d", size, sd);
    while (cnt < size) {
        retval = send(sd, (char *) ptr + cnt, size - cnt, 0);
        if (retval < 0) {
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
            if (pmix_socket_errno != EINTR) {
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
        int retval = recv(sd, (char *) data + cnt, size - cnt, MSG_WAITALL);

        /* remote closed connection */
        if (retval == 0) {
            pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                "ptl:base:recv_blocking: remote closed connection");
            return PMIX_ERR_UNREACH;
        }

        /* handle errors */
        if (retval < 0) {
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
            if (pmix_socket_errno != EINTR) {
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

#define PMIX_MAX_RETRIES 10

int pmix_ptl_base_connect_wait(void)
{
    return (0 < pmix_ptl_base.connect_wait) ? pmix_ptl_base.connect_wait
                                            : pmix_ptl_base.handshake_wait_time;
}

void pmix_ptl_base_connect_backoff(int tries, struct timeval *tv)
{
    long ms = 10;

    while (1 < tries-- && 1000 > ms) {
        ms *= 2;
    }
    if (1000 < ms) {
        ms = 1000;
    }
    tv->tv_sec = ms / 1000;
    tv->tv_usec = (ms % 1000) * 1000;
}

/* connect() bounded by pmix_ptl_base_connect_wait(): the caller's
 * PMIX_TIMEOUT, else ptl_base_handshake_wait_time.
 *
 * A blocking connect() to a host that silently drops the attempt waits out
 * the kernel's own connect timeout - often more than a minute - and the
 * loop below makes up to eleven attempts. Every caller of this function
 * blocks its thread for the duration, so give each attempt the same bound
 * the handshake replies get. poll() waits on a descriptor of any number.
 * Returns 0 on success, or -1 with errno set - ETIMEDOUT when the bound
 * expired. With the bound disabled, it is a plain connect(). */
static int bounded_connect(int sd, struct sockaddr *addr, pmix_socklen_t addrlen)
{
    int flags, rc, err, n, wait = pmix_ptl_base_connect_wait();
    struct pollfd pfd;
    pmix_socklen_t errlen = sizeof(err);

    if (0 < wait) {
        flags = fcntl(sd, F_GETFL, 0);
        if (0 <= flags && 0 == fcntl(sd, F_SETFL, flags | O_NONBLOCK)) {
            rc = connect(sd, addr, addrlen);
            if (0 > rc && EINPROGRESS == pmix_socket_errno) {
                do {
                    pfd.fd = sd;
                    pfd.events = POLLOUT;
                    pfd.revents = 0;
                    n = poll(&pfd, 1, wait * 1000);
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
    int sd = -1, sd2, err, wait = pmix_ptl_base_connect_wait();
    int retries = -1;
    bool connected = false;
    struct timeval start, now, tv;
    struct timespec ts;
    long elapsed_ms;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl_base_connect: attempting to connect to server");
    gettimeofday(&start, NULL);

    /* Create the new socket */
    sd = socket(addr->ss_family, SOCK_STREAM, 0);

    while (retries < PMIX_MAX_RETRIES) {
        retries++;
        if (sd < 0) {
            pmix_output(0, "pmix:create_socket: socket() failed: %s (%d)\n",
                        strerror(pmix_socket_errno), pmix_socket_errno);
            sd = socket(addr->ss_family, SOCK_STREAM, 0);
            continue;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "pmix_ptl_base_connect: attempting to connect to server on socket %d",
                            sd);
        /* try to connect */
        if (bounded_connect(sd, (struct sockaddr *) addr, addrlen) < 0) {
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
                gettimeofday(&now, NULL);
                elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                             (now.tv_usec - start.tv_usec) / 1000L;
                if (0 < wait &&
                    elapsed_ms + tv.tv_sec * 1000L + tv.tv_usec / 1000L >= wait * 1000L) {
                    break;
                }
                ts.tv_sec = tv.tv_sec;
                ts.tv_nsec = tv.tv_usec * 1000L;
                while (0 != nanosleep(&ts, &ts) && EINTR == errno) {
                }
            }
            /* get a different socket, but do that BEFORE we release the current
             * one so we don't just get the same socket handed back to us */
            sd2 = socket(addr->ss_family, SOCK_STREAM, 0);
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
        return PMIX_ERR_UNREACH;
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

    if (sysctl(mib, 2, &argmax, &size, NULL, 0) == -1) {
        fprintf(stderr, "sysctl() argmax failed\n");
        return NULL;
    }

    /* Allocate space for the arguments. */
    procargs = (char *) malloc(argmax);
    if (procargs == NULL) {
        return NULL;
    }

    /* Make a sysctl() call to get the raw argument space of the process. */
    mib[0] = CTL_KERN;
    mib[1] = KERN_PROCARGS2;
    mib[2] = getpid();

    size = (size_t) argmax;

    if (sysctl(mib, 3, procargs, &size, NULL, 0) == -1) {
        fprintf(stderr, "Lacked permissions\n");
        ;
        free(procargs);
        return NULL;
    }

    memcpy(&nargs, procargs, sizeof(nargs));
    /* this points to the executable - skip over that to get the rest */
    cp = procargs + sizeof(nargs);
    cp += strlen(cp);
    /* this is the first argv */
    PMIx_Argv_append_nosize(&stack, cp);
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
    char tmp[512];
    FILE *fp;
    pid_t mypid;

    /* open the pid's info file */
    mypid = getpid();
    pmix_snprintf(tmp, 512, "/proc/%lu/cmdline", (unsigned long) mypid);
    fp = fopen(tmp, "r");
    if (NULL != fp) {
        /* read the cmd line */
        if (NULL == fgets(tmp, 512, fp)) {
            fclose(fp);
            return NULL;
        }
        if (0 != fclose(fp)) {
            ;
        }
        p = strdup(tmp);
    }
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

static pmix_status_t tryfile(pmix_peer_t *peer, char **nspace,
                             pmix_rank_t *rank, char **suri,
                             bool optional, bool rndz, char *filename)
{
    pmix_list_t connections;
    pmix_status_t rc;
    pmix_connection_t *cn;

    /* try to read the file */
    PMIX_CONSTRUCT(&connections, pmix_list_t);
    if (rndz) {
        rc = pmix_ptl_base_parse_rndz_file(filename, optional, &connections);
    } else {
        rc = pmix_ptl_base_parse_uri_file(filename, optional, &connections);
    }
    if (PMIX_SUCCESS == rc) {
        rc = check_connections(&connections);
        if (PMIX_SUCCESS != rc) {
            PMIX_LIST_DESTRUCT(&connections);
            return rc;
        }
        cn = (pmix_connection_t *) pmix_list_get_first(&connections);
        *nspace = cn->nspace;
        cn->nspace = NULL;
        *rank = cn->rank;
        *suri = cn->uri;
        cn->uri = NULL;
        peer->protocol = PMIX_PROTOCOL_V2;
        PMIX_SET_PEER_VERSION(peer, cn->version, 2, 0);
    }
    PMIX_LIST_DESTRUCT(&connections);
    return rc;
}

static pmix_status_t trysearch(pmix_peer_t *peer, char **nspace,
                               pmix_rank_t *rank, char **suri,
                               char *filename, bool exact, pmix_info_t *iptr,
                               size_t niptr, bool optional)
{
    pmix_list_t connections;
    pmix_status_t rc;
    pmix_connection_t *cn;

    PMIX_CONSTRUCT(&connections, pmix_list_t);
    rc = pmix_ptl_base_df_search(pmix_ptl_base.system_tmpdir, filename, exact, iptr, niptr,
                                 optional, &connections);
    if (PMIX_SUCCESS == rc) {
        rc = check_connections(&connections);
        if (PMIX_SUCCESS != rc) {
            PMIX_LIST_DESTRUCT(&connections);
            return rc;
        }
        cn = (pmix_connection_t *) pmix_list_get_first(&connections);
        peer->protocol = PMIX_PROTOCOL_V2;
        PMIX_SET_PEER_VERSION(peer, cn->version, 2, 0);
        *nspace = cn->nspace;
        cn->nspace = NULL;
        *rank = cn->rank;
        *suri = cn->uri;
        cn->uri = NULL;
        PMIX_LIST_DESTRUCT(&connections);
        return rc;
    } else if (1 < pmix_list_get_size(&connections)) {
        pmix_show_help("help-ptl-base.txt", "too-many-conns", true);
    }
    PMIX_LIST_DESTRUCT(&connections);
    return rc;
}

/* A string directive must carry a string. Its value comes from the caller,
 * and one of any other type used to be read out of the union as a pointer
 * - so a PMIX_SERVER_URI, PMIX_TCP_URI, PMIX_TOOL_ATTACHMENT_FILE,
 * PMIX_SERVER_NSPACE or PMIX_CONNECTION_ORDER holding a bool took
 * PMIx_tool_init down with SIGSEGV. */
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

pmix_status_t pmix_ptl_base_connect_to_peer(struct pmix_peer_t *pr,
                                            pmix_info_t *info, size_t ninfo,
                                            char **suriout)
{
    char *suri = NULL, *evar;
    char *filename, *nspace = NULL;
    char **order = NULL;
    const char* tmp;
    pmix_rank_t rank = PMIX_RANK_WILDCARD;
    char *p = NULL, *server_nspace = NULL, *rendfile = NULL;
    int rc;
    size_t n, m;
    pid_t pid = 0;
    pmix_list_t ilist;
    pmix_info_caddy_t *kv;
    pmix_info_t *iptr = NULL, mypidinfo, mycmdlineinfo, launcher;
    pmix_info_t realuid, effectiveuid, realgid, effectivegid;
    size_t niptr = 0;
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    bool optional = false;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: connecting to server");

    /* every path out hands back the URI it got as far as - none, yet */
    *suriout = NULL;

    /* the URI an earlier connect was given is not this one's */
    free(pmix_ptl_base.uri);
    pmix_ptl_base.uri = NULL;

    /* check for common directives */
    rc = pmix_ptl_base_check_directives(info, ninfo);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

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
                if (!is_string_value(&info[n])) {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto badinput;
                }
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
                    tmp = pmix_attributes_lookup(order[m]);
                    if (NULL == tmp) {
                        /* they named something that isn't an attribute */
                        pmix_show_help("help-ptl-base.txt", "unknown-attribute", true,
                                       order[m], PMIX_CONNECTION_ORDER);
                        rc = PMIX_ERR_BAD_PARAM;
                        goto badinput;
                    }
                    free(order[m]);
                    order[m] = strdup(tmp);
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
                /* read as a number: a value of the wrong type used to be
                 * taken from the union as whatever bits it held, and a pid
                 * that means nothing still sends us searching for it */
                PMIX_VALUE_GET_NUMBER(rc, &info[n].value, pid, pid_t);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_NSPACE)) {
                if (!is_string_value(&info[n])) {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto badinput;
                }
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
                if (!is_string_value(&info[n])) {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto badinput;
                }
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

            } else if (PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)
                       && PMIX_CHECK_KEY(&info[n], PMIX_LAUNCHER_RENDEZVOUS_FILE)) {
                if (!is_string_value(&info[n])) {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto badinput;
                }
                if (NULL != pmix_ptl_base.rendezvous_filename) {
                    free(pmix_ptl_base.rendezvous_filename);
                }
                pmix_ptl_base.rendezvous_filename = strdup(info[n].value.data.string);
                if (NULL == pmix_ptl_base.rendezvous_filename) {
                    rc = PMIX_ERR_NOMEM;
                    goto badinput;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_TOOL_CONNECT_OPTIONAL)) {
                optional = PMIX_INFO_TRUE(&info[n]);

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_TIMEOUT)) {
                /* the bound on this connect: a positive count of seconds.
                 * Zero leaves ptl_base_handshake_wait_time in force */
                PMIX_VALUE_GET_NUMBER(rc, &info[n].value, pmix_ptl_base.connect_wait, int);
                if (PMIX_SUCCESS != rc || 0 > pmix_ptl_base.connect_wait) {
                    pmix_ptl_base.connect_wait = 0;
                    rc = PMIX_ERR_BAD_PARAM;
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
            rc = tryfile(peer, &nspace, &rank, &suri, optional, false, &pmix_ptl_base.uri[5]);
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
        goto complete;
    }

    /* if they gave us a rendezvous file, use it */
    if (NULL != rendfile) {
        rc = tryfile(peer, &nspace, &rank, &suri, optional, false, rendfile);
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
            if (0 == strcmp(order[n], PMIX_CONNECT_TO_SYSTEM) ||
                0 == strcmp(order[n], PMIX_CONNECT_SYSTEM_FIRST)) {
                if (0 > asprintf(&filename, "%s/pmix.sys.%s", pmix_ptl_base.system_tmpdir,
                                 pmix_globals.hostname)) {
                    rc = PMIX_ERR_NOMEM;
                    goto cleanup;
                }
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "ptl:tool:tool looking for system server at %s", filename);
                rc = tryfile(peer, &nspace, &rank, &suri, optional, true, filename);
                free(filename);
                if (PMIX_SUCCESS == rc) {
                    PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
                    goto complete;
                }
                if (0 == strcmp(order[n], PMIX_CONNECT_TO_SYSTEM)) {
                    if (!optional) {
                        // not optional, so report error
                        goto cleanup;
                    }
                }

            } else if (0 == strcmp(order[n], PMIX_CONNECT_TO_SCHEDULER)) {
                if (0 > asprintf(&filename, "%s/pmix.sched.%s",
                                 pmix_ptl_base.system_tmpdir,
                                 pmix_globals.hostname)) {
                    rc = PMIX_ERR_NOMEM;
                    goto cleanup;
                }
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "ptl:tool:tool looking for scheduler at %s", filename);
                rc = tryfile(peer, &nspace, &rank, &suri, optional, true, filename);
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
                if (0 > asprintf(&filename, "%s/pmix.sysctrlr.%s",
                                 pmix_ptl_base.system_tmpdir,
                                 pmix_globals.hostname)) {
                    rc = PMIX_ERR_NOMEM;
                    goto cleanup;
                }
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "ptl:tool:tool looking for system controller at %s", filename);
                rc = tryfile(peer, &nspace, &rank, &suri, optional, true, filename);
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
        if (0 > asprintf(&filename, "pmix.%s.tool.%d", pmix_globals.hostname, pid)) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:tool searching for given session server %s", filename);
        rc = trysearch(peer, &nspace, &rank, &suri, filename, true, iptr, niptr, optional);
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
        if (0 > asprintf(&filename, "pmix.%s.tool.%s", pmix_globals.hostname, server_nspace)) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:tool searching for given nspace server %s", filename);
        rc = trysearch(peer, &nspace, &rank, &suri, filename, true, iptr, niptr, optional);
        free(filename);
        if (PMIX_SUCCESS != rc) {
            /* since they gave us a specific nspace and we couldn't
             * connect to it, return an error */
            goto cleanup;
        }
        PMIX_SET_PEER_TYPE(peer, PMIX_PROC_SERVER);
        goto complete;
    }

    /* see if we are a client of some server */
    rc = pmix_ptl_base_check_server_uris(peer, &evar);
    if (PMIX_SUCCESS == rc) {
        PMIX_SET_PEER_TYPE(pmix_globals.mypeer, PMIX_PROC_CLIENT_TOOL);
        rc = pmix_ptl_base_parse_uri(evar, &nspace, &rank, &suri);
        if (PMIX_SUCCESS != rc) {
            goto cleanup;
        }
        goto complete;
    } else if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) ||
               PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        /* we aren't a client, so we will search to see what session-level
         * tools are available to this user. We will take the first connection
         * that succeeds - this is based on the likelihood that there is only
         * one session per user on a node */

        if (0 > asprintf(&filename, "pmix.%s.tool", pmix_globals.hostname)) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:tool searching for session server %s", filename);
        rc = trysearch(peer, &nspace, &rank, &suri, filename, false, iptr, niptr, optional);
        free(filename);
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
    rc = pmix_ptl_base_make_connection(peer, suri, iptr, niptr);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "tool_peer_try_connect: Connection across to server succeeded");

    rc = pmix_ptl_base_complete_connection(peer, nspace, rank);

cleanup:
    /* the bound was for this connect alone */
    pmix_ptl_base.connect_wait = 0;
    *suriout = suri;
    if (NULL != nspace) {
        free(nspace);
    }
    if (NULL != iptr) {
        PMIX_INFO_FREE(iptr, niptr);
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
