/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014      Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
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

#include "src/class/pmix_pointer_array.h"
#include "src/client/pmix_client_ops.h"
#include "src/common/pmix_user_worker.h"
#include "src/include/pmix_globals.h"
#include "src/mca/psensor/psensor.h"
#include "src/mca/pstat/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_getid.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_show_help.h"

#include "src/mca/ptl/base/base.h"
#include "src/mca/bfrops/base/base.h"

/* How long pmix_ptl_base_flush_sends() is willing to wait on a peer that is
 * not draining its socket: DEADLINE_USEC for the whole flush, however many
 * messages are queued, in waits of at most RETRY_USEC. Small on purpose -
 * the messages this path exists for are a few tens of bytes on a socket
 * the peer is about to read to EOF, so a full kernel buffer here means the
 * peer is wedged, not busy. */
#define PMIX_PTL_FLUSH_DEADLINE_USEC 10000
#define PMIX_PTL_FLUSH_RETRY_USEC    1000

/* How long a send waits before trying again when the kernel will not take
 * the descriptors it carries yet (see fd_wait()) */
#define PMIX_PTL_FD_RETRY_SEC 0.01

/* A peer's send event, paused until the kernel will take descriptors
 * again. It holds a reference on the peer, so a peer torn down meanwhile
 * is still there to look at when it fires. */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_peer_t *peer;
} pmix_ptl_fd_wait_t;
static void fd_wait_des(pmix_ptl_fd_wait_t *w)
{
    if (NULL != w->peer) {
        PMIX_RELEASE(w->peer);
    }
}
static PMIX_CLASS_INSTANCE(pmix_ptl_fd_wait_t, pmix_object_t, NULL, fd_wait_des);

/* The aggregation window to use for a report that cannot aggregate: deliver
 * on the next pass of the event loop rather than a second from now. */
static struct timeval report_now = {0, 0};

static void _notify_complete(pmix_status_t status, void *cbdata)
{
    (void) status;
    pmix_event_chain_t *chain = (pmix_event_chain_t *) cbdata;
    PMIX_RELEASE(chain);
}

/* Hand a sendrecv that will never be answered the empty buffer its
 * callback treats as "no reply", so a caller blocked on it unwinds. */
static void deliver_empty(pmix_peer_t *peer, pmix_ptl_tag_t tag,
                          pmix_ptl_cbfunc_t cbfunc, void *cbdata)
{
    pmix_buffer_t buf;
    pmix_ptl_hdr_t hdr;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    /* must set the buffer type so it doesn't fail in unpack */
    if (NULL != peer && NULL != peer->nptr) {
        buf.type = peer->nptr->compat.type;
    } else {
        buf.type = pmix_globals.mypeer->nptr->compat.type;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.tag = tag;
    cbfunc(pmix_globals.mypeer, &hdr, &buf, cbdata);
    PMIX_DESTRUCT(&buf);
}

/* A connection has dropped, so any sendrecv still waiting on a reply from
 * that peer will never get one. Complete each with an empty buffer, and
 * take it off the list - a dynamic-tag recv is one-shot, and its callback
 * has now fired.
 *
 * Only this peer's recvs. A tool can be connected to more than one server
 * at once and switch which one is its primary, so the recvs on the list
 * can be waiting on several peers. Completing the others as well answers
 * requests whose connection is still up - and when their real reply then
 * arrives it matches the recv again and runs the callback a second time,
 * on a caddy the first run released. Leaving this peer's recvs posted is
 * the same fault in another form: nothing else ever removes them, and
 * each holds a pointer to a peer that may be freed and its address reused.
 *
 * The reserved tags below PMIX_PTL_TAG_DYNAMIC hold persistent recvs - the
 * notification, IOF and IOF flow control handlers - and nobody is waiting
 * on those. Handing one of them this empty buffer would only make it fail
 * to unpack a message that was never sent. The recvs are moved to a list
 * of our own before any callback runs, so a callback cannot disturb the
 * walk. */
void pmix_ptl_base_complete_recvs(pmix_peer_t *peer)
{
    pmix_ptl_posted_recv_t *rcv, *rnext;
    pmix_list_t done;

    PMIX_CONSTRUCT(&done, pmix_list_t);
    PMIX_LIST_FOREACH_SAFE (rcv, rnext, &pmix_ptl_base.posted_recvs, pmix_ptl_posted_recv_t) {
        if (PMIX_PTL_TAG_DYNAMIC <= rcv->tag && UINT_MAX != rcv->tag &&
            peer == rcv->peer) {
            pmix_list_remove_item(&pmix_ptl_base.posted_recvs, &rcv->super);
            pmix_list_append(&done, &rcv->super);
        }
    }
    while (NULL != (rcv = (pmix_ptl_posted_recv_t *) pmix_list_remove_first(&done))) {
        if (NULL != rcv->cbfunc) {
            deliver_empty(peer, rcv->tag, rcv->cbfunc, rcv->cbdata);
        }
        PMIX_RELEASE(rcv);
    }
    PMIX_DESTRUCT(&done);
}

/* a wait for a reply, and the timer that ends it */
typedef struct {
    pmix_event_t ev;
    pmix_cb_t *cb;
} reply_wait_t;

/* The time for a reply has passed. The recv posted for it stays, to match
 * the reply should it come, with no callback to give it to. When there is
 * none the reply has been handled, and the lock woken: the recv was posted
 * before this timer was armed */
static void reply_expired(int sd, short args, void *cbdata)
{
    reply_wait_t *w = (reply_wait_t *) cbdata;
    pmix_ptl_posted_recv_t *rcv;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(w);
    PMIX_LIST_FOREACH (rcv, &pmix_ptl_base.posted_recvs, pmix_ptl_posted_recv_t) {
        if (NULL != rcv->cbfunc && (void *) w->cb == rcv->cbdata) {
            rcv->cbfunc = NULL;
            rcv->cbdata = NULL;
            w->cb->status = PMIX_ERR_TIMEOUT;
            PMIX_POST_OBJECT(w->cb);
            PMIX_WAKEUP_THREAD(&w->cb->lock);
            return;
        }
    }
}

void pmix_ptl_base_wait_reply(pmix_cb_t *cb, const struct timeval *deadline)
{
    reply_wait_t w;
    struct timeval left;

    if (NULL == deadline) {
        PMIX_WAIT_THREAD(&cb->lock);
        return;
    }
    w.cb = cb;
    pmix_event_assign(&w.ev, pmix_globals.evbase, -1, 0, reply_expired, &w);
    pmix_ptl_base_time_left(deadline, &left);
    PMIX_POST_OBJECT(&w);
    pmix_event_add(&w.ev, &left);
    PMIX_WAIT_THREAD(&cb->lock);
    /* waits for the timer's callback, if that is running */
    pmix_event_del(&w.ev);
}

/* The memory a queued send holds, charged against its peer's bound: the
 * buffer's allocation and the two objects that carry it. A short reply
 * holds several times its wire length, so counting wire bytes would let a
 * queue of short replies hold far more than the bound. A queued buffer is
 * not packed into, so the charge is the same when the send leaves. */
static size_t buffer_charge(const pmix_buffer_t *buf)
{
    size_t held = sizeof(pmix_ptl_send_t) + sizeof(pmix_buffer_t);

    if (NULL != buf) {
        held += (buf->bytes_allocated > buf->bytes_used) ? buf->bytes_allocated : buf->bytes_used;
    }
    return held;
}

static size_t send_charge(const pmix_ptl_send_t *snd)
{
    return buffer_charge(snd->data);
}

/* Does a buffer carry descriptors? Its count does not change while it is
 * queued: they are attached to the writes, and closed or released only
 * with the buffer */
static bool carries_fds(const pmix_buffer_t *buf)
{
    return NULL != buf && 0 < buf->nfds;
}

/* Queue snd to peer - on deck if nothing is, else at the end of the queue
 * - and count it in peer->queued_bytes. Every send queued to a peer comes
 * through here, and every one that leaves the queue goes through
 * send_done(), so the count is what the queue holds. */
void pmix_ptl_base_enqueue(pmix_peer_t *peer, pmix_ptl_send_t *snd)
{
    if (NULL == peer->send_msg) {
        peer->send_msg = snd;
    } else {
        pmix_list_append(&peer->send_queue, &snd->super);
    }
    peer->queued_bytes += send_charge(snd);
    if (carries_fds(snd->data)) {
        peer->queued_fd_msgs++;
    }
}

/* A send has gone, or will not: take it out of the count and release it */
static void send_done(pmix_peer_t *peer, pmix_ptl_send_t *snd)
{
    size_t charge = send_charge(snd);

    peer->queued_bytes = (charge < peer->queued_bytes) ? peer->queued_bytes - charge : 0;
    if (carries_fds(snd->data) && 0 < peer->queued_fd_msgs) {
        peer->queued_fd_msgs--;
    }
    PMIX_RELEASE(snd);
}

/* Release everything still queued to peer */
static void drop_queue(pmix_peer_t *peer)
{
    pmix_ptl_send_t *snd;

    if (NULL != peer->send_msg) {
        snd = peer->send_msg;
        peer->send_msg = NULL;
        send_done(peer, snd);
    }
    while (NULL != (snd = (pmix_ptl_send_t *) pmix_list_remove_first(&peer->send_queue))) {
        send_done(peer, snd);
    }
}

/* May buf be queued to peer?
 *
 * Nothing makes a peer read what is sent to it, so a peer that sends
 * requests and never reads the replies has them queued here for as long
 * as its connection lasts. The queue to each peer this process serves is
 * held to two bounds:
 *
 * - the memory its messages hold (buffer_charge) to
 *   ptl_base_max_queued_bytes (0: no limit);
 * - its messages that carry descriptors to PMIX_PTL_MAX_QUEUED_FD_MSGS.
 *   A descriptor sent by reference (gds/shmem3's segments) costs the
 *   queue a reference rather than bytes, but the reference keeps what it
 *   names: a segment the server has retired stays in memory while a
 *   queued message holds it. Hardcoded: it is not a setting anyone could
 *   choose a value for.
 *
 * A message that would take the queue past either is refused, and the
 * peer's connection is shut down: its receive handler then sees the close
 * and handles it as the loss of the peer, which drops the queue
 * (lost_connection). Every message after that is refused too.
 *
 * The message on deck - the one being written - is not counted against
 * the byte bound: it is going out, and a peer reading it is reading. So
 * a message to a peer with nothing queued is always taken, whatever its
 * size - job data for a large job can exceed the bound on its own - and
 * what queues behind it is held to the bound. And a server of ours (our
 * server, or a peer marked upstream) is never held to them: a client or
 * tool has one server, and closing that connection would end the
 * process's own session rather than protect it. */
bool pmix_ptl_base_queue_full(pmix_peer_t *peer, const pmix_buffer_t *buf)
{
    static bool reported = false, reported_fds = false;
    size_t max = pmix_ptl_base.max_queued_bytes;
    size_t want = buffer_charge(buf);
    size_t behind;
    bool bytes_fit, fds_fit;

    if (peer == pmix_client_globals.myserver || peer->upstream) {
        return false;
    }
    if (peer->queue_overflowed) {
        return true;
    }
    if (0 == peer->queued_bytes) {
        return false;
    }
    /* what waits behind the message being written */
    behind = peer->queued_bytes;
    if (NULL != peer->send_msg) {
        behind = (send_charge(peer->send_msg) < behind) ? behind - send_charge(peer->send_msg) : 0;
    }
    bytes_fit = (0 == max || (behind <= max && want <= max - behind));
    fds_fit = (!carries_fds(buf) || peer->queued_fd_msgs < PMIX_PTL_MAX_QUEUED_FD_MSGS);
    if (bytes_fit && fds_fit) {
        return false;
    }
    peer->queue_overflowed = true;
    if (!bytes_fit && !reported) {
        reported = true;
        pmix_show_help("help-ptl-base.txt", "queue-bound", true, pmix_globals.hostname,
                       (NULL == peer->info) ? "UNKNOWN" : peer->info->pname.nspace,
                       (unsigned) ((NULL == peer->info) ? PMIX_RANK_UNDEF
                                                        : peer->info->pname.rank),
                       (unsigned long) (behind + want), (unsigned long) max);
    } else if (bytes_fit && !reported_fds) {
        reported_fds = true;
        pmix_show_help("help-ptl-base.txt", "queue-bound-fds", true, pmix_globals.hostname,
                       (NULL == peer->info) ? "UNKNOWN" : peer->info->pname.nspace,
                       (unsigned) ((NULL == peer->info) ? PMIX_RANK_UNDEF
                                                        : peer->info->pname.rank),
                       (unsigned long) peer->queued_fd_msgs,
                       (unsigned long) PMIX_PTL_MAX_QUEUED_FD_MSGS);
    }
    pmix_output_verbose(1, pmix_ptl_base_framework.framework_output,
                        "%s ptl:base:queue_full closing the connection to %s: "
                        "%zu bytes queued behind the one being sent with this one (bound %zu), "
                        "%zu with descriptors (bound %d)",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        (NULL == peer->info) ? "UNKNOWN" : PMIX_PNAME_PRINT(&peer->info->pname),
                        behind + want, max, peer->queued_fd_msgs,
                        PMIX_PTL_MAX_QUEUED_FD_MSGS);
    if (0 <= peer->sd) {
        shutdown(peer->sd, SHUT_RDWR);
    }
    return true;
}

/* A client went without finalizing, and its cleanup is over or has taken
 * longer than runas_timeout */
static void report_loss(void *cbdata)
{
    pmix_peer_t *peer = (pmix_peer_t *) cbdata;

    /* a host that has deregistered it in the meantime knows, and may have
     * registered the rank again */
    if (!pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped) &&
        !pmix_globals.mypeer->finalized && !peer->deregistered) {
        PMIX_REPORT_EVENT(PMIX_ERR_LOST_CONNECTION, peer, PMIX_RANGE_PROC_LOCAL,
                          _notify_complete);
    }
    PMIX_RELEASE(peer);
}

