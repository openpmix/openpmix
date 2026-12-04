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
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"
#include "include/pmix_stdint.h"

#include <stdio.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif

#include "include/pmix_socket_errno.h"
#include "src/client/pmix_client_ops.h"
#include "src/common/pmix_pfexec.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/psec/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_getid.h"
#include "src/util/pmix_if.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_strnlen.h"

#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/base/ptl_base_handshake.h"

static void process_cbfunc(int sd, short args, void *cbdata);
static void cnct_cbfunc(pmix_status_t status, pmix_proc_t *proc, void *cbdata);
static void _check_cached_events(pmix_peer_t *peer);
static pmix_status_t process_tool_request(pmix_pending_connection_t *pnd, char *mg, size_t cnt);

// Local objects
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_status_t status;
    pmix_status_t reply;
    pmix_pending_connection_t *pnd;
    pmix_peer_t *peer;
    /* the psec module the peer was validated with - which need not be
     * the one its namespace carries */
    pmix_psec_module_t *psec;
    pmix_info_t *info;
    size_t ninfo;
} cnct_hdlr_t;
static void chcon(cnct_hdlr_t *p)
{
    memset(&p->ev, 0, sizeof(pmix_event_t));
    p->pnd = NULL;
    p->peer = NULL;
    p->psec = NULL;
    p->info = NULL;
    p->ninfo = 0;
}
static void chdes(cnct_hdlr_t *p)
{
    if (NULL != p->pnd) {
        PMIX_RELEASE(p->pnd);
    }
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
}
static PMIX_CLASS_INSTANCE(cnct_hdlr_t,
                           pmix_object_t,
                           chcon, chdes);

static void _cnct_complete(int sd, short args, void *cbdata)
{
    cnct_hdlr_t *ch = (cnct_hdlr_t *) cbdata;
    uint32_t u32;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    if (PMIX_SUCCESS != ch->status) {
        goto error;
    }

    /* tell the client all is good */
    u32 = htonl(ch->reply);
    rc = pmix_ptl_base_send_blocking(ch->pnd->sd, (char *) &u32, sizeof(uint32_t));
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    /* If needed, perform the handshake. The macro will update reply */
    PMIX_PSEC_SERVER_HANDSHAKE_IFNEED_WITH(ch->reply, ch->psec, ch->peer);

    /* It is possible that connection validation failed */
    if (PMIX_SUCCESS != ch->reply) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "validation of client connection failed");
        goto error;
    }

    /* send the client's array index */
    u32 = htonl(ch->peer->index);
    rc = pmix_ptl_base_send_blocking(ch->pnd->sd, (char *) &u32, sizeof(uint32_t));
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "connect-ack from client completed");

    pmix_ptl_base_set_nonblocking(ch->pnd->sd);

    /* start the events for this client */
    pmix_event_assign(&ch->peer->recv_event, pmix_globals.evbase, ch->pnd->sd, EV_READ | EV_PERSIST,
                      pmix_ptl_base_recv_handler, ch->peer);
    pmix_event_add(&ch->peer->recv_event, NULL);
    ch->peer->recv_ev_active = true;
    pmix_event_assign(&ch->peer->send_event, pmix_globals.evbase, ch->pnd->sd, EV_WRITE | EV_PERSIST,
                      pmix_ptl_base_send_handler, ch->peer);
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "pmix:server client %s:%u has connected on socket %d",
                        ch->peer->info->pname.nspace, ch->peer->info->pname.rank, ch->peer->sd);

    /* check the cached events and update the client */
    _check_cached_events(ch->peer);
    PMIX_RELEASE(ch);
    return;

error:
    if (NULL != ch->peer) {
        /* Undo the bookkeeping the connection handler did on this rank's
         * behalf before it handed us the peer: the live-process count it
         * incremented and the clients-array slot it pointed the rank at.
         * Leaving proc_cnt raised strands the rank at a count that never
         * drops again, which blocks the tombstone reclaim on a later
         * reconnect (that reclaim requires proc_cnt == 0), and leaving
         * peerid set points the rank at a slot we are about to empty. */
        if (NULL != ch->peer->info) {
            if (0 < ch->peer->info->proc_cnt) {
                --ch->peer->info->proc_cnt;
            }
            if (ch->peer->info->peerid == ch->peer->index) {
                ch->peer->info->peerid = -1;
            }
        }
        if (0 <= ch->peer->index) {
            pmix_pointer_array_set_item(&pmix_server_globals.clients, ch->peer->index, NULL);
        }
        /* the socket is closed once, below */
        ch->peer->sd = -1;
        PMIX_RELEASE(ch->peer);
    }
    CLOSE_THE_SOCKET(ch->pnd->sd);
    PMIX_RELEASE(ch);
}

static void _connect_complete(pmix_status_t status, void *cbdata)
{
    cnct_hdlr_t *ch = (cnct_hdlr_t *) cbdata;
    /* need to thread-shift this response */
    ch->status = status;
    PMIX_THREADSHIFT(ch, _cnct_complete);
}

/* Is the far end of this connection at one of this host's own
 * addresses? A peer that is would be in the kernel's table of this
 * host's TCP connections - so if the table does not list it, the
 * connection is already gone. */
static bool peer_is_on_this_host(int sd)
{
    struct sockaddr_storage peer, addr;
    socklen_t plen = sizeof(peer);
    struct sockaddr_in6 *p6;
    struct sockaddr_in *p4;
    struct in_addr v4;
    int i;

    memset(&peer, 0, sizeof(peer));
    if (0 != getpeername(sd, (struct sockaddr *) &peer, &plen)) {
        return false;
    }
    /* a dual-stack socket reports an IPv4 peer as a mapped address */
    if (AF_INET6 == peer.ss_family) {
        p6 = (struct sockaddr_in6 *) &peer;
        if (IN6_IS_ADDR_V4MAPPED(&p6->sin6_addr)) {
            memcpy(&v4, &p6->sin6_addr.s6_addr[12], sizeof(v4));
            memset(&peer, 0, sizeof(peer));
            p4 = (struct sockaddr_in *) &peer;
            p4->sin_family = AF_INET;
            p4->sin_addr = v4;
        }
    }
    if (pmix_net_islocalhost((struct sockaddr *) &peer)) {
        return true;
    }
    for (i = pmix_ifbegin(); i >= 0; i = pmix_ifnext(i)) {
        memset(&addr, 0, sizeof(addr));
        if (PMIX_SUCCESS != pmix_ifindextoaddr(i, (struct sockaddr *) &addr, sizeof(addr)) ||
            addr.ss_family != peer.ss_family) {
            continue;
        }
        if (AF_INET == peer.ss_family &&
            ((struct sockaddr_in *) &addr)->sin_addr.s_addr ==
                ((struct sockaddr_in *) &peer)->sin_addr.s_addr) {
            return true;
        }
        if (AF_INET6 == peer.ss_family &&
            0 == memcmp(&((struct sockaddr_in6 *) &addr)->sin6_addr,
                        &((struct sockaddr_in6 *) &peer)->sin6_addr, sizeof(struct in6_addr))) {
            return true;
        }
    }
    return false;
}

/* Ask the kernel who owns the peer's end of the connection, and record
 * the answer on the pending connection. The identity a peer sends in its
 * connect-ack is only what it says it is; the kernel's record is not.
 *
 * Under ptl_base_peer_owner_check=mismatch (the default):
 *  - an owner the kernel reports is recorded, and the caller compares it
 *    with the identity the peer is claimed or registered as;
 *  - a peer at one of this host's addresses that the kernel does not
 *    list has no connection behind it any longer, and is refused;
 *  - a peer the kernel cannot vouch for otherwise - one on another host,
 *    or on a platform with no table to ask - is taken at its word, as it
 *    always has been.
 * Under "require" that last case is refused too; under "off" nothing is
 * asked. */
