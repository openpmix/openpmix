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
#include <dirent.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <event.h>
#include <pthread.h>

#include "src/class/pmix_list.h"
#include "src/include/pmix_socket_errno.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/psec/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_getid.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_idname.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_parse_options.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_string_copy.h"

#include "src/mca/ptl/base/base.h"

// local connection handler
static void connection_event_handler(int incoming_sd, short flags, void *cbdata);

static void arm_listener(pmix_listener_t *lt)
{
    if (lt->active || 0 > lt->socket) {
        return;
    }
    pmix_event_set(pmix_globals.evbase, &lt->ev, lt->socket,
                   PMIX_EV_READ|PMIX_EV_PERSIST,
                   connection_event_handler, lt);
    lt->active = true;
    pmix_event_add(&lt->ev, 0);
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

/* How many connections may be waiting on their connect-ack at once - and,
 * separately, how many tools may be waiting on the host. Each holds a
 * descriptor, and a peer need not have a credential to open one, so by
 * default each gets an eighth of the descriptors we have; the rest stay
 * for connected clients, IOF and the files we open. Read here rather than
 * at register, so a host that raises its limit during init is counted with
 * the limit it raised */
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
        if (8 > rl.rlim_cur) {
            return 1;
        }
        if ((rlim_t) INT_MAX < rl.rlim_cur / 8) {
            return INT_MAX;
        }
        return (int) (rl.rlim_cur / 8);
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

    pmix_ptl_base.pending_cap = pending_cap();
    arm_listener(lt);
    arm_listener(&pmix_ptl_base.local_listener);
}