static void lost_connection(pmix_peer_t *peer);

static void lost_connection(pmix_peer_t *peer)
{
    pmix_user_gate_t *gate = NULL;
    pmix_ptl_recv_t *msg;

    /* stop all events */
    if (peer->recv_ev_active) {
        pmix_event_del(&peer->recv_event);
        peer->recv_ev_active = false;
    }
    if (peer->send_ev_active) {
        pmix_event_del(&peer->send_event);
        peer->send_ev_active = false;
    }
    /* Detach the message this peer was part-way through reading, but do
     * NOT release it here.
     *
     * That message holds a reference on this peer, taken in
     * pmix_ptl_base_recv_handler when the message was created, and it can
     * be the last one - a peer whose only remaining holder is the partial
     * message it was reading is exactly the peer that turns up in a
     * teardown.  Releasing it at this point would run rdes, drop that
     * reference, and free the peer; the assignment that used to follow was
     * then a write into freed memory, and so was every use of peer in the
     * rest of this function.
     *
     * Holding a reference of our own instead does not work, because the
     * tail of this function hands the peer to pmix_server_peer_finalized(),
     * which is an ownership transfer and not a balanced release - the
     * comment there says the call must be the last use of the object.  So
     * let the message's reference do exactly what a reference is for: keep
     * the peer alive until we are finished with it, and release it at the
     * very end. */
    msg = peer->recv_msg;
    peer->recv_msg = NULL;
    CLOSE_THE_SOCKET(peer->sd);
    peer->closed = true;
    /* nothing can send what is still queued, and it holds memory - and,
     * for a reply carrying descriptors, references on them - until the
     * peer object goes, which may be much later */
    drop_queue(peer);
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
        /* A peer whose FINALIZE arrived has finalized, even if the host
         * has not answered it yet: peer->finalized is set only by that
         * answer, which may come after the peer gave up waiting and
         * closed. It is neither lost nor reported */
        bool fin = peer->finalized || peer->finalize_counted;

        if (peer != pmix_client_globals.myserver && !peer->upstream) {
            /* A process of our own - not a server of ours, which a
             * launcher, a tool and a server at once, also has.
             *
             * If the peer simply died without finalizing, account for it:
             * its job has one local process fewer, and every collective it
             * was to take part in records it as departed. The host may have
             * told us first - by deregistering it - and the same routine
             * then does nothing a second time.
             *
             * A peer that dropped its connection by calling PMIx_Finalize
             * has not left the accounting - the rank remains expected, since
             * it may initialize again. See pmix_server_rank_lost() and issue
             * #4113. */
            if (!fin) {
                pmix_server_rank_lost(peer->nptr, peer->info);
            }
            /* finalized or lost, it is not here to be answered */
            pmix_server_grp_peer_closed(peer);
        }
        /* The rank's count of live connections goes down whatever kind of
         * server this is - a launcher, which is a tool as well, counts the
         * tools connected to it too (the finalize path gives the count back
         * in pmix_server_peer_finalized) */
        if (!peer->finalized && NULL != peer->info && 0 < peer->info->proc_cnt) {
            --peer->info->proc_cnt;
        }

        /* purge any notifications cached for this client.  Here the
         * connection really did drop, so that is what anyone parked on
         * this peer's data is told. */
        pmix_server_purge_events(peer, NULL, PMIX_ERR_LOST_CONNECTION);
        /* Its finalize may be waiting for its cleanup. The host is told now
         * instead: a self-started tool's name is free once this is over,
         * and the notice is not to come after another has taken it */
        pmix_user_gate_let_go(peer->fin_gate);
        /* Ensure we honor any peer-level epilog requests. The loss of a
         * client is reported when they are over, since a host may start the
         * process again when it hears of it. That of a self-started tool is
         * not held up, for the reason given where it is reported */
        if (!fin && !pmix_globals.mypeer->finalized &&
            peer != pmix_client_globals.myserver && NULL != peer->nptr &&
            !peer->nptr->self_started) {
            PMIX_RETAIN(peer);
            gate = pmix_user_gate_open(report_loss, peer);
            if (NULL == gate) {
                PMIX_RELEASE(peer);
            }
        }
        pmix_execute_epilog(&peer->epilog, gate);

        /* Ask which peer went away, not what I am. A launcher - prun, and
         * anything else that passes PMIX_LAUNCHER to PMIx_tool_init - is a
         * tool with an upstream server AND a server with downstream peers of
         * its own, because PMIX_PROC_LAUNCHER carries PMIX_PROC_SERVER. So
         * "am I a server" cannot distinguish the two directions, and testing
         * it here got both of them wrong: losing a tool of my own would
         * declare me disconnected from my server, while losing my server
         * would leave every sendrecv I had outstanding on it unanswered -
         * the finalize sync among them, so a launcher paid its full
         * finalize guard timer on every departure whose reply went astray.
         * That recovery lives in the client arm below, which a launcher
         * never reaches. */
        if (peer == pmix_client_globals.myserver) {
            pmix_atomic_unset_bool(&pmix_globals.connected);
        } else {
            /* end the liveness monitors it asked for - a tool can ask for
             * them as a client can */
            pmix_psensor.stop(peer, NULL);
        }
        /* end the resource monitors this peer asked for, and stop
         * sampling it in anyone else's - its pid is no longer its own */
        if (peer != pmix_client_globals.myserver) {
            pmix_pstat_base_peer_lost((struct pmix_peer_t *) peer);
        }
        pmix_ptl_base_complete_recvs(peer);
        if (NULL != gate) {
            pmix_user_gate_close(gate);
        } else if (!pmix_globals.mypeer->finalized && !fin) {
            /* if this peer already called finalize, then
             * we are just seeing their connection go away
             * when they terminate - so do not generate
             * an event. If an abnormal termination, then we do.
             *
             * Which peer it was decides whether the aggregation window is
             * worth waiting out.  Losing a client is precisely the cascade
             * the window exists for: a job that dies drops all of its
             * peers at once, and one event naming them all is the point.
             * Losing my own server is not - I have exactly one, so that
             * chain can never gain a second source and the window is a
             * second of delay in exchange for nothing.
             *
             * Nor is losing a self-started tool. It is a job of its own,
             * and this report is how the host learns it left - so it has
             * to reach the host before the tool can come back under the
             * same name, or the host would take the report for the tool
             * that came back. */
            PMIX_REPORT_EVENT_WINDOW(PMIX_ERR_LOST_CONNECTION, peer,
                                     PMIX_RANGE_PROC_LOCAL, _notify_complete,
                                     (peer == pmix_client_globals.myserver ||
                                      (NULL != peer->nptr && peer->nptr->self_started))
                                         ? &report_now
                                         : &pmix_globals.event_window);
        }

        /* if a local peer finalized cleanly and its socket has now dropped,
         * retire its peer object so it does not leak until the nspace is
         * deregistered. This MUST be the last use of peer here: the object
         * may be freed. The callers only issue a write barrier afterward
         * (they never dereference peer), so doing it inline is safe. */
        if (peer != pmix_client_globals.myserver && NULL != peer->nptr &&
            peer->nptr->self_started) {
            /* a self-started tool is retired however it left, and so are
             * its rank entry and namespace once nothing connected holds
             * them - the host did not start it and may never be told it
             * went, so nothing else would. Coming back builds them anew */
            pmix_server_tool_departed(peer);
        } else if (peer->finalized && PMIX_PEER_IS_CLIENT(peer) && !PMIX_PEER_IS_TOOL(peer)) {
            /* a pure client is tombstoned - reclaimed on reconnect or
             * namespace deregistration */
            pmix_server_peer_finalized(peer);
        } else if (peer->finalized && PMIX_PEER_IS_TOOL(peer) && !PMIX_PEER_IS_CLIENT(peer)) {
            /* a tool is freed outright: nothing resolves a tool through
             * info->peerid, so it needs no tombstone, and leaving it would
             * leak one peer per init/finalize cycle. That includes a tool
             * on a rank the host registered as a client - the server types
             * every tool's peer a tool, never a client, so it is retired
             * here too, and the rank's next connection finds it free */
            pmix_server_peer_finalized(peer);
        }

    } else {
        /* if this was the server to which I am connected,
         * then we need to exit */
        if (peer == pmix_client_globals.myserver) {
            pmix_atomic_unset_bool(&pmix_globals.connected);
        }
        /* and whichever server it was, nothing it owed us is coming. A
         * tool attached to several servers loses one that is not its
         * primary through here too, and used to leave every request
         * outstanding on it waiting forever */
        pmix_ptl_base_complete_recvs(peer);
        /* if I called finalize, then don't generate an event.
         *
         * No aggregation window here: this report names my one and only
         * server, so nothing can ever join it.  Waiting the window out is
         * what made a tool whose whole job is to watch for this - pterm,
         * which orders a DVM down and then waits for the connection to
         * drop as proof it went - spend a full second of its ~1.02 s
         * runtime waiting for an event that was ready immediately. */
        if (peer == pmix_client_globals.myserver && !pmix_globals.mypeer->finalized) {
            PMIX_REPORT_EVENT_WINDOW(PMIX_ERR_LOST_CONNECTION,
                                     pmix_client_globals.myserver,
                                     PMIX_RANGE_PROC_LOCAL, _notify_complete,
                                     &report_now);
        }
    }

    /* Now let the in-flight message go.  This is the last statement that can
     * touch the peer: the release runs rdes, which drops the message's
     * reference, and where that was the last one the peer is freed right
     * here - which is why nothing below may use it. */
    if (NULL != msg) {
        PMIX_RELEASE(msg);
    }
}