static pmix_status_t check_peer_owner(pmix_pending_connection_t *pnd)
{
    pmix_status_t rc;
    uid_t owner;

    pnd->owner_known = false;
    if (PMIX_PTL_OWNER_CHECK_OFF == pmix_ptl_base.peer_owner_check) {
        return PMIX_SUCCESS;
    }
    rc = pmix_util_getid_tcp(pnd->sd, &owner);
    if (PMIX_SUCCESS == rc &&
        pmix_util_id_from_outside("/proc/self/uid_map", (uint32_t) owner,
                                  pmix_util_overflow_uid())) {
        /* an id the kernel can only report as the overflow id, which this
         * user namespace does not map, names no process of it - so the
         * kernel has not said who the peer is */
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: the peer on socket %d is uid %lu, which this "
                            "user namespace does not map",
                            pnd->sd, (unsigned long) owner);
        rc = PMIX_ERR_NOT_SUPPORTED;
    } else if (PMIX_SUCCESS == rc) {
        pnd->owner_known = true;
        pnd->owner_uid = owner;
        return PMIX_SUCCESS;
    }
    if (PMIX_ERR_NOT_FOUND == rc && peer_is_on_this_host(pnd->sd)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: peer on this host is not in the "
                            "kernel's table of connections - refusing it");
        return PMIX_ERR_UNREACH;
    }
    if (PMIX_PTL_OWNER_CHECK_REQUIRE == pmix_ptl_base.peer_owner_check) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: owner of peer connection "
                            "unknown (%s) - refusing it", PMIx_Error_string(rc));
        return PMIX_ERR_INVALID_CRED;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base:connection_handler: owner of peer connection unknown (%s) - "
                        "taking the identity it claims", PMIx_Error_string(rc));
    return PMIX_SUCCESS;
}

/* PMIX_PTL_LEGACY_PAD: a trailer too short to hold an info count is not an
 * info blob.
 *
 * v4.1.0 through v4.2.2 counted the connector-flag byte twice when they
 * sized a connect-ack - once in send_connect_ack, once in construct_message
 * - so every connect-ack from such a client or tool ends with one zero byte
 * after the gds name. A peer that also sends info has that byte after the
 * blob, where nothing reads it; a peer that does not has it where the blob
 * would be, and unpacking a count out of it reads past the end. That is a
 * released wire format and must keep connecting, so both blob parsers
 * below read "past the end" on the count as "no blob". Any other failure,
 * and a count that does not fit the bytes received, is still refused.
 *
 * A trailer of fewer than eight bytes cannot hold a count and even one
 * info - a count alone takes four or eight - and the pad is one byte. So
 * the parsers take such a trailer as "no blob" before unpacking anything:
 * the unpack would fail as expected, but log an error line for it on every
 * such connection.
 */
#define PMIX_PTL_LEGACY_PAD_ONLY(len) ((len) < 8)

