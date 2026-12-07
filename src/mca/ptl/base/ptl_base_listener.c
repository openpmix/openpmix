/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "src/include/pmix_socket_errno.h"
#include "src/include/pmix_stdint.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#include <fcntl.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#ifdef HAVE_SYS_UN_H
#    include <sys/un.h>
#endif
#ifdef HAVE_SYS_UIO_H
#    include <sys/uio.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <ctype.h>
#include <signal.h>
#include <sys/resource.h>
#include <dirent.h>
#include <sys/stat.h>
#include <event.h>
#include <pthread.h>

#include "src/class/pmix_list.h"
#include "src/include/pmix_socket_errno.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_string_copy.h"

#include "src/mca/ptl/base/base.h"

// local connection handler
static void connection_event_handler(int incoming_sd, short flags, void *cbdata);

// local value for connection support
static bool setup_complete = false;

/* Bind the socket and publish how to reach it, but do not yet answer.
 *
 * This is deliberately separate from arming the accept event below. The
 * two used to be one call, and that put the moment an outside process
 * could schedule work on our progress thread in the *middle* of the
 * caller's init: pmix_rte_init() ends by starting that thread, so
 * everything an init does afterwards runs on the caller's thread, while
 * a connection handler on the progress thread extends
 * pmix_globals.nspaces, pmix_server_globals.clients and the gds tracker
 * lists. gds/hash takes no lock; it is correct only because everything
 * that touches it is meant to be on one thread.
 *
 * Splitting it here rather than simply moving the whole call to the foot
 * of init keeps the URI and the rendezvous file where they were - a
 * launcher that attaches to a parent partway through its own init has to
 * have a URI of its own to offer it. A peer that connects in the
 * meantime is not refused: the socket is bound and listening as far as
 * the kernel is concerned, so its connection waits in the backlog until
 * we start accepting. */
pmix_status_t pmix_ptl_base_create_listener(pmix_info_t info[], size_t ninfo)
{
    pmix_status_t rc;

    /* setup the listener */
    if (!setup_complete) {
        rc = pmix_ptl.setup_listener(info, ninfo);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    setup_complete = true;

    return PMIX_SUCCESS;
}

/* stop accepting on lt, whether it is armed or waiting out a pause */
static void disarm_listener(pmix_listener_t *lt)
{
    if (lt->active) {
        pmix_event_del(&lt->ev);
        lt->active = false;
    }
    if (lt->paused) {
        pmix_event_evtimer_del(&lt->retry_ev);
        lt->paused = false;
    }
}

/* Close and forget a connection that has not started its connect-ack */
static void drop_pending_connection(pmix_pending_connection_t *pnd)
{
    pmix_event_del(&pnd->ev);
    pmix_list_remove_item(&pmix_ptl_base.pending_connections, &pnd->super);
    CLOSE_THE_SOCKET(pnd->sd);
    PMIX_RELEASE(pnd);
}

/* How many connections may be waiting to start their connect-ack at once.
 * Each holds a descriptor, and a peer need not have a credential to open
 * one, so by default they get a quarter of the descriptors we have - the
 * rest stay for connected clients, IOF and the files we open. Read here
 * rather than at register, so a host that raises its limit during init is
 * counted with the limit it raised */
static int pending_cap(void)
{
    struct rlimit rl;

    if (0 > pmix_ptl_base.max_pending_connections) {
        return 0;
    }
    if (0 < pmix_ptl_base.max_pending_connections) {
        return pmix_ptl_base.max_pending_connections;
    }
    if (0 == getrlimit(RLIMIT_NOFILE, &rl) && RLIM_INFINITY != rl.rlim_cur) {
        if (4 > rl.rlim_cur) {
            return 1;
        }
        if ((rlim_t) INT_MAX < rl.rlim_cur / 4) {
            return INT_MAX;
        }
        return (int) (rl.rlim_cur / 4);
    }
    /* no limit we can see, so none we can run into */
    return 0;
}

/* Begin answering the connections the kernel has been holding for us.
 *
 * Call this at the foot of init, once there is nothing left for the
 * caller's thread to do to shared state. It is a no-op when no listener
 * was ever created - a tool that is not acting as a server never calls
 * pmix_ptl_base_create_listener - so the call site need not be
 * conditional. */
void pmix_ptl_base_start_listening(void)
{
    pmix_listener_t *lt = &pmix_ptl_base.listener;

    if (lt->active || 0 > lt->socket) {
        return;
    }

    pmix_ptl_base.pending_cap = pending_cap();
    pmix_event_set(pmix_globals.evbase, &lt->ev, lt->socket,
                   PMIX_EV_READ|PMIX_EV_PERSIST,
                   connection_event_handler, 0);
    lt->active = true;
    pmix_event_add(&lt->ev, 0);
}

void pmix_ptl_base_stop_listening(void)
{
    pmix_listener_t *lt = &pmix_ptl_base.listener;

    pmix_pending_connection_t *pnd;

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "listen_thread: shutdown");

    /* connections that never started their connect-ack go with us */
    while (NULL != (pnd = (pmix_pending_connection_t *) pmix_list_get_first(&pmix_ptl_base.pending_connections)) &&
           (void *) pnd != (void *) pmix_list_get_end(&pmix_ptl_base.pending_connections)) {
        drop_pending_connection(pnd);
    }

    /* A paused listener is not active, but its socket is still open and
     * its retry timer still armed - so this cannot stop at "not active" */
    if (!lt->active && !lt->paused) {
        /* nothing we need do */
        return;
    }
    disarm_listener(lt);
    /* close the socket to remove the connection points */
    CLOSE_THE_SOCKET(lt->socket);
    lt->socket = -1;
}

/* Stop accepting for good, after an accept() failure we cannot retry.
 *
 * All three pieces go together. The handler used to close only the
 * descriptor it was handed, which left the event registered, the listener
 * marked active, and lt->socket naming a number the kernel was free to
 * hand out again - to a client socket or an IOF pipe. The stale event then
 * fired on that reuse and called accept() on it, and finalize closed it,
 * so the failure took some unrelated descriptor down with it. */
static void abandon_listener(pmix_listener_t *lt)
{
    disarm_listener(lt);
    CLOSE_THE_SOCKET(lt->socket);
}

/* An error accept() reports when it cannot go on: one of these is retried
 * this many times, a second apart, before the listener is abandoned. A
 * minute is longer than anyone waits on a connection */
#define PMIX_PTL_ACCEPT_MAX_RETRIES 60