bool pmix_ptl_base_sd_closed(int sd)
{
    char c;
    ssize_t rc;
    int flags;

    if (0 > sd) {
        return false;
    }
    /* Look without taking: anything there is for whoever reads the socket.
     * Only an orderly close, or a connection the other end reset, is
     * closed - any other error, a shortage of buffers say, says nothing
     * about the other end */
#ifdef MSG_DONTWAIT
    flags = MSG_PEEK | MSG_DONTWAIT;
#else
    flags = fcntl(sd, F_GETFL, 0);
    if (0 > flags || !(flags & O_NONBLOCK)) {
        /* a look could wait */
        return false;
    }
    flags = MSG_PEEK;
#endif
    rc = recv(sd, &c, 1, flags);
    if (0 < rc ||
        (0 > rc && ECONNRESET != pmix_socket_errno && ENOTCONN != pmix_socket_errno &&
         EPIPE != pmix_socket_errno)) {
        return false;
    }
    return true;
}

bool pmix_ptl_base_reap_if_closed(pmix_peer_t *peer)
{
    if (!pmix_ptl_base_sd_closed(peer->sd)) {
        return false;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: the connection on socket %d has closed - handling its loss",
                        peer->sd);
    lost_connection(peer);
    return true;
}

/* A notice that a process the host accepted is not connected, and who to
 * tell once the host has been handed it */
typedef struct {
    pmix_event_t ev;
    pmix_event_chain_t *chain;
    pmix_op_cbfunc_t cbfunc;
    void *cbdata;
} not_connected_t;

static void not_connected_done_cb(int sd, short args, void *cbdata)
{
    not_connected_t *nc = (not_connected_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(nc);
    if (NULL != nc->cbfunc) {
        nc->cbfunc(PMIX_SUCCESS, nc->cbdata);
    }
    free(nc);
}

/* The notice has been delivered: the host's handlers have been given it.
 * Its caller is told on the progress thread, whichever thread a handler
 * finished on */
static void not_connected_done(pmix_status_t status, void *cbdata)
{
    not_connected_t *nc = (not_connected_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(status);

    PMIX_RELEASE(nc->chain);
    nc->chain = NULL;
    PMIX_THREADSHIFT(nc, not_connected_done_cb);
}

static void deliver_not_connected(int sd, short args, void *cbdata)
{
    not_connected_t *nc = (not_connected_t *) cbdata;
    pmix_event_chain_t *ch = nc->chain;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(nc);
    /* what pmix_event_timeout_cb does with a lost peer's report */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) && !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        rc = pmix_server_notify_client_of_event(ch->status, &ch->source, ch->range, ch->info,
                                                ch->ninfo, not_connected_done, nc);
        if (PMIX_SUCCESS != rc) {
            /* nothing was delivered, and nothing will be */
            PMIX_ERROR_LOG(rc);
            not_connected_done(rc, nc);
        }
    } else {
        pmix_invoke_local_event_hdlr(ch);
    }
}

void pmix_ptl_base_report_not_connected(const pmix_proc_t *proc, pmix_op_cbfunc_t cbfunc,
                                        void *cbdata)
{
    pmix_event_chain_t *ch;
    not_connected_t *nc;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: %s:%u was accepted but is not connected - telling the host",
                        proc->nspace, proc->rank);
    /* what PMIX_REPORT_EVENT_WINDOW raises for a lost peer, for a process
     * that never became one - delivered on its own, at once: it must
     * reach the host before anything else of this name can */
    nc = (not_connected_t *) calloc(1, sizeof(not_connected_t));
    ch = PMIX_NEW(pmix_event_chain_t);
    if (NULL == nc || NULL == ch) {
        goto fail;
    }
    ch->status = PMIX_ERR_LOST_CONNECTION;
    ch->range = PMIX_RANGE_PROC_LOCAL;
    PMIX_LOAD_PROCID(&ch->source, proc->nspace, proc->rank);
    PMIX_PROC_CREATE(ch->affected, 1);
    if (NULL == ch->affected) {
        goto fail;
    }
    ch->naffected = 1;
    PMIX_LOAD_PROCID(ch->affected, proc->nspace, proc->rank);
    ch->nallocated = 2;
    PMIX_INFO_CREATE(ch->info, ch->nallocated);
    if (NULL == ch->info) {
        goto fail;
    }
    ch->final_cbfunc = not_connected_done;
    ch->final_cbdata = nc;
    nc->chain = ch;
    nc->cbfunc = cbfunc;
    nc->cbdata = cbdata;
    PMIX_THREADSHIFT(nc, deliver_not_connected);
    return;

fail:
    if (NULL != ch) {
        PMIX_RELEASE(ch);
    }
    free(nc);
    /* the host cannot be told - its caller need not wait */
    if (NULL != cbfunc) {
        cbfunc(PMIX_ERR_NOMEM, cbdata);
    }
}

/* Descriptors that go with a message - see "Descriptors travel with a
 * message" in AGENTS.md.
 *
 * At most PMIX_PTL_FDS_PER_SEND go in one sendmsg, the most Linux takes
 * (SCM_MAX_FD); the receiver's control buffer has room for them. Each
 * batch rides on the bytes of the sendmsg that carries it, so a message
 * with more than one batch sends every batch but the last with a single
 * byte of its own, and the last with the rest. */