void pmix_ptl_base_connection_handler(int sd, short args, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;
    pmix_ptl_hdr_t hdr;
    pmix_peer_t *peer = NULL;
    pmix_status_t rc, reply;
    char *msg = NULL, *mg, *p, *blob = NULL;
    size_t cnt, n, nblob = 0;
    size_t len = 0;
    pmix_namespace_t *nptr, *tmp;
    pmix_rank_info_t *info = NULL, *iptr;
    pmix_proc_t proc;
    pmix_info_t ginfo, *iblob = NULL;
    pmix_byte_object_t cred;
    uint8_t major, minor, release;
    cnct_hdlr_t *ch;
    void *ilist;
    pmix_data_array_t darray;
    pmix_buffer_t buf;
    int32_t i32;
    bool counted = false;
    pmix_psec_module_t *psec = NULL;
    pmix_bfrops_module_t *bfrops = NULL;
    pmix_gds_base_module_t *gds = NULL;

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(pnd);

    // must use sd, args to avoid -Werror
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "ptl:base:connection_handler: new connection: %d", pnd->sd);

    /* ensure the socket is in blocking mode */
    pmix_ptl_base_set_blocking(pnd->sd);

    /* Bound every blocking read below. The listener only calls us once
     * the peer has started sending, and a well-behaved peer writes its
     * whole connect-ack at once - but this runs before the credential is
     * checked, on the progress thread, so a peer that sends part of a
     * request and stops would otherwise hold that thread indefinitely.
     * The timeout stays on the socket for the rest of the handshake,
     * which bounds a psec server handshake too; once the socket goes
     * non-blocking for steady-state traffic it no longer applies. A
     * failure to set it is not fatal - we are no worse off than before */
    if (0 < pmix_ptl_base.connect_ack_timeout) {
        struct timeval tv;
        tv.tv_sec = pmix_ptl_base.connect_ack_timeout;
        tv.tv_usec = 0;
        if (0 != setsockopt(pnd->sd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv))) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base:connection_handler: could not set SO_RCVTIMEO: %s",
                                strerror(pmix_socket_errno));
        }
    }

    /* ensure all is zero'd */
    memset(&hdr, 0, sizeof(pmix_ptl_hdr_t));

    /* get the header */
    rc = pmix_ptl_base_recv_blocking(pnd->sd, (char *) &hdr, sizeof(pmix_ptl_hdr_t));
    if (PMIX_SUCCESS != rc) {
        goto error;
    }

    /* get the id, authentication and version payload (and possibly
     * security credential) - to guard against potential attacks,
     * we'll set an arbitrary limit per a define */
    if (PMIX_MAX_CRED_SIZE < hdr.nbytes) {
        goto error;
    }
    if (NULL == (msg = (char *) malloc(hdr.nbytes+1))) {
        goto error;
    }
    memset(msg, 0, hdr.nbytes + 1);  // ensure NULL termination of result
    if (PMIX_SUCCESS != pmix_ptl_base_recv_blocking(pnd->sd, msg, hdr.nbytes)) {
        /* unable to complete the recv */
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:tool:connection_handler unable to complete recv of connect-ack "
                            "with client ON SOCKET %d",
                            pnd->sd);
        goto error;
    }

    cnt = hdr.nbytes;
    mg = msg;
    /* extract the name of the sec module they used */
    PMIX_PTL_GET_STRING(pnd->psec);

    /* extract any credential so we can validate this connection
     * before doing anything else */
    PMIX_PTL_GET_U32(pnd->len);

    /* if a credential is present, then create space and
     * extract it for processing */
    PMIX_PTL_GET_BLOB(pnd->cred, pnd->len);

    /* get the process type of the connecting peer */
    PMIX_PTL_GET_U8(pnd->flag);

    switch (pnd->flag) {
    case PMIX_SIMPLE_CLIENT:
        /* simple client process */
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_CLIENT);
        /* get their identifier */
        PMIX_PTL_GET_PROCID(pnd->proc);
        break;

    case PMIX_LEGACY_TOOL:
        /* legacy tool - may or may not have an identifier */
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_TOOL);
        /* get their uid/gid */
        PMIX_PTL_GET_U32(pnd->uid);
        PMIX_PTL_GET_U32(pnd->gid);
        break;

    case PMIX_LEGACY_LAUNCHER:
        /* legacy launcher - may or may not have an identifier */
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_LAUNCHER);
        /* get their uid/gid */
        PMIX_PTL_GET_U32(pnd->uid);
        PMIX_PTL_GET_U32(pnd->gid);
        break;

    case PMIX_TOOL_NEEDS_ID:
    case PMIX_LAUNCHER_NEEDS_ID:
        /* self-started tool/launcher process that needs an identifier */
        if (PMIX_TOOL_NEEDS_ID == pnd->flag) {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_TOOL);
        } else {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_LAUNCHER);
        }
        /* get their uid/gid */
        PMIX_PTL_GET_U32(pnd->uid);
        PMIX_PTL_GET_U32(pnd->gid);
        /* they need an id */
        pnd->need_id = true;
        break;

    case PMIX_TOOL_GIVEN_ID:
    case PMIX_LAUNCHER_GIVEN_ID:
    case PMIX_SINGLETON_CLIENT:
    case PMIX_SCHEDULER_WITH_ID:
        /* self-started tool/launcher process that was given an identifier by caller */
        if (PMIX_TOOL_GIVEN_ID == pnd->flag) {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_TOOL);
        } else if (PMIX_LAUNCHER_GIVEN_ID == pnd->flag) {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_LAUNCHER);
        } else if (PMIX_SCHEDULER_WITH_ID == pnd->flag) {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_SCHEDULER);
        } else {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_CLIENT);
        }
        /* get their uid/gid */
        PMIX_PTL_GET_U32(pnd->uid);
        PMIX_PTL_GET_U32(pnd->gid);
        /* get their identifier */
        PMIX_PTL_GET_PROCID(pnd->proc);
        break;

    case PMIX_TOOL_CLIENT:
    case PMIX_LAUNCHER_CLIENT:
        /* tool/launcher that was started by a PMIx server - identifier specified by server */
        if (PMIX_TOOL_CLIENT == pnd->flag) {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_TOOL);
        } else {
            PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_LAUNCHER);
        }
        /* get their uid/gid */
        PMIX_PTL_GET_U32(pnd->uid);
        PMIX_PTL_GET_U32(pnd->gid);
        /* get their identifier */
        PMIX_PTL_GET_PROCID(pnd->proc);
        break;

    default:
        /* we don't know what they are! */
        PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
        goto error;
    }

    /* extract their VERSION - the expected form is "major.minor.release",
     * but the string comes off the wire and a malformed (or simply older)
     * peer can send something shorter. Step over each separator only after
     * confirming we have not already reached the end of the string */
    PMIX_PTL_GET_STRING(pnd->version);
    minor = 0;
    release = 0;
    major = strtoul(pnd->version, &p, 10);
    if ('\0' != *p) {
        minor = strtoul(&p[1], &p, 10);
        if ('\0' != *p) {
            release = strtoul(&p[1], NULL, 10);
        }
    }
    PMIX_SET_PROC_MAJOR(&pnd->proc_type, major);
    PMIX_SET_PROC_MINOR(&pnd->proc_type, minor);
    PMIX_SET_PROC_RELEASE(&pnd->proc_type, release);

    if (2 == major && 0 == minor) {
        /* the 2.0 release handshake ends with the version string */
        pnd->bfrops = strdup("v20");
        pnd->buffer_type = pmix_bfrops_globals.default_type; // we can't know any better
        pnd->gds = strdup("ds12,hash");
        cnt = 0;
    } else {
        /* extract the name of the bfrops module they used */
        PMIX_PTL_GET_STRING(pnd->bfrops);

        /* extract the type of buffer they used - one of the two: the
         * first peer of a namespace sets the namespace's */
        PMIX_PTL_GET_U8(pnd->buffer_type);
        if (PMIX_BFROP_BUFFER_NON_DESC != pnd->buffer_type &&
            PMIX_BFROP_BUFFER_FULLY_DESC != pnd->buffer_type) {
            rc = PMIX_ERR_BAD_PARAM;
            goto error;
        }

        /* extract the name of the gds module they used */
        PMIX_PTL_GET_STRING(pnd->gds);

        /* extract the blob */
        if (0 < cnt) {
            len = cnt;
            PMIX_PTL_GET_BLOB(blob, len);
        }
    }

    /* learn who owns the peer's end of the connection before anything
     * is done for it */
    rc = check_peer_owner(pnd);
    if (PMIX_SUCCESS != rc) {
        goto error;
    }

    /* see if this is a tool connection request */
    if (PMIX_SIMPLE_CLIENT != pnd->flag &&
        PMIX_SINGLETON_CLIENT != pnd->flag) {
        /* nope, it's for a tool, so process it
         * separately - it is a 2-step procedure */
        rc = process_tool_request(pnd, blob, len);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }
        if (NULL != blob) {
            free(blob);
            blob = NULL;
        }
        free(msg);
        return;
    }

    /* The modules this peer asked for, checked before its namespace is
     * looked up: a client naming one the server does not have is refused
     * the same way whether or not its rank is registered. Nothing is
     * attached to the namespace - which the job's other peers share - or
     * recorded anywhere else until the peer has been validated, so hold
     * them here */
    psec = pmix_psec_base_assign_module(pnd->psec);
    bfrops = pmix_bfrops_base_assign_module(pnd->bfrops);
    if (NULL != pnd->gds) {
        PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, pnd->gds, PMIX_STRING);
        gds = pmix_gds_base_assign_module(&ginfo, 1);
        PMIX_INFO_DESTRUCT(&ginfo);
    } else {
        gds = pmix_gds_base_assign_module(NULL, 0);
    }
    if (NULL == psec || NULL == bfrops || NULL == gds) {
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto error;
    }

    /* it is a client that is connecting, so it should have
     * been registered with us prior to being started.
     * See if we know this nspace */
    nptr = NULL;
    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, pnd->proc.nspace)) {
            nptr = tmp;
            break;
        }
    }
    if (NULL == nptr) {
        /* we don't know this namespace, reject it */
        rc = PMIX_ERR_NOT_FOUND;
        goto error;
    }

    /* likewise, we should have this peer in our list */
    info = NULL;
    PMIX_LIST_FOREACH (iptr, &nptr->ranks, pmix_rank_info_t) {
        if (iptr->pname.rank == pnd->proc.rank) {
            info = iptr;
            break;
        }
    }
    if (NULL == info) {
        /* rank unknown, reject it */
        rc = PMIX_ERR_NOT_FOUND;
        goto error;
    }

    /* a client was registered by the host with the uid it is to run
     * as, so its connection must belong to that user */
    if (pnd->owner_known && pnd->owner_uid != info->uid) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: client %s:%u is registered as uid %lu "
                            "but its connection belongs to uid %lu",
                            pnd->proc.nspace, pnd->proc.rank, (unsigned long) info->uid,
                            (unsigned long) pnd->owner_uid);
        rc = PMIX_ERR_INVALID_CRED;
        goto error;
    }

    /* The tracker for this peer, attached to nothing yet. Validation
     * reads only the identity the rank was registered with, the protocol
     * and the socket. */
    peer = PMIX_NEW(pmix_peer_t);
    if (NULL == peer) {
        goto error;
    }
    /* not in the clients array - the error path must not empty a slot */
    peer->index = -1;
    memcpy(&peer->proc_type, &pnd->proc_type, sizeof(pmix_proc_type_t));
    peer->protocol = pnd->protocol;
    PMIX_RETAIN(info);
    peer->info = info;
    peer->sd = pnd->sd;

    /* validate the connection before anything is done for it */
    cred.bytes = pnd->cred;
    cred.size = pnd->len;
    PMIX_PSEC_VALIDATE_CONNECTION_WITH(reply, psec, peer, NULL, 0, NULL, NULL, &cred);
    if (PMIX_SUCCESS != reply) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "validation of client connection failed");
        goto error;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "client connection validated");

    /* The namespace's wire format is shared by all of its peers - what
     * the server packs for one it packs for every one. The first peer to
     * connect sets it, and a later one that disagrees cannot be served. */
    if (NULL != nptr->compat.bfrops &&
        (nptr->compat.bfrops != bfrops || nptr->compat.type != pnd->buffer_type)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "client %s:%u wire format %s does not match its namespace's %s",
                            pnd->proc.nspace, pnd->proc.rank, pnd->bfrops,
                            nptr->compat.bfrops->version);
        goto error;
    }

    /* save the version in the namespace object */
    if (0 == nptr->version.major) {
        nptr->version.major = pnd->proc_type.major;
        nptr->version.minor = pnd->proc_type.minor;
        nptr->version.release = pnd->proc_type.release;
    }

    /* a peer can connect on multiple sockets since it can fork/exec
     * a child that also calls PMIX_Init, so add it here if necessary.
     * Add in the nspace pointer */
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    info->proc_cnt++; /* increase number of processes on this rank */
    counted = true;
    if (0 > (peer->index = pmix_pointer_array_add(&pmix_server_globals.clients, peer))) {
        goto error;
    }
    info->peerid = peer->index;

    /* The namespace's modules are set by the first of its peers to
     * connect, and not replaced by a later one */
    if (NULL == nptr->compat.bfrops) {
        nptr->compat.bfrops = bfrops;
        nptr->compat.type = pnd->buffer_type;
    }
    if (NULL == nptr->compat.psec) {
        nptr->compat.psec = psec;
    }
    if (NULL == nptr->compat.gds) {
        nptr->compat.gds = gds;
    }

    /* if we haven't previously stored the version for this
     * nspace, do so now */
    if (!nptr->version_stored) {
        PMIX_INFO_LOAD(&ginfo, PMIX_BFROPS_MODULE, pnd->version, PMIX_STRING);
        PMIX_GDS_CACHE_JOB_INFO(rc, pmix_globals.mypeer, peer->nptr, &ginfo, 1);
        PMIX_INFO_DESTRUCT(&ginfo);
        nptr->version_stored = true;
    }

    ilist = PMIx_Info_list_start();
    // if a blob was provided, then unpack it
    if (NULL != blob && !PMIX_PTL_LEGACY_PAD_ONLY(len)) {
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_LOAD_BUFFER_NON_DESTRUCT(peer, &buf, blob, len); // allocates no memory
        i32 = 1;
        PMIX_BFROPS_UNPACK(rc, peer, &buf, &nblob, &i32, PMIX_SIZE);
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
            /* too short to hold even the count - see PMIX_PTL_LEGACY_PAD */
            nblob = 0;
        } else if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIx_Info_list_release(ilist);
            goto error;
        }
        /* nblob came off the wire before the credential was validated - a
         * packed pmix_info_t is never smaller than a byte, so a count
         * larger than the blob we actually received is malformed and must
         * not be handed to PMIX_INFO_CREATE (a huge value over-allocates,
         * or fails and leaves iblob NULL for the unpack below to walk off
         * of). This mirrors the guard on the tool path in
         * process_tool_request(). */
        if (nblob > len) {
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            PMIx_Info_list_release(ilist);
            goto error;
        }
        if (0 < nblob) {
            PMIX_INFO_CREATE(iblob, nblob);
            i32 = nblob;
            PMIX_BFROPS_UNPACK(rc, peer, &buf, iblob, &i32, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_INFO_FREE(iblob, nblob);
                iblob = NULL;
                PMIx_Info_list_release(ilist);
                goto error;
            }
            // process the data
            for (n=0; n < nblob; n++) {
                if (PMIx_Check_key(iblob[n].key, PMIX_PROC_PID)) {
                    info->pid = iblob[n].value.data.pid;
                    PMIx_Info_list_add(ilist, PMIX_PROC_PID, &info->pid, PMIX_PID);

                } else if (PMIx_Check_key(iblob[n].key, PMIX_REALUID)) {
                    info->realuid = iblob[n].value.data.uint32;
                    PMIx_Info_list_add(ilist, PMIX_REALUID, &info->realuid, PMIX_UINT32);

                } else if (PMIx_Check_key(iblob[n].key, PMIX_USERID)) {
                    // check if the client is claiming to be someone other
                    // than what they were registered as
                    if (info->uid != iblob[n].value.data.uint32) {
                        // mismatch
                        PMIx_Info_list_release(ilist);
                        pmix_show_help("help-ptl-base.txt", "mismatch-id", true,
                                       "user", iblob[n].value.data.uint32, info->uid);
                        goto error;
                    }

                } else if (PMIx_Check_key(iblob[n].key, PMIX_REALGID)) {
                    info->realgid = iblob[n].value.data.uint32;
                    PMIx_Info_list_add(ilist, PMIX_REALGID, &info->realgid, PMIX_UINT32);

                } else if (PMIx_Check_key(iblob[n].key, PMIX_GRPID)) {
                    // check if the client is claiming to be someone other
                    // than what they were registered as
                    if (info->gid != iblob[n].value.data.uint32) {
                        // mismatch
                        PMIx_Info_list_release(ilist);
                        pmix_show_help("help-ptl-base.txt", "mismatch-id", true,
                                       "group", iblob[n].value.data.uint32, info->uid);
                        goto error;
                    }
                }
            }
            PMIX_INFO_FREE(iblob, nblob);
            iblob = NULL;
            nblob = 0;
        }
        free(blob);
        blob = NULL;
    }

    free(msg); // can now release the data buffer
    msg = NULL;

    // prep for processing
    ch = PMIX_NEW(cnct_hdlr_t);
    if (NULL == ch) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIx_Info_list_release(ilist);
        goto error;
    }
    ch->peer = peer;
    ch->pnd = pnd;
    ch->reply = reply;
    ch->psec = psec;

    PMIx_Info_list_add(ilist, PMIX_USERID, &info->uid, PMIX_UINT32);
    PMIx_Info_list_add(ilist, PMIX_GRPID, &info->gid, PMIX_UINT32);
    PMIx_Info_list_convert(ilist, &darray);
    ch->info = (pmix_info_t*)darray.array;
    ch->ninfo = darray.size;
    PMIx_Info_list_release(ilist);

    /* let the host server know that this client has connected */
    if (NULL != pmix_host_server.client_connected2) {
        PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, peer->info->pname.rank);
        rc = pmix_host_server.client_connected2(&proc, peer->info->server_object,
                                                ch->info, ch->ninfo,
                                                _connect_complete, ch);
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            ch->status = PMIX_SUCCESS;
            _cnct_complete(0, 0, ch);
            return;
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            /* the error path below closes the socket and releases pnd, so
             * detach it from the caddy first - the caddy's destructor
             * would otherwise release it out from under us */
            ch->pnd = NULL;
            PMIX_RELEASE(ch);
            goto error;
        }

    } else if (NULL != pmix_host_server.client_connected) {
        PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, peer->info->pname.rank);
        rc = pmix_host_server.client_connected(&proc, peer->info->server_object, _connect_complete, ch);
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            ch->status = PMIX_SUCCESS;
            _cnct_complete(0, 0, ch);
            return;
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            /* as above - the error path owns pnd from here on */
            ch->pnd = NULL;
            PMIX_RELEASE(ch);
            goto error;
        }
    } else {
        // if neither of those conditions are met, then we simply assume the host is ready
        ch->status = PMIX_SUCCESS;
        _cnct_complete(0, 0, ch);
    }

    return;