void pmix_ptl_base_stop_listening(void)
{
    pmix_listener_t *lt = &pmix_ptl_base.listener;
    pmix_pending_connection_t *pnd, *pnext;
    uint32_t u32;

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "ptl:base:stop_listening");

    /* A connection still sending its connect-ack holds a socket, an armed
     * read event and perhaps a timer, and nothing else refers to it - with
     * the timeout disabled, a peer that connected and went quiet would keep
     * all three for the life of the process. Every caller has stopped the
     * progress thread by now, so neither of its handlers can be running. */
    PMIX_LIST_FOREACH_SAFE (pnd, pnext, &pmix_ptl_base.pending_connections,
                            pmix_pending_connection_t) {
        pmix_ptl_base_drop_pending_connection(pnd, PMIX_ERR_UNREACH);
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    /* and those whose process is still being looked for */
    pmix_ptl_base_stop_legacy_search();
#endif
    /* and the tools still waiting their turn with the host */
    while (NULL != (pnd = (pmix_pending_connection_t *) pmix_list_remove_first(
                        &pmix_ptl_base.tool_queue))) {
        u32 = htonl((uint32_t) PMIX_ERR_UNREACH);
        if (0 <= pnd->sd) {
            (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
        }
        PMIX_RELEASE(pnd);
    }

    /* The listener has to be built again if the framework is opened
     * again in this process - pmix_ptl_close destructs the listener
     * object, so the socket and URI this flag says we already have are
     * gone with it. Clear it here rather than at the top of setup so a
     * repeated start_listening within one cycle still short-circuits. */
    setup_complete = false;

    /* the local listener's socket too, whether or not it was ever armed */
    disarm_listener(&pmix_ptl_base.local_listener);
    if (0 <= pmix_ptl_base.local_listener.socket) {
        CLOSE_THE_SOCKET(pmix_ptl_base.local_listener.socket);
        pmix_ptl_base.local_listener.socket = -1;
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
    arm_listener(lt);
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
     * close - an unfinished connect-ack is dropped after
     * ptl_base_connect_ack_timeout - so it is retried for as long as it
     * lasts */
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

static void owner_con(pmix_ptl_pending_owner_t *p)
{
    p->known = false;
    p->uid = (uid_t) -1;
    p->count = 0;
    p->bytes = 0;
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(pmix_ptl_pending_owner_t, pmix_list_item_t, owner_con, NULL);

pmix_status_t pmix_ptl_base_add_pending(pmix_pending_connection_t *pnd)
{
    pmix_ptl_pending_owner_t *owner = NULL, *p;
    uid_t uid = (uid_t) -1;
    gid_t gid;
    pid_t pid;
    bool known = false;

    if (NULL != pnd->transport && NULL != pnd->transport->peer_identity &&
        PMIX_SUCCESS == pnd->transport->peer_identity(pnd->sd, &uid, &gid, &pid)) {
        known = true;
    }
    PMIX_LIST_FOREACH (p, &pmix_ptl_base.pending_owners, pmix_ptl_pending_owner_t) {
        if (known == p->known && (!known || uid == p->uid)) {
            owner = p;
            break;
        }
    }
    if (NULL == owner) {
        owner = PMIX_NEW(pmix_ptl_pending_owner_t);
        if (NULL == owner) {
            return PMIX_ERR_NOMEM;
        }
        owner->known = known;
        owner->uid = uid;
        pmix_list_append(&pmix_ptl_base.pending_owners, &owner->super);
    }
    ++owner->count;
    pnd->owner = owner;
    pmix_list_append(&pmix_ptl_base.pending_connections, &pnd->super);
    return PMIX_SUCCESS;
}

void pmix_ptl_base_remove_pending(pmix_pending_connection_t *pnd)
{
    pmix_ptl_pending_owner_t *owner = (pmix_ptl_pending_owner_t *) pnd->owner;

    pmix_list_remove_item(&pmix_ptl_base.pending_connections, &pnd->super);
    pnd->owner = NULL;
    owner->bytes -= pnd->msg_size;
    if (0 == --owner->count) {
        pmix_list_remove_item(&pmix_ptl_base.pending_owners, &owner->super);
        PMIX_RELEASE(owner);
    }
}

pmix_pending_connection_t *pmix_ptl_base_pending_to_drop(pmix_pending_connection_t *pnd,
                                                         size_t more)
{
    pmix_ptl_pending_owner_t *mine = (pmix_ptl_pending_owner_t *) pnd->owner, *o;
    pmix_pending_connection_t *p;
    size_t most = 0, has;
    bool own;

    PMIX_LIST_FOREACH (o, &pmix_ptl_base.pending_owners, pmix_ptl_pending_owner_t) {
        has = (0 < more) ? o->bytes : o->count;
        if (o != mine && most < has) {
            most = has;
        }
    }
    if (0 < more) {
        own = (most <= mine->bytes + more);
    } else {
        /* with one connection each there is nobody to take from but the
         * one that has waited longest */
        own = (most <= mine->count && 1 < mine->count);
    }
    /* the list is in the order they arrived, but for a local-socket peer
     * whose offer has been answered, which arrives again as it builds its
     * credential */
    PMIX_LIST_FOREACH (p, &pmix_ptl_base.pending_connections, pmix_pending_connection_t) {
        if (p == pnd || (0 < more && 0 == p->msg_size)) {
            continue;
        }
        o = (pmix_ptl_pending_owner_t *) p->owner;
        if (own ? (o == mine) : (o != mine && most == ((0 < more) ? o->bytes : o->count))) {
            return p;
        }
    }
    return NULL;
}

/* Give up on a connection whose connect-ack is still arriving: take it
 * off the pending list, disarm its events, tell the peer `why` (unless
 * that is PMIX_SUCCESS) and release it - so no event is left registered
 * on a descriptor number that has been given back. Runs on the progress
 * thread, or once that has stopped. */
void pmix_ptl_base_drop_pending_connection(pmix_pending_connection_t *pnd, pmix_status_t why)
{
    uint32_t u32;

    pmix_ptl_base_remove_pending(pnd);
    pmix_event_del(&pnd->ev);
    if (pnd->timer_active) {
        pmix_event_evtimer_del(&pnd->timer);
        pnd->timer_active = false;
    }
    if (PMIX_SUCCESS != why && 0 <= pnd->sd) {
        u32 = htonl((uint32_t) why);
        (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
    }
    PMIX_RELEASE(pnd);
}

/* ptl_base_connect_ack_timeout expired before a connection delivered its
 * whole connect-ack */
static void connect_ack_expired(int sd, short args, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(pnd);
    pnd->timer_active = false;
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base:listener: connection on socket %d sent %" PRIsize_t
                        " bytes of its connect-ack in %d seconds - dropping it",
                        pnd->sd, pnd->hdr_recvd + pnd->msg_recvd,
                        pmix_ptl_base.connect_ack_timeout);
    pmix_ptl_base_drop_pending_connection(pnd, PMIX_ERR_TIMEOUT);
}

/*
 * Handler for accepting connections from the event library
 */
static void connection_event_handler(int incoming_sd, short flags, void *cbdata)
{
    struct sockaddr_storage addr;
    pmix_socklen_t addrlen = sizeof(addr);
    int sd, fdflags;

    memset(&addr, 0, sizeof(addr));
    struct timeval tv;
    pmix_pending_connection_t *pending_connection, *pnd;
    pmix_listener_t *lt = (pmix_listener_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(flags);

    /* the address is only printed, but an IPv6 peer's does not fit in a
     * plain struct sockaddr - it was truncated, and then read past the
     * end of the stack variable to print it */
#if defined(HAVE_ACCEPT4) && defined(SOCK_CLOEXEC)
    /* close-on-exec from the moment it exists, where the platform can */
    sd = accept4(incoming_sd, (struct sockaddr *) &addr, &addrlen, SOCK_CLOEXEC);
#else
    sd = accept(incoming_sd, (struct sockaddr *) &addr, &addrlen);
#endif
    pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                        "connection_event_handler: working connection "
                        "(%d, %d) %s:%d\n",
                        sd, pmix_socket_errno,
                        pmix_net_get_hostname((struct sockaddr *) &addr),
                        pmix_net_get_port((struct sockaddr *) &addr));
    if (0 <= sd) {
        pmix_ptl_base_own_socket(sd);
    }
    if (sd < 0) {
        pmix_ptl_base_accept_failed(lt, pmix_socket_errno);
        return;
    }
    /* whatever was failing has cleared */
    lt->nretries = 0;
    lt->warned = false;
    pmix_ptl_base_set_nosigpipe(sd);

    /* The connect-ack that follows is read on the progress thread, from a
     * port that anything able to reach it can open, before any credential
     * has been checked - so it is read as its bytes arrive and never waited
     * for. That only works on a socket that says so when it has nothing: an
     * accepted socket inherits the listener's O_NONBLOCK on BSD-derived
     * systems but never does on Linux, and a blocking one parks the progress
     * thread in recv() until the far end sends the rest, which it need never
     * do. So a socket we cannot make non-blocking is not used at all. */
    fdflags = fcntl(sd, F_GETFL, 0);
    if (0 > fdflags || 0 > fcntl(sd, F_SETFL, fdflags | O_NONBLOCK)) {
        pmix_output(0, "connection_event_handler: unable to make socket %d non-blocking: %s (%d)",
                    sd, strerror(pmix_socket_errno), pmix_socket_errno);
        CLOSE_THE_SOCKET(sd);
        return;
    }

    /* this descriptor is ready to be read, which means a connection
     * request has been received - so harvest it. All we want to do
     * here is accept the connection and wait for its connect-ack to
     * arrive - we don't want to actually process the connection here
     * as it takes too long, and so the OS might start rejecting
     * connections due to timeout. The handler runs each time the
     * socket becomes readable until it has the whole connect-ack.
     */
    pending_connection = PMIX_NEW(pmix_pending_connection_t);
    if (NULL == pending_connection) {
        CLOSE_THE_SOCKET(sd);
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    pending_connection->protocol = lt->protocol;
    pending_connection->transport = lt->transport;
    pending_connection->sd = sd;
    /* where it came from, which decides what may vouch for it */
    memcpy(&pending_connection->addr, &addr, sizeof(addr));

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "connection_event_handler: new connection: (%d, %d)", pending_connection->sd,
                        pmix_socket_errno);

    /* Run the handler only when the peer has sent something. It used to be
     * activated the moment the connection was accepted, and to read the
     * connect-ack with blocking recvs: any process that could reach the
     * listener - or a tool suspended between its connect() and its send -
     * held the progress thread, and with it every client of this server,
     * for as long as it stayed silent. Waiting costs nothing while the peer
     * is idle, and a peer that closes without sending still wakes us, so
     * the handler's error path reclaims the socket. */
    pmix_event_assign(&pending_connection->ev, pmix_globals.evbase,
                      sd, EV_READ,
                      lt->cbfunc, pending_connection);
    /* Track it until its connect-ack is complete, so that one which never
     * finishes is still closed when we finalize - and, unless the timeout
     * is disabled, closed well before that. A peer holding a connection
     * costs nothing but a descriptor, but it costs one for as long as it
     * likes, and anything that can reach the listener can open more. */
    if (PMIX_SUCCESS != pmix_ptl_base_add_pending(pending_connection)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIX_RELEASE(pending_connection);
        return;
    }
    if (0 < pmix_ptl_base.pending_cap &&
        (size_t) pmix_ptl_base.pending_cap <
            pmix_list_get_size(&pmix_ptl_base.pending_connections) &&
        NULL != (pnd = pmix_ptl_base_pending_to_drop(pending_connection, 0))) {
        /* Over the cap. Make room by dropping the connection that has
         * waited longest to send its connect-ack, of the user that has the
         * most of them - so one user's connections do not push out those
         * of another with fewer. The kernel gives the user of a
         * local-socket peer; all those whose user is not known yet, over
         * TCP, count as one user's. A process that means to connect sends
         * its connect-ack (or its offer, and then its credential) at once,
         * so it is not the one still waiting; refusing the new connection
         * instead would let whoever holds the cap keep everyone else out.
         * Tools waiting on the host are not on this list and are never
         * dropped for it: they have a cap of their own, the same size, at
         * which a further tool is refused */
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:listener: %d connections are still sending their "
                            "connect-ack - dropping the oldest of the user with the most, "
                            "on socket %d",
                            pmix_ptl_base.pending_cap, pnd->sd);
        pmix_ptl_base_drop_pending_connection(pnd, PMIX_ERR_OUT_OF_RESOURCE);
    }
    if (0 < pmix_ptl_base.connect_ack_timeout) {
        pmix_event_evtimer_set(pmix_globals.evbase, &pending_connection->timer,
                               connect_ack_expired, pending_connection);
        tv.tv_sec = pmix_ptl_base.connect_ack_timeout;
        tv.tv_usec = 0;
        if (0 == pmix_event_evtimer_add(&pending_connection->timer, &tv)) {
            pending_connection->timer_active = true;
        }
    }
    /* post the object */
    PMIX_POST_OBJECT(pending_connection);
    if (0 != pmix_event_add(&pending_connection->ev, NULL)) {
        /* nothing will ever service this connection */
        PMIX_ERROR_LOG(PMIX_ERROR);
        pmix_ptl_base_drop_pending_connection(pending_connection, PMIX_ERROR);
    }
}


/* A rendezvous file is removed by pmix_ptl_close when we finalize, so
 * a server that was killed or that crashed leaves its file behind. As
 * the file records the pid of the process that created it, we can tell
 * a stale file from one belonging to a still-running server - and
 * reclaim the stale one instead of refusing to start.
 *
 * Returns a string describing the live owner of the given file, or
 * NULL if the file has no live owner (i.e., it is stale and can be
 * reclaimed). The caller must free any returned string. `held` is the
 * lock line's value for the lock we hold at this name (NULL for none),
 * and *stale_alt, when the file is stale and its lock had a name of its
 * own, that name - to go with the file (caller frees).
 */
/* in use, though there was no memory to say by whom */
static char inuse_unknown[] = "a running process";

static char *rndz_file_owner(int dirfd, const char *name, const char *held, char **stale_alt)
{
    FILE *fp;
    struct stat buf;
    char *line, *owner = NULL, *lock = NULL;
    pid_t pid = 0;
    bool havepid = false;
    pmix_ptl_lock_state_t state;
    size_t budget = PMIX_PTL_MAX_CONN_FILE;
    int fd, n;

    /* the file holds the uri, the version, the pid of the process
     * that wrote it, its uid:gid, and a timestamp - one per line - and
     * then tagged lines. We only care about the pid, and the line that
     * says its writer holds it locked while it runs.
     *
     * It is read relative to the directory we checked, and not thru a
     * symlink. O_NONBLOCK keeps a FIFO at the name from stalling us in
     * the open, and anything that is not a regular file is not one we
     * wrote. In each case we cannot identify an owner, so treat it as
     * stale - if it truly is in use, then the removal below will fail
     * and we will report that instead */
    fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | PMIX_O_CLOEXEC);
    if (0 > fd) {
        return NULL;
    }
    if (0 != fstat(fd, &buf) || !S_ISREG(buf.st_mode) || PMIX_PTL_MAX_CONN_FILE < buf.st_size) {
        close(fd);
        return NULL;
    }
    fp = fdopen(fd, "r");
    if (NULL == fp) {
        close(fd);
        return NULL;
    }
    for (n = 0; n < 3; n++) {
        line = pmix_ptl_base_getline(fp, &budget);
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
    /* and whether its writer holds it locked, on a tagged line further on */
    for (n = 0; havepid && n < PMIX_PTL_MAX_TAG_LINES && NULL != (line = pmix_ptl_base_getline(fp, &budget));
         n++) {
        if (NULL == lock && 0 == strncmp(line, PMIX_PTL_LOCK_TAG, strlen(PMIX_PTL_LOCK_TAG))) {
            lock = strdup(line + strlen(PMIX_PTL_LOCK_TAG));
        }
        free(line);
    }
    /* A writer that holds the lock beside the file is running, whatever
     * its pid says here - which from another pid namespace, as another
     * container sharing this directory, is another process or none. A
     * lock nothing holds - we hold it ourselves already when no other
     * server of this name runs - is not enough to take the file: a lock
     * file a tmp cleaner removed from under a running server is one
     * nothing holds. That, and a file without the line, from an earlier
     * release, are judged by the pid as before */
    state = PMIX_PTL_LOCK_UNKNOWN;
    *stale_alt = NULL;
    if (havepid && NULL != lock) {
        /* Holding the lock the file names shows its writer holds it no
         * longer. Holding another - ours of a name of its own, or the
         * usual one where the file names one of its own - shows nothing
         * of the file's */
        state = (NULL != held && 0 == strcmp(held, lock))
                    ? PMIX_PTL_LOCK_GONE
                    : pmix_ptl_base_lock_state(dirfd, name, buf.st_uid, lock);
        if (PMIX_PTL_LOCK_GONE == state &&
            0 == strncmp(lock, PMIX_PTL_LOCK_FLOCK_AT, strlen(PMIX_PTL_LOCK_FLOCK_AT))) {
            /* checked by lock_state: one beside the file, its own */
            *stale_alt = strdup(lock + strlen(PMIX_PTL_LOCK_FLOCK_AT));
        }
    }
    free(lock);
    fclose(fp);
    if (PMIX_PTL_LOCK_GONE != state) {
        free(*stale_alt);
        *stale_alt = NULL;
    }
    if (PMIX_PTL_LOCK_HELD == state) {
        if (0 > pmix_asprintf(&owner, "pid %lu, which holds the lock beside the file",
                              (unsigned long) pid)) {
            return inuse_unknown;
        }
        return owner;
    }

    if (!havepid) {
        return NULL;
    }
    /* if that process is gone - or is us, who did not write it - the file
     * is a leftover; if it is still running, the file is in use and we
     * must not touch it */
    if (pmix_ptl_base_pid_gone(pid)) {
        return NULL;
    }
    if (0 > pmix_asprintf(&owner, "pid %lu", (unsigned long) pid)) {
        return inuse_unknown;
    }
    return owner;
}

typedef struct {
    const char *role;
    const char *filename;
    int dirfd;
    const char *held; // the lock line's value for the lock we hold, if any
    bool reported;
    bool foreign;   // the file at the name is another user's
} rndz_reclaim_t;

/* A rendezvous file is already at the name. If a live process owns it,
 * then another server holds this role and we must not disturb it;
 * otherwise it was left behind by an instance that is no longer running,
 * so reclaim it. Either refusal is explained here, and says so in
 * cbdata so the caller does not add a misleading message on top. */
static bool rndz_reclaim(const char *name, void *cbdata)
{
    rndz_reclaim_t *ctx = (rndz_reclaim_t *) cbdata;
    struct stat st;
    char *owner, *alt = NULL, *lname;

    /* A file of another user's - root's too, unless we are root - is not
     * ours to judge, whatever its pid or lock says: it is never reclaimed,
     * and never taken as another server of ours in this role. We write no
     * file at the name, say why, and run on */
    if (0 == fstatat(ctx->dirfd, name, &st, AT_SYMLINK_NOFOLLOW) && geteuid() != st.st_uid) {
        pmix_show_help("help-ptl-base.txt", "rndz-file-foreign", true, ctx->role,
                       ctx->filename, (unsigned long) st.st_uid);
        ctx->foreign = true;
        ctx->reported = true;
        return false;
    }

    owner = rndz_file_owner(ctx->dirfd, name, ctx->held, &alt);
    if (NULL != owner) {
        free(alt);
        pmix_show_help("help-ptl-base.txt", "rndz-file-in-use", true,
                       ctx->role, ctx->filename, owner);
        if (owner != inuse_unknown) {
            free(owner);
        }
        ctx->reported = true;
        return false;
    }
    /* someone else beating us to the removal is fine - anything else
     * is not */
    if (0 != unlinkat(ctx->dirfd, name, 0) && ENOENT != errno) {
        pmix_show_help("help-ptl-base.txt", "rndz-file-stale", true,
                       ctx->role, ctx->filename, strerror(errno));
        ctx->reported = true;
        free(alt);
        return false;
    }
    if (NULL != alt) {
        /* the lock of a name of its own that a server gone left beside
         * the file: no other server takes that name, so nothing else
         * would remove it */
        if (NULL != (lname = pmix_ptl_base_lock_path(name, false, alt))) {
            (void) unlinkat(ctx->dirfd, lname, 0);
            free(lname);
        }
        free(alt);
    }
    return true;
}

/* On success, *dirfd is left holding a descriptor on the file's
 * directory, which pmix_ptl_close uses to remove the file */
/* The lines that tell a process finding us through a file which wire
 * formats and security mechanisms we accept a connection with - each
 * tagged, after every line a released reader takes by position. Empty
 * when there is nothing to list. The caller frees it */
static char *compat_lines(void)
{
    char *bfrops, *psec, *lines = NULL;

    /* a server that takes only peers of this release settles these in the
     * handshake */
    if (!pmix_ptl_base.legacy_clients) {
        return NULL;
    }
    bfrops = pmix_bfrops_base_get_available_modules();
    psec = pmix_psec_base_get_available_modules();
    if (0 > pmix_asprintf(&lines, "%s%s%s%s%s%s",
                          (NULL == bfrops) ? "" : PMIX_PTL_BFROPS_TAG,
                          (NULL == bfrops) ? "" : bfrops,
                          (NULL == bfrops) ? "" : "\n",
                          (NULL == psec) ? "" : PMIX_PTL_PSEC_TAG,
                          (NULL == psec) ? "" : psec,
                          (NULL == psec) ? "" : "\n")) {
        lines = NULL;
    }
    free(bfrops);
    free(psec);
    return lines;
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

/* Make and open the directory a server puts a file in, when it lies
 * below one of the server's tmpdirs - checked at init
 * (ptl_base_tmpdir.c). The part of the path below the tmpdir is made one
 * component at a time, each reached without following a symlink and, if
 * it was already there, used only if it is ours; the descriptor returned
 * is on the directory that walk reached (pmix_os_dirpath_open_dir_under()).
 * -1 with *rc PMIX_ERR_NOT_FOUND when the path is not below a tmpdir -
 * a tmpdir itself, or a path outside them, is the host's - else -1 with
 * *rc PMIX_ERR_SILENT once reported, or the descriptor with *created */
static int open_dir_below_tmpdir(const char *dirname, mode_t mode, bool *created,
                                 pmix_status_t *rc)
{
    const char *roots[2] = {pmix_ptl_base.session_tmpdir, pmix_ptl_base.system_tmpdir};
    const char *tail;
    char *root;
    size_t len;
    int i, fd;

    *rc = PMIX_ERR_NOT_FOUND;
    /* A tmpdir itself is the host's, even one that lies inside the other
     * tmpdir - the system tmpdir is often named inside the session one */
    for (i = 0; i < 2; i++) {
        if (NULL == roots[i]) {
            continue;
        }
        len = strlen(roots[i]);
        while (1 < len && PMIX_PATH_SEP[0] == roots[i][len - 1]) {
            --len;
        }
        if (0 != strncmp(dirname, roots[i], len)) {
            continue;
        }
        tail = dirname + len;
        while (PMIX_PATH_SEP[0] == *tail) {
            ++tail;
        }
        if ('\0' == *tail) {
            return -1;
        }
    }
    for (i = 0; i < 2; i++) {
        if (NULL == roots[i]) {
            continue;
        }
        len = strlen(roots[i]);
        while (1 < len && PMIX_PATH_SEP[0] == roots[i][len - 1]) {
            --len;
        }
        /* "/" is no tmpdir to walk below: everything is */
        if (2 > len || 0 != strncmp(dirname, roots[i], len) ||
            (PMIX_PATH_SEP[0] != dirname[len] && '\0' != dirname[len])) {
            continue;
        }
        tail = dirname + len;
        while (PMIX_PATH_SEP[0] == *tail) {
            ++tail;
        }
        root = strndup(roots[i], len);
        if (NULL == root) {
            *rc = PMIX_ERR_NOMEM;
            return -1;
        }
        fd = pmix_os_dirpath_open_dir_under(root, tail, mode, created);
        free(root);
        *rc = (0 > fd) ? PMIX_ERR_SILENT : PMIX_SUCCESS;
        return fd;
    }
    return -1;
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
    bool created = false;

    dirfd = open_dir_below_tmpdir(dirname, mode, &created, rc);
    if (0 <= dirfd) {
        if (created && NULL != made) {
            made->created = true;
            hold_made_dir(made, dirname, dirfd, mode);
        }
        *rc = PMIX_SUCCESS;
        return dirfd;
    }
    if (PMIX_ERR_NOT_FOUND != *rc) {
        if (PMIX_ERR_SILENT != *rc) {
            PMIX_ERROR_LOG(*rc);
        }
        return -1;
    }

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

/* Let go of the lock beside a rendezvous file we did not write after all,
 * and remove it - and the name of its own it may have had (`*alt`, freed) */
static void release_lock(int dirfd, const char *base, int lockfd, bool in_dir, char **alt)
{
    char *lname;

    if (0 <= lockfd) {
        if (NULL != (lname = pmix_ptl_base_lock_path(base, in_dir, *alt))) {
            (void) unlinkat(dirfd, lname, 0);
            free(lname);
        }
        close(lockfd);
    }
    free(*alt);
    *alt = NULL;
}

/* Write a rendezvous file at filename. `given_dirfd`, when not -1, is a
 * descriptor on the directory it goes in, already opened and checked by
 * the caller - the file is made there, whatever the directory's name now
 * leads to - and `made` is then unused. `lock_in_dir`: the file is one of
 * the rendezvous tree's, whose lock goes in the lock directory beside it
 * (PMIX_PTL_LOCK_FLOCK_DIR) */
static pmix_status_t write_rndz_file(char *filename, char *uri, const char *role, bool optional,
                                     pmix_ptl_made_dir_t *made, bool *file_created,
                                     int *dirfd_out, int given_dirfd, bool lock_in_dir)
{
    char tbuf[64];
    int fd, dirfd;
    char *dirname, *tmp, *compat;
    const char *base, *local;
    time_t mytime;
    bool locked;
    int rc, lockfd = -1;
    char *lockalt = NULL;
    char lockval[sizeof(PMIX_PTL_LOCK_FLOCK_AT) + PMIX_PATH_MAX];
    static bool alt_reported = false;
    size_t n;
    rndz_reclaim_t reclaim = {.role = role, .filename = filename, .dirfd = -1,
                              .held = NULL, .reported = false, .foreign = false};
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

    /* The mode applies only if we have to create the directory. One
     * that is already there - normally the tmpdir we were given - is
     * used as found: its permissions belong to whoever named it */
    mode = S_IRWXU;
    if (pmix_ptl_base.allow_foreign_tools) {
        mode |= S_IXGRP | S_IRGRP | S_IXOTH | S_IROTH;
    }
    if (0 <= given_dirfd) {
        dirfd = fcntl(given_dirfd, F_DUPFD_CLOEXEC, 0);
        if (0 > dirfd) {
            free(dirname);
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
    } else {
        dirfd = open_dir(dirname, mode, made, &rc);
        if (0 > dirfd) {
            free(dirname);
            return rc;
        }
    }
    /* a directory we were given may keep other users out, in which
     * case a foreign tool cannot reach the file however we mark it.
     * That is the directory owner's call, but say so for whoever is
     * wondering why their tool cannot find us */
    if (pmix_ptl_base.allow_foreign_tools && 0 > given_dirfd &&
        0 == fstat(dirfd, &buf) &&
        (S_IXGRP | S_IXOTH) != (buf.st_mode & (S_IXGRP | S_IXOTH))) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: %s rendezvous directory %s has mode %04o - "
                            "tools under other user IDs may be unable to reach it",
                            role, dirname, (unsigned) (buf.st_mode & 07777));
    }
    free(dirname);
    reclaim.dirfd = dirfd;
    /* the lock beside the file, held for as long as we run, so that a
     * process that finds the file can tell whether we still do - whatever
     * pid namespace it is in. The kernel lets go of it however we exit */
    lockfd = -1;
    if (PMIX_PTL_NLOCKS > pmix_ptl_base.nrndz_lockfd) {
        lockfd = pmix_ptl_base_take_lock(dirfd, base, lock_in_dir, &lockalt);
    }
    if (NULL != lockalt && !alt_reported) {
        /* the usual name was taken by a file not ours: worth saying,
         * once - nothing is lost by it */
        alt_reported = true;
        pmix_show_help("help-ptl-base.txt", "rndz-lock-elsewhere", true, role, filename,
                       lockalt);
    }
    if (PMIX_PTL_LOCK_BUSY == lockfd) {
        /* another server of this name runs. A name with our pid in it
         * collides only with one in another pid namespace, and is one
         * of several we write: that one is let go */
        close(dirfd);
        *file_created = false;
        if (optional) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base: %s rendezvous file %s is another server's - not "
                                "writing it", role, filename);
            return PMIX_ERR_EXISTS;
        }
        pmix_show_help("help-ptl-base.txt", "rndz-name-held", true, role, filename,
                       "the lock beside the file");
        return PMIX_ERR_SILENT;
    }
    /* what the file will say of the lock we hold */
    if (0 <= lockfd &&
        sizeof(lockval) <= (size_t) snprintf(lockval, sizeof(lockval), "%s%s",
                                             (NULL != lockalt) ? PMIX_PTL_LOCK_FLOCK_AT
                                             : lock_in_dir     ? PMIX_PTL_LOCK_FLOCK_DIR
                                                               : PMIX_PTL_LOCK_FLOCK,
                                             (NULL != lockalt) ? lockalt : "")) {
        /* no room to name it: go without */
        release_lock(dirfd, base, lockfd, lock_in_dir, &lockalt);
        lockfd = -1;
    }
    reclaim.held = (0 <= lockfd) ? lockval : NULL;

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
        release_lock(dirfd, base, lockfd, lock_in_dir, &lockalt);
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

    /* output the information - the time as ctime() writes it, newline and
     * all, which leaves the empty line older readers find there */
    mytime = time(NULL);
    if (NULL == ctime_r(&mytime, tbuf)) {
        snprintf(tbuf, sizeof(tbuf), "\n");
    }
    /* The five lines every release reads by position come first and are
     * unchanged; our local transport's address, wire formats and security
     * mechanisms follow them, tagged, where no older reader looks. */
    compat = compat_lines();
    locked = (0 <= lockfd);
    /* with no TCP listener the first line is the local socket already */
    local = pmix_ptl_base.legacy_clients ? pmix_ptl_base.local_listener.uri : NULL;
    if (0 > pmix_asprintf(&tmp, "%s\n%s\n%lu\n%lu:%lu\n%s\n%s%s%s%s%s%s%s%s%s",
                          uri, PMIX_VERSION, (unsigned long)pmix_globals.pid,
                          (unsigned long)pmix_globals.uid,
                          (unsigned long)pmix_globals.gid,
                          tbuf,
                          (NULL == local) ? "" : PMIX_PTL_LOCAL_URI_TAG,
                          (NULL == local) ? "" : pmix_globals.hostname,
                          (NULL == local) ? "" : ";",
                          (NULL == local) ? "" : local,
                          (NULL == local) ? "" : "\n",
                          (NULL == compat) ? "" : compat,
                          locked ? PMIX_PTL_LOCK_TAG : "",
                          locked ? lockval : "",
                          locked ? "\n" : "")) {
        free(compat);
        /* nothing has been written, so do not leave an empty file behind
         * for a peer to read as a server that died partway thru */
        close(fd);
        unlinkat(dirfd, base, 0);
        release_lock(dirfd, base, lockfd, lock_in_dir, &lockalt);
        close(dirfd);
        *file_created = false;
        return PMIX_ERR_NOMEM;
    }
    free(compat);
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
        release_lock(dirfd, base, lockfd, lock_in_dir, &lockalt);
        close(dirfd);
        return PMIX_ERR_FILE_WRITE_FAILURE;
    }
    pmix_free(tmp);
    /* which file we wrote, so that finalize removes this one and no other
     * now at the name - and the lock beside it */
    n = pmix_ptl_base.nrndz_lockfd;
    if (PMIX_PTL_NLOCKS > n && 0 == fstat(fd, &buf) &&
        NULL != (pmix_ptl_base.rndz_lockname[n] = strdup(filename))) {
        pmix_ptl_base.rndz_dev[n] = buf.st_dev;
        pmix_ptl_base.rndz_ino[n] = buf.st_ino;
        pmix_ptl_base.rndz_lockdir[n] = lock_in_dir;
        pmix_ptl_base.rndz_lockalt[n] = lockalt;
        pmix_ptl_base.rndz_lockfd[n] = lockfd;
        ++pmix_ptl_base.nrndz_lockfd;
    } else {
        /* with no name to remove it by at finalize, let go of it now:
         * the file is then judged by its pid */
        release_lock(dirfd, base, lockfd, lock_in_dir, &lockalt);
    }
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
bool pmix_ptl_base_replace_string(const pmix_info_t *info, char **target, int *rc)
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

size_t pmix_ptl_base_waiting_tools(void)
{
    return pmix_list_get_size(&pmix_ptl_base.tool_queue) +
           pmix_list_get_size(&pmix_ptl_base.tool_asking);
}

size_t pmix_ptl_base_waiting_tools_of(uid_t uid)
{
    void *value;

    if (PMIX_SUCCESS != pmix_hash_table_get_value_uint32(&pmix_ptl_base.tool_uids,
                                                         (uint32_t) uid, &value)) {
        return 0;
    }
    return (size_t) (uintptr_t) value;
}

bool pmix_ptl_base_host_side_uid(uid_t uid)
{
    return 0 == uid || pmix_globals.uid == uid ||
           (pmix_ptl_base.host_uid_given && uid == pmix_ptl_base.host_uid);
}

/* Count a tool joining the tools waiting on the host among its uid's.
 * Only a uid other than the server's and root's is counted: those two are
 * bounded by the cap on all waiting tools alone. A uid not on the host's
 * side is counted among the foreign tools as well */
void pmix_ptl_base_count_tool(pmix_pending_connection_t *pnd)
{
    size_t n;

    if (!pnd->foreign_counted && !pmix_ptl_base_host_side_uid(pnd->uid)) {
        ++pmix_ptl_base.foreign_tools;
        pnd->foreign_counted = true;
    }
    if (pnd->uid_counted || 0 == pnd->uid || pmix_globals.uid == pnd->uid) {
        return;
    }
    n = pmix_ptl_base_waiting_tools_of(pnd->uid) + 1;
    if (PMIX_SUCCESS != pmix_hash_table_set_value_uint32(&pmix_ptl_base.tool_uids,
                                                         (uint32_t) pnd->uid,
                                                         (void *) (uintptr_t) n)) {
        /* not counted, so never uncounted */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    pnd->uid_counted = true;
}

/* The tool is no longer waiting on the host - on neither tool_queue nor
 * tool_asking - or is being released */
void pmix_ptl_base_uncount_tool(pmix_pending_connection_t *pnd)
{
    size_t n;

    if (pnd->foreign_counted) {
        pnd->foreign_counted = false;
        if (0 < pmix_ptl_base.foreign_tools) {
            --pmix_ptl_base.foreign_tools;
        } else {
            /* every tool counted is uncounted once, so this cannot happen */
            PMIX_ERROR_LOG(PMIX_ERROR);
        }
    }
    if (!pnd->uid_counted) {
        return;
    }
    pnd->uid_counted = false;
    n = pmix_ptl_base_waiting_tools_of(pnd->uid);
    if (1 < n) {
        (void) pmix_hash_table_set_value_uint32(&pmix_ptl_base.tool_uids, (uint32_t) pnd->uid,
                                                (void *) (uintptr_t) (n - 1));
    } else {
        (void) pmix_hash_table_remove_value_uint32(&pmix_ptl_base.tool_uids,
                                                   (uint32_t) pnd->uid);
    }
}

void pmix_ptl_base_uncount_payload(pmix_pending_connection_t *pnd)
{
    if (pnd->msg_size <= pmix_ptl_base.pending_bytes) {
        pmix_ptl_base.pending_bytes -= pnd->msg_size;
    } else {
        /* every buffer is counted as it grows, so this cannot happen */
        PMIX_ERROR_LOG(PMIX_ERROR);
        pmix_ptl_base.pending_bytes = 0;
    }
    pnd->msg_size = 0;
}

pmix_status_t pmix_ptl_base_listen(pmix_info_t info[], size_t ninfo, pmix_listener_t *lt)
{
    pmix_ptl_base_active_t *active;

    PMIX_LIST_FOREACH (active, &pmix_ptl_base.actives, pmix_ptl_base_active_t) {
        if (!active->module->local && NULL != active->module->setup_listener) {
            lt->transport = active->module;
            return active->module->setup_listener(info, ninfo, lt);
        }
    }
    return PMIX_ERR_NOT_SUPPORTED;
}

char *pmix_ptl_base_local_uri_value(void)
{
    char *value = NULL;

    if (NULL == pmix_ptl_base.local_listener.uri) {
        return NULL;
    }
    if (pmix_ptl_base.local_userns_known) {
        /* and the user namespace those ids are numbered in, so that a
         * process we start can tell whether the kernel numbers them for
         * it as it does for us */
        if (0 > pmix_asprintf(&value, "%s;%lu:%lu:%llu.%llu", pmix_ptl_base.local_listener.uri,
                              (unsigned long) pmix_ptl_base.local_uid,
                              (unsigned long) pmix_ptl_base.local_gid,
                              (unsigned long long) pmix_ptl_base.local_userns_dev,
                              (unsigned long long) pmix_ptl_base.local_userns_ino)) {
            return NULL;
        }
    } else if (0 > pmix_asprintf(&value, "%s;%lu:%lu", pmix_ptl_base.local_listener.uri,
                                 (unsigned long) pmix_ptl_base.local_uid,
                                 (unsigned long) pmix_ptl_base.local_gid)) {
        return NULL;
    }
    return value;
}

pmix_status_t pmix_ptl_base_listen_local(pmix_info_t info[], size_t ninfo, pmix_listener_t *lt)
{
    pmix_ptl_base_active_t *active;

    PMIX_LIST_FOREACH (active, &pmix_ptl_base.actives, pmix_ptl_base_active_t) {
        if (active->module->local && NULL != active->module->setup_listener) {
            lt->transport = active->module;
            return active->module->setup_listener(info, ninfo, lt);
        }
    }
    return PMIX_ERR_NOT_SUPPORTED;
}

/* store our URI under the given key in our own datastore */
static pmix_status_t store_uri(const char *key, const char *uri)
{
    pmix_kval_t *urikv;
    pmix_status_t rc;

    PMIX_KVAL_NEW(urikv, key);
    if (NULL == urikv || NULL == urikv->value) {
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
 * If we are a tool and were given a rendezvous file, then we first
 * check to see if it already exists. If it does, then this is the
 * connection info we are to use. If it doesn't, then this is the
 * name of the file we are to use to store our listener info.
 *
 * If we are a server and are given a rendezvous file, then that is
 * is the name of the file we are to use to store our listener info.
 */
/* the files of each system role we hold - the scheduler's, the system
 * controller's, the system server's - in `dir`: open on dirfd, or, with
 * dirfd -1, the system tmpdir the host named, made if need be and
 * removed at finalize if we made it. The roles are independent: a system
 * controller that is also the system server is found as either */
static pmix_status_t write_system_files(const char *dir, int dirfd, char *uri)
{
    pmix_status_t rc;
    pmix_ptl_made_dir_t *made = (0 > dirfd) ? &pmix_ptl_base.system_dir : NULL;

    if (PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer)) {
        /* so the system's resource manager can find us */
        if (0 > pmix_asprintf(&pmix_ptl_base.scheduler_filename, "%s/pmix.sched.%s", dir,
                              pmix_globals.hostname)) {
            return PMIX_ERR_NOMEM;
        }
        rc = write_rndz_file(pmix_ptl_base.scheduler_filename, uri, "scheduler", false, made,
                             &pmix_ptl_base.created_scheduler_filename,
                             &pmix_ptl_base.scheduler_dirfd, dirfd, false);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    if (PMIX_PEER_IS_SYS_CTRLR(pmix_globals.mypeer)) {
        if (0 > pmix_asprintf(&pmix_ptl_base.sysctrlr_filename, "%s/pmix.sysctrlr.%s", dir,
                              pmix_globals.hostname)) {
            return PMIX_ERR_NOMEM;
        }
        rc = write_rndz_file(pmix_ptl_base.sysctrlr_filename, uri, "system controller", false,
                             made, &pmix_ptl_base.created_sysctrlr_filename,
                             &pmix_ptl_base.sysctrlr_dirfd, dirfd, false);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    if (pmix_ptl_base.tool_support && pmix_ptl_base.system_tool) {
        if (0 > pmix_asprintf(&pmix_ptl_base.system_filename, "%s/pmix.sys.%s", dir,
                              pmix_globals.hostname)) {
            return PMIX_ERR_NOMEM;
        }
        rc = write_rndz_file(pmix_ptl_base.system_filename, uri, "system tool", false, made,
                             &pmix_ptl_base.created_system_filename,
                             &pmix_ptl_base.system_dirfd, dirfd, false);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

/* One file of the rendezvous tree: <dir>/<host>/<kind>/<name>, its path
 * left in *filename and a descriptor on its directory in *dirfd_out - see
 * write_rndz_file */
static pmix_status_t write_tree_file(const char *dir, int dirfd, const char *kind,
                                     const char *name, char *uri, const char *role,
                                     bool optional, char **filename, bool *created,
                                     int *dirfd_out)
{
    pmix_status_t rc;
    char *kpath;
    int kfd;

    /* the directory is ours, so one we cannot use has been reported: the
     * server runs on, found by the URI its clients are given */
    kfd = pmix_ptl_base_open_kind_dir(dirfd, dir, kind, &kpath);
    if (0 > kfd) {
        return PMIX_SUCCESS;
    }
    rc = (0 > pmix_asprintf(filename, "%s/%s", kpath, name)) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
    free(kpath);
    if (PMIX_SUCCESS == rc) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "WRITING %s FILE %s", role, *filename);
        rc = write_rndz_file(*filename, uri, role, optional, NULL, created, dirfd_out, kfd,
                             true);
    }
    close(kfd);
    return rc;
}

/* One of the flat names a tool of a release before v7.0 looks for,
 * pmix.<host>.tool.<what>, in the pmix-user directory `dir` (open on
 * dirfd). Written only for legacy clients, and only where it fits: a name
 * the file system cannot hold, or one another server holds, is passed
 * over and the server runs on - found by such a tool by its URI, and by
 * every other tool in the tree */
static pmix_status_t write_legacy_file(const char *dir, int dirfd, const char *what,
                                       char *uri, const char *role, char **filename,
                                       bool *created, int *dirfd_out)
{
    char *name = NULL;
    long max;
    pmix_status_t rc;

    if (NULL != strchr(pmix_globals.hostname, PMIX_PATH_SEP[0]) ||
        NULL != strchr(what, PMIX_PATH_SEP[0])) {
        return PMIX_SUCCESS;
    }
    if (0 > pmix_asprintf(&name, "pmix.%s.tool.%s", pmix_globals.hostname, what)) {
        return PMIX_ERR_NOMEM;
    }
    errno = 0;
    max = fpathconf(dirfd, _PC_NAME_MAX);
    if (0 > max && 0 == errno) {
        max = -1;   // no limit
    } else if (0 > max) {
        max = 255;
    }
    if (0 <= max && strlen(name) > (size_t) max) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: legacy %s file %s is longer than a name can be - "
                            "not writing it", role, name);
        free(name);
        return PMIX_SUCCESS;
    }
    rc = (0 > pmix_asprintf(filename, "%s/%s", dir, name)) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
    free(name);
    if (PMIX_SUCCESS != rc) {
        *filename = NULL;
        return rc;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "WRITING LEGACY %s FILE %s", role, *filename);
    rc = write_rndz_file(*filename, uri, role, true, NULL, created, dirfd_out, dirfd, false);
    if (PMIX_ERR_NOMEM == rc) {
        return rc;
    }
    if (PMIX_SUCCESS != rc) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: legacy %s file %s not written: %s", role, *filename,
                            PMIx_Error_string(rc));
    }
    return PMIX_SUCCESS;
}

/* the files a tool finds a server of its user by, in the rendezvous tree
 * beneath `dir` (open on dirfd): <host>/session/<id>, <host>/pid/<pid> and
 * <host>/ns/<namespace>.
 *
 * The session and namespace names belong to a namespace on a node, not to
 * a process: every server of a namespace (a DVM's daemons) shares the
 * session ID and the namespace. Where two of them share a node, the host
 * tells one of them PMIX_SERVER_RNDZ_DEFER, and that one writes only the
 * file named by its pid - the other holds both shared names. Without it,
 * the second to start finds the names held and fails, as any second
 * server in a role does */
static pmix_status_t write_tool_files(const char *dir, int dirfd, char *uri)
{
    pmix_status_t rc;
    char name[32];

    if (pmix_ptl_base.session_tool && !pmix_ptl_base.rndz_defer) {
        /* one per rendezvous ID on a node: a second server given the ID
         * finds the name held and fails to start - see write_rndz_file */
        snprintf(name, sizeof(name), "%lu", (unsigned long) pmix_ptl_base.session_rndz_id);
        rc = write_tree_file(dir, dirfd, PMIX_PTL_RNDZ_SESSION_DIR, name, uri, "session tool",
                             false, &pmix_ptl_base.session_filename,
                             &pmix_ptl_base.created_session_filename,
                             &pmix_ptl_base.session_dirfd);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    snprintf(name, sizeof(name), "%d", (int) getpid());
    rc = write_tree_file(dir, dirfd, PMIX_PTL_RNDZ_PID_DIR, name, uri, "tool (by pid)", true,
                         &pmix_ptl_base.pid_filename, &pmix_ptl_base.created_pid_filename,
                         &pmix_ptl_base.pid_dirfd);
    if (PMIX_ERR_EXISTS == rc) {
        rc = PMIX_SUCCESS;
    } else if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* a tool of an earlier release looks for neither the tree nor a
     * session file: it searches below the system tmpdir for these two
     * names, and with no server named, for any name they begin */
    if (pmix_ptl_base.legacy_clients) {
        rc = write_legacy_file(dir, dirfd, name, uri, "tool (by pid)",
                               &pmix_ptl_base.legacy_pid_filename,
                               &pmix_ptl_base.created_legacy_pid_filename,
                               &pmix_ptl_base.legacy_pid_dirfd);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (pmix_ptl_base.rndz_defer) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: leaving the shared rendezvous files of %s on %s to "
                            "another of its servers", pmix_globals.myid.nspace,
                            pmix_globals.hostname);
        return PMIX_SUCCESS;
    }

    /* a namespace that cannot be a name in a directory - one with a
     * separator in it, or one beginning with '.' - has no file by
     * namespace: such a server is found by its pid or session */
    if (!pmix_ptl_base_rndz_name_ok(pmix_globals.myid.nspace)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: namespace %s cannot name a file - no file by namespace",
                            pmix_globals.myid.nspace);
        return PMIX_SUCCESS;
    }
    rc = write_tree_file(dir, dirfd, PMIX_PTL_RNDZ_NSPACE_DIR, pmix_globals.myid.nspace, uri,
                         "tool (by namespace)", false, &pmix_ptl_base.nspace_filename,
                         &pmix_ptl_base.created_nspace_filename, &pmix_ptl_base.nspace_dirfd);
    if (PMIX_SUCCESS != rc || !pmix_ptl_base.legacy_clients) {
        return rc;
    }
    return write_legacy_file(dir, dirfd, pmix_globals.myid.nspace, uri, "tool (by namespace)",
                             &pmix_ptl_base.legacy_nspace_filename,
                             &pmix_ptl_base.created_legacy_nspace_filename,
                             &pmix_ptl_base.legacy_nspace_dirfd);
}

pmix_status_t pmix_ptl_base_setup_listener(pmix_info_t info[], size_t ninfo)
{
    pmix_listener_t *lt, *llt = NULL;
    int rc = 0;
    int outpipe, rdfd;
    char *leftover, *uri, *rdir = NULL;
    size_t n;
    bool legacy_attr = false;
    pmix_info_t *sessinfo = NULL;
    uint32_t idval;
    bool tool_support_given = false;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base:setup_listener");

    /* ptl_base_legacy_peers asks for every direction this PMIx was built
     * with, so in a build without legacy clients it asks a server for
     * nothing. ptl_base_legacy_clients asks for them by name - and in
     * such a build fails the init below. The host's attribute overrides
     * both, and asks such a build for nothing: see below */
    pmix_ptl_base.legacy_clients = pmix_ptl_base.legacy_clients_param ||
                                   (PMIX_ENABLE_LEGACY_CLIENTS && pmix_ptl_base.legacy_peers_param);
    for (n = 0; n < ninfo; n++) {
        if (0 == strcmp(info[n].key, PMIX_SERVER_SESSION_SUPPORT)) {
            pmix_ptl_base.session_tool = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_RNDZ_ID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value,
                                                      &pmix_ptl_base.session_rndz_id, PMIX_UINT32)) {
                pmix_show_help("help-ptl-base.txt", "session-rndz-id-bad", true,
                               pmix_globals.hostname, PMIX_SESSION_RNDZ_ID,
                               PMIx_Data_type_string(info[n].value.type));
                return PMIX_ERR_SILENT;
            }
            pmix_ptl_base.session_rndz_id_given = true;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_ID)) {
            /* the default rendezvous ID - see below */
            sessinfo = &info[n];

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_RNDZ_DEFER)) {
            pmix_ptl_base.rndz_defer = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_SYSTEM_SUPPORT)) {
            pmix_ptl_base.system_tool = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_ALLOW_FOREIGN_TOOLS)) {
            pmix_ptl_base.allow_foreign_tools = PMIX_INFO_TRUE(&info[n]);

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
            /* the user the host serves - the local socket's owner, which
             * the local transport sets, and refuses a value naming no
             * user for */
            if (PMIX_SUCCESS == pmix_util_uid_from_value(&info[n].value, &idval)) {
                pmix_ptl_base.host_uid = (uid_t) idval;
                pmix_ptl_base.host_uid_given = true;
            }

        } else if (0 == strcmp(info[n].key, PMIX_SERVER_TOOL_SUPPORT)) {
            pmix_ptl_base.tool_support = PMIX_INFO_TRUE(&info[n]);
            tool_support_given = true;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_REMOTE_CONNECTIONS)) {
            /* a server takes connections from its own host only */
            if (PMIX_INFO_TRUE(&info[n])) {
                pmix_show_help("help-ptl-base.txt", "remote-connections-not-supported", true,
                               pmix_globals.hostname);
                return PMIX_ERR_SILENT;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_LEGACY_PEERS)) {
            pmix_ptl_base.legacy_clients = PMIX_INFO_TRUE(&info[n]);
            legacy_attr = true;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TCP_REPORT_URI)) {
            if (!pmix_ptl_base_replace_string(&info[n], &pmix_ptl_base.report_uri, &rc)) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_TMPDIR)) {
            if (!pmix_ptl_base_replace_string(&info[n], &pmix_ptl_base.session_tmpdir, &rc)) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SYSTEM_TMPDIR)) {
            pmix_ptl_base.system_tmpdir_given = true;
            if (!pmix_ptl_base_replace_string(&info[n], &pmix_ptl_base.system_tmpdir, &rc)) {
                return rc;
            }

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_LAUNCHER_RENDEZVOUS_FILE)) {
            if (!pmix_ptl_base_replace_string(&info[n], &pmix_ptl_base.rendezvous_filename,
                                              &rc)) {
                return rc;
            }
        }
    }

    /* A scheduler and a system controller are reached only by tools - a
     * runtime asking for an allocation, a tool of the system - so each
     * serves tools without being told to. A host that says it must not
     * has asked for a server nothing can use, and is told so */
    if (PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer) ||
        PMIX_PEER_IS_SYS_CTRLR(pmix_globals.mypeer)) {
        if (tool_support_given && !pmix_ptl_base.tool_support) {
            pmix_show_help("help-ptl-base.txt", "role-needs-tool-support", true,
                           pmix_globals.hostname,
                           PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer)
                               ? "the system scheduler (PMIX_SERVER_SCHEDULER)"
                               : "the system controller (PMIX_SERVER_SYS_CONTROLLER)");
            return PMIX_ERR_SILENT;
        }
        pmix_ptl_base.tool_support = true;
    }