static void resume_listener(int sd, short args, void *cbdata)
{
    pmix_listener_t *lt = (pmix_listener_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    lt->paused = false;
    if (!lt->active && 0 <= lt->socket) {
        lt->active = true;
        pmix_event_add(&lt->ev, 0);
    }
}

/* Stop accepting on lt for a second, leaving the socket open. On Linux the
 * connection whose accept() failed stays in the backlog, so the event would
 * fire again at once for as long as the error lasts, and the connection is
 * accepted when we resume. BSD-derived systems, macOS among them, take it
 * off the backlog and close it - the peer sees its connection closed - so
 * there the pause is for the connections that follow */
static void pause_listener(pmix_listener_t *lt)
{
    struct timeval tv = {1, 0};

    if (lt->active) {
        pmix_event_del(&lt->ev);
        lt->active = false;
    }
    if (!lt->paused) {
        pmix_event_evtimer_set(pmix_globals.evbase, &lt->retry_ev, resume_listener, lt);
        lt->paused = true;
    }
    pmix_event_evtimer_add(&lt->retry_ev, &tv);
}

void pmix_ptl_base_accept_failed(pmix_listener_t *lt, int err)
{
    const char *why;

    /* Errors that concern only the connection being accepted. Besides
     * the obvious ones, a connection that was reset or hit a network
     * error while it waited in the backlog is reported by accept() on
     * some systems - Linux documents that these are to be retried like
     * EAGAIN. None of them says anything about the listening socket */
    if (EINTR == err || EAGAIN == err || EWOULDBLOCK == err ||
        ECONNABORTED == err || EPROTO == err ||
        ENETDOWN == err || ENETUNREACH == err ||
        EHOSTUNREACH == err || EHOSTDOWN == err) {
        return;
    }

    /* The descriptor is no longer our socket. Nothing is gained by trying
     * it again, and a number we keep may be handed to something else */
    if (EBADF == err || ENOTSOCK == err) {
        pmix_show_help("help-ptl-base.txt", "accept failed", true,
                       pmix_globals.hostname, err, strerror(err),
                       "The listening socket is gone; no further connections "
                       "will be accepted");
        abandon_listener(lt);
        return;
    }

    /* Out of descriptors or memory. That clears as connections finish or
     * close, so it is retried for as long as it lasts */
    if (EMFILE == err || ENFILE == err || ENOBUFS == err || ENOMEM == err) {
        if (!lt->warned) {
            PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
            why = (ENOBUFS == err || ENOMEM == err) ? "Out of memory" : "Out of file descriptors";
            pmix_show_help("help-ptl-base.txt", "accept failed", true,
                           pmix_globals.hostname, err, strerror(err), why);
            lt->warned = true;
        }
        pause_listener(lt);
        return;
    }

    /* Anything else may or may not clear, so it is retried for a while */
    if (PMIX_PTL_ACCEPT_MAX_RETRIES <= lt->nretries) {
        pmix_show_help("help-ptl-base.txt", "accept failed", true,
                       pmix_globals.hostname, err, strerror(err),
                       "Still failing after a minute of retries; no further "
                       "connections will be accepted");
        abandon_listener(lt);
        return;
    }
    if (!lt->warned) {
        pmix_show_help("help-ptl-base.txt", "accept failed", true,
                       pmix_globals.hostname, err, strerror(err),
                       "Unknown cause; retrying once a second for up to a minute");
        lt->warned = true;
    }
    ++lt->nretries;
    pause_listener(lt);
}

/* The peer has started its connect-ack: it is no longer waiting, so take
 * it off the list before the connection handler gets it */
static void pending_ready(int sd, short args, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;

    pmix_list_remove_item(&pmix_ptl_base.pending_connections, &pnd->super);
    pmix_ptl_base.listener.cbfunc(sd, args, pnd);
}

/*
 * Handler for accepting connections from the event library
 */
static void connection_event_handler(int incoming_sd, short flags, void *cbdata)
{
    struct sockaddr_storage addr;
    pmix_socklen_t addrlen = sizeof(addr);
    int sd;
    pmix_pending_connection_t *pending_connection, *pnd;
    pmix_listener_t *lt = &pmix_ptl_base.listener;
    PMIX_HIDE_UNUSED_PARAMS(flags, cbdata);

    /* the address is only printed, but an IPv6 peer's does not fit in a
     * plain struct sockaddr - it was truncated, and then read past the
     * end of the stack variable to print it */
    sd = accept(incoming_sd, (struct sockaddr *) &addr, &addrlen);
    pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                        "connection_event_handler: working connection "
                        "(%d, %d) %s:%d\n",
                        sd, pmix_socket_errno,
                        pmix_net_get_hostname((struct sockaddr *) &addr),
                        pmix_net_get_port((struct sockaddr *) &addr));
    if (sd < 0) {
        pmix_ptl_base_accept_failed(lt, pmix_socket_errno);
        return;
    }
    /* whatever was failing has cleared */
    lt->nretries = 0;
    lt->warned = false;

    /* this descriptor is ready to be read, which means a connection
     * request has been received - so harvest it. All we want to do
     * here is accept the connection and push the info onto the event
     * library for subsequent processing - we don't want to actually
     * process the connection here as it takes too long, and so the
     * OS might start rejecting connections due to timeout.
     */
    pending_connection = PMIX_NEW(pmix_pending_connection_t);
    if (NULL == pending_connection) {
        CLOSE_THE_SOCKET(sd);
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    pending_connection->protocol = lt->protocol;
    pending_connection->sd = sd;

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "connection_event_handler: new connection: (%d, %d)", pending_connection->sd,
                        pmix_socket_errno);

    /* Do not run the connection handler until the peer has actually sent
     * something. The handler reads the connect-ack with blocking recvs on
     * the progress thread, so running it the moment the connection is
     * accepted let any process that could reach the listener - or a tool
     * suspended between its connect() and its send - hold the progress
     * thread, and with it every client of this server, for as long as it
     * stayed silent. Waiting for readability costs nothing while the peer
     * is idle, and a peer that closes without sending still wakes us, so
     * the handler's error path reclaims the socket as before. A peer that
     * sends part of a request and then stalls is bounded by the receive
     * timeout the handler sets. */
    pmix_event_assign(&pending_connection->ev, pmix_globals.evbase,
                      sd, EV_READ,
                      pending_ready, pending_connection);
    /* post the object */
    PMIX_POST_OBJECT(pending_connection);
    if (0 != pmix_event_add(&pending_connection->ev, NULL)) {
        /* nothing will ever service this connection */
        PMIX_ERROR_LOG(PMIX_ERROR);
        CLOSE_THE_SOCKET(pending_connection->sd);
        PMIX_RELEASE(pending_connection);
        return;
    }
    /* A connection waiting to start its connect-ack costs nothing but a
     * descriptor, but it costs one for as long as the peer likes, and
     * anything that can reach the listener can open more. So they are
     * capped. At the cap, make room by dropping the connection that has
     * waited longest - the list is in accept order. A process that means
     * to connect sends its connect-ack at once, so it is not the one still
     * waiting; refusing the new connection instead would let whoever
     * holds the cap keep everyone else out */
    if (0 < pmix_ptl_base.pending_cap &&
        (size_t) pmix_ptl_base.pending_cap <= pmix_list_get_size(&pmix_ptl_base.pending_connections)) {
        pnd = (pmix_pending_connection_t *) pmix_list_get_first(&pmix_ptl_base.pending_connections);
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:listener: %d connections have not started their "
                            "connect-ack - dropping the oldest, on socket %d",
                            pmix_ptl_base.pending_cap, pnd->sd);
        drop_pending_connection(pnd);
    }
    pmix_list_append(&pmix_ptl_base.pending_connections, &pending_connection->super);
}


/* Whether the directory fd is open on (O_RDONLY) has nothing in it */
static bool dir_is_empty(int fd)
{
    DIR *dp;
    struct dirent *ep;
    bool empty = true;
    int dfd;

    dfd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (0 > dfd) {
        return false;
    }
    dp = fdopendir(dfd);
    if (NULL == dp) {
        close(dfd);
        return false;
    }
    while (NULL != (ep = readdir(dp))) {
        if (0 != strcmp(ep->d_name, ".") && 0 != strcmp(ep->d_name, "..")) {
            empty = false;
            break;
        }
    }
    closedir(dp);
    return empty;
}