error:
    /* 'info' is a member of the namespace's rank list, not something we
     * own - the only reference this function took on it is the one it
     * gave the peer, which PMIX_RELEASE(peer) below gives back. Releasing
     * it here as well drove its refcount to zero while it was still on
     * that list, which aborts the server in a debug build and leaves the
     * list holding freed memory in an optimized one. Undo the count we
     * added and leave the object alone. */
    if (NULL != info && counted) {
        info->proc_cnt--;
    }
    if (NULL != msg) {
        free(msg);
    }
    if (NULL != blob) {
        free(blob);
    }
    if (NULL != iblob) {
        PMIX_INFO_FREE(iblob, nblob);
    }
    if (NULL != peer) {
        if (0 <= peer->index) {
            pmix_pointer_array_set_item(&pmix_server_globals.clients, peer->index, NULL);
            /* the rank was pointed at the slot we just emptied */
            if (NULL != info && info->peerid == peer->index) {
                info->peerid = -1;
            }
        }
        /* the socket is closed once, below - releasing a peer closes the
         * one it holds */
        peer->sd = -1;
        PMIX_RELEASE(peer);
    }
    CLOSE_THE_SOCKET(pnd->sd);
    PMIX_RELEASE(pnd);
    return;
}

/* Put the namespace we built for a connecting tool onto the server's
 * global namespace list, and make sure that list holds exactly one
 * object per namespace name.
 *
 * The append cannot happen any earlier: for a tool that asked us for an
 * identity, the name is not known until the host's tool_connected
 * upcall returns. That upcall is also the window in which the host may
 * register a namespace of its own under the very name it just handed
 * us - so by the time we get here, ours may be a duplicate. It must not
 * be allowed to stand: the whole server resolves a namespace by
 * scanning this list, so a second object for the same name means half
 * the library reaches a tool through one of them and half through the
 * other, and whichever one is not found has an invisible rank list.
 *
 * Returns the namespace the peer should use. On return, pnd->nspace_created
 * is true only if the object we created is the one now on the list -
 * i.e. it is exactly "the caller must withdraw this on failure".
 */