#define PMIX_PTL_FDS_PER_SEND 253

typedef union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(PMIX_PTL_FDS_PER_SEND * sizeof(int))];
} pmix_ptl_fd_ctl_t;

/* The room to take descriptors in. Linux lets a sender attach no more than
 * we do. macOS lets it attach one more (254), and any the receiver has no
 * room for stay open where nothing can find them - so elsewhere there is
 * room to spare */
#if defined(__linux__)
#    define PMIX_PTL_FDS_PER_RECV PMIX_PTL_FDS_PER_SEND
#else
#    define PMIX_PTL_FDS_PER_RECV 512
#endif

typedef union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(PMIX_PTL_FDS_PER_RECV * sizeof(int))];
} pmix_ptl_fd_recv_t;

static ssize_t send_with_fds(int sd, struct iovec *iov, int iovcnt, const int *fds,
                             size_t nfds)
{
    struct msghdr mh;
    pmix_ptl_fd_ctl_t ctl;
    struct cmsghdr *cm;

    memset(&mh, 0, sizeof(mh));
    memset(&ctl, 0, sizeof(ctl));
    mh.msg_iov = iov;
    mh.msg_iovlen = iovcnt;
    mh.msg_control = ctl.buf;
    mh.msg_controllen = CMSG_SPACE(nfds * sizeof(int));
    cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(nfds * sizeof(int));
    memcpy(CMSG_DATA(cm), fds, nfds * sizeof(int));
    return sendmsg(sd, &mh, PMIX_PTL_NOSIGNAL);
}

static pmix_status_t send_msg(int sd, pmix_ptl_send_t *msg)
{
    struct iovec iov[2];
    int iov_count;
    size_t nbytes = ntohl(msg->hdr.nbytes), want, cap, done, fdleft, batch;
    ssize_t rc;

    /* No single writev may carry more than max_write bytes. A message can
     * be up to 4 GB, and macOS refuses a writev totalling more than
     * INT_MAX with EINVAL rather than writing part of it - which dropped
     * the connection. A capped write that goes out whole is not the kernel
     * buffer filling, so keep going; only a short write waits for the
     * socket to become writable again. */
    cap = (0 < pmix_ptl_base.max_write) ? pmix_ptl_base.max_write : (size_t) INT_MAX;

    while (1) {
        /* what is left of the current region, plus the payload if the
         * header is still going out */
        iov[0].iov_base = msg->sdptr;
        iov[0].iov_len = (msg->sdbytes < cap) ? msg->sdbytes : cap;
        want = iov[0].iov_len;
        iov_count = 1;
        if (!msg->hdr_sent && NULL != msg->data && 0 < nbytes && want < cap) {
            iov[1].iov_base = msg->data->base_ptr;
            iov[1].iov_len = (nbytes < cap - want) ? nbytes : cap - want;
            want += iov[1].iov_len;
            iov_count = 2;
        }

        /* descriptors still to go out ride on this write */
        fdleft = (NULL == msg->data) ? 0 : msg->data->nfds - msg->fds_sent;
        batch = (fdleft < PMIX_PTL_FDS_PER_SEND) ? fdleft : PMIX_PTL_FDS_PER_SEND;
        if (0 < batch) {
            if (batch < fdleft) {
                /* another batch follows, and needs a byte of its own */
                iov[0].iov_len = 1;
                iov_count = 1;
                want = 1;
            }
            rc = send_with_fds(sd, iov, iov_count, &msg->data->fds[msg->fds_sent], batch);
        } else {
            rc = pmix_ptl_base_writev(sd, iov, iov_count);
        }
        if (rc < 0) {
            if (pmix_socket_errno == EINTR) {
                continue;
            } else if (pmix_socket_errno == EAGAIN) {
                /* tell the caller to keep this message on active,
                 * but let the event lib cycle so other messages
                 * can progress while this socket is busy
                 */
                return PMIX_ERR_RESOURCE_BUSY;
            } else if (pmix_socket_errno == EWOULDBLOCK) {
                /* tell the caller to keep this message on active,
                 * but let the event lib cycle so other messages
                 * can progress while this socket is busy
                 */
                return PMIX_ERR_WOULD_BLOCK;
            }
#ifdef ETOOMANYREFS
            if (0 < batch && ETOOMANYREFS == pmix_socket_errno) {
                /* Linux counts every descriptor sent and not yet read
                 * against the sender's open-file limit, and takes no more
                 * past it. Nothing of this write went out, and the count
                 * falls as peers read: the message waits and is tried
                 * again, rather than its peer being dropped */
                return PMIX_ERR_OUT_OF_RESOURCE;
            }
#endif
            /* we hit an error and cannot progress this message */
            pmix_output(0, "pmix_ptl_base: send_msg: write failed: %s (%d) [sd = %d]",
                        strerror(pmix_socket_errno), pmix_socket_errno, sd);
            return PMIX_ERR_UNREACH;
        }

        /* account for what went out - any batch went with it */
        msg->fds_sent += batch;
        if ((size_t) rc < msg->sdbytes) {
            /* part of the current region - header or payload */
            msg->sdptr = (char *) msg->sdptr + rc;
            msg->sdbytes -= (size_t) rc;
        } else if (!msg->hdr_sent) {
            /* the rest of the header, and perhaps some of the payload */
            done = (size_t) rc - msg->sdbytes;
            msg->hdr_sent = true;
            msg->sdptr = (NULL == msg->data) ? NULL : (char *) msg->data->base_ptr + done;
            msg->sdbytes = nbytes - done;
        } else {
            /* the rest of the payload */
            msg->sdptr = (char *) msg->sdptr + rc;
            msg->sdbytes = 0;
        }

        if (msg->hdr_sent && 0 == msg->sdbytes) {
            /* we successfully sent the header and the msg data if any */
            return PMIX_SUCCESS;
        }
        if ((size_t) rc < want) {
            /* short writev. This usually means the kernel buffer is full,
             * so there is no point for retrying at that time */
            return PMIX_ERR_RESOURCE_BUSY;
        }
    }
}

/* Write out everything already queued for this peer, right now.
 *
 * A peer's queued sends normally drain from its send_event, which cannot
 * fire until the event base next polls. That is fine while the peer is
 * alive, and wrong at the moment we are about to close its socket in an
 * orderly teardown: the bytes sitting on send_msg are a reply we owe that
 * peer, and closing the socket under them discards the reply with no notice
 * to either side. The peer is then left waiting for an answer that was
 * packed, queued and thrown away - which for the finalize reply means
 * waiting out the client's or tool's finalize guard timer, seconds spent
 * for nothing on every clean departure.
 *
 * Bounded and best-effort by design: the socket is non-blocking, so a peer
 * that has stopped reading gets a short grace period and then loses the
 * remainder. Truncating a message to a peer that is not draining it is much
 * cheaper than letting that peer stall the progress thread, which is what
 * an unbounded wait here would do.
 */
void pmix_ptl_base_flush_sends(pmix_peer_t *peer)
{
    pmix_ptl_send_t *msg;
    pmix_status_t rc;
    fd_set wfds;
    struct timeval tv, now, deadline;
    long left;

    if (NULL == peer || peer->sd < 0) {
        return;
    }

    /* stop the send event: we are draining by hand, and leaving it armed
     * would let it fire against a socket that is about to be closed */
    if (peer->send_ev_active) {
        pmix_event_del(&peer->send_event);
        peer->send_ev_active = false;
    }

    /* one deadline for the whole flush: a wait per message let a peer with
     * many replies queued, and not reading them, hold the progress thread
     * for as many waits */
    pmix_ptl_base_monotime(&deadline);
    deadline.tv_usec += PMIX_PTL_FLUSH_DEADLINE_USEC;
    deadline.tv_sec += deadline.tv_usec / 1000000;
    deadline.tv_usec %= 1000000;

    while (1) {
        if (NULL == peer->send_msg) {
            peer->send_msg = (pmix_ptl_send_t *) pmix_list_remove_first(&peer->send_queue);
            if (NULL == peer->send_msg) {
                break;
            }
        }
        msg = peer->send_msg;
        while (PMIX_SUCCESS != (rc = send_msg(peer->sd, msg))) {
            pmix_ptl_base_monotime(&now);
            left = (long) (deadline.tv_sec - now.tv_sec) * 1000000L +
                   (long) (deadline.tv_usec - now.tv_usec);
            if ((PMIX_ERR_RESOURCE_BUSY != rc && PMIX_ERR_WOULD_BLOCK != rc &&
                 PMIX_ERR_OUT_OF_RESOURCE != rc) ||
                0 >= left) {
                /* the peer is unreachable, or is not reading fast enough to
                 * be worth waiting on - drop this message and everything
                 * queued behind it */
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "%s ptl:base:flush_sends giving up on sd %d: %s",
                                    PMIX_NAME_PRINT(&pmix_globals.myid), peer->sd,
                                    PMIx_Error_string(rc));
                drop_queue(peer);
                return;
            }
            /* the kernel buffer is full - give it a moment to drain. select
             * is used rather than poll because sys/select.h is what PMIx
             * already requires of the platform.
             *
             * An fd_set holds only descriptors below FD_SETSIZE, and FD_SET
             * does not check: a larger one writes past the end of the set,
             * on the stack. A server hosting a few hundred local procs has
             * descriptors well past 1024, so such a socket just waits out
             * the interval - select with no sets is a portable sleep. */
            tv.tv_sec = 0;
            tv.tv_usec = (PMIX_PTL_FLUSH_RETRY_USEC < left) ? PMIX_PTL_FLUSH_RETRY_USEC : left;
            if (PMIX_ERR_OUT_OF_RESOURCE != rc && FD_SETSIZE > peer->sd) {
                /* (the socket is writable while the kernel refuses the
                 * descriptors, so for that this is the plain sleep) */
                FD_ZERO(&wfds);
                FD_SET(peer->sd, &wfds);
                select(peer->sd + 1, NULL, &wfds, NULL, &tv);
            } else {
                select(0, NULL, NULL, NULL, &tv);
            }
        }
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "%s ptl:base:flush_sends MSG SENT on sd %d tag %u",
                            PMIX_NAME_PRINT(&pmix_globals.myid), peer->sd,
                            ntohl(msg->hdr.tag));
        peer->send_msg = NULL;
        send_done(peer, msg);
    }
}