/* Hold on to a directory we just made, so that finalize can remove it
 * from wherever it has come to be: a descriptor on the directory that
 * holds it, its name there, and one on the directory itself, which keeps
 * it from being replaced by another with the same identity. Only while
 * that name in that parent leads to the directory dirfd is open on, and
 * it is ours and empty - the directory just made. It is given the mode
 * asked for, whatever the umask took from it. Otherwise nothing is held
 * and the directory is left at finalize */
static void hold_made_dir(pmix_ptl_made_dir_t *made, const char *dirname, int dirfd,
                          mode_t mode)
{
    char *clean = NULL, *parent = NULL;
    const char *base;
    struct stat given, there;
    size_t len;
    int pfd = -1, fd = -1;

    if (0 <= made->parentfd) {
        return;
    }
    /* "dir/" names dir: its last component is before the separators */
    clean = strdup(dirname);
    if (NULL == clean) {
        goto leave;
    }
    len = strlen(clean);
    while (1 < len && PMIX_PATH_SEP[0] == clean[len - 1]) {
        clean[--len] = '\0';
    }
    base = strrchr(clean, PMIX_PATH_SEP[0]);
    base = (NULL == base) ? clean : base + 1;
    if ('\0' == base[0] || 0 == strcmp(base, ".") || 0 == strcmp(base, "..") ||
        0 != fstat(dirfd, &given)) {
        goto leave;
    }
    parent = pmix_dirname(clean);
    if (NULL == parent) {
        goto leave;
    }
    pfd = pmix_os_dirpath_open_dir(parent);
    if (0 > pfd) {
        goto leave;
    }
    fd = openat(pfd, base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (0 > fd || 0 != fstat(fd, &there) ||
        there.st_dev != given.st_dev || there.st_ino != given.st_ino ||
        geteuid() != there.st_uid || !dir_is_empty(fd) ||
        0 != fchmod(fd, mode | (there.st_mode & S_ISGID)) || 0 != fstat(fd, &made->st) ||
        NULL == (made->name = strdup(base)) || NULL == (made->path = strdup(clean))) {
        goto leave;
    }
    made->parentfd = pfd;
    made->fd = fd;
    free(parent);
    free(clean);
    return;

leave:
    free(made->name);
    made->name = NULL;
    if (0 <= fd) {
        close(fd);
    }
    if (0 <= pfd) {
        close(pfd);
    }
    free(parent);
    free(clean);
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: the directory %s will be left at finalize", dirname);
}

/* Open a directory a server puts its files in, making it with the given
 * mode if it is not there. One this call makes is held in `made`, if
 * given, which pmix_ptl_close removes from wherever it has come to be. The descriptor,
 * close-on-exec; or -1 with *rc saying why - PMIX_ERR_SILENT once
 * reported */
static int open_dir(const char *dirname, mode_t mode, pmix_ptl_made_dir_t *made,
                    pmix_status_t *rc)
{
    int dirfd;

    *rc = pmix_os_dirpath_create(dirname, mode);
    if (PMIX_ERR_SILENT == *rc) {
        // error has already been reported
        return -1;
    }
    if (PMIX_SUCCESS != *rc && PMIX_ERR_EXISTS != *rc) {
        PMIX_ERROR_LOG(*rc);
        return -1;
    }

    /* The directory is the one we were given, and is trusted as such.
     * Open it once and do everything from here on - including the
     * removal at finalize - relative to that descriptor, so the
     * directory a file is created in is the one it is removed from,
     * whatever the name comes to lead to in the meantime */
    dirfd = pmix_os_dirpath_open_dir(dirname);
    if (0 > dirfd) {
        pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                       dirname, strerror(errno));
        *rc = PMIX_ERR_SILENT;
        return -1;
    }
    if (PMIX_SUCCESS == *rc && NULL != made) {
        // do not change the created flag if the directory
        // already exists as we don't know if we previously
        // created it or it already existed. Success is returned
        // only when we created the directory ourselves
        made->created = true;
        hold_made_dir(made, dirname, dirfd, mode);
    }
    *rc = PMIX_SUCCESS;
    return dirfd;
}

/* Hold the directory the report file was written in, provided its name
 * there leads to the file we wrote. Otherwise the file is left at
 * finalize */