static pmix_namespace_t *consolidate_nspace(pmix_pending_connection_t *pnd,
                                            pmix_peer_t *peer,
                                            pmix_namespace_t *nptr)
{
    pmix_namespace_t *ns, *existing = NULL;
    pmix_rank_info_t *rinfo, *match = NULL;

    /* An object with no name cannot be looked up by one, so there is
     * nothing to reconcile against and nothing for the list to do with
     * it. Leave it to the peer. */
    if (NULL == nptr->nspace || '\0' == nptr->nspace[0]) {
        return nptr;
    }

    /* Compare names EXACTLY. Do not reach for PMIx_Check_nspace() here:
     * it reports a match whenever *either* name is absent, which is the
     * right answer for the wildcard matching its callers do and a
     * catastrophic one for us. The server's list legitimately carries
     * namespaces whose name is not set yet, and treating the first of
     * those as "the same namespace" hands this tool an object belonging
     * to something else - after which the job data the server packs for
     * it is somebody else's, and the tool fails to unpack its own
     * identity out of the reply. */
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (ns != nptr && NULL != ns->nspace &&
            0 == strncmp(nptr->nspace, ns->nspace, PMIX_MAX_NSLEN)) {
            existing = ns;
            break;
        }
    }
    if (NULL == existing) {
        /* ours is the only one - the reference PMIX_NEW gave us becomes
         * the one the list holds */
        pmix_list_append(&pmix_globals.nspaces, &nptr->super);
        return nptr;
    }

    /* Someone got there first. Move what we built onto their object and
     * dispose of ours. */
    if (pnd->rinfo_created && NULL != peer->info) {
        PMIX_LIST_FOREACH (rinfo, &existing->ranks, pmix_rank_info_t) {
            if (rinfo->pname.rank == peer->info->pname.rank) {
                match = rinfo;
                break;
            }
        }
        pmix_list_remove_item(&nptr->ranks, &peer->info->super);
        if (NULL == match) {
            /* they have no entry for this rank - carry ours across. The
             * reference the rank list holds moves with it, so nothing is
             * released here, and rinfo_created stays true because the
             * entry is still ours to withdraw on failure */
            pmix_list_append(&existing->ranks, &peer->info->super);
        } else {
            /* they already describe this rank - use their entry and drop
             * ours entirely: the reference its rank list was holding and
             * the peer's both belong to an object nobody will reach */
            PMIX_RELEASE(peer->info);
            PMIX_RELEASE(peer->info);
            PMIX_RETAIN(match);
            peer->info = match;
            pnd->rinfo_created = false;
        }
    }

    /* the peer moves to their object, so it needs a reference on it;
     * ours gives back both the peer's and the one we were holding for
     * the list we are not going to join, which disposes of it */
    PMIX_RETAIN(existing);
    PMIX_RELEASE(nptr);
    PMIX_RELEASE(nptr);
    peer->nptr = existing;
    /* we no longer own a created namespace - theirs is on the list and
     * is not ours to withdraw */
    pnd->nspace_created = false;
    return existing;
}

/* process the host's callback with tool connection info */
static void process_cbfunc(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cd->cbdata;
    pmix_namespace_t *nptr = NULL;
    pmix_rank_info_t *info;
    pmix_peer_t *peer = NULL, *pr2;
    pmix_status_t rc, reply;
    uint32_t u32;
    int n;
    pmix_info_t ginfo;
    pmix_byte_object_t cred;
    pmix_iof_req_t *req = NULL;
    bool nspace_listed = false;
    bool wire_ok = true;
    pmix_bfrops_module_t *bfrops;
    pmix_gds_base_module_t *gds;

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(cd);
    // must use sd, args to avoid -Werror
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* shortcuts */
    peer = (pmix_peer_t *) pnd->peer;
    nptr = peer->nptr;

    /* send this status so they don't hang */
    u32 = ntohl(cd->status);
    rc = pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    /* if the request failed, then we are done */
    if (PMIX_SUCCESS != cd->status) {
        goto error;
    }

    /* if we got an identifier, send it back to the tool */
    if (pnd->need_id) {
        /* start with the nspace */
        rc = pmix_ptl_base_send_blocking(pnd->sd, cd->proc.nspace, PMIX_MAX_NSLEN + 1);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }

        /* now the rank, suitably converted */
        u32 = ntohl(cd->proc.rank);
        rc = pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }
    }

    /* send my nspace back to the tool */
    rc = pmix_ptl_base_send_blocking(pnd->sd, pmix_globals.myid.nspace,
                                             PMIX_MAX_NSLEN + 1);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    /* send my rank back to the tool */
    u32 = ntohl(pmix_globals.myid.rank);
    rc = pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    /* shortcuts */
    peer = (pmix_peer_t *) pnd->peer;
    nptr = peer->nptr;

    /* if this tool is a client, then check against our list of
     * local clients to verify they are the same */
    if (PMIX_TOOL_CLIENT == pnd->flag || PMIX_LAUNCHER_CLIENT == pnd->flag) {
        for (n=0; n < pmix_server_globals.clients.size; n++) {
            pr2 = (pmix_peer_t*)pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
            if (NULL == pr2) {
                continue;
            }
            if (PMIx_Check_nspace(pr2->info->pname.nspace, cd->proc.nspace) &&
                pr2->info->pname.rank == cd->proc.rank) {
                // this matches the existing client record - check uid/gid
                if (pr2->info->uid != pnd->uid) {
                    reply = PMIX_ERR_INVALID_CRED;
                    u32 = htonl(reply);
                    rc = pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                    }
                    goto error;
                }
            }
        }
    }

    /* if this tool wasn't initially registered as a client,
     * then add some required structures */
    if (PMIX_TOOL_CLIENT != pnd->flag && PMIX_LAUNCHER_CLIENT != pnd->flag) {
        if (NULL != nptr->nspace) {
            free(nptr->nspace);
        }
        nptr->nspace = strdup(cd->proc.nspace);
        info = PMIX_NEW(pmix_rank_info_t);
        info->pname.nspace = strdup(nptr->nspace);
        info->pname.rank = cd->proc.rank;
        info->uid = pnd->uid;
        info->gid = pnd->gid;
        pmix_list_append(&nptr->ranks, &info->super);
        PMIX_RETAIN(info);
        peer->info = info;
        pnd->rinfo_created = true;
    }

    /* The namespace has its final name now, so this is the point at
     * which it can join the server's list - and the point at which a
     * duplicate registered by the host during the upcall has to be
     * reconciled against. This applies to every tool we built a
     * namespace for, not only one the server had already registered as
     * a client: a self-started tool's namespace used to be left off the
     * list entirely, which stranded the reference held for it and left
     * the server able to hold two objects for one name. */
    if (pnd->nspace_created) {
        nptr = consolidate_nspace(pnd, peer, nptr);
        nspace_listed = pnd->nspace_created;
    }

    /* mark the peer proc type */
    memcpy(&peer->proc_type, &pnd->proc_type, sizeof(pmix_proc_type_t));
    /* save the protocol */
    peer->protocol = pnd->protocol;
    peer->proc_cnt = 1;
    peer->sd = pnd->sd;

    /* Get the appropriate compatibility modules based on the info
     * provided by the tool during the initial connection request. They
     * are attached here, once the connection is committed, rather than
     * in process_tool_request. The namespace this peer ends up on need
     * not be the object process_tool_request built, either: if the host
     * registered this namespace during its tool_connected upcall, we
     * adopted its object, which carries no compat modules until a peer
     * connects through it.
     *
     * As on the client path, the namespace's modules are set by the first
     * of its peers to connect, and its wire format is shared by all of
     * them - so a tool that disagrees with it is refused, at the point
     * where it would be told the outcome of its validation. */
    bfrops = pmix_bfrops_base_assign_module(pnd->bfrops);
    PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, pnd->gds, PMIX_STRING);
    gds = pmix_gds_base_assign_module(&ginfo, 1);
    PMIX_INFO_DESTRUCT(&ginfo);
    if (NULL == bfrops || NULL == gds || NULL == pnd->psecmod) {
        goto error;
    }
    if (NULL != peer->nptr->compat.bfrops &&
        (peer->nptr->compat.bfrops != bfrops ||
         peer->nptr->compat.type != pnd->buffer_type)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "tool wire format %s does not match its namespace's %s",
                            pnd->bfrops, peer->nptr->compat.bfrops->version);
        wire_ok = false;
    } else {
        if (NULL == peer->nptr->compat.bfrops) {
            peer->nptr->compat.bfrops = bfrops;
            peer->nptr->compat.type = pnd->buffer_type;
        }
        if (NULL == peer->nptr->compat.psec) {
            peer->nptr->compat.psec = (pmix_psec_module_t *) pnd->psecmod;
        }
        if (NULL == peer->nptr->compat.gds) {
            peer->nptr->compat.gds = gds;
        }
    }

    /* if we haven't previously stored the version for this
     * nspace, do so now */
    if (wire_ok && !peer->nptr->version_stored) {
        PMIX_INFO_LOAD(&ginfo, PMIX_BFROPS_MODULE, pnd->version, PMIX_STRING);
        PMIX_GDS_CACHE_JOB_INFO(rc, pmix_globals.mypeer, peer->nptr, &ginfo, 1);
        PMIX_INFO_DESTRUCT(&ginfo);
        nptr->version_stored = true;
    }

    /* automatically setup to forward output to the tool */
    req = PMIX_NEW(pmix_iof_req_t);
    if (NULL == req) {
        goto error;
    }
    PMIX_RETAIN(peer);
    req->requestor = peer;
    req->nprocs = 1;
    PMIX_PROC_CREATE(req->procs, req->nprocs);
    PMIX_LOAD_PROCID(&req->procs[0], pmix_globals.myid.nspace, pmix_globals.myid.rank);
    req->channels = PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL | PMIX_FWD_STDDIAG_CHANNEL;
    // default to formatting output as we were directed to do
    req->flags = pmix_globals.iof_flags;
    req->remote_id = 0; // default ID for tool during init
    req->local_id = pmix_pointer_array_add(&pmix_globals.iof_requests, req);

    /* The credential was validated before anything was done for the
     * tool (process_tool_request). Only a module that authenticates with
     * a live handshake is left to validate here, where its exchange has
     * always taken place. */
    if (!wire_ok) {
        reply = PMIX_ERR_NOT_SUPPORTED;
    } else if (pnd->validated) {
        reply = PMIX_SUCCESS;
    } else {
        cred.bytes = pnd->cred;
        cred.size = pnd->len;
        PMIX_PSEC_VALIDATE_CONNECTION_WITH(reply, (pmix_psec_module_t *) pnd->psecmod, peer,
                                           NULL, 0, NULL, NULL, &cred);
        if (PMIX_SUCCESS != reply && PMIX_ERR_READY_FOR_HANDSHAKE != reply) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "validation of tool credentials failed: %s",
                                PMIx_Error_string(reply));
        }
    }

    /* communicate the result to the other side */
    u32 = htonl(reply);
    rc = pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
    if (PMIX_SUCCESS != rc || PMIX_SUCCESS != reply) {
        goto error;
    }

    /* If needed perform the handshake. The macro will update reply */
    PMIX_PSEC_SERVER_HANDSHAKE_IFNEED_WITH(reply, (pmix_psec_module_t *) pnd->psecmod, peer);

    /* If verification wasn't successful - stop here */
    if (PMIX_SUCCESS != reply) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "security handshake for tool failed: %s",
                            PMIx_Error_string(reply));
        goto error;
    }

    /* set the socket non-blocking for all further operations */
    pmix_ptl_base_set_nonblocking(pnd->sd);

    if (0 > (peer->index = pmix_pointer_array_add(&pmix_server_globals.clients, peer))) {
        goto error;
    }
    peer->info->peerid = peer->index;

    /* start the events for this tool */
    pmix_event_assign(&peer->recv_event, pmix_globals.evbase, peer->sd, EV_READ | EV_PERSIST,
                      pmix_ptl_base_recv_handler, peer);
    pmix_event_add(&peer->recv_event, NULL);
    peer->recv_ev_active = true;
    pmix_event_assign(&peer->send_event, pmix_globals.evbase, peer->sd, EV_WRITE | EV_PERSIST,
                      pmix_ptl_base_send_handler, peer);
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "pmix:server tool %s:%d has connected on socket %d",
                        peer->info->pname.nspace, peer->info->pname.rank, peer->sd);

    /* check the cached events and update the tool */
    _check_cached_events(peer);
    PMIX_RELEASE(pnd);
    PMIX_RELEASE(cd);
    return;