/* Make room for more of the message being read, and point the read at it.
 *
 * The length in a header is what the sender says it will send, not bytes
 * that have arrived, so nothing is allocated on its strength alone. The
 * region starts at PMIX_PTL_RECV_FIRST bytes - or the whole message, if
 * that is smaller - and doubles each time it fills, up to the length.
 * Memory then follows what has actually been received: a header naming
 * 4 GiB costs a MiB until the bytes to fill it arrive. Growing copies at
 * most once more than the message holds, and glibc extends a block this
 * large with mremap, so it usually copies nothing. Nothing is zeroed: every
 * byte is read before anything looks at it.
 *
 * On failure the region already allocated is still the message's, and is
 * released with it. */
#define PMIX_PTL_RECV_FIRST ((size_t) 1 << 20)

static bool recv_grow(pmix_ptl_recv_t *msg)
{
    size_t total = msg->hdr.nbytes, have = msg->rdalloc, want;
    char *p;

    if (0 == have) {
        want = (total < PMIX_PTL_RECV_FIRST) ? total : PMIX_PTL_RECV_FIRST;
    } else if (have > total / 2) {
        want = total;
    } else {
        want = 2 * have;
    }
    p = (char *) realloc(msg->data, want);
    if (NULL == p) {
        return false;
    }
    msg->data = p;
    msg->rdptr = p + have;
    msg->rdbytes = want - have;
    msg->rdalloc = want;
    return true;
}

/* Whether to take the descriptors a message from this peer brings. Only a
 * process's own server sends any. What another peer - a server's client or
 * tool among them - attaches is not wanted. On Linux such a peer is read
 * with no room for them, and the kernel discards them without installing
 * them here: closing one could block (a FUSE file's flush waits on its
 * daemon) and would drop every record lock this process holds on its
 * file. Elsewhere a read with no room installs them anyway, where nothing
 * can find them to close (macOS does), so they are taken and closed */
#if defined(__linux__)
#define PMIX_PTL_DISCARDS_UNREAD_FDS 1
#else
#define PMIX_PTL_DISCARDS_UNREAD_FDS 0
#endif

static bool keeps_fds(pmix_peer_t *peer)
{
    return NULL != peer && (peer == pmix_client_globals.myserver || peer->upstream);
}

/* How many descriptors a control message holds. Where there was no room for
 * all of them its length may still count those that were dropped (macOS), so
 * no more than the buffer it is in has room for */
static size_t count_fds(const struct msghdr *mh, struct cmsghdr *cm)
{
    const char *data = (const char *) CMSG_DATA(cm);
    const char *end = (const char *) mh->msg_control + mh->msg_controllen;
    size_t n, room;

    if (SOL_SOCKET != cm->cmsg_level || SCM_RIGHTS != cm->cmsg_type ||
        cm->cmsg_len < CMSG_LEN(0)) {
        return 0;
    }
    n = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    room = (data < end) ? (size_t) (end - data) / sizeof(int) : 0;
    return (n < room) ? n : room;
}

ssize_t pmix_ptl_base_recv_no_fds(int sd, void *buf, size_t size)
{
#if PMIX_PTL_DISCARDS_UNREAD_FDS
    return recv(sd, buf, size, 0);
#else
    struct msghdr mh;
    struct iovec iov;
    struct cmsghdr *cm;
    pmix_ptl_fd_recv_t ctl;
    ssize_t rc;
    size_t n, i;
    int fd;

    iov.iov_base = buf;
    iov.iov_len = size;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl.buf;
    mh.msg_controllen = sizeof(ctl.buf);
    rc = recvmsg(sd, &mh, 0);
    if (0 < rc) {
        for (cm = CMSG_FIRSTHDR(&mh); NULL != cm; cm = CMSG_NXTHDR(&mh, cm)) {
            n = count_fds(&mh, cm);
            for (i = 0; i < n; i++) {
                memcpy(&fd, (char *) CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
                close(fd);
            }
        }
    }
    return rc;
#endif
}

/* Collect the descriptors one read brought, in the order they came */
static pmix_status_t take_fds(pmix_ptl_recv_t *msg, struct msghdr *mh)
{
    struct cmsghdr *cm;
    bool keep = keeps_fds(msg->peer);
    pmix_status_t ret = PMIX_SUCCESS;
    size_t n, i;
    int fd, *tmp;

    for (cm = CMSG_FIRSTHDR(mh); NULL != cm; cm = CMSG_NXTHDR(mh, cm)) {
        n = count_fds(mh, cm);
        for (i = 0; i < n; i++) {
            memcpy(&fd, (char *) CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
            if (!keep || PMIX_SUCCESS != ret) {
                close(fd);
                continue;
            }
#ifndef MSG_CMSG_CLOEXEC
            (void) fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
            tmp = (int *) realloc(msg->fds, (msg->nfds + 1) * sizeof(int));
            if (NULL == tmp) {
                close(fd);
                ret = PMIX_ERR_NOMEM;
                continue;
            }
            msg->fds = tmp;
            msg->fds[msg->nfds++] = fd;
        }
    }
    /* some did not fit, and the kernel has dropped them: a message we take
     * descriptors from can no longer be read correctly */
    if (keep && 0 != (mh->msg_flags & MSG_CTRUNC)) {
        ret = PMIX_ERR_UNREACH;
    }
    return ret;
}

static pmix_status_t read_bytes(int sd, char **buf, size_t *remain, pmix_ptl_recv_t *msg)
{
    pmix_status_t ret = PMIX_SUCCESS;
    ssize_t rc;
    size_t chunk;
    char *ptr = *buf;
    struct msghdr mh;
    struct iovec iov;
    pmix_ptl_fd_recv_t ctl;
    bool room = PMIX_PTL_DISCARDS_UNREAD_FDS ? keeps_fds(msg->peer) : true;

    /* read until all bytes recvd or error */
    while (0 < *remain) {
        /* a message may be up to 4 GB, and macOS refuses a read() of more
         * than INT_MAX bytes with EINVAL rather than returning a short
         * count - which would drop the connection */
        chunk = (INT_MAX < *remain) ? (size_t) INT_MAX : *remain;
        /* recvmsg, not read: a read drops any descriptors that came with
         * the bytes it returns - which, where the kernel then discards them,
         * is what is wanted from a peer whose descriptors are not taken */
        iov.iov_base = ptr;
        iov.iov_len = chunk;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        if (room) {
            mh.msg_control = ctl.buf;
            mh.msg_controllen = sizeof(ctl.buf);
        }
#ifdef MSG_CMSG_CLOEXEC
        rc = recvmsg(sd, &mh, MSG_CMSG_CLOEXEC);
#else
        rc = recvmsg(sd, &mh, 0);
#endif
        if (room && 0 < rc && 0 < mh.msg_controllen) {
            ret = take_fds(msg, &mh);
            if (PMIX_SUCCESS != ret) {
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "pmix_ptl_base_msg_recv: descriptors lost: %s",
                                    PMIx_Error_string(ret));
                ret = PMIX_ERR_UNREACH;
                goto exit;
            }
        }
        if (rc < 0) {
            if (pmix_socket_errno == EINTR) {
                continue;
            } else if (pmix_socket_errno == EAGAIN) {
                /* tell the caller to keep this message on active,
                 * but let the event lib cycle so other messages
                 * can progress while this socket is busy
                 */
                ret = PMIX_ERR_RESOURCE_BUSY;
                goto exit;
            } else if (pmix_socket_errno == EWOULDBLOCK) {
                /* tell the caller to keep this message on active,
                 * but let the event lib cycle so other messages
                 * can progress while this socket is busy
                 */
                ret = PMIX_ERR_WOULD_BLOCK;
                goto exit;
            }
            /* we hit an error and cannot progress this message - let
             * the caller know to abort it
             */
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "pmix_ptl_base_msg_recv: read failed: %s (%d)",
                                strerror(pmix_socket_errno), pmix_socket_errno);
            ret = PMIX_ERR_UNREACH;
            goto exit;
        } else if (0 == rc) {
            /* the remote peer closed the connection */
            ret = PMIX_ERR_UNREACH;
            goto exit;
        }
        /* we were able to read something, so adjust counters and location */
        *remain -= (size_t) rc;
        ptr += rc;
    }
    /* we read the full data block */
exit:
    *buf = ptr;
    return ret;
}

/* Resume a send that fd_wait() paused, unless the peer has since stopped
 * sending - torn down, or drained by hand - which clears send_ev_active */