static void hold_report_file(const struct stat *wrote)
{
    char *dirname;
    const char *base;
    struct stat there;
    int fd;

    if (0 <= pmix_ptl_base.urifile_dirfd) {
        close(pmix_ptl_base.urifile_dirfd);
        pmix_ptl_base.urifile_dirfd = -1;
    }
    base = strrchr(pmix_ptl_base.urifile, PMIX_PATH_SEP[0]);
    base = (NULL == base) ? pmix_ptl_base.urifile : base + 1;
    dirname = pmix_dirname(pmix_ptl_base.urifile);
    fd = (NULL == dirname) ? -1 : pmix_os_dirpath_open_dir(dirname);
    free(dirname);
    if (0 <= pmix_ptl_base.urifile_fd) {
        close(pmix_ptl_base.urifile_fd);
        pmix_ptl_base.urifile_fd = -1;
    }
    /* and one on the file, so that its identity stays its own */
    if (0 <= fd) {
        pmix_ptl_base.urifile_fd = openat(fd, base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    }
    if (0 > fd || 0 > pmix_ptl_base.urifile_fd ||
        0 != fstat(pmix_ptl_base.urifile_fd, &there) ||
        there.st_dev != wrote->st_dev || there.st_ino != wrote->st_ino) {
        if (0 <= fd) {
            close(fd);
        }
        if (0 <= pmix_ptl_base.urifile_fd) {
            close(pmix_ptl_base.urifile_fd);
            pmix_ptl_base.urifile_fd = -1;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: the report file %s will be left at finalize",
                            pmix_ptl_base.urifile);
        return;
    }
    pmix_ptl_base.urifile_st = *wrote;
    pmix_ptl_base.urifile_dirfd = fd;
}

/* A rendezvous file is removed by pmix_ptl_close when we finalize, so
 * a server that was killed or that crashed leaves its file behind. As
 * the file records the pid of the process that created it, we can tell
 * a stale file from one belonging to a still-running server - and
 * reclaim the stale one instead of refusing to start.
 *
 * Returns a string describing the live owner of the given file, or
 * NULL if the file has no live owner (i.e., it is stale and can be
 * reclaimed). The caller must free any returned string.
 */
static char *rndz_file_owner(int dirfd, const char *name)
{
    FILE *fp;
    struct stat buf;
    char *line, *owner = NULL;
    pid_t pid = 0;
    bool havepid = false;
    int fd, n;

    /* the file holds the uri, the version, the pid of the process
     * that wrote it, its uid:gid, and a timestamp - one per line.
     * We only care about the pid.
     *
     * It is read relative to the directory we checked, and not thru a
     * symlink. O_NONBLOCK keeps a FIFO at the name from stalling us in
     * the open, and anything that is not a regular file is not one we
     * wrote. In each case we cannot identify an owner, so treat it as
     * stale - if it truly is in use, then the removal below will fail
     * and we will report that instead */
    fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (0 > fd) {
        return NULL;
    }
    if (0 != fstat(fd, &buf) || !S_ISREG(buf.st_mode)) {
        close(fd);
        return NULL;
    }
    fp = fdopen(fd, "r");
    if (NULL == fp) {
        close(fd);
        return NULL;
    }
    for (n = 0; n < 3; n++) {
        line = pmix_getline(fp);
        if (NULL == line) {
            /* the file was never completely written - e.g., its
             * creator died partway thru doing so */
            break;
        }
        if (2 == n) {
            /* a pid that does not fit in a pid_t is no pid - see
             * pmix_ptl_base_rndz_pid */
            havepid = pmix_ptl_base_rndz_pid(line, &pid);
        }
        free(line);
    }
    fclose(fp);

    if (!havepid) {
        return NULL;
    }
    /* if that process is gone - or is us, who did not write it - the file
     * is a leftover; if it is still running, the file is in use and we
     * must not touch it */
    if (pmix_ptl_base_pid_gone(pid)) {
        return NULL;
    }
    pmix_asprintf(&owner, "pid %lu", (unsigned long) pid);
    return owner;
}

typedef struct {
    const char *role;
    const char *filename;
    int dirfd;
    bool reported;
    bool foreign;   // the file at the name is another user's
} rndz_reclaim_t;

/* A file already at a rendezvous name: if a live process owns it, then
 * another server holds this role and we must not disturb it -
 * otherwise it was left behind by an instance that is no longer running,
 * so reclaim it. Either refusal is explained here, and says so in
 * cbdata so the caller does not add a misleading message on top. */
static bool rndz_reclaim(const char *name, void *cbdata)
{
    rndz_reclaim_t *ctx = (rndz_reclaim_t *) cbdata;
    struct stat st;
    char *owner;

    /* A file of another user's - root's too, unless we are root - is not
     * ours to judge, whatever its pid says: it is never reclaimed, and
     * never taken as another server of ours in this role. We write no
     * file at the name, say why, and run on */
    if (0 == fstatat(ctx->dirfd, name, &st, AT_SYMLINK_NOFOLLOW) && geteuid() != st.st_uid) {
        pmix_show_help("help-ptl-base.txt", "rndz-file-foreign", true, ctx->role,
                       ctx->filename, (unsigned long) st.st_uid);
        ctx->foreign = true;
        ctx->reported = true;
        return false;
    }

    owner = rndz_file_owner(ctx->dirfd, name);
    if (NULL != owner) {
        pmix_show_help("help-ptl-base.txt", "rndz-file-in-use", true,
                       ctx->role, ctx->filename, owner);
        free(owner);
        ctx->reported = true;
        return false;
    }
    /* someone else beating us to the removal is fine - anything else
     * is not */
    if (0 != unlinkat(ctx->dirfd, name, 0) && ENOENT != errno) {
        pmix_show_help("help-ptl-base.txt", "rndz-file-stale", true,
                       ctx->role, ctx->filename, strerror(errno));
        ctx->reported = true;
        return false;
    }
    return true;
}

/* On success, *dirfd_out is left holding a descriptor on the file's
 * directory, which pmix_ptl_close uses to remove the file */
static pmix_status_t write_rndz_file(char *filename, char *uri, const char *role,
                                     pmix_ptl_made_dir_t *made, bool *file_created,
                                     int *dirfd_out)
{
    int fd, dirfd;
    char *dirname, *tmp;
    const char *base;
    time_t mytime;
    int rc;
    rndz_reclaim_t reclaim = {.role = role, .filename = filename, .dirfd = -1,
                              .reported = false, .foreign = false};
    mode_t mode;
    struct stat buf;

    base = strrchr(filename, PMIX_PATH_SEP[0]);
    base = (NULL == base) ? filename : base + 1;
    if ('\0' == base[0]) {
        /* the name ends in a separator, so it names no file */
        pmix_output(0, "Rendezvous file %s names a directory, not a file\n", filename);
        return PMIX_ERR_BAD_PARAM;
    }
    dirname = pmix_dirname(filename);
    if (NULL == dirname) {
        return PMIX_ERR_NOMEM;
    }

    /* The mode applies only if we have to create the directory, or to
     * one already there that is ours and closed to everyone else - see
     * pmix_os_dirpath_create(). Any other one - normally the tmpdir we
     * were given - is used as found: its permissions belong to whoever
     * named it */
    mode = S_IRWXU;
    if (pmix_ptl_base.allow_foreign_tools) {
        mode |= S_IXGRP | S_IRGRP | S_IXOTH | S_IROTH;
    }
    dirfd = open_dir(dirname, mode, made, &rc);
    if (0 > dirfd) {
        free(dirname);
        return rc;
    }
    /* a directory we were given may keep other users out, in which
     * case a foreign tool cannot reach the file however we mark it.
     * That is the directory owner's call, but say so for whoever is
     * wondering why their tool cannot find us */
    if (pmix_ptl_base.allow_foreign_tools &&
        0 == fstat(dirfd, &buf) &&
        (S_IXGRP | S_IXOTH) != (buf.st_mode & (S_IXGRP | S_IXOTH))) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: rendezvous directory %s has mode %04o - "
                            "tools under other user IDs may be unable to reach it",
                            dirname, (unsigned) (buf.st_mode & 07777));
    }
    free(dirname);
    reclaim.dirfd = dirfd;

    /* set the file mode */
    mode = S_IRUSR | S_IWUSR ;
    if (pmix_ptl_base.allow_foreign_tools) {
        mode |= S_IRGRP | S_IROTH;
    }
    /* if the file already exists, we get one chance to reclaim it as
     * stale and try the create again */
    fd = pmix_os_dirpath_create_file_at(dirfd, base, O_RDWR, mode, rndz_reclaim, &reclaim);
    if (0 > fd) {
        *file_created = false;
        close(dirfd);
        if (reclaim.foreign) {
            /* reported - and not ours to stop over */
            return PMIX_SUCCESS;
        }
        if (reclaim.reported) {
            return PMIX_ERR_SILENT;
        }
        if (EEXIST == errno) {
            /* another process recreated the file while we were
             * reclaiming it */
            pmix_show_help("help-ptl-base.txt", "rndz-file-in-use", true,
                           role, filename, "another process");
            return PMIX_ERR_SILENT;
        }
        pmix_output(0, "Impossible to open the file %s in write mode\n", filename);
        PMIX_ERROR_LOG(PMIX_ERR_FILE_OPEN_FAILURE);
        return PMIX_ERR_FILE_OPEN_FAILURE;
    }

    /* output the information */
    mytime = time(NULL);
    if (0 > pmix_asprintf(&tmp, "%s\n%s\n%lu\n%lu:%lu\n%s\n",
                          uri, PMIX_VERSION, (unsigned long)pmix_globals.pid,
                          (unsigned long)pmix_globals.uid,
                          (unsigned long)pmix_globals.gid,
                          ctime(&mytime))) {
        /* nothing has been written, so do not leave an empty file behind
         * for a peer to read as a server that died partway thru */
        close(fd);
        unlinkat(dirfd, base, 0);
        close(dirfd);
        *file_created = false;
        return PMIX_ERR_NOMEM;
    }
    /* a short write leaves a file a peer will read as truncated, which
     * is indistinguishable from the creator having died partway thru
     * writing it - so treat it exactly like a failure */
    rc = write(fd, tmp, strlen(tmp));
    if (0 > rc || (size_t) rc != strlen(tmp)) {
        PMIX_ERROR_LOG(PMIX_ERR_FILE_WRITE_FAILURE);
        *file_created = false;
        pmix_free(tmp);
        close(fd);
        unlinkat(dirfd, base, 0);
        close(dirfd);
        return PMIX_ERR_FILE_WRITE_FAILURE;
    }
    pmix_free(tmp);
    close(fd);
    if (0 <= *dirfd_out) {
        close(*dirfd_out);
    }
    *dirfd_out = dirfd;
    *file_created = true;
    return PMIX_SUCCESS;
}