error:
    CLOSE_THE_SOCKET(pnd->sd);
    if (NULL != peer) {
        if (NULL != peer->info && pnd->rinfo_created) {
            /* withdraw it from the namespace's rank list and give back
             * the reference that list was holding - removing an item
             * does not release it. The peer's own reference is given
             * back when the peer is released below. */
            pmix_list_remove_item(&peer->nptr->ranks, &peer->info->super);
            PMIX_RELEASE(peer->info);
        }
        if (NULL != peer->nptr && pnd->nspace_created) {
            /* This namespace is one we built. Whether it reached the
             * global list depends on how far we got - several of the
             * gotos above fire before the block that appends it - so
             * withdraw it only if it is actually there. Either way we are
             * still holding the reference PMIX_NEW gave us on behalf of
             * that list, and removing an item does not release it, so
             * give it back here. The peer's own reference comes back when
             * the peer is released below. */
            if (nspace_listed) {
                pmix_list_remove_item(&pmix_globals.nspaces, &peer->nptr->super);
            }
            PMIX_RELEASE(peer->nptr);
        }
        PMIX_RELEASE(peer);
    }
    PMIX_RELEASE(cd);
    if (NULL != req) {
        pmix_pointer_array_set_item(&pmix_globals.iof_requests, req->local_id, NULL);
        PMIX_RELEASE(req);
    }
    PMIX_RELEASE(pnd);
}

/* receive a callback from the host RM with an nspace
 * for a connecting tool */
static void cnct_cbfunc(pmix_status_t status, pmix_proc_t *proc, void *cbdata)
{
    pmix_setup_caddy_t *cd;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "pmix:tool:cnct_cbfunc returning %s:%d %s", proc->nspace, proc->rank,
                        PMIx_Error_string(status));

    /* need to thread-shift this into our context */
    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    cd->status = status;
    PMIX_LOAD_PROCID(&cd->proc, proc->nspace, proc->rank);
    cd->cbdata = cbdata;
    PMIX_THREADSHIFT(cd, process_cbfunc);
}

/* The keys of a tool's connect-ack info the server sets itself for the
 * host: the identity its connection established, its version, and the
 * name it is given. A tool's own value for any of them does not go to the
 * host - its connection is the only identity the host is given for it */
static bool server_sets(const char *key)
{
    return PMIx_Check_key(key, PMIX_USERID) || PMIx_Check_key(key, PMIX_GRPID) ||
           PMIx_Check_key(key, PMIX_CRED_TYPE) || PMIx_Check_key(key, PMIX_VERSION_INFO) ||
           PMIx_Check_key(key, PMIX_NSPACE) || PMIx_Check_key(key, PMIX_RANK) ||
           PMIx_Check_key(key, PMIX_TIMEOUT);
}