static void fd_resume(int sd, short args, void *cbdata)
{
    pmix_ptl_fd_wait_t *w = (pmix_ptl_fd_wait_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(w);
    if (w->peer->send_ev_active && 0 <= w->peer->sd) {
        pmix_event_add(&w->peer->send_event, 0);
    }
    PMIX_RELEASE(w);
}

/* The kernel will not take the descriptors this peer's message carries
 * yet. The socket is writable, so its send event would fire again at
 * once: take it off for a moment instead. send_ev_active stays set, so
 * nothing queued meanwhile re-adds it early, and every teardown still
 * finds it to clear */
static void fd_wait(pmix_peer_t *peer)
{
    pmix_ptl_fd_wait_t *w = PMIX_NEW(pmix_ptl_fd_wait_t);

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "%s ptl:base:send_handler descriptors to %s must wait: "
                        "too many are not yet read",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIX_PNAME_PRINT(&peer->info->pname));
    pmix_event_del(&peer->send_event);
    PMIX_RETAIN(peer);
    w->peer = peer;
    PMIX_THREADSHIFT_DELAY(w, fd_resume, PMIX_PTL_FD_RETRY_SEC);
}

/*
 * A file descriptor is available/ready for send. Check the state
 * of the socket and take the appropriate action.
 */
void pmix_ptl_base_send_handler(int sd, short flags, void *cbdata)
{
    pmix_peer_t *peer = (pmix_peer_t *) cbdata;
    pmix_ptl_send_t *msg = peer->send_msg;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, flags);

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(peer);

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "%s ptl:base:send_handler SENDING TO PEER %s tag %u with %s msg",
                        PMIX_NAME_PRINT(&pmix_globals.myid), PMIX_PNAME_PRINT(&peer->info->pname),
                        (NULL == msg) ? UINT_MAX : ntohl(msg->hdr.tag),
                        (NULL == msg) ? "NULL" : "NON-NULL");

    if (NULL != msg) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:send_handler SENDING MSG TO %s TAG %u",
                            PMIX_PNAME_PRINT(&peer->info->pname), ntohl(msg->hdr.tag));
        if (PMIX_SUCCESS == (rc = send_msg(peer->sd, msg))) {
            // message is complete
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base:send_handler MSG SENT");
            peer->send_msg = NULL;
            send_done(peer, msg);
        } else if (PMIX_ERR_RESOURCE_BUSY == rc || PMIX_ERR_WOULD_BLOCK == rc) {
            /* exit this event and let the event lib progress */
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base:send_handler RES BUSY OR WOULD BLOCK");
            /* ensure we post the modified peer object before another thread
             * picks it back up */
            PMIX_POST_OBJECT(peer);
            return;
        } else if (PMIX_ERR_OUT_OF_RESOURCE == rc) {
            fd_wait(peer);
            PMIX_POST_OBJECT(peer);
            return;
        } else {
            pmix_output_verbose(5, pmix_ptl_base_framework.framework_output, "%s SEND ERROR %s",
                                PMIX_NAME_PRINT(&pmix_globals.myid), PMIx_Error_string(rc));
            // report the error
            pmix_event_del(&peer->send_event);
            peer->send_ev_active = false;
            peer->send_msg = NULL;
            send_done(peer, msg);
            lost_connection(peer);
            /* ensure we post the modified peer object before another thread
             * picks it back up */
            PMIX_POST_OBJECT(peer);
            return;
        }

        /* if current message completed - progress any pending sends by
         * moving the next in the queue into the "on-deck" position. Note
         * that this doesn't mean we send the message right now - we will
         * wait for another send_event to fire before doing so. This gives
         * us a chance to service any pending recvs.
         */
        peer->send_msg = (pmix_ptl_send_t *) pmix_list_remove_first(&peer->send_queue);
    }

    /* if nothing else to do unregister for send event notifications */
    if (NULL == peer->send_msg && peer->send_ev_active) {
        pmix_event_del(&peer->send_event);
        peer->send_ev_active = false;
    }
    /* ensure we post the modified peer object before another thread
     * picks it back up */
    PMIX_POST_OBJECT(peer);
}

/*
 * Dispatch to the appropriate action routine based on the state
 * of the connection with the peer.
 */

void pmix_ptl_base_recv_handler(int sd, short flags, void *cbdata)
{
    pmix_status_t rc;
    pmix_peer_t *peer = (pmix_peer_t *) cbdata;
    pmix_ptl_recv_t *msg = NULL;
    size_t limit;
    PMIX_HIDE_UNUSED_PARAMS(flags);

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(peer);

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "%s ptl:base:recv:handler called with peer %s:%u",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        (NULL == peer) ? "NULL" : peer->info->pname.nspace,
                        (NULL == peer) ? PMIX_RANK_UNDEF : peer->info->pname.rank);

    if (NULL == peer) {
        return;
    }
    /* allocate a new message and setup for recv */
    if (NULL == peer->recv_msg) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:recv:handler allocate new recv msg");
        peer->recv_msg = PMIX_NEW(pmix_ptl_recv_t);
        if (NULL == peer->recv_msg) {
            pmix_output(0, "ptl:base:recv_handler: unable to allocate recv message\n");
            goto err_close;
        }
        PMIX_RETAIN(peer);
        peer->recv_msg->peer = peer; // provide a handle back to the peer object
        /* start by reading the header */
        peer->recv_msg->rdptr = (char *) &peer->recv_msg->hdr;
        peer->recv_msg->rdbytes = sizeof(pmix_ptl_hdr_t);
    }
    msg = peer->recv_msg;
    msg->sd = sd;
    /* if the header hasn't been completely read, read it
     *
     * Straight into the message, through the cursor set up above, so a
     * header that arrives in pieces resumes where it stopped. It used to
     * be read into a local copy that each call started afresh, which threw
     * away whatever part had arrived before the socket ran dry - and from
     * then on every header was read from the wrong offset in the stream.
     * A sender produces exactly that split when its own kernel buffer
     * fills part-way through a header (see send_msg). */
    if (!msg->hdr_recvd) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:recv:handler read hdr on socket %d", peer->sd);
        if (PMIX_SUCCESS == (rc = read_bytes(peer->sd, &msg->rdptr, &msg->rdbytes, msg))) {
            /* completed reading the header */
            peer->recv_msg->hdr_recvd = true;
            /* convert the hdr to host format */
            peer->recv_msg->hdr.pindex = ntohl(peer->recv_msg->hdr.pindex);
            peer->recv_msg->hdr.tag = ntohl(peer->recv_msg->hdr.tag);
            peer->recv_msg->hdr.nbytes = ntohl(peer->recv_msg->hdr.nbytes);
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "%s RECVD MSG FROM %s FOR TAG %d SIZE %d",
                                PMIX_NAME_PRINT(&pmix_globals.myid),
                                PMIX_PNAME_PRINT(&peer->info->pname), (int) peer->recv_msg->hdr.tag,
                                (int) peer->recv_msg->hdr.nbytes);
            /* if this is a zero-byte message, then we are done */
            if (0 == peer->recv_msg->hdr.nbytes) {
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "%s RECVD ZERO-BYTE MESSAGE FROM %s for tag %d",
                                    PMIX_NAME_PRINT(&pmix_globals.myid),
                                    PMIX_PNAME_PRINT(&peer->info->pname), peer->recv_msg->hdr.tag);
                peer->recv_msg->data = NULL; // make sure
                peer->recv_msg->rdptr = NULL;
                peer->recv_msg->rdbytes = 0;
                /* post it for delivery */
                PMIX_ACTIVATE_POST_MSG(peer->recv_msg);
                peer->recv_msg = NULL;
                PMIX_POST_OBJECT(peer);
                return;
            } else {
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "ptl:base:recv:handler allocate data region of size %lu",
                                    (unsigned long) peer->recv_msg->hdr.nbytes);
                /* allocate the data region - after checking it against the
                 * size limit, which is this transport's own bound unless
                 * bfrops_base_max_unpack_size is set lower */
                limit = pmix_bfrop_size_limit(pmix_ptl_base.max_msg_size);
                if (limit < peer->recv_msg->hdr.nbytes) {
                    pmix_show_help("help-pmix-runtime.txt", "ptl:msg_size", true,
                                   (unsigned long) peer->recv_msg->hdr.nbytes,
                                   (unsigned long) limit);
                    goto err_close;
                }
                /* The length came off the wire: it is what the sender says
                 * it will send, so only the first part of it is allocated
                 * now and the rest as it arrives (recv_grow) */
                if (!recv_grow(peer->recv_msg)) {
                    pmix_output(0, "ptl:base:recv_handler: cannot allocate room for "
                                "a %lu-byte message from %s",
                                (unsigned long) peer->recv_msg->hdr.nbytes,
                                PMIX_PNAME_PRINT(&peer->info->pname));
                    goto err_close;
                }
            }
            /* fall thru and attempt to read the data */
        } else if (PMIX_ERR_RESOURCE_BUSY == rc || PMIX_ERR_WOULD_BLOCK == rc) {
            /* exit this event and let the event lib progress */
            return;
        } else {
            /* the remote peer closed the connection - report that condition
             * and let the caller know
             */
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "%s ptl:base:msg_recv: peer %s closed connection",
                                PMIX_NAME_PRINT(&pmix_globals.myid),
                                PMIX_PNAME_PRINT(&peer->info->pname));
            goto err_close;
        }
    }

    if (peer->recv_msg->hdr_recvd) {
        /* continue to read the data block - we start from
         * wherever we left off, which could be at the
         * beginning or somewhere in the message
         */
        while (PMIX_SUCCESS == (rc = read_bytes(peer->sd, &msg->rdptr, &msg->rdbytes, msg)) &&
               msg->rdalloc < msg->hdr.nbytes) {
            /* filled what is allocated so far, and more is coming */
            if (!recv_grow(msg)) {
                pmix_output(0, "ptl:base:recv_handler: cannot allocate room for "
                            "a %lu-byte message from %s",
                            (unsigned long) msg->hdr.nbytes,
                            PMIX_PNAME_PRINT(&peer->info->pname));
                goto err_close;
            }
        }
        if (PMIX_SUCCESS == rc) {
            /* we recvd all of the message */
            pmix_output_verbose(
                2, pmix_ptl_base_framework.framework_output,
                "%s:%d RECVD COMPLETE MESSAGE FROM SERVER OF %d BYTES FOR TAG %d ON PEER SOCKET %d",
                pmix_globals.myid.nspace, pmix_globals.myid.rank, (int) peer->recv_msg->hdr.nbytes,
                peer->recv_msg->hdr.tag, peer->sd);
            /* post it for delivery */
            PMIX_ACTIVATE_POST_MSG(peer->recv_msg);
            peer->recv_msg = NULL;
            /* ensure we post the modified peer object before another thread
             * picks it back up */
            PMIX_POST_OBJECT(peer);
            return;
        } else if (PMIX_ERR_RESOURCE_BUSY == rc || PMIX_ERR_WOULD_BLOCK == rc) {
            /* exit this event and let the event lib progress */
            /* ensure we post the modified peer object before another thread
             * picks it back up */
            PMIX_POST_OBJECT(peer);
            return;
        } else {
            /* the remote peer closed the connection - report that condition
             * and let the caller know
             */
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "%s:%d ptl:base:msg_recv: peer %s:%d closed connection",
                                pmix_globals.myid.nspace, pmix_globals.myid.rank,
                                peer->nptr->nspace, peer->info->pname.rank);
            goto err_close;
        }
    }
    /* success */
    return;