/* Replace a string global from a directive. These come straight from the
 * host, and the key says what the value should be, never what it is: a
 * value of any other type was read out of the union as a pointer and
 * handed to strdup. Returns false, with *rc set, if the directive cannot
 * be used. */
static bool replace_string(const pmix_info_t *info, char **target, int *rc)
{
    char *copy;

    if (PMIX_STRING != info->value.type || NULL == info->value.data.string) {
        pmix_output(0, "ptl:base:setup_listener: directive %s must be a non-NULL PMIX_STRING, "
                    "not %s", info->key, PMIx_Data_type_string(info->value.type));
        *rc = PMIX_ERR_BAD_PARAM;
        return false;
    }
    copy = strdup(info->value.data.string);
    if (NULL == copy) {
        *rc = PMIX_ERR_NOMEM;
        return false;
    }
    free(*target);
    *target = copy;
    return true;
}

/* A port directive is a single port number. Zero and a negative number
 * ask for the ephemeral port. A number too large to be a port is refused
 * rather than bound: the bind narrows it to 16 bits, so 70000 used to
 * listen on 4464. The value was also read out of the union as an int
 * whatever type it carried. */
static pmix_status_t port_directive(const pmix_info_t *info, int *port)
{
    pmix_status_t rc;
    int value;

    PMIX_VALUE_GET_NUMBER(rc, &info->value, value, int);
    if (PMIX_SUCCESS != rc) {
        pmix_output(0, "ptl:base:setup_listener: directive %s must be a number, not %s",
                    info->key, PMIx_Data_type_string(info->value.type));
        return PMIX_ERR_BAD_PARAM;
    }
    if (65535 < value) {
        pmix_output(0, "ptl:base:setup_listener: %s value %d is not a port number",
                    info->key, value);
        return PMIX_ERR_BAD_PARAM;
    }
    *port = (0 < value) ? value : 0;
    return PMIX_SUCCESS;
}

/* store our URI under the given key in our own datastore */
static pmix_status_t store_uri(const char *key, const char *uri)
{
    pmix_kval_t *urikv;
    pmix_status_t rc;

    PMIX_KVAL_NEW(urikv, key);
    if (NULL == urikv || NULL == urikv->key || NULL == urikv->value) {
        if (NULL != urikv) {
            PMIX_RELEASE(urikv);
        }
        return PMIX_ERR_NOMEM;
    }
    rc = PMIx_Value_load(urikv->value, uri, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(urikv);
        return rc;
    }
    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, PMIX_INTERNAL, urikv);
    PMIX_RELEASE(urikv); // maintain accounting
    return rc;
}

/* discover the available
 * interfaces, filter them thru any given directives, and select
 * the one we will listen on for connection requests. This will
 * be a loopback device by default, unless we are asked to support
 * tool connections - in that case, we will take a non-loopback
 * device by default, if one is available after filtering directives
 *
 * If we are a tool and were give a rendezvous file, then we first
 * check to see if it already exists. If it does, then this is the
 * connection info we are to use. If it doesn't, then this is the
 * name of the file we are to use to store our listener info.
 *
 * If we are a server and are given a rendezvous file, then that is
 * is the name of the file we are to use to store our listener info.
 */