static pmix_status_t process_tool_request(pmix_pending_connection_t *pnd,
                                          char *mg, size_t cnt)
{
    pmix_peer_t *peer, *p2;
    pmix_namespace_t *nptr, *tmp;
    pmix_rank_info_t *info;
    bool found;
    size_t n, sz;
    pmix_buffer_t buf;
    pmix_status_t rc;
    void *ilist;
    pmix_info_t *iptr;
    pmix_data_array_t darray;
    pmix_pfexec_child_t *child;
    pmix_psec_module_t *psec;
    pmix_bfrops_module_t *bfrops;
    pmix_peer_t *vpeer;
    pmix_rank_info_t *vinfo;
    pmix_byte_object_t cred;
    uint32_t u32;

    /* A tool names its own uid and gid. Where the kernel has told us who
     * owns the tool's connection, that is the uid - for the foreign-tool
     * gate below, for the credential check and for the host - and one
     * that claimed some other uid is refused. No kernel table records a
     * group, so the tool must also belong to the group it names. */
    if (pnd->owner_known) {
        rc = PMIX_SUCCESS;
        if (pnd->uid != pnd->owner_uid) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base:tool claims uid %lu but its connection belongs to uid %lu",
                                (unsigned long) pnd->uid, (unsigned long) pnd->owner_uid);
            rc = PMIX_ERR_INVALID_CRED;
        } else if (!(pnd->owner_uid == geteuid() && pnd->gid == getegid()) &&
                   !pmix_psec_base_gid_held(pnd->owner_uid, pnd->gid)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base:tool uid %lu does not belong to the group %lu it claims",
                                (unsigned long) pnd->owner_uid, (unsigned long) pnd->gid);
            rc = PMIX_ERR_INVALID_CRED;
        }
        if (PMIX_SUCCESS != rc) {
            /* the outcome of its request is the first thing a tool
             * reads, so that is where it is told */
            u32 = htonl((uint32_t) rc);
            (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
            return rc;
        }
        pnd->uid = pnd->owner_uid;
    }

    if (!pmix_ptl_base.allow_foreign_tools) {
        if (pnd->uid != pmix_globals.uid) {
            // reject this connection
            return PMIX_ERR_NOT_SUPPORTED;
        }
    }

    /* Validate the tool before anything is done for it - before its info
     * is unpacked, its namespace looked up or built, or the host asked to
     * give it an identity. The credential vouches for the uid and gid the
     * tool claimed, so that is the identity it is checked against. A
     * module that authenticates with a live handshake cannot be run here:
     * its exchange has a fixed place later in the connection, after the
     * identity replies (see process_cbfunc). */
    psec = pmix_psec_base_assign_module(pnd->psec);
    if (NULL == psec) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    pnd->psecmod = psec;
    if (NULL != psec->validate_cred) {
        vpeer = PMIX_NEW(pmix_peer_t);
        vinfo = PMIX_NEW(pmix_rank_info_t);
        if (NULL == vpeer || NULL == vinfo) {
            if (NULL != vpeer) {
                PMIX_RELEASE(vpeer);
            }
            if (NULL != vinfo) {
                PMIX_RELEASE(vinfo);
            }
            return PMIX_ERR_NOMEM;
        }
        vinfo->pname.nspace = strdup(pnd->proc.nspace);
        vinfo->pname.rank = pnd->proc.rank;
        vinfo->uid = pnd->uid;
        vinfo->gid = pnd->gid;
        vpeer->info = vinfo;
        vpeer->index = -1;
        memcpy(&vpeer->proc_type, &pnd->proc_type, sizeof(pmix_proc_type_t));
        vpeer->protocol = pnd->protocol;
        vpeer->sd = pnd->sd;
        cred.bytes = pnd->cred;
        cred.size = pnd->len;
        PMIX_PSEC_VALIDATE_CONNECTION_WITH(rc, psec, vpeer, NULL, 0, NULL, NULL, &cred);
        /* the socket is the connection's, not this scratch peer's */
        vpeer->sd = -1;
        PMIX_RELEASE(vpeer);
        if (PMIX_SUCCESS != rc) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "validation of tool credentials failed: %s",
                                PMIx_Error_string(rc));
            /* the outcome of its request is the first thing a tool
             * reads, so that is where it is told */
            u32 = htonl((uint32_t) rc);
            (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
            return rc;
        }
        pnd->validated = true;
    }

    peer = PMIX_NEW(pmix_peer_t);
    if (NULL == peer) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return PMIX_ERR_NOMEM;
    }
    pnd->peer = peer;

    /* see if we know this nspace - i.e., was it registered or did
     * another tool within it already connect */
    nptr = NULL;
    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, pnd->proc.nspace)) {
            nptr = tmp;
            break;
        }
    }

    /* if this is a tool we launched, then the host may
     * have already registered it as a client - so check
     * to see if we already have a peer for it */
    if (PMIX_TOOL_CLIENT == pnd->flag || PMIX_LAUNCHER_CLIENT == pnd->flag) {
       if (NULL == nptr) {
           /* it is possible that this is a tool inside of
             * a job-script as part of a multi-spawn operation.
             * Since each tool invocation may have finalized and
             * terminated, the tool will appear to "terminate", thus
             * causing us to cleanup all references to it, and then
             * reappear. So we don't reject this connection request.
             * Instead, we create the nspace and rank objects for
             * it and let the RM/host decide if this behavior
             * is allowed */
            nptr = PMIX_NEW(pmix_namespace_t);
            if (NULL == nptr) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_RELEASE(peer);
                return PMIX_ERR_NOMEM;
            }
            nptr->nspace = strdup(pnd->proc.nspace);
            /* save the version */
            nptr->version.major = pnd->proc_type.major;
            nptr->version.minor = pnd->proc_type.minor;
            nptr->version.release = pnd->proc_type.release;
            pnd->nspace_created = true;
        }
        /* now look for the rank */
        info = NULL;
        found = false;
        PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
            if (info->pname.rank == pnd->proc.rank) {
                found = true;
                break;
            }
        }
        if (found) {
            /* check that the uid/gid of the connecting tool
             * matches the expected values */
            if (info->uid != pnd->uid ||
                info->gid != pnd->gid) {
                PMIX_RELEASE(peer);
                PMIX_ERROR_LOG(PMIX_ERR_INVALID_CRED);
                return PMIX_ERR_INVALID_CRED;
            }

        } else {
           /* see above note about not finding nspace */
            info = PMIX_NEW(pmix_rank_info_t);
            info->pname.nspace = strdup(pnd->proc.nspace);
            info->pname.rank = pnd->proc.rank;
            info->uid = pnd->uid;
            info->gid = pnd->gid;
            pmix_list_append(&nptr->ranks, &info->super);
            pnd->rinfo_created = true;
        }
        PMIX_RETAIN(info);
        peer->info = info;

    } else if (NULL != nptr) {
        /* this is an non-client tool/launcher that already
         * has a known nspace that wasn't defined by register_client.
         * We must therefore already have a rank for it that connected
         * (so we would know the nspace), and the uid/gid's of this proc
         * must match those already registered */
        info = (pmix_rank_info_t*)pmix_list_get_first(&nptr->ranks);
        if (NULL == info) {
            /* this cannot happen - the nspace can only exist because
             * a prior instance of the tool already connected */
            PMIX_RELEASE(peer);
            PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
            return PMIX_ERR_NOT_SUPPORTED;
        }
        if (-1 == info->peerid) {
            /* the tool may be one we fork/exec'd ourselves - check
             * the local children to see */
            found = false;
            PMIX_LIST_FOREACH(child, &pmix_pfexec_globals.children, pmix_pfexec_child_t) {
                if (PMIx_Check_nspace(child->proc.nspace, nptr->nspace)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                /* this proc is not a child of ours and has not connected - this
                 * cannot happen for a tool as we otherwise would not know of it */
                PMIX_RELEASE(peer);
                PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
                return PMIX_ERR_NOT_SUPPORTED;
            }
        } else {
            p2 = (pmix_peer_t*)pmix_pointer_array_get_item(&pmix_server_globals.clients, info->peerid);
            if (NULL == p2) {
                // that's an error
                PMIX_RELEASE(peer);
                PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
                return PMIX_ERR_NOT_FOUND;
            }
            if (!PMIX_PEER_IS_TOOL(p2)) {
                /* cannot happen - the entire nspace must be a tool if this proc claims
                 * to be a member of that nspace and is a tool */
                PMIX_RELEASE(peer);
                PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
                return PMIX_ERR_NOT_SUPPORTED;
            }
        }
        /* all members of an nspace must be from the same uid and gid */
        if (info->uid != pnd->uid ||
            info->gid != pnd->gid) {
            PMIX_RELEASE(peer);
            PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
            return PMIX_ERR_NOT_SUPPORTED;
        }

    } else {
        nptr = PMIX_NEW(pmix_namespace_t);
        if (NULL == nptr) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            PMIX_RELEASE(peer);
            return PMIX_ERR_NOMEM;
        }
        if (!pnd->need_id) {
            // must have been given one
            nptr->nspace = strdup(pnd->proc.nspace);
        }
        /* save the version */
        nptr->version.major = pnd->proc_type.major;
        nptr->version.minor = pnd->proc_type.minor;
        nptr->version.release = pnd->proc_type.release;
        pnd->nspace_created = true;
        /* must add the nspace to the global list after we return
         * from the host's upcall since they can/will assign the
         * tool with a namespace */
    }

    /* the peer holds one reference on the namespace object. If we created
     * that object here, then the reference PMIX_NEW gave us is the one
     * held on behalf of the global namespace list - process_cbfunc either
     * appends it to that list or releases it once the host has told us
     * the tool's identity. If the namespace already existed, the list is
     * already holding its own reference, so all we add is the peer's. */
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    /* the tool's wire format, to unpack the info it sent. It is not
     * attached to the namespace here - that may be one other peers
     * already share - but in process_cbfunc, once the connection is
     * committed */
    bfrops = pmix_bfrops_base_assign_module(pnd->bfrops);
    if (NULL == bfrops) {
        rc = PMIX_ERR_NOT_AVAILABLE;
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    n = 0;
    /* if info structs need to be passed along, then unpack them */
    ilist = PMIx_Info_list_start();
    if (0 < cnt && !PMIX_PTL_LEGACY_PAD_ONLY(cnt)) {
        int32_t foo;
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_LOAD_BUFFER_NON_DESTRUCT(peer, &buf, mg, cnt); // allocates no memory
        buf.type = pnd->buffer_type;
        foo = 1;
        rc = bfrops->unpack(&buf, &sz, &foo, PMIX_SIZE);
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
            /* too short to hold even the count - see PMIX_PTL_LEGACY_PAD */
            sz = 0;
        } else if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIx_Info_list_release(ilist);
            goto cleanup;
        }
        /* the count came off the wire - a packed pmix_info_t is never
         * smaller than a byte, so anything larger than the bytes we
         * actually received is malformed and must not be allocated */
        if (sz > cnt) {
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            PMIx_Info_list_release(ilist);
            goto cleanup;
        }
        if (0 < sz) {
            foo = (int32_t) sz;
            PMIX_INFO_CREATE(iptr, sz);
            rc = bfrops->unpack(&buf, iptr, &foo, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_INFO_FREE(iptr, sz);
                PMIx_Info_list_release(ilist);
                goto cleanup;
            }
            for (n=0; n < sz; n++) {
                if (server_sets(iptr[n].key)) {
                    continue;
                }
                PMIx_Info_list_xfer(ilist, &iptr[n]);
            }
            PMIX_INFO_FREE(iptr, sz);
        }
    }

    /* does the server support tool connections? */
    if (NULL == pmix_host_server.tool_connected) {
        PMIx_Info_list_release(ilist);
        if (pnd->need_id) {
            /* we need someone to provide the tool with an
             * identifier and they aren't available */
            /* send an error reply to the client */
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto cleanup;
        } else {
            /* just process it locally */
            cnct_cbfunc(PMIX_SUCCESS, &pnd->proc, (void *) pnd);
            /* release the msg */
            return PMIX_SUCCESS;
        }
    }

    /* setup the info array to pass the relevant info
     * to the server */
    /* provide the version */
    PMIx_Info_list_add_unique(ilist, PMIX_VERSION_INFO,
                              pnd->version, PMIX_STRING, true);

    /* provide the user id */
    PMIx_Info_list_add_unique(ilist, PMIX_USERID,
                              &pnd->uid, PMIX_UINT32, true);

    /* and the group id */
    PMIx_Info_list_add_unique(ilist, PMIX_GRPID,
                              &pnd->gid, PMIX_UINT32, true);

    /* if we have it, pass along their ID */
    if (!pnd->need_id) {
        PMIx_Info_list_add_unique(ilist, PMIX_NSPACE,
                                  pnd->proc.nspace, PMIX_STRING, true);
        PMIx_Info_list_add_unique(ilist, PMIX_RANK,
                                  &pnd->proc.rank, PMIX_PROC_RANK, true);
    }
    rc = PMIx_Info_list_convert(ilist, &darray);
    PMIx_Info_list_release(ilist);
    if (PMIX_SUCCESS  != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    pnd->info = (pmix_info_t*)darray.array;
    pnd->ninfo = darray.size;

    /* pass it up for processing */
    pmix_host_server.tool_connected(pnd->info, pnd->ninfo, cnct_cbfunc, pnd);
    return PMIX_SUCCESS;

cleanup:
    /* Unwind exactly what we built here and nothing else. The peer holds
     * one reference on each of the rank-info and namespace objects, so
     * releasing it below gives those back - the pre-existing objects then
     * remain owned by the lists that already held them. pnd->info is
     * owned by the pending connection and is freed by its destructor when
     * our caller releases it. */
    if (pnd->rinfo_created) {
        /* we appended this rank info to the namespace - withdraw it */
        pmix_list_remove_item(&nptr->ranks, &peer->info->super);
    }
    if (pnd->nspace_created) {
        /* the namespace we created was never placed on the global list -
         * that only happens once the host has assigned the tool an
         * identity - so simply drop the reference we held for it */
        PMIX_RELEASE(nptr);
    }
    PMIX_RELEASE(peer);
    return rc;

}