err_close:
    /* Everything this used to do before calling lost_connection - stop the
     * two events, release peer->recv_msg - lost_connection does itself, on
     * exactly the same object, as its first three statements.  Doing it
     * here as well was not merely redundant: releasing peer->recv_msg drops
     * the reference it holds on this peer (taken above, when the message
     * was created), so this teardown could free the peer and then hand the
     * dangling pointer to lost_connection.  Just call it. */
    lost_connection(peer);
    /* ensure we post the modified peer object before another thread
     * picks it back up.  lost_connection may have freed the peer, which is
     * why this is a write barrier and not a dereference. */
    PMIX_POST_OBJECT(peer);
}

/* Deliver a message to ourselves, bypassing the socket we do not have.
 *
 * A one-way loopback (kind NONE) matches like anything off a socket. A
 * sendrecv to ourselves is harder, because the request and its reply carry
 * the same tag. The request is posted AFTER the recv for its reply, and a
 * dynamic-tag recv is prepended, so the request would match that recv
 * first and be handed to the reply callback as if it were the answer. And
 * the reply, arriving where nothing waits for it, would fall through to a
 * server's wildcard recv and be read as a command - the error that draws
 * is itself a reply to ourselves, and the two go round forever. So
 * pmix_ptl_base_process_msg keeps them apart: a REQUEST never matches a
 * dynamic-tag recv, and a REPLY never matches the wildcard.
 */
pmix_status_t pmix_ptl_base_post_loopback(struct pmix_peer_t *pr, pmix_ptl_tag_t tag,
                                          pmix_buffer_t *buf, pmix_ptl_loopback_t kind)
{
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    pmix_ptl_recv_t *msg;

    msg = PMIX_NEW(pmix_ptl_recv_t);
    if (NULL == msg) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(peer);
    msg->peer = peer;
    msg->hdr.pindex = pmix_globals.pindex;
    msg->hdr.tag = tag;
    msg->loopback = kind;
    if (NULL != buf) {
        msg->hdr.nbytes = buf->bytes_used;
        msg->data = buf->base_ptr;
        buf->base_ptr = NULL;
        buf->bytes_used = 0;
        /* The message holds plain descriptors, each its own, so any the
         * buffer borrowed become duplicates first. One that cannot be
         * duplicated arrives empty, as one the reader was not sent. */
        if (PMIX_SUCCESS != pmix_bfrops_base_buffer_own_fds(buf)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "%s: a descriptor could not be duplicated for a message to ourselves",
                                PMIX_NAME_PRINT(&pmix_globals.myid));
        }
        msg->fds = buf->fds;
        msg->nfds = buf->nfds;
        buf->fds = NULL;
        buf->nfds = 0;
        PMIX_RELEASE(buf);
    }
    PMIX_ACTIVATE_POST_MSG(msg);
    return PMIX_SUCCESS;
}

void pmix_ptl_base_send(int sd, short args, void *cbdata)
{
    pmix_ptl_queue_t *queue = (pmix_ptl_queue_t *) cbdata;
    pmix_ptl_send_t *snd;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(queue);

    if (NULL == queue->peer || NULL == queue->peer->info || NULL == queue->peer->nptr) {
        /* we don't know this peer */
        if (NULL != queue->buf) {
            PMIX_RELEASE(queue->buf);
        }
        PMIX_RELEASE(queue);
        return;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "[%s:%d] send to %s:%u of size %u on tag %d", __FILE__, __LINE__,
                        (queue->peer)->info->pname.nspace, (queue->peer)->info->pname.rank,
                        (NULL == queue->buf) ? 0 : (unsigned) queue->buf->bytes_used, (queue->tag));

    if (NULL == queue->buf) {
        /* nothing to send? */
        PMIX_RELEASE(queue);
        return;
    }

    if (PMIX_PTL_MSG_TOO_BIG(queue->buf)) {
        /* see PMIX_PTL_MSG_TOO_BIG - nobody waits on a one-way send, so
         * refusing it is all there is to do, but say so */
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        PMIX_RELEASE(queue->buf);
        PMIX_RELEASE(queue);
        return;
    }

    /* is this a send to myself? */
    if (queue->peer == pmix_globals.mypeer) {
        /* just push it to the matching code */
        if (PMIX_SUCCESS != pmix_ptl_base_post_loopback(queue->peer, queue->tag, queue->buf,
                                                        PMIX_PTL_LOOPBACK_NONE)) {
            goto nomem;
        }
        queue->buf = NULL;
        PMIX_RELEASE(queue);
        return;
    }

    /* do we have a live connection? */
    if (queue->peer->sd < 0) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output, "%s no connection",
                            PMIX_NAME_PRINT(&pmix_globals.myid));
        if (NULL != queue->buf) {
            PMIX_RELEASE(queue->buf);
        }
        PMIX_RELEASE(queue);
        return;
    }

    /* held to the peer's bound: nobody waits on a one-way send, so the
     * message is simply not sent */
    if (pmix_ptl_base_queue_full(queue->peer, queue->buf)) {
        PMIX_RELEASE(queue->buf);
        PMIX_RELEASE(queue);
        return;
    }

    snd = PMIX_NEW(pmix_ptl_send_t);
    if (NULL == snd) {
        goto nomem;
    }
    snd->hdr.pindex = htonl(pmix_globals.pindex);
    snd->hdr.tag = htonl(queue->tag);
    snd->hdr.nbytes = htonl((queue->buf)->bytes_used);
    snd->data = (queue->buf);
    /* always start with the header */
    snd->sdptr = (char *) &snd->hdr;
    snd->sdbytes = sizeof(pmix_ptl_hdr_t);

    pmix_ptl_base_enqueue(queue->peer, snd);
    /* Ensure the send event is active.
     *
     * Only claim it is if it really became so. A peer is on
     * pmix_server_globals.clients and has its sd from the moment the
     * connection is accepted, but its send_event is not assigned a base
     * until the handshake completes - so a send posted in that window
     * reaches here, passes the sd test above, and finds an event
     * libevent will not take ("event_add: event has no event_base
     * set"). Recording that as active is what makes the failure
     * permanent rather than transient: the flag says an event will
     * drain this peer, no event ever fires, and this message and every
     * one queued behind it sit on send_msg for the life of the peer.
     * A collective involving it then never completes and nothing says
     * why.
     *
     * Leaving the flag false keeps the message queued and lets the next
     * send - or the connection completing, which activates a pending
     * one - try again against an event that by then has a base. */
    if (!(queue->peer)->send_ev_active) {
        PMIX_POST_OBJECT(queue->peer);
        if (0 == pmix_event_add(&(queue->peer)->send_event, 0)) {
            (queue->peer)->send_ev_active = true;
        }
    }
    PMIX_RELEASE(queue);
    PMIX_POST_OBJECT(snd);
    return;

nomem:
    /* a one-way send has nobody waiting on it, so dropping it is all
     * there is to do - but say so */
    PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
    PMIX_RELEASE(queue->buf);
    PMIX_RELEASE(queue);
}