pmix_status_t pmix_ptl_base_setup_listener(pmix_info_t info[], size_t ninfo)
{
    int flags = 0;
    pmix_listener_t *lt;
    int i, rc = 0, saveindex = -1, savelpbk = -1;
    char **interfaces = NULL, **candidates = NULL;
    bool including = false;
    char name[32];
    struct sockaddr_storage my_ss;
    int kindex;
    pmix_socklen_t addrlen;
    char *prefix;
    char myconnhost[PMIX_MAXHOSTNAMELEN] = {0};
    int myport;
    pid_t mypid;
    int outpipe;
    char *leftover;
    size_t n;
    FILE *fptst;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:tool setup_listener");

    for (n = 0; n < ninfo; n++) {
        if (0 == strcmp(info[n].key, PMIX_SERVER_SESSION_SUPPORT)) {
            pmix_ptl_base.session_tool = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_SYSTEM_SUPPORT)) {
            pmix_ptl_base.system_tool = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_ALLOW_FOREIGN_TOOLS)) {
            pmix_ptl_base.allow_foreign_tools = PMIX_INFO_TRUE(&info[n]);

        } else if (0 == strcmp(info[n].key, PMIX_SERVER_TOOL_SUPPORT)) {
            pmix_ptl_base.tool_support = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_REMOTE_CONNECTIONS)) {
            pmix_ptl_base.remote_connections = PMIX_INFO_TRUE(&info[n]);
            pmix_ptl_base.connections_specified = true;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_IF_INCLUDE)) {
            if (!replace_string(&info[n], &pmix_ptl_base.if_include, &rc)) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_IF_EXCLUDE)) {
            if (!replace_string(&info[n], &pmix_ptl_base.if_exclude, &rc)) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_IPV4_PORT)) {
            rc = port_directive(&info[n], &pmix_ptl_base.ipv4_port);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_IPV6_PORT)) {
            rc = port_directive(&info[n], &pmix_ptl_base.ipv6_port);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_DISABLE_IPV4)) {
            pmix_ptl_base.disable_ipv4_family = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_DISABLE_IPV6)) {
            pmix_ptl_base.disable_ipv6_family = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_REPORT_URI)) {
            if (!replace_string(&info[n], &pmix_ptl_base.report_uri, &rc)) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_TMPDIR)) {
            if (!replace_string(&info[n], &pmix_ptl_base.session_tmpdir, &rc)) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SYSTEM_TMPDIR)) {
            if (!replace_string(&info[n], &pmix_ptl_base.system_tmpdir, &rc)) {
                return rc;
            }
        }
    }

    if (NULL != pmix_ptl_base.if_include && NULL != pmix_ptl_base.if_exclude) {
        pmix_show_help("help-ptl-base.txt", "include-exclude", true, pmix_ptl_base.if_include,
                       pmix_ptl_base.if_exclude);
        return PMIX_ERR_SILENT;
    }

    /* the tmpdirs are where our rendezvous files and their directories
     * go, and tools find us by them: one another user could change is
     * reported before anything is made in it */
    rc = pmix_ptl_base_check_tmpdirs();
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    lt = &pmix_ptl_base.listener;

    /* if interface include was given, construct a list
     * of those interfaces which match the specifications - remember,
     * the includes could be given as named interfaces, IP addrs, or
     * subnet+mask
     */
    if (NULL != pmix_ptl_base.if_include) {
        interfaces = pmix_ptl_base_split_and_resolve(pmix_ptl_base.if_include, "include");
        including = true;
    } else if (NULL != pmix_ptl_base.if_exclude) {
        interfaces = pmix_ptl_base_split_and_resolve(pmix_ptl_base.if_exclude, "exclude");
        including = false;
    }

    /* look at all available interfaces and pick one - we default to a
     * loopback interface if available, but otherwise pick the first
     * available interface since we are only talking locally */
    for (i = pmix_ifbegin(); i >= 0; i = pmix_ifnext(i)) {
        if (PMIX_SUCCESS != pmix_ifindextoaddr(i, (struct sockaddr *) &my_ss, sizeof(my_ss))) {
            pmix_output(0, "ptl_tool: problems getting address for index %i (kernel index %i)\n", i,
                        pmix_ifindextokindex(i));
            continue;
        }
        /* ignore non-ip4/6 interfaces */
        if (AF_INET != my_ss.ss_family && AF_INET6 != my_ss.ss_family) {
            continue;
        }
        /* get the name for diagnostic purposes */
        pmix_ifindextoname(i, name, sizeof(name));

        /* ignore any virtual interfaces */
        if (0 == strncmp(name, "vir", 3)) {
            continue;
        }
        /* ignore any interfaces in a disabled family */
        if (AF_INET == my_ss.ss_family) {
            if (pmix_ptl_base.disable_ipv4_family) {
                continue;
            }
        } else if (AF_INET6 == my_ss.ss_family) {
            if (pmix_ptl_base.disable_ipv6_family) {
                continue;
            }
        } else {
            /* ignore any other type */
            continue;
        }

        /* get the kernel index */
        kindex = pmix_ifindextokindex(i);
        if (kindex <= 0) {
            continue;
        }

        // cache the candidates
        PMIx_Argv_append_nosize(&candidates, name);

        pmix_output_verbose(10, pmix_ptl_base_framework.framework_output,
                            "WORKING INTERFACE %d KERNEL INDEX %d FAMILY: %s", i, kindex,
                            (AF_INET == my_ss.ss_family) ? "V4" : "V6");
        /* handle include/exclude directives */
        if (NULL != interfaces) {
            /* check for match */
            rc = pmix_ifmatches(kindex, interfaces);
            /* if one of the network specifications isn't parseable, then
             * error out as we can't do what was requested
             */
            if (PMIX_ERR_FABRIC_NOT_PARSEABLE == rc) {
                pmix_show_help("help-ptl-base.txt", "not-parseable", true);
                PMIx_Argv_free(interfaces);
                PMIx_Argv_free(candidates);
                return PMIX_ERR_BAD_PARAM;
            }
            /* if we are including, then ignore this if not present */
            if (including) {
                if (PMIX_SUCCESS != rc) {
                    pmix_output_verbose(
                        10, pmix_ptl_base_framework.framework_output,
                        "ptl:tool:init rejecting interface %s (not in include list)", name);
                    continue;
                }
            } else {
                /* we are excluding, so ignore if present */
                if (PMIX_SUCCESS == rc) {
                    pmix_output_verbose(10, pmix_ptl_base_framework.framework_output,
                                        "ptl:tool:init rejecting interface %s (in exclude list)",
                                        name);
                    continue;
                }
            }
        }

        /* if this is the loopback device and they didn't enable
         * remote connections, then we are done */
        if (pmix_ifisloopback(i)) {
            pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                                "ptl:tool:init loopback interface %s found", name);
            if (savelpbk < 0) {
                savelpbk = i;
            }

        } else if (saveindex < 0) {
            saveindex = i;
        }
        if (0 <= savelpbk && 0 <= saveindex) {
            break;
        }
    }
    /* cleanup */
    if (NULL != interfaces) {
        PMIx_Argv_free(interfaces);
    }

    // if they enabled remote connections, then we must have a public
    // interface available to us
    if (pmix_ptl_base.remote_connections) {
        if (saveindex < 0) {
            prefix = PMIx_Argv_join(candidates, ',');
            pmix_show_help("help-ptl-base.txt", "no-remote-interfaces", true,
                            (NULL == pmix_ptl_base.if_include) ? "NULL" : pmix_ptl_base.if_include,
                            (NULL == pmix_ptl_base.if_exclude) ? "NULL" : pmix_ptl_base.if_exclude,
                            prefix);
            PMIx_Argv_free(candidates);
            free(prefix);
            return PMIX_ERR_SILENT;
        }
        // if we found a public interface, then just fall through and use it
        PMIx_Argv_free(candidates);

    } else {
        // if there are no loopback interfaces, and if they didn't specify
        // we shouldn't support remote connections, then take a public
        // interface if available
        if (savelpbk < 0) {
            if (!pmix_ptl_base.connections_specified) {
                // fallback to a public interface, if available
                if (saveindex < 0) {
                    // didn't find anything!
                    prefix = PMIx_Argv_join(candidates, ',');
                    pmix_show_help("help-ptl-base.txt", "no-available-interfaces", true,
                                    (NULL == pmix_ptl_base.if_include) ? "NULL" : pmix_ptl_base.if_include,
                                    (NULL == pmix_ptl_base.if_exclude) ? "NULL" : pmix_ptl_base.if_exclude,
                                    prefix);
                    PMIx_Argv_free(candidates);
                    free(prefix);
                    return PMIX_ERR_SILENT;
                } else {
                    // go ahead and use the public interface
                    PMIx_Argv_free(candidates);
                    goto complete;
                }
            } else {
                // they said not to allow remote connections, so we cannot
                // take a public interface
                prefix = PMIx_Argv_join(candidates, ',');
                pmix_show_help("help-ptl-base.txt", "no-loopback-interfaces", true,
                                (NULL == pmix_ptl_base.if_include) ? "NULL" : pmix_ptl_base.if_include,
                                (NULL == pmix_ptl_base.if_exclude) ? "NULL" : pmix_ptl_base.if_exclude,
                                prefix);
                PMIx_Argv_free(candidates);
                free(prefix);
                return PMIX_ERR_SILENT;
            }

        } else {
            // they didn't ask for remote support, and we found a loopback
            // interface, so use it
            saveindex = savelpbk;
            PMIx_Argv_free(candidates);
        }
    }