static void _check_cached_events(pmix_peer_t *peer)
{
    pmix_notify_caddy_t *cd;
    int i;
    size_t n;
    pmix_range_trkr_t rngtrk;
    pmix_buffer_t *relay;
    pmix_proc_t proc;
    pmix_status_t ret;
    pmix_cmd_t cmd = PMIX_NOTIFY_CMD;
    bool matched, found;

    PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, peer->info->pname.rank);

    for (i = 0; i < pmix_globals.max_events; i++) {
        pmix_hotel_knock(&pmix_globals.notifications, i, (void **) &cd);
        if (NULL == cd) {
            continue;
        }
        /* check the range */
        if (NULL == cd->targets) {
            rngtrk.procs = &cd->source;
            rngtrk.nprocs = 1;
        } else {
            rngtrk.procs = cd->targets;
            rngtrk.nprocs = cd->ntargets;
        }
        rngtrk.range = cd->range;
        if (!pmix_notify_check_range(&rngtrk, &proc)) {
            continue;
        }
        found = false;
        /* if we were given specific targets, check if this is one */
        if (NULL != cd->targets) {
            matched = false;
            for (n = 0; n < cd->ntargets; n++) {
                if (PMIX_CHECK_PROCID(&proc, &cd->targets[n])) {
                    matched = true;
                    /* track the number of targets we have left to notify */
                    --cd->nleft;
                    /* if this is the last one, then evict this event
                     * from the cache */
                    if (0 == cd->nleft) {
                        pmix_hotel_checkout(&pmix_globals.notifications, cd->room);
                        found = true; // mark that we should release cd
                    }
                    break;
                }
            }
            if (!matched) {
                /* do not notify this one */
                continue;
            }
        }

        /* all matches - notify */
        relay = PMIX_NEW(pmix_buffer_t);
        if (NULL == relay) {
            /* nothing we can do */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            break;
        }
        /* pack the info data stored in the event */
        PMIX_BFROPS_PACK(ret, peer, relay, &cmd, 1, PMIX_COMMAND);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_RELEASE(relay);
            break;
        }
        PMIX_BFROPS_PACK(ret, peer, relay, &cd->status, 1, PMIX_STATUS);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_RELEASE(relay);
            break;
        }
        PMIX_BFROPS_PACK(ret, peer, relay, &cd->source, 1, PMIX_PROC);
        if (PMIX_SUCCESS != ret) {
            PMIX_RELEASE(relay);
            PMIX_ERROR_LOG(ret);
            break;
        }
        PMIX_BFROPS_PACK(ret, peer, relay, &cd->ninfo, 1, PMIX_SIZE);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_RELEASE(relay);
            break;
        }
        if (0 < cd->ninfo) {
            PMIX_BFROPS_PACK(ret, peer, relay, cd->info, cd->ninfo, PMIX_INFO);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_RELEASE(relay);
                break;
            }
        }
        PMIX_SERVER_QUEUE_REPLY(ret, peer, 0, relay);
        if (PMIX_SUCCESS != ret) {
            PMIX_RELEASE(relay);
        }
        if (found) {
            PMIX_RELEASE(cd);
        }
    }
}