void pmix_ptl_base_send_recv(int fd, short args, void *cbdata)
{
    pmix_ptl_sr_t *ms = (pmix_ptl_sr_t *) cbdata;
    pmix_ptl_posted_recv_t *req = NULL;
    pmix_ptl_send_t *snd;
    uint32_t tag;
    PMIX_HIDE_UNUSED_PARAMS(fd, args);

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(ms);

    if (NULL == ms->peer || NULL == ms->peer->info || NULL == ms->peer->nptr ||
        (ms->peer != pmix_globals.mypeer && ms->peer->sd < 0)) {
        /* this peer has lost connection - or lost it after the caller
         * checked, which is the race that matters. The caller is waiting
         * on this callback, blocked if the API is, so it must still be
         * answered: with the empty buffer a sendrecv outstanding when a
         * connection drops gets, which every callback already reads as
         * "no reply". Dropping the request silently left it waiting
         * forever. */
        goto unanswered;
    }

    if (ms->peer == pmix_globals.mypeer && !PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
        /* a request to ourselves is answered by our own server half - a
         * process without one has nobody to read it, and would wait on
         * the reply forever */
        goto unanswered;
    }

    if (NULL == ms->bfr) {
        /* nothing to send? */
        PMIX_RELEASE(ms);
        return;
    }

    if (PMIX_PTL_MSG_TOO_BIG(ms->bfr)) {
        /* see PMIX_PTL_MSG_TOO_BIG - the caller is waiting, so answer it */
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        goto unanswered;
    }

    /* take the next tag in the sequence of tags for this peer */
    ms->peer->dyn_tags_current++;
    if (ms->peer->dyn_tags_current == ms->peer->dyn_tags_end) {
        ms->peer->dyn_tags_current = ms->peer->dyn_tags_start;
    }
    tag = ms->peer->dyn_tags_current;

    if (NULL != ms->cbfunc) {
        /* if a callback msg is expected, setup a recv for it */
        req = PMIX_NEW(pmix_ptl_posted_recv_t);
        if (NULL == req) {
            goto unanswered;
        }
        req->peer = ms->peer;
        req->tag = tag;
        req->cbfunc = ms->cbfunc;
        req->cbdata = ms->cbdata;

        pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                            "posting recv on tag %d",
                            req->tag);
        /* add it to the list of recvs - ahead of any wildcard recv, so
         * the reply is matched here rather than read as a command */
        pmix_list_prepend(&pmix_ptl_base.posted_recvs, &req->super);
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "QUEUEING MSG TO SERVER %s ON SOCKET %d OF SIZE %d",
                        PMIX_PNAME_PRINT(&ms->peer->info->pname), ms->peer->sd,
                        (int) ms->bfr->bytes_used);

    /* is this a send to myself? The request goes to our own command
     * handler, and its reply comes back through PMIX_SERVER_QUEUE_REPLY to
     * the recv just posted - see pmix_ptl_base_post_loopback for how the
     * two are kept apart, since they carry the same tag */
    if (ms->peer == pmix_globals.mypeer) {
        if (PMIX_SUCCESS != pmix_ptl_base_post_loopback(ms->peer, tag, ms->bfr,
                                                        PMIX_PTL_LOOPBACK_REQUEST)) {
            goto unposted;
        }
        ms->bfr = NULL;
        PMIX_RELEASE(ms);
        return;
    }

    /* held to the peer's bound: the caller is waiting, so the request is
     * answered as one that could not be sent */
    if (pmix_ptl_base_queue_full(ms->peer, ms->bfr)) {
        goto unposted;
    }

    snd = PMIX_NEW(pmix_ptl_send_t);
    if (NULL == snd) {
        goto unposted;
    }
    snd->hdr.pindex = htonl(pmix_globals.pindex);
    snd->hdr.tag = htonl(tag);
    snd->hdr.nbytes = htonl(ms->bfr->bytes_used);
    snd->data = ms->bfr;
    /* always start with the header */
    snd->sdptr = (char *) &snd->hdr;
    snd->sdbytes = sizeof(pmix_ptl_hdr_t);

    pmix_ptl_base_enqueue(ms->peer, snd);
    /* ensure the send event is active - see the note on the same
     * sequence in pmix_ptl_base_send() for why the flag follows the
     * event rather than leading it */
    if (!ms->peer->send_ev_active) {
        PMIX_POST_OBJECT(snd);
        if (0 == pmix_event_add(&ms->peer->send_event, 0)) {
            ms->peer->send_ev_active = true;
        }
    }

    /* cleanup */
    PMIX_RELEASE(ms);
    PMIX_POST_OBJECT(snd);
    return;

unposted:
    /* the message cannot be sent, so take back the recv posted for its
     * reply before answering the caller ourselves */
    if (NULL != req) {
        pmix_list_remove_item(&pmix_ptl_base.posted_recvs, &req->super);
        PMIX_RELEASE(req);
    }
unanswered:
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "%s ptl:base:send_recv could not send to %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        (NULL == ms->peer) ? "NULL" : PMIX_PEER_PRINT(ms->peer));
    if (NULL != ms->bfr) {
        PMIX_RELEASE(ms->bfr);
    }
    if (NULL != ms->cbfunc) {
        deliver_empty(ms->peer, UINT32_MAX, ms->cbfunc, ms->cbdata);
    }
    PMIX_RELEASE(ms);
}

void pmix_ptl_base_process_msg(int fd, short flags, void *cbdata)
{
    pmix_ptl_recv_t *msg = (pmix_ptl_recv_t *) cbdata;
    pmix_ptl_posted_recv_t *rcv;
    pmix_buffer_t buf;
    PMIX_HIDE_UNUSED_PARAMS(fd, flags);

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(msg);

    pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                        "%s message received from %s with %d bytes for tag %u on socket %d",
                        PMIX_NAME_PRINT(&pmix_globals.myid), PMIX_PEER_PRINT(msg->peer),
                        (int) msg->hdr.nbytes, msg->hdr.tag, msg->sd);

    /* A process we serve whose connection was torn down after this was read
     * is accounted for as gone, and what it asked for is not started. What
     * our own server sent before it went still counts. */
    if (NULL != msg->peer && msg->peer->closed &&
        msg->peer != pmix_client_globals.myserver && !msg->peer->upstream) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "%s discarding message from departed %s on tag %u",
                            PMIX_NAME_PRINT(&pmix_globals.myid), PMIX_PEER_PRINT(msg->peer),
                            msg->hdr.tag);
        PMIX_RELEASE(msg);
        return;
    }

    /* see if we have a waiting recv for this message */
    PMIX_LIST_FOREACH (rcv, &pmix_ptl_base.posted_recvs, pmix_ptl_posted_recv_t) {
        pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                            "checking msg from %s on tag %u for peer %s tag %u",
                            (NULL == msg->peer) ? "NULL" : PMIX_PEER_PRINT(msg->peer), msg->hdr.tag,
                            (NULL == rcv->peer) ? "NULL" : PMIX_PEER_PRINT(rcv->peer), rcv->tag);

        // if the msg and rcv peers don't match, then skip this rcv
        if (NULL != rcv->peer && msg->peer != rcv->peer && UINT_MAX != rcv->tag) {
            continue;
        }
        /* a request to ourselves is not the reply to itself, and a reply
         * to ourselves is never a command - see pmix_ptl_base_post_loopback */
        if (PMIX_PTL_LOOPBACK_REQUEST == msg->loopback &&
            PMIX_PTL_TAG_DYNAMIC <= rcv->tag && UINT_MAX != rcv->tag) {
            continue;
        }
        if (PMIX_PTL_LOOPBACK_REPLY == msg->loopback && UINT_MAX == rcv->tag) {
            continue;
        }
        if (msg->hdr.tag == rcv->tag || UINT_MAX == rcv->tag) {
            /* a dynamic-tag recv is one-shot: take it off the list before
             * its callback runs, so nothing the callback does - posting
             * another recv, or a lost connection completing this peer's
             * outstanding ones - can find it still there */
            if (PMIX_PTL_TAG_DYNAMIC <= rcv->tag && UINT_MAX != rcv->tag) {
                pmix_list_remove_item(&pmix_ptl_base.posted_recvs, &rcv->super);
            }
            if (NULL != rcv->cbfunc) {
                /* construct and load the buffer */
                PMIX_CONSTRUCT(&buf, pmix_buffer_t);
                if (NULL != msg->data) {
                    PMIX_LOAD_BUFFER(msg->peer, &buf, msg->data, msg->hdr.nbytes);
                } else {
                    /* we need to at least set the buffer type so
                     * unpack of a zero-byte message doesn't error */
                    buf.type = msg->peer->nptr->compat.type;
                }
                msg->data = NULL; // protect the data region
                /* and the descriptors that came with it go to the buffer,
                 * whose destruct closes any the callback did not take */
                buf.fds = msg->fds;
                buf.nfds = msg->nfds;
                msg->fds = NULL;
                msg->nfds = 0;
                pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                                    "%s:%d EXECUTE CALLBACK for tag %u with %d bytes",
                                    pmix_globals.myid.nspace, pmix_globals.myid.rank,
                                    msg->hdr.tag, (int)buf.bytes_used);
                rcv->cbfunc(msg->peer, &msg->hdr, &buf, rcv->cbdata);
                pmix_output_verbose(5, pmix_ptl_base_framework.framework_output,
                                    "%s:%d CALLBACK COMPLETE", pmix_globals.myid.nspace,
                                    pmix_globals.myid.rank);
                PMIX_DESTRUCT(&buf); // free's the msg data
            }
            /* done with the recv if it is a dynamic tag */
            if (PMIX_PTL_TAG_DYNAMIC <= rcv->tag && UINT_MAX != rcv->tag) {
                PMIX_RELEASE(rcv);
            }
            PMIX_RELEASE(msg);
            return;
        }
    }

    /* Nothing was waiting for this message. That is unusual, but it is
     * not necessarily a defect, and it is never something the user can
     * act on - so it is a framework trace rather than a show_help that
     * asks them to report a bug to the PMIx developers.
     *
     * Note that on a server this is nearly unreachable: the command
     * switchyard posts a wildcard (UINT_MAX) recv, which matches
     * anything. So an unmatched message is almost always a *reply* that
     * arrived after the recv expecting it was removed, or one sent on a
     * reserved tag by a peer whose partner never posted for it. Raise
     * the framework verbosity to see these. */
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "%s discarding unexpected message from %s on tag %u",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIX_PEER_PRINT(msg->peer), msg->hdr.tag);
    if (PMIX_PTL_LOOPBACK_REPLY != msg->loopback) {
        /* a reply to ourselves that nobody waits for is our own server
         * half answering a request its caller has already given up on -
         * nothing to tell anyone */
        PMIX_REPORT_EVENT(PMIX_ERROR, msg->peer, PMIX_RANGE_NAMESPACE, _notify_complete);
    }
    PMIX_RELEASE(msg);
}