complete:
    /* save the connection */
    if (PMIX_SUCCESS
        != pmix_ifindextoaddr(saveindex, (struct sockaddr *) pmix_ptl_base.connection,
                              sizeof(struct sockaddr_storage))) {
        pmix_output(0, "ptl:base: problems getting address for kernel index %i\n",
                    pmix_ifindextokindex(saveindex));
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* set the port - the MCA parameter can still name one that does not
     * fit in 16 bits, and narrowing it would bind some other port instead */
    if (0 > pmix_ptl_base.ipv4_port || 65535 < pmix_ptl_base.ipv4_port ||
        0 > pmix_ptl_base.ipv6_port || 65535 < pmix_ptl_base.ipv6_port) {
        pmix_output(0, "ptl:base:setup_listener: port %d is not a port number",
                    (0 > pmix_ptl_base.ipv4_port || 65535 < pmix_ptl_base.ipv4_port)
                        ? pmix_ptl_base.ipv4_port : pmix_ptl_base.ipv6_port);
        return PMIX_ERR_BAD_PARAM;
    }
    if (AF_INET == pmix_ptl_base.connection->ss_family) {
        ((struct sockaddr_in *) pmix_ptl_base.connection)->sin_port = htons(pmix_ptl_base.ipv4_port);
        addrlen = sizeof(struct sockaddr_in);
        if (0 != pmix_ptl_base.ipv4_port) {
            flags = 1;
        }
    } else if (AF_INET6 == pmix_ptl_base.connection->ss_family) {
        ((struct sockaddr_in6 *) pmix_ptl_base.connection)->sin6_port = htons(pmix_ptl_base.ipv6_port);
        addrlen = sizeof(struct sockaddr_in6);
        if (0 != pmix_ptl_base.ipv6_port) {
            flags = 1;
        }
    } else {
        /* unrecognized family type - shouldn't be possible as we only
         * included IPv4 and IPv6 interfaces, but this is needed to
         * silence warnings */
        return PMIX_ERR_NOT_SUPPORTED;
    }

    lt->varname = strdup("PMIX_SERVER_URI41:PMIX_SERVER_URI4:PMIX_SERVER_URI3:"
                         "PMIX_SERVER_URI2:PMIX_SERVER_URI21");
    lt->protocol = PMIX_PROTOCOL_V2;
    lt->cbfunc = pmix_ptl_base_connection_handler;

    /* create a listen socket for incoming connection attempts */
    lt->socket = socket(pmix_ptl_base.connection->ss_family, SOCK_STREAM, 0);
    if (lt->socket < 0) {
        pmix_output(0, "ptl:base:create_listen: socket() failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
        rc = PMIX_ERR_OUT_OF_RESOURCE;
        goto sockerror;
    }

    /* set reusing ports flag */
    if (setsockopt(lt->socket, SOL_SOCKET, SO_REUSEADDR, (const char *) &flags, sizeof(flags))
        < 0) {
        pmix_output(0,
                    "ptl:base:create_listen: unable to set the "
                    "SO_REUSEADDR option (%s:%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
        rc = PMIX_ERROR;
        goto sockerror;
    }

    /* Set the socket to close-on-exec so that no children inherit
     * this FD */
    if (pmix_fd_set_cloexec(lt->socket) != PMIX_SUCCESS) {
        rc = PMIX_ERROR;
        goto sockerror;
    }

    if (bind(lt->socket, (struct sockaddr *) pmix_ptl_base.connection, addrlen) < 0) {
        pmix_output(0, "ptl:base:create_listen: bind() failed for socket %d "
                    "storage size %u: %s (%d)\n", lt->socket, (unsigned) addrlen,
                    strerror(pmix_socket_errno), pmix_socket_errno);
        rc = PMIX_ERROR;
        goto sockerror;
    }

    /* resolve assigned port */
    if (getsockname(lt->socket, (struct sockaddr *) pmix_ptl_base.connection, &addrlen) < 0) {
        pmix_output(0, "ptl:base:create_listen: getsockname(): %s (%d)",
                    strerror(pmix_socket_errno), pmix_socket_errno);
        rc = PMIX_ERROR;
        goto sockerror;
    }

    /* setup listen backlog to maximum allowed by kernel */
    if (listen(lt->socket, SOMAXCONN) < 0) {
        pmix_output(0, "ptl:base:create_listen: listen() failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
        rc = PMIX_ERROR;
        goto sockerror;
    }

    /* set socket up to be non-blocking, otherwise accept could block */
    if ((flags = fcntl(lt->socket, F_GETFL, 0)) < 0) {
        pmix_output(0, "ptl:base:create_listen: fcntl(F_GETFL) failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
        rc = PMIX_ERROR;
        goto sockerror;
    }
    flags |= O_NONBLOCK;
    if (fcntl(lt->socket, F_SETFL, flags) < 0) {
        pmix_output(0, "ptl:base:create_listen: fcntl(F_SETFL) failed: %s (%d)\n",
                    strerror(pmix_socket_errno), pmix_socket_errno);
        rc = PMIX_ERROR;
        goto sockerror;
    }

    if (AF_INET == pmix_ptl_base.connection->ss_family) {
        prefix = "tcp4://";
        myport = ntohs(((struct sockaddr_in *) pmix_ptl_base.connection)->sin_port);
        inet_ntop(AF_INET, &((struct sockaddr_in *) pmix_ptl_base.connection)->sin_addr,
                  myconnhost, PMIX_MAXHOSTNAMELEN - 1);
    } else if (AF_INET6 == pmix_ptl_base.connection->ss_family) {
        prefix = "tcp6://";
        myport = ntohs(((struct sockaddr_in6 *) pmix_ptl_base.connection)->sin6_port);
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *) pmix_ptl_base.connection)->sin6_addr,
                  myconnhost, PMIX_MAXHOSTNAMELEN - 1);
    } else {
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto sockerror;
    }

    if (0 > asprintf(&lt->uri, "%s.%u;%s%s:%d", pmix_globals.myid.nspace,
                     pmix_globals.myid.rank, prefix, myconnhost, myport)
        || NULL == lt->uri) {
        rc = PMIX_ERR_NOMEM;
        goto sockerror;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base URI %s", lt->uri);

    /* save the URI internally so we can report it - and a legacy copy
     * for older tools */
    rc = store_uri(PMIX_MYSERVER_URI, lt->uri);
    if (PMIX_SUCCESS == rc) {
        rc = store_uri(PMIX_SERVER_URI, lt->uri);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto sockerror;
    }

    /* an empty value names nowhere to report to */
    if (NULL != pmix_ptl_base.report_uri && '\0' != pmix_ptl_base.report_uri[0]) {
        /* if the string is a "-", then output to stdout */
        if (0 == strcmp(pmix_ptl_base.report_uri, "-")) {
            fprintf(stdout, "%s\n", lt->uri);
        } else if (0 == strcmp(pmix_ptl_base.report_uri, "+")) {
            /* output to stderr */
            fprintf(stderr, "%s\n", lt->uri);
        } else {
            /* see if it is an integer pipe. It is one only if there were
             * digits and nothing after them: strtol consumes nothing of
             * an empty value and leaves no leftover, so "" used to be
             * read as descriptor 0 - and stdin was written and closed */
            leftover = NULL;
            outpipe = strtol(pmix_ptl_base.report_uri, &leftover, 10);
            if (NULL != leftover && leftover != pmix_ptl_base.report_uri &&
                '\0' == *leftover) {
                /* stitch together the var names and URI */
                if (0 > pmix_asprintf(&leftover, "%s;%s", lt->varname, lt->uri)) {
                    rc = PMIX_ERR_NOMEM;
                    goto sockerror;
                }
                /* output to the pipe */
                rc = pmix_fd_write(outpipe, strlen(leftover) + 1, leftover);
                free(leftover);
                close(outpipe);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto sockerror;
                }
            } else {
                /* must be a file - a regular one with a single name. A
                 * symlink at the name is not followed, and the file is
                 * opened without O_TRUNC so that nothing is emptied until
                 * it has passed that check */
                FILE *fp = NULL;
                struct stat sbuf;
                int fd;
                bool notours = false;
                /* anyone may read it; only we write it. Opened without
                 * blocking, so that a FIFO at the name - which a blocking
                 * open for writing waits on for a reader - is refused by
                 * the type check below rather than holding init */
                fd = pmix_os_dirpath_open_file(pmix_ptl_base.report_uri,
                                               O_WRONLY | O_CREAT | O_NONBLOCK,
                                               S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
                if (0 <= fd) {
                    /* One already there is reused only if it is ours: a
                     * file of anyone else's - root's too, unless we are
                     * root - would stay theirs, to rewrite as they like
                     * once we had written it. Say so and leave it, and
                     * run on without a report file. Ours, or new, it is
                     * given its mode whatever the umask or an earlier
                     * run made it: we write it, anyone may read it */
                    if (0 == fstat(fd, &sbuf) && S_ISREG(sbuf.st_mode) &&
                        geteuid() != sbuf.st_uid) {
                        pmix_show_help("help-ptl-base.txt", "report-file-not-ours", true,
                                       pmix_ptl_base.report_uri, (unsigned long) sbuf.st_uid);
                        close(fd);
                        notours = true;
                    } else if (0 != fstat(fd, &sbuf) || !S_ISREG(sbuf.st_mode) ||
                               1 != sbuf.st_nlink ||
                               PMIX_SUCCESS != pmix_ptl_base_set_blocking(fd) ||
                               0 != fchmod(fd, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH) ||
                               0 != ftruncate(fd, 0) || NULL == (fp = fdopen(fd, "w"))) {
                        close(fd);
                        fp = NULL;
                    }
                }
                if (!notours) {
                    if (NULL == fp) {
                        pmix_output(0, "Impossible to open the file %s in write mode\n",
                                    pmix_ptl_base.report_uri);
                        PMIX_ERROR_LOG(PMIX_ERR_FILE_OPEN_FAILURE);
                        rc = PMIX_ERR_FILE_OPEN_FAILURE;
                        goto sockerror;
                    }
                    /* output my nspace and rank plus the URI */
                    fprintf(fp, "%s\n", lt->uri);
                    /* add a flag that indicates we accept v2.1 protocols */
                    fprintf(fp, "v%s\n", PMIX_VERSION);
                    fclose(fp);
                    /* record the name of the file we actually wrote, which is
                     * what pmix_ptl_close removes. The open took its copy from
                     * the MCA parameter, before a PMIX_TCP_REPORT_URI directive
                     * could replace it - so a file named by the directive was
                     * left behind, and one named by the parameter removed
                     * though this run never wrote it */
                    leftover = strdup(pmix_ptl_base.report_uri);
                    if (NULL == leftover) {
                        rc = PMIX_ERR_NOMEM;
                        goto sockerror;
                    }
                    free(pmix_ptl_base.urifile);
                    pmix_ptl_base.urifile = leftover;
                    pmix_ptl_base.created_urifile = true;
                    /* and hold the directory it is in, with the file it is,
                     * so that finalize removes this file from there */
                    hold_report_file(&sbuf);
                }
            }
        }
    }

    /* if we were given a rendezvous file, then drop it */
    if (NULL != pmix_ptl_base.rendezvous_filename) {
        /* if we are a tool and the file already exists, then we
         * just use it as providing the rendezvous info for our
         * server */
        if (PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {
            fptst = fopen(pmix_ptl_base.rendezvous_filename, "r");
            if (NULL != fptst) {
                fclose(fptst);
                goto nextstep;
            }
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "WRITING RENDEZVOUS FILE %s", pmix_ptl_base.rendezvous_filename);
        rc = write_rndz_file(pmix_ptl_base.rendezvous_filename, lt->uri,
                             "server",
                             &pmix_ptl_base.rendezvous_dir,
                             &pmix_ptl_base.created_rendezvous_file,
                             &pmix_ptl_base.rendezvous_dirfd);
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }
    }

nextstep:
    /* if we are the scheduler, then drop an appropriately named
     * contact file so the system's resource manager can find us */
    if (PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer)) {
        if (0 > asprintf(&pmix_ptl_base.scheduler_filename, "%s/pmix.sched.%s",
                         pmix_ptl_base.system_tmpdir, pmix_globals.hostname)) {
            rc = PMIX_ERR_NOMEM;
            goto sockerror;
        }
        rc = write_rndz_file(pmix_ptl_base.scheduler_filename, lt->uri,
                             "scheduler",
                             &pmix_ptl_base.system_dir,
                             &pmix_ptl_base.created_scheduler_filename,
                             &pmix_ptl_base.scheduler_dirfd);
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }

    } else if (PMIX_PEER_IS_SYS_CTRLR(pmix_globals.mypeer)) {
        /* if we are the system controller, then drop an appropriately named
         * contact file so others can find us */
            if (0 > asprintf(&pmix_ptl_base.sysctrlr_filename, "%s/pmix.sysctrlr.%s",
                         pmix_ptl_base.system_tmpdir, pmix_globals.hostname)) {
            rc = PMIX_ERR_NOMEM;
            goto sockerror;
        }
        rc = write_rndz_file(pmix_ptl_base.sysctrlr_filename, lt->uri,
                             "system controller",
                             &pmix_ptl_base.system_dir,
                             &pmix_ptl_base.created_sysctrlr_filename,
                             &pmix_ptl_base.sysctrlr_dirfd);
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }
    } else if (pmix_ptl_base.tool_support) {
        /* if we are going to support tools, then drop contact file(s) */
        if (pmix_ptl_base.system_tool) {
            if (0 > asprintf(&pmix_ptl_base.system_filename, "%s/pmix.sys.%s",
                             pmix_ptl_base.system_tmpdir, pmix_globals.hostname)) {
                rc = PMIX_ERR_NOMEM;
                goto sockerror;
            }
            rc = write_rndz_file(pmix_ptl_base.system_filename, lt->uri,
                                 "system tool",
                                 &pmix_ptl_base.system_dir,
                                 &pmix_ptl_base.created_system_filename,
                                 &pmix_ptl_base.system_dirfd);
            if (PMIX_SUCCESS != rc) {
                goto sockerror;
            }
        }

        if (pmix_ptl_base.session_tool) {
            /* first output to a std file */
            if (0 > asprintf(&pmix_ptl_base.session_filename, "%s/pmix.%s.tool",
                             pmix_ptl_base.session_tmpdir, pmix_globals.hostname)) {
                rc = PMIX_ERR_NOMEM;
                goto sockerror;
            }
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "WRITING SESSION TOOL FILE %s", pmix_ptl_base.session_filename);
            rc = write_rndz_file(pmix_ptl_base.session_filename, lt->uri,
                                 "session tool",
                                 &pmix_ptl_base.session_dir,
                                 &pmix_ptl_base.created_session_filename,
                                 &pmix_ptl_base.session_dirfd);
            if (PMIX_SUCCESS != rc) {
                goto sockerror;
            }
        }

        /* now output to a file based on pid */
        mypid = getpid();
        if (0 > asprintf(&pmix_ptl_base.pid_filename, "%s/pmix.%s.tool.%d",
                         pmix_ptl_base.session_tmpdir, pmix_globals.hostname, mypid)) {
            rc = PMIX_ERR_NOMEM;
            goto sockerror;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output, "WRITING PID TOOL FILE %s",
                            pmix_ptl_base.pid_filename);
        rc = write_rndz_file(pmix_ptl_base.pid_filename, lt->uri,
                             "tool (by pid)",
                             &pmix_ptl_base.session_dir,
                             &pmix_ptl_base.created_pid_filename,
                             &pmix_ptl_base.pid_dirfd);
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }

        /* now output it into a file based on my nspace */
        if (0 > asprintf(&pmix_ptl_base.nspace_filename, "%s/pmix.%s.tool.%s",
                         pmix_ptl_base.session_tmpdir, pmix_globals.hostname,
                         pmix_globals.myid.nspace)) {
            rc = PMIX_ERR_NOMEM;
            goto sockerror;
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "WRITING NSPACE TOOL FILE %s", pmix_ptl_base.nspace_filename);
        rc = write_rndz_file(pmix_ptl_base.nspace_filename, lt->uri,
                             "tool (by namespace)",
                             &pmix_ptl_base.session_dir,
                             &pmix_ptl_base.created_nspace_filename,
                             &pmix_ptl_base.nspace_dirfd);
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }
    }

    return PMIX_SUCCESS;

sockerror:
    CLOSE_THE_SOCKET(lt->socket);
    return rc;
}