#if !PMIX_ENABLE_LEGACY_CLIENTS
    if (pmix_ptl_base.legacy_clients) {
        if (legacy_attr) {
            /* A host cannot know how the PMIx it runs against was built,
             * and is told to pass this wherever it means to take older
             * clients - so in a build that cannot, the attribute asks
             * for nothing, as ptl_base_legacy_peers does. Say so where
             * someone looking will see it */
            pmix_output_verbose(1, pmix_ptl_base_framework.framework_output,
                                "%s: the host asked, by %s, to take clients and tools "
                                "of PMIx releases before v7.0, but this PMIx was built "
                                "without support for them - none will be taken",
                                pmix_globals.hostname, PMIX_SERVER_LEGACY_PEERS);
            pmix_ptl_base.legacy_clients = false;
        } else {
            /* the site's parameter, asked by name */
            pmix_show_help("help-ptl-base.txt", "legacy-clients-not-built", true,
                           pmix_globals.hostname);
            return PMIX_ERR_SILENT;
        }
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(legacy_attr);
#endif

    /* A session-level server's file is named by the ID its host gives it,
     * PMIX_SESSION_RNDZ_ID, else by the session's PMIX_SESSION_ID: servers
     * of different sessions share a node, and a tool asks for the one it
     * wants. Told to be one with neither, we cannot be, and say so */
    if (pmix_ptl_base.session_tool && !pmix_ptl_base.session_rndz_id_given &&
        NULL != sessinfo) {
        if (PMIX_SUCCESS != PMIx_Value_get_number(&sessinfo->value,
                                                  &pmix_ptl_base.session_rndz_id, PMIX_UINT32)) {
            pmix_show_help("help-ptl-base.txt", "session-rndz-id-bad", true,
                           pmix_globals.hostname, PMIX_SESSION_ID,
                           PMIx_Data_type_string(sessinfo->value.type));
            return PMIX_ERR_SILENT;
        }
        pmix_ptl_base.session_rndz_id_given = true;
    }
    if (pmix_ptl_base.session_tool && !pmix_ptl_base.session_rndz_id_given) {
        pmix_show_help("help-ptl-base.txt", "session-server-no-id", true,
                       pmix_globals.hostname);
        return PMIX_ERR_SILENT;
    }

    /* the tmpdirs are where our socket's and pmix-user directories go,
     * and clients reach the socket by its path: one another user could
     * change is refused before anything is made in it */
    rc = pmix_ptl_base_check_tmpdirs();
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    lt = &pmix_ptl_base.listener;
    lt->varname = pmix_bfrops_base_get_components();
    lt->protocol = PMIX_PROTOCOL_V2;
    lt->cbfunc = pmix_ptl_base_connection_handler;

    /* The TCP transport opens its socket and says where it is - only for
     * those who use it: peers of earlier releases. A process of this
     * release uses the local one */
    if (pmix_ptl_base.legacy_clients) {
#if PMIX_ENABLE_LEGACY_CLIENTS
        rc = pmix_ptl_base_start_legacy_search();
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }
#endif
        rc = pmix_ptl_base_listen(info, ninfo, lt);
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }
    }

    /* and the local transport its own, which every process of this
     * release on this host connects to - there is no running without it */
    llt = &pmix_ptl_base.local_listener;
    llt->varname = strdup(lt->varname);
    llt->protocol = PMIX_PROTOCOL_V2;
    llt->cbfunc = pmix_ptl_base_connection_handler;
    rc = pmix_ptl_base_listen_local(info, ninfo, llt);
    if (PMIX_SUCCESS != rc) {
        goto sockerror;
    }
    pmix_ptl_base.local_uid = geteuid();
    pmix_ptl_base.local_gid = getegid();
    pmix_ptl_base.local_userns_known = pmix_util_userns_id(&pmix_ptl_base.local_userns_dev,
                                                           &pmix_ptl_base.local_userns_ino);

    /* Where we are, as we report it. PMIX_MYSERVER_URI is the URI a
     * process of this release connects to - the local socket's - and is
     * what a launcher or tool we start is handed to call back on.
     * PMIX_SERVER_URI, the key earlier releases read, is the TCP address
     * when we listen on one: a reader of an earlier release can use
     * nothing else. Without a TCP listener both are the local socket's */
    uri = (NULL != lt->uri) ? lt->uri : llt->uri;

    rc = store_uri(PMIX_MYSERVER_URI, llt->uri);
    if (PMIX_SUCCESS == rc) {
        rc = store_uri(PMIX_SERVER_URI, uri);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto sockerror;
    }

    /* an empty value names nowhere to report to.
     *
     * "-" and "+" print the URI a reader of this release uses - the local
     * socket's - on stdout or stderr. "tcp-" and "tcp+" print the TCP URI
     * instead, for a person pointing a reader of an earlier release at us;
     * they are refused when there is no TCP listener. A pipe gets both
     * where we listen on TCP, TCP first: a program reading it - Open MPI,
     * say - built against an earlier release takes the first string, and
     * one of this release the second. The file is below */
    if (NULL != pmix_ptl_base.report_uri && '\0' != pmix_ptl_base.report_uri[0]) {
        if (0 == strcmp(pmix_ptl_base.report_uri, "-")) {
            fprintf(stdout, "%s\n", llt->uri);
        } else if (0 == strcmp(pmix_ptl_base.report_uri, "+")) {
            fprintf(stderr, "%s\n", llt->uri);
        } else if (0 == strcmp(pmix_ptl_base.report_uri, "tcp-") ||
                   0 == strcmp(pmix_ptl_base.report_uri, "tcp+")) {
            if (NULL == lt->uri) {
                pmix_show_help("help-ptl-base.txt", "report-tcp-no-listener", true,
                               pmix_ptl_base.report_uri);
                rc = PMIX_ERR_SILENT;
                goto sockerror;
            }
            fprintf(('-' == pmix_ptl_base.report_uri[3]) ? stdout : stderr, "%s\n", lt->uri);
        } else {
            /* see if it is an integer pipe. It is one only if there were
             * digits and nothing after them: strtol consumes nothing of
             * an empty value and leaves no leftover, so "" used to be
             * read as descriptor 0 - and stdin was written and closed */
            leftover = NULL;
            outpipe = strtol(pmix_ptl_base.report_uri, &leftover, 10);
            if (NULL != leftover && leftover != pmix_ptl_base.report_uri &&
                '\0' == *leftover) {
                char *usock = NULL;
                size_t len;

                /* stitch together the var names and URI - each string with
                 * its NUL, and the TCP one first where there is one */
                if (0 > pmix_asprintf(&usock, "%s;%s", llt->varname, llt->uri)) {
                    rc = PMIX_ERR_NOMEM;
                    goto sockerror;
                }
                if (NULL != lt->uri) {
                    char *tcp = NULL;
                    size_t tlen;

                    if (0 > pmix_asprintf(&tcp, "%s;%s", lt->varname, lt->uri)) {
                        free(usock);
                        rc = PMIX_ERR_NOMEM;
                        goto sockerror;
                    }
                    tlen = strlen(tcp) + 1;
                    len = tlen + strlen(usock) + 1;
                    leftover = (char *) malloc(len);
                    if (NULL == leftover) {
                        free(tcp);
                        free(usock);
                        rc = PMIX_ERR_NOMEM;
                        goto sockerror;
                    }
                    memcpy(leftover, tcp, tlen);
                    memcpy(leftover + tlen, usock, strlen(usock) + 1);
                    free(tcp);
                    free(usock);
                } else {
                    leftover = usock;
                    len = strlen(usock) + 1;
                }
                /* output to the pipe - in one write, well under PIPE_BUF,
                 * so a reader that stops early cannot split it */
                rc = pmix_fd_write_nosigpipe(outpipe, len, leftover);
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
                /* anyone may read it; only we write it. Opened without
                 * blocking, so that a FIFO at the name - which a blocking
                 * open for writing waits on for a reader - is refused by
                 * the type check below rather than holding init. As root,
                 * the directories on its path are checked too */
                fd = pmix_ptl_base_open_report_file(pmix_ptl_base.report_uri,
                                                    O_WRONLY | O_CREAT | O_NONBLOCK,
                                                    S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH, &rc);
                if (0 > fd && PMIX_ERR_SILENT == rc) {
                    goto sockerror;
                }
                if (0 <= fd) {
                    /* One already there is reused only if it is ours: a
                     * file of anyone else's - root's too, unless we are
                     * root - would stay theirs, to rewrite as they like
                     * once we had written it. The name is the caller's,
                     * and the caller is waiting for the file, so say so
                     * and stop rather than skip it. Ours, or new, it is
                     * given its mode whatever the umask or an earlier
                     * run made it: we write it, anyone may read it */
                    if (0 == fstat(fd, &sbuf) && S_ISREG(sbuf.st_mode) &&
                        geteuid() != sbuf.st_uid) {
                        pmix_show_help("help-ptl-base.txt", "report-file-not-ours", true,
                                       pmix_ptl_base.report_uri, (unsigned long) sbuf.st_uid);
                        close(fd);
                        rc = PMIX_ERR_SILENT;
                        goto sockerror;
                    }
                    if (0 != fstat(fd, &sbuf) || !S_ISREG(sbuf.st_mode) ||
                        1 != sbuf.st_nlink ||
                        PMIX_SUCCESS != pmix_ptl_base_set_blocking(fd) ||
                        0 != fchmod(fd, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH) ||
                        0 != ftruncate(fd, 0) || NULL == (fp = fdopen(fd, "w"))) {
                        close(fd);
                        fp = NULL;
                    }
                }
                if (NULL == fp) {
                    pmix_output(0, "Impossible to open the file %s in write mode\n",
                                pmix_ptl_base.report_uri);
                    PMIX_ERROR_LOG(PMIX_ERR_FILE_OPEN_FAILURE);
                    rc = PMIX_ERR_FILE_OPEN_FAILURE;
                    goto sockerror;
                }
                /* output my nspace and rank plus the URI */
                fprintf(fp, "%s\n", uri);
                /* record our version - a connecting peer uses it to decide
                 * whether it can talk to us */
                fprintf(fp, "v%s\n", PMIX_VERSION);
                /* and, after everything an older reader looks at, the
                 * local socket, for a tool on this host - a report file
                 * may be read on another */
                if (pmix_ptl_base.legacy_clients && NULL != pmix_ptl_base.local_listener.uri) {
                    fprintf(fp, "%s%s;%s\n", PMIX_PTL_LOCAL_URI_TAG, pmix_globals.hostname,
                            pmix_ptl_base.local_listener.uri);
                }
                /* and the wire formats and security mechanisms we accept */
                leftover = compat_lines();
                if (NULL != leftover) {
                    fprintf(fp, "%s", leftover);
                    free(leftover);
                }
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

    /* if we were given a rendezvous file, then write it - a file
     * already at the name is handled as any role's is */
    if (NULL != pmix_ptl_base.rendezvous_filename) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "WRITING RENDEZVOUS FILE %s", pmix_ptl_base.rendezvous_filename);
        rc = write_rndz_file(pmix_ptl_base.rendezvous_filename, uri,
                             "server", false,
                             &pmix_ptl_base.rendezvous_dir,
                             &pmix_ptl_base.created_rendezvous_file,
                             &pmix_ptl_base.rendezvous_dirfd, -1, false);
        if (PMIX_SUCCESS != rc) {
            goto sockerror;
        }
    }

    /* The files tools find us by. A system role's go in the system
     * directory - the system tmpdir the host named, else /run/pmix for
     * root, else our own pmix-user directory - and the others in our own
     * pmix-user directory, whatever the session tmpdir is: so only our
     * user (or root) can put a file at those names, and a tool has one
     * place to look. A directory that is not ours has been reported, and
     * its files are not written: clients reach us by the URI in their
     * environment all the same - see ptl_base_rndz.c */
    if (PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer) || PMIX_PEER_IS_SYS_CTRLR(pmix_globals.mypeer) ||
        (pmix_ptl_base.tool_support && pmix_ptl_base.system_tool)) {
        if (pmix_ptl_base.system_tmpdir_given) {
            rdir = strdup(pmix_ptl_base.system_tmpdir);
            rdfd = -1;
            rc = (NULL == rdir) ? PMIX_ERR_NOMEM : write_system_files(rdir, -1, uri);
            if (PMIX_SUCCESS != rc) {
                free(rdir);
                goto sockerror;
            }
        } else if (0 <= (rdfd = pmix_ptl_base_open_system_dir(&rdir))) {
            rc = write_system_files(rdir, rdfd, uri);
            close(rdfd);
            if (PMIX_SUCCESS != rc) {
                free(rdir);
                goto sockerror;
            }
        }
        free(rdir);
        rdir = NULL;
    }
    /* ...and any server that takes tools - a system role among them -
     * can be found by its pid and its namespace too */
    if (pmix_ptl_base.tool_support) {
        rdfd = pmix_ptl_base_open_user_dir(&rdir);
        if (0 <= rdfd) {
            rc = write_tool_files(rdir, rdfd, uri);
            close(rdfd);
            if (PMIX_SUCCESS != rc) {
                free(rdir);
                goto sockerror;
            }
        }
        free(rdir);
    }

    return PMIX_SUCCESS;

sockerror:
    CLOSE_THE_SOCKET(lt->socket);
    if (NULL != llt && 0 <= llt->socket) {
        CLOSE_THE_SOCKET(llt->socket);
        llt->socket = -1;
    }
    return rc;
}
