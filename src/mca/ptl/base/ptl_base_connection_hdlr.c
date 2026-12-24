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
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"
#include "include/pmix_stdint.h"

#include <pthread.h>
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
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/psec/base/base.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_getid.h"
#include "src/util/pmix_net.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_strnlen.h"

#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/base/ptl_base_handshake.h"
#include "src/mca/psec/psec.h"

/* Accepting a connection.
 *
 * A connection is accepted as a sequence of steps, each run on the
 * progress thread from an event: its connect-ack arriving, the host
 * deciding.
 * Nothing waits on a peer in between, so a slow or misbehaving peer holds only
 * its own connection. See docs/how-things-work/connections.rst.
 *
 * The pending connection carries everything the connection holds until
 * it is accepted - its socket, a scratch peer, the namespace and rank
 * entry it will join, a namespace or rank entry built for it - and nothing
 * of it is attached to anything shared until then. So refusing a
 * connection, at any step, is the same act: send the peer the reason, in
 * the status word it reads next, and release the pending connection. Its
 * destructor gives everything back.
 *
 * The status word the peer reads next is its first reply - which a tool
 * is sent once the host has decided on it. A tool reads one last status
 * after the identity replies. */
/* where a peer goes on from when it has been validated, or its search is
 * done: `rc` says whether it was identified, and the peer is refused from
 * there if not */
typedef void (*resume_fn_t)(pmix_pending_connection_t *pnd, void *ilist,
                                   pmix_status_t rc);

static void client_settled(pmix_pending_connection_t *pnd, void *none, pmix_status_t status);
static void client_identified(pmix_pending_connection_t *pnd, void *none, pmix_status_t status);
static void client_answered(int sd, short args, void *cbdata);
static void tool_settled(pmix_pending_connection_t *pnd, void *none, pmix_status_t status);
static void next_tool(void);
static void next_tool_cb(int sd, short args, void *cbdata);
static void ask_about_tool(pmix_pending_connection_t *pnd);
static void tool_identified(pmix_pending_connection_t *pnd, void *ilist, pmix_status_t status);
#if PMIX_ENABLE_LEGACY_CLIENTS
static void tool_searched(pmix_pending_connection_t *pnd, void *ilist, pmix_status_t status);
#endif
static void tool_answered(int sd, short args, void *cbdata);
static void cnct_cbfunc(pmix_status_t status, pmix_proc_t *proc, void *cbdata);
static void _check_cached_events(pmix_peer_t *peer);
static void accept_client(pmix_pending_connection_t *pnd);
static void accept_tool(pmix_pending_connection_t *pnd);
static void kick_tool_queue(void);
static bool local_peer(pmix_pending_connection_t *pnd);
static bool is_tool(pmix_pending_connection_t *pnd);
static bool nspace_is_tools(pmix_namespace_t *nptr, uid_t uid, gid_t gid);

/* Turn a connection away: tell the peer why, in the status it reads next,
 * and release it. */
static void refuse(pmix_pending_connection_t *pnd, pmix_status_t why)
{
    uint32_t u32;

    if (PMIX_SUCCESS == why || PMIX_OPERATION_SUCCEEDED == why) {
        /* a refusal is never reported as a success */
        why = PMIX_ERROR;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: refusing the connection on socket %d: %s", pnd->sd,
                        PMIx_Error_string(why));
    if (0 <= pnd->sd) {
        u32 = htonl((uint32_t) why);
        /* nothing more is owed if the peer is not there to read it */
        (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
    }
    PMIX_RELEASE(pnd);
}

/* A scratch peer to validate a connection with: what the security module
 * reads and may change - the identity, the protocol, the socket - and
 * nothing else. The identity is the caller's copy, so a module settling an
 * identity changes nothing shared. */
static pmix_peer_t *scratch_peer(pmix_pending_connection_t *pnd, const char *nspace,
                                 pmix_rank_t rank, uid_t uid, gid_t gid, bool registered)
{
    pmix_peer_t *peer;
    pmix_rank_info_t *info;

    peer = PMIX_NEW(pmix_peer_t);
    info = PMIX_NEW(pmix_rank_info_t);
    if (NULL == peer || NULL == info) {
        if (NULL != peer) {
            PMIX_RELEASE(peer);
        }
        if (NULL != info) {
            PMIX_RELEASE(info);
        }
        return NULL;
    }
    info->pname.nspace = strdup(nspace);
    info->pname.rank = rank;
    info->uid = uid;
    info->gid = gid;
    info->host_registered = registered;
    peer->info = info;
    peer->index = -1;
    memcpy(&peer->proc_type, &pnd->proc_type, sizeof(pmix_proc_type_t));
    peer->protocol = pnd->protocol;
    peer->transport = pnd->transport;
    /* the socket stays the connection's: it is lent to the module only
     * while it validates */
    peer->sd = -1;
    return peer;
}

pmix_status_t pmix_ptl_base_read_groups(pmix_peer_t *peer)
{
    uid_t uid;
    gid_t gid, *gids = NULL, *tmp;
    pid_t pid;
    size_t n, ngids = 0;

    free(peer->kgroups.gids);
    memset(&peer->kgroups, 0, sizeof(peer->kgroups));
    if (0 > peer->sd || NULL == peer->transport || NULL == peer->transport->peer_identity ||
        PMIX_SUCCESS != peer->transport->peer_identity(peer->sd, &uid, &gid, &pid)) {
        return PMIX_SUCCESS;
    }
    peer->kgroups.read = true;
    peer->kgroups.gid = gid;
    switch (pmix_util_getgroups(peer->sd, &gids, &ngids)) {
    case PMIX_SUCCESS:
        break;
    case PMIX_ERR_NOMEM:
        return PMIX_ERR_NOMEM;
    default:
        /* no list */
        return PMIX_SUCCESS;
    }
    /* the effective gid is one of the process's groups, and is first */
    for (n = 0; n < ngids && gids[n] != gid; n++) {
    }
    if (n == ngids) {
        tmp = (gid_t *) realloc(gids, (ngids + 1) * sizeof(gid_t));
        if (NULL == tmp) {
            free(gids);
            return PMIX_ERR_NOMEM;
        }
        gids = tmp;
        n = ngids++;
    }
    if (0 < n) {
        gids[n] = gids[0];
    }
    gids[0] = gid;
    peer->kgroups.gids = gids;
    peer->kgroups.ngids = ngids;
    return PMIX_SUCCESS;
}

/* Whether a tool of this uid may connect. A tool of another user is
 * refused unless allowed. Not another user's: one of the server's own uid,
 * root's, or that of the user the host named to PMIx_server_init */
static bool tool_user_ok(uid_t uid)
{
    if (pmix_ptl_base.allow_foreign_tools || pmix_ptl_base_host_side_uid(uid)) {
        return true;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "refusing a tool of uid %lu - this server does not accept "
                        "tools of other users",
                        (unsigned long) uid);
    return false;
}

/* Validate the credential the peer sent. A tool the kernel says is of a
 * user whose tools are not taken is refused first: neither its credential
 * nor its groups, which may have to be asked of the group database, are
 * looked at. A peer whose uid the kernel does not give is left to the
 * security module */
static pmix_status_t validate(pmix_pending_connection_t *pnd)
{
    pmix_psec_module_t *psec = (pmix_psec_module_t *) pnd->psecmod;
    pmix_peer_t *peer = (pmix_peer_t *) pnd->peer;
    pmix_byte_object_t cred;
    pmix_status_t rc;

    if (is_tool(pnd)) {
        if (local_peer(pnd)) {
            if (!tool_user_ok(pnd->uid)) {
                return PMIX_ERR_NOT_SUPPORTED;
            }
        } else if (peer->tcp_owner_asked && PMIX_SUCCESS == peer->tcp_owner_rc &&
                   !tool_user_ok(peer->tcp_owner)) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
    }

    cred.bytes = pnd->cred;
    cred.size = pnd->len;
    peer->sd = pnd->sd;
    /* the process's groups, as the kernel has them now */
    rc = pmix_ptl_base_read_groups(peer);
    if (PMIX_SUCCESS == rc) {
        PMIX_PSEC_VALIDATE_CONNECTION_WITH(rc, psec, peer, NULL, 0, NULL, NULL, &cred);
    }
    peer->sd = -1;
    return rc;
}

/* A tool that brings no identity of its own is known to the server by the
 * one the host gives it, and is sent it: a tool that asks for one gets the
 * namespace and rank, and a tool of the legacy kinds - which only v2.1
 * sends, and which takes its rank to be 0 - gets the namespace alone */
static bool host_names_tool(pmix_pending_connection_t *pnd)
{
    return pnd->need_id || PMIX_LEGACY_TOOL == pnd->flag || PMIX_LEGACY_LAUNCHER == pnd->flag;
}

/* How much longer than the time it asks the host to answer in the server
 * waits, for an answer given at the end of that time to arrive */
#define PMIX_PTL_HOST_GRACE_SEC 2

/* Whether a process of this name has a live connection */
static bool name_is_live(const pmix_proc_t *id)
{
    pmix_peer_t *pr;
    int n;

    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL != pr && NULL != pr->info && !pr->finalized && 0 <= pr->sd &&
            pr->info->pname.rank == id->rank &&
            PMIx_Check_nspace(pr->info->pname.nspace, id->nspace)) {
            return true;
        }
    }
    return false;
}

/* Whether this is a tool's connection rather than a client's */
/* Whether a connection is on the local transport, whose far end the
 * kernel identifies */
static bool local_peer(pmix_pending_connection_t *pnd)
{
    return NULL != pnd->transport && NULL != pnd->transport->peer_identity;
}

/* The pid the kernel reports for a local connection's far end, or 0 if it
 * gives none */
static pid_t kernel_pid(pmix_pending_connection_t *pnd)
{
    uid_t uid;
    gid_t gid;
    pid_t pid = 0;

    if (PMIX_SUCCESS != pnd->transport->peer_identity(pnd->sd, &uid, &gid, &pid)) {
        return 0;
    }
    return pid;
}

static bool is_tool(pmix_pending_connection_t *pnd)
{
    return PMIX_SIMPLE_CLIENT != pnd->flag && PMIX_SINGLETON_CLIENT != pnd->flag;
}

/* The name a tool's connection is known by: the one it brought, or the one
 * the host gave it */
static const pmix_proc_t *tool_name(pmix_pending_connection_t *pnd)
{
    return host_names_tool(pnd) ? &pnd->assigned : &pnd->proc;
}

/* The host has been handed the notice, and the name the connection held
 * is free */
static void noticed(pmix_status_t status, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(status);

    if (pnd->late_listed) {
        pmix_list_remove_item(&pmix_ptl_base.tool_late, &pnd->super);
        pnd->late_listed = false;
    }
    PMIX_RELEASE(pnd);
    kick_tool_queue();
}

/* The host accepted `id`, and it is not connected - the connection could
 * not be completed, or the server had stopped waiting for the answer.
 * Tell the host, as for any process that leaves without finalizing, and
 * release the connection once the host has been given the notice. Until
 * then the connection keeps the name: a client's rank, and a tool's on a
 * rank it was counted on, by `connecting`, and any tool's by its place on
 * tool_late, so nothing accepted under the name meanwhile can be what the
 * notice names. If a live connection has the name already, the notice
 * would name it, and the host is not told */
static void release_not_connected(pmix_pending_connection_t *pnd, const pmix_proc_t *id)
{
    if (0 <= pnd->sd) {
        CLOSE_THE_SOCKET(pnd->sd);
        pnd->sd = -1;
    }
    if (name_is_live(id)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: %s:%u was accepted but not connected, and a live "
                            "connection has the name - the host is not told",
                            id->nspace, id->rank);
        noticed(PMIX_SUCCESS, pnd);
        return;
    }
    if (is_tool(pnd) && !pnd->late_listed) {
        pmix_list_append(&pmix_ptl_base.tool_late, &pnd->super);
        pnd->late_listed = true;
    }
    pmix_ptl_base_report_not_connected(id, noticed, pnd);
}

/* Refuse a connection the host accepted, with `why`, and tell the host */
static void refuse_accepted(pmix_pending_connection_t *pnd, const pmix_proc_t *id,
                            pmix_status_t why)
{
    uint32_t u32;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: refusing %s:%u, which the host accepted: %s", id->nspace,
                        id->rank, PMIx_Error_string(why));
    if (0 <= pnd->sd) {
        u32 = htonl((uint32_t) why);
        (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
    }
    release_not_connected(pnd, id);
}

/* The host's late answer for a connection the server stopped waiting on.
 * A yes is for a process that is not connected - tell the host so. `id`
 * is NULL when the answer named nobody */
static void late_answer(pmix_pending_connection_t *pnd, const pmix_proc_t *id)
{
    if (PMIX_SUCCESS == pnd->status && PMIX_SUCCESS == pnd->upcall_rc && NULL != id) {
        release_not_connected(pnd, id);
        return;
    }
    noticed(PMIX_SUCCESS, pnd);
}

/* The seconds the host can be given to answer in: what a process waits
 * for each reply while it connects, less what it has waited for this one
 * already - in the queue for the host, say. 0 when that wait is
 * unbounded; less than 1 once it is used up */
static int host_timeout(pmix_pending_connection_t *pnd)
{
    struct timeval now;
    long waited;

    if (0 >= pmix_ptl_base.handshake_wait_time) {
        return 0;
    }
    pmix_ptl_base_monotime(&now);
    waited = (long) (now.tv_sec - pnd->waiting.tv_sec);
    if (now.tv_usec < pnd->waiting.tv_usec) {
        --waited;
    }
    if (0 > waited) {
        waited = 0;
    }
    if (waited >= (long) pmix_ptl_base.handshake_wait_time) {
        return -1;
    }
    return pmix_ptl_base.handshake_wait_time - (int) waited;
}

static void host_expired(int sd, short args, void *cbdata);

/* Wait for the host's answer no longer than it was asked to give it in,
 * and a little more */
static void await_host(pmix_pending_connection_t *pnd)
{
    struct timeval tv;

    if (0 >= pnd->host_tmo) {
        return;
    }
    tv.tv_sec = pnd->host_tmo + PMIX_PTL_HOST_GRACE_SEC;
    tv.tv_usec = 0;
    pmix_event_evtimer_set(pmix_globals.evbase, &pnd->timer, host_expired, pnd);
    if (0 == pmix_event_evtimer_add(&pnd->timer, &tv)) {
        pnd->timer_active = true;
    }
}

/* What the host answers with: the cbdata of its up-call. It is not the
 * connection itself, because the server may be finalized with the host's
 * answer outstanding. The connection is then released with everything
 * else, and the answer, when it comes, finds that this no longer has one.
 *
 * A request is on the list from when the host is asked until its answer is
 * acted on, and is freed with its connection - or, once it has none, by
 * the host's answer. The answer may come on any thread, and at any time:
 * the lock keeps it from posting an event for a connection that
 * pmix_ptl_base_abandon_host_requests() is releasing */
typedef struct host_request {
    struct host_request *prev;
    struct host_request *next;
    pmix_pending_connection_t *pnd;
    bool listed;
    bool posted; // the answer is on its way to the progress thread
} host_request_t;

static host_request_t *host_requests = NULL;
static pthread_mutex_t host_requests_lock = PTHREAD_MUTEX_INITIALIZER;

/* with the lock held */
static void unlist_request(host_request_t *req)
{
    if (!req->listed) {
        return;
    }
    if (NULL != req->prev) {
        req->prev->next = req->next;
    } else {
        host_requests = req->next;
    }
    if (NULL != req->next) {
        req->next->prev = req->prev;
    }
    req->prev = NULL;
    req->next = NULL;
    req->listed = false;
}

/* The host is about to be asked about this connection */
static pmix_status_t add_host_request(pmix_pending_connection_t *pnd)
{
    host_request_t *req = (host_request_t *) calloc(1, sizeof(host_request_t));

    if (NULL == req) {
        return PMIX_ERR_NOMEM;
    }
    req->pnd = pnd;
    pnd->host_req = req;
    pthread_mutex_lock(&host_requests_lock);
    req->next = host_requests;
    if (NULL != host_requests) {
        host_requests->prev = req;
    }
    host_requests = req;
    req->listed = true;
    pthread_mutex_unlock(&host_requests_lock);
    return PMIX_SUCCESS;
}

void pmix_ptl_base_free_host_request(pmix_pending_connection_t *pnd)
{
    host_request_t *req = (host_request_t *) pnd->host_req;

    if (NULL == req) {
        return;
    }
    pthread_mutex_lock(&host_requests_lock);
    unlist_request(req);
    pthread_mutex_unlock(&host_requests_lock);
    pnd->host_req = NULL;
    free(req);
}

void pmix_ptl_base_abandon_host_requests(void)
{
    host_request_t *req;
    pmix_pending_connection_t *pnd;
    uint32_t u32;

    for (;;) {
        pthread_mutex_lock(&host_requests_lock);
        req = host_requests;
        if (NULL == req) {
            pthread_mutex_unlock(&host_requests_lock);
            return;
        }
        unlist_request(req);
        pnd = req->pnd;
        if (!req->posted) {
            /* the host's answer frees it */
            req->pnd = NULL;
            pnd->host_req = NULL;
        }
        pthread_mutex_unlock(&host_requests_lock);

        if (NULL != pnd->host_req) {
            /* answered, but the progress thread stopped before it got to it */
            pmix_event_del(&pnd->ev);
        }
        if (0 <= pnd->sd) {
            u32 = htonl((uint32_t) PMIX_ERR_UNREACH);
            (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
        }
        if (pnd->late_listed) {
            pmix_list_remove_item(&pmix_ptl_base.tool_late, &pnd->super);
            pnd->late_listed = false;
        }
        PMIX_RELEASE(pnd);
    }
}

/* the host has answered: stop waiting for it */
static void host_answered(pmix_pending_connection_t *pnd)
{
    host_request_t *req = (host_request_t *) pnd->host_req;

    if (NULL != req) {
        pthread_mutex_lock(&host_requests_lock);
        unlist_request(req);
        pthread_mutex_unlock(&host_requests_lock);
    }
    if (pnd->timer_active) {
        pmix_event_evtimer_del(&pnd->timer);
        pnd->timer_active = false;
    }
}

/* the namespace of this name on the server's list, if there is one */
static pmix_namespace_t *find_nspace(const char *nspace)
{
    pmix_namespace_t *nptr;

    if (NULL == nspace || '\0' == nspace[0]) {
        return NULL;
    }
    PMIX_LIST_FOREACH (nptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != nptr->nspace && 0 == strcmp(nptr->nspace, nspace)) {
            return nptr;
        }
    }
    return NULL;
}

/* whether a namespace is still on the server's list - the host may
 * deregister one while it decides on a connection */
static bool nspace_listed(pmix_namespace_t *nptr)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (ns == nptr) {
            return true;
        }
    }
    return false;
}

static pmix_rank_info_t *find_rank(pmix_namespace_t *nptr, pmix_rank_t rank)
{
    pmix_rank_info_t *info;

    PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
        if (info->pname.rank == rank) {
            return info;
        }
    }
    return NULL;
}

/* Whether a tool on the local socket uses the datastore of the namespace it
 * is to join. One that does not has named a job of clients, as a tool a job
 * script runs does, having the script's environment. A namespace holds
 * tools or clients, not both, so the name is not the tool's to use */
static bool datastore_fits(pmix_pending_connection_t *pnd, pmix_namespace_t *nptr)
{
    if (pnd->offered && NULL != nptr->compat.gds &&
        nptr->compat.gds != (pmix_gds_base_module_t *) pnd->gdsmod) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "tool %s:%u uses datastore %s, and its namespace %s",
                            pnd->proc.nspace, pnd->proc.rank, pnd->gds,
                            nptr->compat.gds->name);
        return false;
    }
    return true;
}

/* A namespace's wire format is shared by all of its peers - what the
 * server packs for one it packs for every one. The first peer to connect
 * sets it, and a later one that disagrees cannot be served. */
static bool wire_format_fits(pmix_pending_connection_t *pnd, pmix_namespace_t *nptr)
{
    pmix_bfrops_module_t *bfrops = (pmix_bfrops_module_t *) pnd->bfropsmod;

    if (NULL != nptr->compat.bfrops &&
        (nptr->compat.bfrops != bfrops || nptr->compat.type != pnd->buffer_type)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "%s:%u wire format %s does not match its namespace's %s",
                            pnd->proc.nspace, pnd->proc.rank, pnd->bfrops,
                            nptr->compat.bfrops->version);
        return false;
    }
    return true;
}

#if PMIX_ENABLE_LEGACY_CLIENTS
/* A peer of an earlier release names the release it is and the wire
 * format it speaks, and nothing else ties the one to the other. A wire
 * format of a later major release than the one it declares is not one
 * its library has - in particular this release's own, which a peer
 * declaring an earlier release in order to skip the connection token
 * would otherwise name. Only the major release is compared: a v5.0 peer
 * speaks "v41" and a v6.1 one "v61", but no release names a format of a
 * later major one. A component's name is "v" and the release that
 * introduced it, one digit of major and an optional digit of minor */
static bool wire_format_predates(pmix_pending_connection_t *pnd)
{
    pmix_bfrops_module_t *bfrops = (pmix_bfrops_module_t *) pnd->bfropsmod;
    const char *ptr;

    if (PMIX_PTL_LOCAL_MAJOR <= pnd->proc_type.major || NULL == bfrops) {
        return true;
    }
    ptr = (NULL == bfrops->version) ? NULL : strrchr(bfrops->version, 'v');
    if (NULL != ptr && '0' <= ptr[1] && '9' >= ptr[1] &&
        (unsigned) (ptr[1] - '0') <= (unsigned) pnd->proc_type.major) {
        return true;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: refusing a peer of release %s that names wire format %s",
                        pnd->version, (NULL == bfrops->version) ? "(none)" : bfrops->version);
    return false;
}

/* Say once, for the first connection that meets it, why a peer of an
 * earlier release could not be identified - usually a property of the
 * server's setup, not of the peer, and later ones meet it too. A server
 * that ran out of descriptors could not ask, which says nothing of the
 * next connection: that is not the one said. `pid` is the process found
 * holding the connection, when the failure is in its environment */
static void report_unidentified(pmix_pending_connection_t *pnd, pmix_status_t rc, pid_t pid)
{
    static bool warned = false, warned_limit = false;
    char *reason = NULL;
    int n = 0;

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: could not identify the process of a peer of release %s: %s",
                        pnd->version, PMIx_Error_string(rc));
    if (PMIX_ERR_OUT_OF_RESOURCE == rc) {
        return;
    }
    /* the limit is a setting a site may change, and is said once of its
     * own, whatever was said before */
    if (PMIX_ERR_RESOURCE_BUSY == rc) {
        if (warned_limit) {
            return;
        }
        warned_limit = true;
    } else if (warned) {
        return;
    } else {
        warned = true;
    }
    if (0 < pid && PMIX_ERR_NOT_FOUND == rc) {
        n = pmix_asprintf(&reason,
                          "process %ld holds the connection, but there is no connection "
                          "token in the environment it was started with",
                          (long) pid);
    } else if (0 < pid) {
        n = pmix_asprintf(&reason,
                          "this server may not read the environment of process %ld, which "
                          "holds the connection",
                          (long) pid);
    } else if (PMIX_ERR_NOT_SUPPORTED == rc) {
        reason = strdup("this platform offers no way to find it");
    } else if (PMIX_ERR_NO_PERMISSIONS == rc) {
        reason = strdup("this server may not look at the processes of the connection's owner");
    } else if (PMIX_ERR_NOT_FOUND == rc) {
        reason = strdup("no single process this server may look at holds it");
    } else if (PMIX_ERR_RESOURCE_BUSY == rc) {
        n = pmix_asprintf(&reason,
                          "the server reached its limit of %lu open descriptors to look "
                          "at without finding it - raise ptl_base_legacy_search_max_fds, "
                          "or set it to 0 for no limit",
                          (unsigned long) pmix_util_tcp_search_max_fds);
    } else {
        reason = strdup(PMIx_Error_string(rc));
    }
    if (0 > n) {
        reason = NULL;
    }
    pmix_show_help("help-ptl-base.txt", "legacy-peer-unidentified", true, pmix_globals.hostname,
                   pmix_fd_get_peer_name(pnd->sd), (NULL == reason) ? "unknown" : reason);
    free(reason);
}

/* A client or tool of an earlier release connects over TCP and presents
 * no connection token; a tool names its own pid, and a client none. So
 * the kernel is asked instead which process is at the far end of the
 * connection, and that pid replaces any it named. When it connects as a
 * rank that has a token, the token must be in the environment that
 * process was started with: PMIx_server_setup_fork put it there, whatever
 * release the process turned out to be. The token is then bound to that
 * pid - and, for a client, to when the process started - as for a client
 * of this release.
 *
 * The search is slow - it looks through the descriptors of the owner's
 * processes, and reads one process's environment - and is done for
 * nothing but a peer of an earlier release. So it is done on a thread of
 * its own, as the look-up of the connection's owner that comes before it
 * is (see identify()), which only reads what the kernel has to say: every decision
 * made from it is made here, on the progress thread, when the search is
 * done. One search runs at a time, in the order they were asked for.
 *
 * Its result, `cd`, is for the peer `nspace`:`rank`. `named` is false for
 * a tool that asked to be given an identity, which has no rank to check.
 * A peer the server cannot identify is refused - but for a tool that
 * names no rank, whose owner's processes the server may not look at: that
 * one is taken with no pid.
 *
 * A client's token is checked against the pid it may be bound to, and is
 * bound to this one at acceptance. A tool's is checked alone - its
 * caller compares the bound pid and binds nothing - as for a tool of this
 * release */

typedef struct {
    pmix_list_item_t super;
    pmix_event_t ev;
    /* the connection, whose reference the search holds, and where it
     * goes on from - with a tool's info list, read before the search */
    pmix_pending_connection_t *pnd;
    void *ilist;
    resume_fn_t resume;
    /* what the thread is given: nothing it reads is anything else. With
     * `owner` it asks only who owns the connection, which the peer is
     * validated with; without, it looks for the process of a peer that
     * has been */
    bool owner;
    int sd;
    pid_t claimed;
    bool named;
    bool client;
    /* when the peer stops waiting for its answer, if it ever does */
    struct timeval deadline;
    bool has_deadline;
    /* and what it found: the process holding the connection; for a peer
     * that names a rank, the token in its environment and whether it
     * still holds the connection after that was read; for a client, when
     * the process started */
    pmix_status_t rc;
    pmix_status_t owner_rc;
    uid_t uid;
    pid_t kpid;
    pmix_status_t env_rc;
    char *env;
    pmix_status_t start_rc;
    uint64_t start;
    pmix_status_t holds_rc;
} legacy_search_t;

static void lscon(legacy_search_t *p)
{
    p->pnd = NULL;
    p->ilist = NULL;
    p->resume = NULL;
    p->owner = false;
    p->owner_rc = PMIX_ERR_NOT_FOUND;
    p->uid = (uid_t) -1;
    p->sd = -1;
    p->claimed = 0;
    p->named = false;
    p->client = false;
    p->deadline.tv_sec = 0;
    p->deadline.tv_usec = 0;
    p->has_deadline = false;
    p->rc = PMIX_ERR_NOT_FOUND;
    p->kpid = 0;
    p->env_rc = PMIX_ERR_NOT_FOUND;
    p->env = NULL;
    p->start_rc = PMIX_ERR_NOT_FOUND;
    p->start = 0;
    p->holds_rc = PMIX_ERR_NOT_FOUND;
}
static void lsdes(legacy_search_t *p)
{
    if (NULL != p->env) {
        pmix_ptl_base_wipe_token(p->env);
        free(p->env);
    }
    if (NULL != p->ilist) {
        PMIx_Info_list_release(p->ilist);
    }
    if (NULL != p->pnd) {
        PMIX_RELEASE(p->pnd);
    }
}
static PMIX_CLASS_INSTANCE(legacy_search_t, pmix_list_item_t, lscon, lsdes);

unsigned int pmix_ptl_base_legacy_search_test_delay = 0;
unsigned int pmix_ptl_base_owner_search_test_delay = 0;

/* the search thread's event base - NULL when there is no thread - and the
 * searches asked for and not yet done, which only the progress thread
 * touches */
static pmix_event_base_t *legacy_search_base = NULL;
static pmix_list_t legacy_searches;
/* set as the server stops: a search not yet begun looks for nothing */
static atomic_bool legacy_search_stopping;
/* how many of legacy_searches are for a client's process, and how many
 * for the owner of a connection - see identify() */
static size_t legacy_client_searches = 0;
static size_t legacy_owner_searches = 0;

pmix_status_t pmix_ptl_base_start_legacy_search(void)
{
    pmix_event_base_t *base;
    pmix_status_t rc;

    if (NULL != legacy_search_base) {
        return PMIX_SUCCESS;
    }
    base = pmix_progress_thread_init(PMIX_PTL_LEGACY_SEARCH_THREAD);
    if (NULL == base) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    rc = pmix_progress_thread_start(PMIX_PTL_LEGACY_SEARCH_THREAD);
    if (PMIX_SUCCESS != rc) {
        /* a thread that failed to start is released as it fails */
        return rc;
    }
    PMIX_CONSTRUCT(&legacy_searches, pmix_list_t);
    legacy_client_searches = 0;
    legacy_owner_searches = 0;
    atomic_store(&legacy_search_stopping, false);
    pmix_util_tcp_search_max_fds = pmix_ptl_base.legacy_search_max_fds;
    legacy_search_base = base;
    return PMIX_SUCCESS;
}

void pmix_ptl_base_stop_legacy_search(void)
{
    legacy_search_t *cd;
    uint32_t u32;

    if (NULL == legacy_search_base) {
        return;
    }
    /* A pause lets the thread run every search already queued before it
     * stops, so each that has not begun is told to look for nothing.
     * Once the thread has stopped, nothing but this one touches a search:
     * each is waiting on the thread's event base, or done and waiting on
     * the progress thread's, which has stopped too */
    atomic_store(&legacy_search_stopping, true);
    (void) pmix_progress_thread_pause(PMIX_PTL_LEGACY_SEARCH_THREAD);
    while (NULL != (cd = (legacy_search_t *) pmix_list_remove_first(&legacy_searches))) {
        pmix_event_del(&cd->ev);
        if (0 <= cd->pnd->sd) {
            u32 = htonl((uint32_t) PMIX_ERR_UNREACH);
            (void) pmix_ptl_base_send_blocking(cd->pnd->sd, (char *) &u32, sizeof(uint32_t));
        }
        PMIX_RELEASE(cd);
    }
    PMIX_DESTRUCT(&legacy_searches);
    legacy_client_searches = 0;
    legacy_owner_searches = 0;
    (void) pmix_progress_thread_stop(PMIX_PTL_LEGACY_SEARCH_THREAD);
    legacy_search_base = NULL;
    pmix_util_tcp_search_max_fds = 0;
}

static void legacy_search_done(int sd, short args, void *cbdata);

/* On the search thread: ask the kernel, and nothing else */
static void legacy_search_run(int sd, short args, void *cbdata)
{
    legacy_search_t *cd = (legacy_search_t *) cbdata;
    unsigned int delay;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);
    delay = cd->owner ? pmix_ptl_base_owner_search_test_delay
                      : pmix_ptl_base_legacy_search_test_delay;
    if (0 < delay && !atomic_load(&legacy_search_stopping)) {
        usleep(delay);
    }
    /* nothing to look for for a server that is stopping, a peer that has
     * gone, or one that has stopped waiting */
    if (atomic_load(&legacy_search_stopping) || pmix_ptl_base_sd_closed(cd->sd)) {
        cd->rc = PMIX_ERR_UNREACH;
        PMIX_THREADSHIFT(cd, legacy_search_done);
        return;
    }
    if (cd->has_deadline) {
        struct timeval now;

        pmix_ptl_base_monotime(&now);
        if (now.tv_sec > cd->deadline.tv_sec ||
            (now.tv_sec == cd->deadline.tv_sec && now.tv_usec >= cd->deadline.tv_usec)) {
            cd->rc = PMIX_ERR_TIMEOUT;
            PMIX_THREADSHIFT(cd, legacy_search_done);
            return;
        }
    }
    if (cd->owner) {
        cd->owner_rc = pmix_util_getid_tcp(cd->sd, &cd->uid);
        cd->rc = PMIX_SUCCESS;
        PMIX_THREADSHIFT(cd, legacy_search_done);
        return;
    }
    cd->rc = pmix_util_getpid_tcp(cd->sd, cd->claimed, &cd->kpid);
    if (PMIX_SUCCESS == cd->rc && cd->named) {
        /* whether the rank has a token is the progress thread's to say,
         * when the search is done: the environment is read either way */
        cd->env_rc = pmix_util_proc_getenv(cd->kpid, PMIX_PTL_TOKEN_ENV, &cd->env);
        if (PMIX_SUCCESS == cd->env_rc) {
            if (cd->client) {
                cd->start_rc = pmix_util_proc_start(cd->kpid, &cd->start);
            }
            /* last: the process found may have gone since, and what was
             * read be that of another that took its pid */
            cd->holds_rc = pmix_util_pid_holds_tcp(cd->sd, cd->kpid);
        }
    }
    PMIX_THREADSHIFT(cd, legacy_search_done);
}

/* Give the search to the thread, which has until the peer stops waiting */
static void legacy_search_queue(legacy_search_t *cd)
{
    if (0 < pmix_ptl_base.handshake_wait_time) {
        cd->deadline = cd->pnd->waiting;
        cd->deadline.tv_sec += pmix_ptl_base.handshake_wait_time;
        cd->has_deadline = true;
    }
    pmix_list_append(&legacy_searches, &cd->super);
    pmix_event_assign(&cd->ev, legacy_search_base, -1, EV_WRITE, legacy_search_run, cd);
    PMIX_POST_OBJECT(cd);
    pmix_event_active(&cd->ev, EV_WRITE, 1);
}

/* Look for the process of a peer of an earlier release, and go on from
 * `resume` when it has been found - or refuse the peer. The search takes
 * the connection, and `ilist`, if there is one */
static void legacy_search(pmix_pending_connection_t *pnd, bool named, bool client,
                          resume_fn_t resume, void *ilist)
{
    legacy_search_t *cd;

    if (NULL == legacy_search_base) {
        /* there is no TCP listener without the thread */
        resume(pnd, ilist, PMIX_ERR_NOT_SUPPORTED);
        return;
    }
    cd = PMIX_NEW(legacy_search_t);
    if (NULL == cd) {
        resume(pnd, ilist, PMIX_ERR_NOMEM);
        return;
    }
    cd->pnd = pnd;
    cd->ilist = ilist;
    cd->resume = resume;
    cd->sd = pnd->sd;
    cd->claimed = pnd->pid;
    cd->named = named;
    cd->client = client;
    if (client) {
        ++legacy_client_searches;
    }
    legacy_search_queue(cd);
}

/* What the search found, for the peer `nspace`:`rank` */
static pmix_status_t legacy_identity(legacy_search_t *cd, const char *nspace, pmix_rank_t rank)
{
    pmix_pending_connection_t *pnd = cd->pnd;
    const char *hex;
    pmix_status_t rc;

    if (PMIX_ERR_NOMEM == cd->rc || PMIX_ERR_UNREACH == cd->rc ||
        PMIX_ERR_TIMEOUT == cd->rc) {
        /* not looked for: it has gone, or stopped waiting */
        return cd->rc;
    }
    if (PMIX_ERR_NO_PERMISSIONS == cd->rc && !cd->named) {
        /* a tool that asked to be given an identity has no token to
         * check, and its process is needed only for the pid the host is
         * given. One of a user whose processes this server may not look
         * at is taken without one, on the owner the TCP table gave */
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: taking a tool of release %s that names no rank "
                            "with no pid - this server may not look at its owner's processes",
                            pnd->version);
        pnd->pid = 0;
        pnd->pid_from_kernel = false;
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != cd->rc) {
        report_unidentified(pnd, cd->rc, 0);
        return PMIX_ERR_INVALID_CRED;
    }
    pnd->pid = cd->kpid;
    pnd->pid_from_kernel = true;
    if (!cd->named || !pmix_ptl_base_rank_has_token(nspace, rank)) {
        return PMIX_SUCCESS;
    }

    if (PMIX_ERR_NOMEM == cd->env_rc) {
        return cd->env_rc;
    }
    if (PMIX_SUCCESS != cd->env_rc) {
        report_unidentified(pnd, cd->env_rc, cd->kpid);
        return PMIX_ERR_INVALID_CRED;
    }
    /* the token setup_fork made for this rank, and for this server */
    hex = pmix_ptl_base_token_for(cd->env, pmix_globals.myid.nspace, pmix_globals.myid.rank);
    rc = pmix_ptl_base_check_token_from(nspace, rank, hex, cd->client ? cd->kpid : 0);
    if (PMIX_SUCCESS == rc && PMIX_ERR_RESOURCE_BUSY == cd->holds_rc) {
        /* its process alone holds more descriptors than the limit */
        report_unidentified(pnd, cd->holds_rc, 0);
        rc = PMIX_ERR_INVALID_CRED;
    } else if (PMIX_SUCCESS == rc && PMIX_SUCCESS != cd->holds_rc) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing %s:%u - process %ld no longer holds the connection",
                            nspace, rank, (long) cd->kpid);
        rc = PMIX_ERR_INVALID_CRED;
    } else if (PMIX_SUCCESS == rc) {
        if (NULL != pnd->token) {
            pmix_ptl_base_wipe_token(pnd->token);
            free(pnd->token);
        }
        pnd->token = strdup(hex);
        if (NULL == pnd->token) {
            rc = PMIX_ERR_NOMEM;
        } else {
            pnd->token_checked = true;
            pnd->pid_start = cd->start;
            pnd->pid_start_known = (PMIX_SUCCESS == cd->start_rc);
        }
    } else {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing %s:%u - process %ld, of release %s, was not started "
                            "with the rank's token, or the token is bound to another process",
                            nspace, rank, (long) cd->kpid, pnd->version);
    }
    return rc;
}

/* Back on the progress thread */
static void legacy_search_done(int sd, short args, void *cbdata)
{
    legacy_search_t *cd = (legacy_search_t *) cbdata;
    pmix_pending_connection_t *pnd;
    pmix_rank_info_t *info;
    resume_fn_t resume;
    void *ilist;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);
    pmix_list_remove_item(&legacy_searches, &cd->super);
    pnd = cd->pnd;
    if (cd->owner) {
        --legacy_owner_searches;
        rc = cd->rc;
        if (PMIX_SUCCESS == rc) {
            pmix_peer_t *peer = (pmix_peer_t *) pnd->peer;

            peer->tcp_owner_asked = true;
            peer->tcp_owner_rc = cd->owner_rc;
            peer->tcp_owner = cd->uid;
            rc = validate(pnd);
        }
    } else if (cd->client) {
        --legacy_client_searches;
        info = (pmix_rank_info_t *) pnd->rinfo;
        rc = legacy_identity(cd, info->pname.nspace, info->pname.rank);
    } else {
        rc = legacy_identity(cd, pnd->proc.nspace, pnd->proc.rank);
    }
    /* the connection, and the list, go on from here */
    ilist = cd->ilist;
    cd->pnd = NULL;
    cd->ilist = NULL;
    resume = cd->resume;
    PMIX_RELEASE(cd);
    resume(pnd, ilist, rc);
}
#endif

/* Validate the credential of a peer whose scratch peer is ready, and go on
 * from `resume`. The kernel is asked on the spot who is at the far end of
 * a local connection. Over TCP the answer may take a read of the host's
 * whole table of TCP connections, which is no work for the progress thread
 * to do for a peer nobody knows yet: the search thread asks, and the peer
 * is validated here when it has - unless it has closed its connection, or
 * stopped waiting, by its turn.
 *
 * A peer waiting for the thread holds its connection as a tool waiting on
 * the host does. Those waiting for this, and the clients waiting for their
 * process to be looked for, which wait in the same line, have one cap
 * between them, the size of that on connections still sending: at it, a
 * further peer is refused. A tool whose process is looked for is under the
 * cap on waiting tools */
static void identify(pmix_pending_connection_t *pnd, resume_fn_t resume)
{
#if PMIX_ENABLE_LEGACY_CLIENTS
    legacy_search_t *cd;
#endif

    if (local_peer(pnd)) {
        resume(pnd, NULL, validate(pnd));
        return;
    }
    /* A peer that connected over TCP from an address that is not this
     * host's is on another host, or in another network namespace: this
     * server takes only peers on its own host */
    if (!pmix_ptl_base_addr_on_host(&pnd->addr)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: refusing a peer at %s, not on this host",
                            pmix_net_get_hostname((struct sockaddr *) &pnd->addr));
        resume(pnd, NULL, PMIX_ERR_NO_PERMISSIONS);
        return;
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    if (0 < pmix_ptl_base.pending_cap &&
        (size_t) pmix_ptl_base.pending_cap <= legacy_owner_searches + legacy_client_searches) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: refusing a peer over TCP - %d are waiting to be "
                            "looked for", pmix_ptl_base.pending_cap);
        resume(pnd, NULL, PMIX_ERR_OUT_OF_RESOURCE);
        return;
    }
    if (NULL != legacy_search_base) {
        cd = PMIX_NEW(legacy_search_t);
        if (NULL == cd) {
            resume(pnd, NULL, PMIX_ERR_NOMEM);
            return;
        }
        cd->pnd = pnd;
        cd->resume = resume;
        cd->owner = true;
        cd->sd = pnd->sd;
        ++legacy_owner_searches;
        legacy_search_queue(cd);
        return;
    }
#endif
    /* there is no TCP listener without the thread */
    resume(pnd, NULL, PMIX_ERR_NOT_SUPPORTED);
}

/* An accepted peer joins its namespace's wire format and datastore, which
 * the first of its peers sets and no later one replaces: choose() and
 * accept_client() refuse a peer that does not have them */
static void adopt_modules(pmix_pending_connection_t *pnd, pmix_namespace_t *nptr)
{
    pmix_info_t ginfo;
    pmix_status_t rc;

    if (NULL == nptr->compat.bfrops) {
        nptr->compat.bfrops = (pmix_bfrops_module_t *) pnd->bfropsmod;
        nptr->compat.type = pnd->buffer_type;
    }
    if (NULL == nptr->compat.psec) {
        nptr->compat.psec = (pmix_psec_module_t *) pnd->psecmod;
    }
    if (NULL == nptr->compat.gds) {
        nptr->compat.gds = (pmix_gds_base_module_t *) pnd->gdsmod;
    }
    /* If we haven't previously stored the wire format for this nspace, do
     * so now. This is what PMIx_Data_pack/unpack fall back on for an
     * nspace with no connected peer left, and they hand it to
     * pmix_bfrops_base_assign_module() - which matches a component name
     * ("v70"), not the peer's library release ("7.0.0") */
    if (!nptr->version_stored) {
        PMIX_INFO_LOAD(&ginfo, PMIX_BFROPS_MODULE, nptr->compat.bfrops->version, PMIX_STRING);
        PMIX_GDS_CACHE_JOB_INFO(rc, pmix_globals.mypeer, nptr, &ginfo, 1);
        PMIX_INFO_DESTRUCT(&ginfo);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        } else {
            nptr->version_stored = true;
        }
    }
}

/* If this rank previously finalized, a harmless finalized "tombstone"
 * peer from that prior cycle may still occupy its clients-array slot -
 * pmix_server_peer_finalized leaves it in place at socket-close rather
 * than mutating shared state amid concurrent collectives. Now that the
 * rank is reconnecting we are at a safe point (no collective from the
 * prior cycle can still be in flight), so reclaim that tombstone: null
 * its slot, drop the finalized count it was still contributing, and
 * release it. A peer whose connection dropped without a finalize is
 * reclaimed the same way: nothing else would release it once the rank's
 * new connection takes over the rank's slot. This is what keeps the clients array and nptr->nfinalized
 * from drifting across repeated init/finalize cycles. Only when no live
 * process remains for the rank (proc_cnt == 0), so a live connection
 * for the rank is never disturbed. See
 * docs/how-things-work/init-finalize.rst. */
static void reclaim_tombstone(pmix_rank_info_t *info)
{
    pmix_peer_t *stale;

    if (0 > info->peerid || 0 != info->proc_cnt) {
        return;
    }
    stale = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients,
                                                        info->peerid);
    if (NULL != stale && (stale->finalized || stale->closed)) {
        pmix_pointer_array_set_item(&pmix_server_globals.clients, info->peerid, NULL);
        /* The slot is empty now and will be handed to the next connection,
         * which may be another job's or user's. The rank no longer has a
         * peer, so drop its reference to the slot: were the accept that
         * follows to fail before it adopts a fresh peer (it sets peerid
         * again only on success), a stale peerid here would otherwise name
         * whatever connection later reused the slot. */
        info->peerid = -1;
        /* the count is on the tombstone's namespace - that is the one its
         * finalize raised. A peer that died without one raised none */
        if ((stale->finalized || stale->finalize_counted) && NULL != stale->nptr &&
            0 < stale->nptr->nfinalized) {
            --stale->nptr->nfinalized;
        }
        PMIX_RELEASE(stale);
    }
}

/* the connection is the peer's now: start serving it */
static void activate(pmix_pending_connection_t *pnd, pmix_peer_t *peer)
{
    peer->sd = pnd->sd;
    pnd->sd = -1;
    pnd->peer = NULL;
    PMIX_RELEASE(pnd);

    pmix_ptl_base_set_nonblocking(peer->sd);
    pmix_event_assign(&peer->recv_event, pmix_globals.evbase, peer->sd, EV_READ | EV_PERSIST,
                      pmix_ptl_base_recv_handler, peer);
    pmix_event_add(&peer->recv_event, NULL);
    peer->recv_ev_active = true;
    pmix_event_assign(&peer->send_event, pmix_globals.evbase, peer->sd, EV_WRITE | EV_PERSIST,
                      pmix_ptl_base_send_handler, peer);
    /* A send may have been queued while this event had no base - see
     * pmix_ptl_base_send(). It could not be activated then; activate it
     * now, or it waits for a send that may never come. */
    if (NULL != peer->send_msg && !peer->send_ev_active) {
        if (0 == pmix_event_add(&peer->send_event, 0)) {
            peer->send_ev_active = true;
        }
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "pmix:server %s %s:%u has connected on socket %d",
                        PMIX_PEER_IS_TOOL(peer) ? "tool" : "client",
                        peer->info->pname.nspace, peer->info->pname.rank, peer->sd);

    /* check the cached events and update the peer */
    _check_cached_events(peer);
}

/* Take into buf, at *recvd, whatever the socket has of the size bytes
 * we want. Returns PMIX_ERR_WOULD_BLOCK when it has given us all it has
 * and that is not yet everything. */
static pmix_status_t read_available(int sd, char *buf, size_t size, size_t *recvd)
{
    ssize_t rc;

    while (*recvd < size) {
        /* a connection request brings no descriptors we want */
        rc = pmix_ptl_base_recv_no_fds(sd, buf + *recvd, size - *recvd);
        if (0 < rc) {
            *recvd += (size_t) rc;
            continue;
        }
        if (0 == rc) {
            /* the far end closed the connection */
            pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                                "ptl:base:connection_handler: remote closed socket %d", sd);
            return PMIX_ERR_UNREACH;
        }
        if (EINTR == pmix_socket_errno) {
            continue;
        }
        if (EAGAIN == pmix_socket_errno || EWOULDBLOCK == pmix_socket_errno) {
            return PMIX_ERR_WOULD_BLOCK;
        }
        pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: recv on socket %d failed: %s (%d)",
                            sd, strerror(pmix_socket_errno), pmix_socket_errno);
        return PMIX_ERR_UNREACH;
    }
    return PMIX_SUCCESS;
}

/* The payload buffer of a connect-ack is first allocated this large, or
 * as large as the header says the payload is if that is smaller */
#define PMIX_PTL_ACK_FIRST_ALLOC 4096

/* Whether `more` bytes can be added to pmix_ptl_base.pending_bytes within
 * ptl_base_max_pending_bytes */
static bool payload_fits(size_t more)
{
    return 0 == pmix_ptl_base.max_pending_bytes ||
           (pmix_ptl_base.pending_bytes <= pmix_ptl_base.max_pending_bytes &&
            more <= pmix_ptl_base.max_pending_bytes - pmix_ptl_base.pending_bytes);
}

/* Make the payload buffer the next size up: the first allocation, or
 * double the last, but no more than the header says the payload is.
 * Each byte added is counted in pmix_ptl_base.pending_bytes, which
 * ptl_base_max_pending_bytes bounds. When the step does not fit, pending
 * connections holding payload are dropped until it does, the oldest of the
 * user holding the most first, as at the pending-connection cap: refusing
 * the one that asked would let whoever fills the budget keep everyone
 * out. A buffer is not grown - PMIX_ERR_OUT_OF_RESOURCE - when it could
 * not fit with every other connection gone, or when its own user would
 * hold the most and has no other to drop. The new buffer is zeroed beyond what it
 * copies, one byte longer than its size, so the string fields parsed out
 * of it are always terminated - and the old one is wiped before it is
 * freed, as every copy of a connect-ack is */
static pmix_status_t grow_payload(pmix_pending_connection_t *pnd)
{
    pmix_pending_connection_t *old;
    size_t want, more;
    char *msg;

    if (0 == pnd->msg_size) {
        want = PMIX_PTL_ACK_FIRST_ALLOC;
    } else {
        want = 2 * pnd->msg_size;
    }
    if (want > pnd->hdr.nbytes) {
        want = pnd->hdr.nbytes;
    }
    if (NULL != pnd->msg && want <= pnd->msg_size) {
        return PMIX_SUCCESS;
    }
    more = want - pnd->msg_size;
    if (0 < pmix_ptl_base.max_pending_bytes && pmix_ptl_base.max_pending_bytes < want) {
        /* more than the whole budget, whoever else holds what */
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: the connect-ack on socket %d needs "
                            "%" PRIsize_t " bytes, more than the %" PRIsize_t " allowed - "
                            "dropping it",
                            pnd->sd, want, pmix_ptl_base.max_pending_bytes);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    while (!payload_fits(more) && NULL != (old = pmix_ptl_base_pending_to_drop(pnd, more))) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: connections still sending their "
                            "connect-ack hold %" PRIsize_t " bytes of it, and the one on "
                            "socket %d needs %" PRIsize_t " more of the %" PRIsize_t
                            " allowed - dropping the oldest of the user holding the most, "
                            "on socket %d",
                            pmix_ptl_base.pending_bytes, pnd->sd, more,
                            pmix_ptl_base.max_pending_bytes, old->sd);
        pmix_ptl_base_drop_pending_connection(old, PMIX_ERR_OUT_OF_RESOURCE);
    }
    if (!payload_fits(more)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: the connect-ack on socket %d needs "
                            "%" PRIsize_t " more bytes than its user can make room for - "
                            "dropping it",
                            pnd->sd, more);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    msg = (char *) pmix_calloc(want + 1, sizeof(char));
    if (NULL == msg) {
        return PMIX_ERR_NOMEM;
    }
    if (NULL != pnd->msg) {
        memcpy(msg, pnd->msg, pnd->msg_recvd);
        pmix_ptl_base_wipe(pnd->msg, pnd->msg_recvd);
        free(pnd->msg);
    }
    pnd->msg = msg;
    pnd->msg_size = want;
    pmix_ptl_base.pending_bytes += more;
    ((pmix_ptl_pending_owner_t *) pnd->owner)->bytes += more;
    return PMIX_SUCCESS;
}

/* Read what has arrived of a connect-ack.
 *
 * This runs on the progress thread, for a socket that anything able to
 * reach our listener can open - and the connect-ack arrives before any
 * credential has been checked. So it must never wait for bytes: it takes
 * what the (non-blocking) socket has, keeps its place in the pending
 * connection, and returns PMIX_ERR_WOULD_BLOCK when that is not yet the
 * whole message. A blocking read, even one bounded by a receive timeout,
 * let a peer that sent part of a request and stalled hold the progress
 * thread - and with it every client of this server - for the length of
 * the timeout, as often as it cared to reconnect and do it again.
 *
 * The header is judged the moment it is complete, before any payload is
 * sized from the length it names. The payload buffer is not allocated at
 * that length at once: it starts at PMIX_PTL_ACK_FIRST_ALLOC bytes and
 * doubles each time it fills, up to that length, so a pending connection
 * holds about as much as it has sent. Every buffer still held by a pending
 * connection is counted in pmix_ptl_base.pending_bytes, which
 * ptl_base_max_pending_bytes bounds (grow_payload). */
static pmix_status_t read_connect_ack(pmix_pending_connection_t *pnd)
{
    pmix_status_t rc;

    rc = read_available(pnd->sd, (char *) &pnd->hdr, sizeof(pmix_ptl_hdr_t), &pnd->hdr_recvd);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* get the id, authentication and version payload (and possibly
     * security credential) - no larger than PMIX_MAX_CRED_SIZE. The
     * length is judged on every pass, not only the one that allocates: it
     * is the bound the reads below run to, and it comes off the wire */
    if (PMIX_MAX_CRED_SIZE < pnd->hdr.nbytes) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: connect-ack of %u bytes "
                            "on socket %d exceeds the limit",
                            pnd->hdr.nbytes, pnd->sd);
        return PMIX_ERR_BAD_PARAM;
    }
    if (NULL == pnd->msg) {
        rc = grow_payload(pnd);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    while (1) {
        rc = read_available(pnd->sd, pnd->msg, pnd->msg_size, &pnd->msg_recvd);
        if (PMIX_SUCCESS != rc || pnd->hdr.nbytes <= pnd->msg_recvd) {
            return rc;
        }
        /* the buffer is full, and more of the payload is to come */
        rc = grow_payload(pnd);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
}

static pmix_status_t check_named(pmix_pending_connection_t *pnd)
{
    bool tool;

    if (PMIX_SIMPLE_CLIENT == pnd->flag || pnd->need_id || PMIX_LEGACY_TOOL == pnd->flag ||
        PMIX_LEGACY_LAUNCHER == pnd->flag ||
        ('\0' != pnd->proc.nspace[0] && PMIX_RANK_IS_VALID(pnd->proc.rank))) {
        return PMIX_SUCCESS;
    }
    tool = (PMIX_TOOL_CLIENT == pnd->flag || PMIX_LAUNCHER_CLIENT == pnd->flag ||
            PMIX_TOOL_GIVEN_ID == pnd->flag || PMIX_LAUNCHER_GIVEN_ID == pnd->flag ||
            PMIX_SCHEDULER_WITH_ID == pnd->flag);

    /* A process that names itself must name a process: a namespace, and a
     * valid rank. An empty namespace would match every namespace wherever
     * names are compared.
     *
     * A tool, launcher or scheduler that names a namespace and no valid
     * rank keeps the namespace, and is given a rank in it when its turn
     * comes (assign_rank) - unless the namespace is another's, when it is
     * refused. One of this release reads the rank back; one of an earlier
     * release cannot, and knows itself by the rank it sent. A tool-client
     * with no valid rank is not one of the ranks its host registered, so
     * it is taken as a tool that named itself */
    if (tool && '\0' != pnd->proc.nspace[0]) {
        if (PMIX_TOOL_CLIENT == pnd->flag) {
            pnd->flag = PMIX_TOOL_GIVEN_ID;
        } else if (PMIX_LAUNCHER_CLIENT == pnd->flag) {
            pnd->flag = PMIX_LAUNCHER_GIVEN_ID;
        }
        pnd->rank_to_assign = true;
        pnd->proc.rank = PMIX_RANK_INVALID;
        return PMIX_SUCCESS;
    }

    /* An earlier release sends an empty name where it should have asked
     * for an identity: a tool or launcher with its server's address in its
     * environment but no namespace and rank says it is on a client's rank,
     * and a scheduler given no namespace and rank says it brings one. It is
     * given an identity by the host, as a tool that asks for one is - but
     * it reads none back, so none is sent, and it knows itself by no name.
     * A tool or scheduler of this release with no namespace and rank asks
     * for an identity instead */
    if ('\0' == pnd->proc.nspace[0] &&
        (PMIX_TOOL_CLIENT == pnd->flag || PMIX_LAUNCHER_CLIENT == pnd->flag ||
         PMIX_SCHEDULER_WITH_ID == pnd->flag)) {
        if (PMIX_TOOL_CLIENT == pnd->flag) {
            pnd->flag = PMIX_TOOL_NEEDS_ID;
        } else if (PMIX_LAUNCHER_CLIENT == pnd->flag) {
            pnd->flag = PMIX_LAUNCHER_NEEDS_ID;
        } else {
            pnd->flag = PMIX_SCHEDULER_NEEDS_ID;
        }
        pnd->need_id = true;
        pnd->id_unsent = true;
        PMIX_LOAD_PROCID(&pnd->proc, NULL, PMIX_RANK_UNDEF);
        return PMIX_SUCCESS;
    }

    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base:connection_handler: connect-ack names no process "
                        "(\"%s\":%u)",
                        pnd->proc.nspace, pnd->proc.rank);
    return PMIX_ERR_BAD_PARAM;
}

/* A local-socket peer's type, from the flag it sent: false for a flag no
 * peer of this release sends. *named says whether an identifier follows */
static bool offer_type(pmix_pending_connection_t *pnd, bool *named)
{
    *named = true;
    switch (pnd->flag) {
    case PMIX_SIMPLE_CLIENT:
    case PMIX_SINGLETON_CLIENT:
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_CLIENT);
        return true;
    case PMIX_TOOL_NEEDS_ID:
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_TOOL);
        pnd->need_id = true;
        *named = false;
        return true;
    case PMIX_LAUNCHER_NEEDS_ID:
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_LAUNCHER);
        pnd->need_id = true;
        *named = false;
        return true;
    case PMIX_TOOL_GIVEN_ID:
    case PMIX_TOOL_CLIENT:
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_TOOL);
        return true;
    case PMIX_LAUNCHER_GIVEN_ID:
    case PMIX_LAUNCHER_CLIENT:
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_LAUNCHER);
        return true;
    case PMIX_SCHEDULER_WITH_ID:
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_SCHEDULER);
        return true;
    case PMIX_SCHEDULER_NEEDS_ID:
        PMIX_SET_PROC_TYPE(&pnd->proc_type, PMIX_PROC_SCHEDULER);
        pnd->need_id = true;
        *named = false;
        return true;
    default:
        return false;
    }
}

/* Read one of the offer's lists into *names */
static pmix_status_t offer_list(char **mgp, size_t *cntp, char ***names)
{
    char *mg = *mgp, *name = NULL;
    size_t cnt = *cntp;
    uint8_t n, i;

    PMIX_PTL_GET_U8(n);
    if (PMIX_PTL_OFFER_MAX_NAMES < n) {
        goto error;
    }
    for (i = 0; i < n; i++) {
        PMIX_PTL_GET_STRING(name);
        if (PMIX_PTL_OFFER_MAX_NAMELEN < strlen(name) || '\0' == name[0]) {
            free(name);
            goto error;
        }
        if (PMIX_SUCCESS != PMIx_Argv_append_nosize(names, name)) {
            free(name);
            return PMIX_ERR_NOMEM;
        }
        free(name);
    }
    *mgp = mg;
    *cntp = cnt;
    return PMIX_SUCCESS;

error:
    return PMIX_ERR_BAD_PARAM;
}

static bool offered(char **names, const char *name)
{
    int i;

    for (i = 0; NULL != names && NULL != names[i]; i++) {
        if (0 == strcmp(names[i], name)) {
            return true;
        }
    }
    return false;
}

/* The active datastore module of this name, if there is one */
static pmix_gds_base_module_t *gds_named(const char *name)
{
    pmix_info_t ginfo;
    pmix_gds_base_module_t *mod;

    PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, name, PMIX_STRING);
    mod = pmix_gds_base_assign_module(&ginfo, 1);
    PMIX_INFO_DESTRUCT(&ginfo);
    if (NULL != mod && 0 != strcmp(mod->name, name)) {
        mod = NULL;
    }
    return mod;
}

/* Whether the kernel's uid and gid for a local-socket peer are those the
 * namespace it names has for it: the rank's, when the rank is listed, or
 * else those of the namespace's owner and of every process in it */
static bool of_namespace(pmix_pending_connection_t *pnd, pmix_namespace_t *nptr)
{
    pmix_rank_info_t *info = find_rank(nptr, pnd->proc.rank);

    if (NULL != info) {
        return info->uid == pnd->uid && info->gid == pnd->gid;
    }
    return nspace_is_tools(nptr, pnd->uid, pnd->gid);
}

/* Whether the peer connected on the local socket, which alone carries the
 * descriptors a local_only datastore hands its clients */
static bool on_local_socket(pmix_pending_connection_t *pnd)
{
    return NULL != pnd->transport && ((pmix_ptl_module_t *) pnd->transport)->local;
}

/* The server's choice for a local-socket peer, from what it offered:
 * - security: the first of the server's active methods, in priority
 *   order, that the peer offered;
 * - wire format: the namespace's if it has one and the peer is of that
 *   namespace (of_namespace), which the peer must then have offered, else
 *   the first the peer offered that the server has. The buffer type goes
 *   with it: the namespace's, or the peer's;
 * - datastore: the namespace's if it has one and the peer is of that
 *   namespace, which the peer must then have offered, else the first the
 *   peer offered that the server has. A tool offers hash alone: where the
 *   namespace it names has another, it is given hash, and refused that
 *   name once its rank has been looked at (datastore_fits) */
static pmix_status_t choose(pmix_pending_connection_t *pnd, char **psecs, char **bfrops,
                            char **gdss)
{
    pmix_psec_base_active_module_t *active;
    pmix_bfrops_module_t *bfmod;
    pmix_gds_base_module_t *gds;
    pmix_namespace_t *nptr = NULL;
    int i;

    PMIX_LIST_FOREACH (active, &pmix_psec_globals.actives, pmix_psec_base_active_module_t) {
        if (offered(psecs, active->module->name)) {
            pnd->psecmod = active->module;
            break;
        }
    }
    if (NULL == pnd->psecmod) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: the peer on socket %d offers no security method "
                            "this server uses", pnd->sd);
        return PMIX_ERR_NOT_SUPPORTED;
    }

    if ('\0' != pnd->proc.nspace[0]) {
        nptr = find_nspace(pnd->proc.nspace);
    }
    if (NULL != nptr && !of_namespace(pnd, nptr)) {
        nptr = NULL;
    }
    if (NULL != nptr && NULL != nptr->compat.bfrops) {
        if (!offered(bfrops, nptr->compat.bfrops->version)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base: %s:%u does not offer its namespace's wire "
                                "format %s", pnd->proc.nspace, pnd->proc.rank,
                                nptr->compat.bfrops->version);
            return PMIX_ERR_NOT_SUPPORTED;
        }
        pnd->bfropsmod = nptr->compat.bfrops;
        pnd->buffer_type = nptr->compat.type;
    } else {
        for (i = 0; NULL != bfrops && NULL != bfrops[i]; i++) {
            bfmod = pmix_bfrops_base_assign_module(bfrops[i]);
            if (NULL != bfmod) {
                pnd->bfropsmod = bfmod;
                break;
            }
        }
        if (NULL == pnd->bfropsmod) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base: the peer on socket %d offers no wire format "
                                "this server has", pnd->sd);
            return PMIX_ERR_NOT_SUPPORTED;
        }
        if (PMIX_BFROP_BUFFER_NON_DESC != pnd->buffer_type &&
            PMIX_BFROP_BUFFER_FULLY_DESC != pnd->buffer_type) {
            return PMIX_ERR_BAD_PARAM;
        }
    }

    if (NULL != nptr && NULL != nptr->compat.gds &&
        (!is_tool(pnd) || offered(gdss, nptr->compat.gds->name))) {
        /* every peer of a namespace uses its datastore - and one that
         * needs the local socket cannot be used over another */
        if (nptr->compat.gds->local_only && !on_local_socket(pnd)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base: %s:%u is not on the local socket, which its "
                                "namespace's datastore %s needs", pnd->proc.nspace,
                                pnd->proc.rank, nptr->compat.gds->name);
            return PMIX_ERR_NOT_SUPPORTED;
        }
        if (!offered(gdss, nptr->compat.gds->name)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base: %s:%u does not offer its namespace's datastore "
                                "%s", pnd->proc.nspace, pnd->proc.rank,
                                nptr->compat.gds->name);
            return PMIX_ERR_NOT_SUPPORTED;
        }
        pnd->gdsmod = nptr->compat.gds;
    }
    for (i = 0; NULL == pnd->gdsmod && NULL != gdss && NULL != gdss[i]; i++) {
        gds = gds_named(gdss[i]);
        if (NULL != gds && (!gds->local_only || on_local_socket(pnd))) {
            pnd->gdsmod = gds;
            break;
        }
    }
    if (NULL == pnd->gdsmod) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: the peer on socket %d offers no datastore this "
                            "server has", pnd->sd);
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* the names, as the rest of the handler and its messages use them */
    pnd->psec = strdup(((pmix_psec_module_t *) pnd->psecmod)->name);
    pnd->bfrops = strdup(((pmix_bfrops_module_t *) pnd->bfropsmod)->version);
    pnd->gds = strdup(((pmix_gds_base_module_t *) pnd->gdsmod)->name);
    pnd->gds_offered = PMIx_Argv_join(gdss, ',');
    if (NULL == pnd->psec || NULL == pnd->bfrops || NULL == pnd->gds ||
        NULL == pnd->gds_offered) {
        return PMIX_ERR_NOMEM;
    }
    return PMIX_SUCCESS;
}

/* Send the choice: a status of success, then its length and the names */
static pmix_status_t send_choice(pmix_pending_connection_t *pnd)
{
    char msg[2 * sizeof(uint32_t) + PMIX_PTL_CHOICE_MAX];
    size_t csize = 2 * sizeof(uint32_t), len;
    uint32_t u32;
    uint8_t bt = pnd->buffer_type;

    len = strlen(pnd->psec) + 1 + strlen(pnd->bfrops) + 1 + 1 + strlen(pnd->gds) + 1;
    if (PMIX_PTL_CHOICE_MAX < len) {
        return PMIX_ERR_BAD_PARAM;
    }
    memset(msg, 0, sizeof(msg));
    u32 = htonl((uint32_t) PMIX_SUCCESS);
    memcpy(msg, &u32, sizeof(uint32_t));
    u32 = htonl((uint32_t) len);
    memcpy(msg + sizeof(uint32_t), &u32, sizeof(uint32_t));
    PMIX_PTL_PUT_STRING(pnd->psec);
    PMIX_PTL_PUT_STRING(pnd->bfrops);
    PMIX_PTL_PUT_U8(bt);
    PMIX_PTL_PUT_STRING(pnd->gds);
    return pmix_ptl_base_send_blocking(pnd->sd, msg, csize);
}

/* A local-socket peer's offer: who it is, and the components it has. The
 * kernel's uid and gid for it are its identity from here on */
static pmix_status_t answer_offer(pmix_pending_connection_t *pnd, char *msg, size_t len)
{
    char *mg = msg;
    size_t cnt = len;
    char **psecs = NULL, **bfrops = NULL, **gdss = NULL;
    uint8_t major, minor, release, bt;
    uid_t kuid;
    gid_t kgid;
    pid_t kpid;
    bool named;
    pmix_status_t rc;

    if (PMIX_SUCCESS != pnd->transport->peer_identity(pnd->sd, &kuid, &kgid, &kpid)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: the kernel does not identify the peer on socket %d",
                            pnd->sd);
        return PMIX_ERR_INVALID_CRED;
    }
    /* an id the kernel can only report as the overflow id, which this
     * user namespace does not map, names no process of it */
    if (pmix_util_id_from_outside("/proc/self/uid_map", (uint32_t) kuid,
                                  pmix_util_overflow_uid()) ||
        pmix_util_id_from_outside("/proc/self/gid_map", (uint32_t) kgid,
                                  pmix_util_overflow_gid())) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: the peer on socket %d is uid %lu gid %lu, which this "
                            "user namespace does not map",
                            pnd->sd, (unsigned long) kuid, (unsigned long) kgid);
        return PMIX_ERR_INVALID_CRED;
    }
    pnd->uid = kuid;
    pnd->gid = kgid;

    PMIX_PTL_GET_STRING(pnd->version);
    rc = pmix_ptl_base_parse_version(pnd->version, &major, &minor, &release);
    if (PMIX_SUCCESS != rc || PMIX_PTL_LOCAL_MAJOR > major) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: refusing a peer of release \"%s\" on the local socket",
                            pnd->version);
        return PMIX_ERR_NOT_SUPPORTED;
    }
    PMIX_SET_PROC_MAJOR(&pnd->proc_type, major);
    PMIX_SET_PROC_MINOR(&pnd->proc_type, minor);
    PMIX_SET_PROC_RELEASE(&pnd->proc_type, release);

    PMIX_PTL_GET_U8(pnd->flag);
    if (!offer_type(pnd, &named)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    if (named) {
        PMIX_PTL_GET_PROCID(pnd->proc);
    }
    rc = check_named(pnd);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    rc = offer_list(&mg, &cnt, &psecs);
    if (PMIX_SUCCESS == rc) {
        rc = offer_list(&mg, &cnt, &bfrops);
    }
    if (PMIX_SUCCESS != rc) {
        goto done;
    }
    rc = PMIX_ERR_BAD_PARAM;
    PMIX_PTL_GET_U8(bt);
    pnd->buffer_type = bt;
    rc = offer_list(&mg, &cnt, &gdss);
    if (PMIX_SUCCESS != rc) {
        goto done;
    }
    if (0 != cnt) {
        rc = PMIX_ERR_BAD_PARAM;
        goto done;
    }

    rc = choose(pnd, psecs, bfrops, gdss);
    if (PMIX_SUCCESS == rc) {
        rc = send_choice(pnd);
    }
    goto done;

error:
    rc = PMIX_ERR_BAD_PARAM;
done:
    PMIx_Argv_free(psecs);
    PMIx_Argv_free(bfrops);
    PMIx_Argv_free(gdss);
    return rc;
}

/* A local-socket peer's second message: the credential, and the info,
 * packed in the chosen wire format */
static pmix_status_t read_credential(pmix_pending_connection_t *pnd, char *msg, size_t len)
{
    char *mg = msg;
    size_t cnt = len;

    PMIX_PTL_GET_U32(pnd->len);
    if (PMIX_TAINT_UINT_LIMIT < pnd->len) {
        goto error;
    }
    PMIX_PTL_GET_BLOB(pnd->cred, pnd->len);
    if (0 < cnt) {
        pnd->bloblen = cnt;
        PMIX_PTL_GET_BLOB(pnd->blob, pnd->bloblen);
    }
    return PMIX_SUCCESS;

error:
    return PMIX_ERR_BAD_PARAM;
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
#define PMIX_PTL_LEGACY_PAD_ONLY(pnd) ((pnd)->bloblen < 8)

void pmix_ptl_base_connection_handler(int sd, short args, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;
    pmix_status_t rc, vrc;
    char *msg = NULL, *mg;
    size_t cnt;
    uint8_t major, minor, release;

    /* acquire the object */
    PMIX_ACQUIRE_OBJECT(pnd);

    // must use sd, args to avoid -Werror
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(8, pmix_ptl_base_framework.framework_output,
                        "ptl:base:connection_handler: readable connection: %d", pnd->sd);

    /* collect what has arrived of the connect-ack */
    rc = read_connect_ack(pnd);
    if (PMIX_ERR_WOULD_BLOCK == rc) {
        /* the rest of it has not arrived - pnd holds what has, so wait for
         * the socket to become readable again. The listener's timer, if
         * the timeout is enabled, is still running */
        PMIX_POST_OBJECT(pnd);
        if (0 != pmix_event_add(&pnd->ev, NULL)) {
            PMIX_ERROR_LOG(PMIX_ERROR);
            pmix_ptl_base_drop_pending_connection(pnd, PMIX_ERROR);
        }
        return;
    }
    if (PMIX_ERR_OUT_OF_RESOURCE == rc) {
        /* its payload cannot grow within ptl_base_max_pending_bytes: it is
         * dropped as a connection beyond the pending-connection cap is */
        pmix_ptl_base_drop_pending_connection(pnd, PMIX_ERR_OUT_OF_RESOURCE);
        return;
    }
    if (PMIX_SUCCESS == rc && local_peer(pnd) && !pnd->offered) {
        /* a local-socket peer's offer: answer it with the server's choice,
         * and wait - under the same deadline - for its credential */
        msg = pnd->msg;
        pnd->msg = NULL;
        cnt = pnd->hdr.nbytes;
        ((pmix_ptl_pending_owner_t *) pnd->owner)->bytes -= pnd->msg_size;
        pmix_ptl_base_uncount_payload(pnd);
        pnd->msg_recvd = 0;
        pnd->hdr_recvd = 0;
        memset(&pnd->hdr, 0, sizeof(pnd->hdr));
        rc = answer_offer(pnd, msg, cnt);
        pmix_ptl_base_wipe(msg, cnt);
        free(msg);
        msg = NULL;
        if (PMIX_SUCCESS != rc) {
            pmix_ptl_base_drop_pending_connection(pnd, rc);
            return;
        }
        pnd->offered = true;
        /* the list is in order of arrival, and the oldest entry is the
         * one dropped at the pending-connection cap: a peer whose offer
         * was just answered arrives again now, as it builds its
         * credential */
        pmix_list_remove_item(&pmix_ptl_base.pending_connections, &pnd->super);
        pmix_list_append(&pmix_ptl_base.pending_connections, &pnd->super);
        PMIX_POST_OBJECT(pnd);
        if (0 != pmix_event_add(&pnd->ev, NULL)) {
            PMIX_ERROR_LOG(PMIX_ERROR);
            pmix_ptl_base_drop_pending_connection(pnd, PMIX_ERROR);
        }
        return;
    }
    /* complete or failed, it is no longer waiting on its socket */
    pmix_ptl_base_remove_pending(pnd);
    if (pnd->timer_active) {
        pmix_event_evtimer_del(&pnd->timer);
        pnd->timer_active = false;
    }
    if (PMIX_SUCCESS != rc) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler unable to complete recv of connect-ack "
                            "on socket %d: %s",
                            pnd->sd, PMIx_Error_string(rc));
        if (PMIX_ERR_UNREACH == rc) {
            /* the peer closed the connection - nobody to tell */
            PMIX_RELEASE(pnd);
        } else {
            /* a connect-ack too large to accept, or one we could not make
             * room for */
            refuse(pnd, rc);
        }
        return;
    }
    /* the payload is ours from here, and no longer a pending
     * connection's */
    msg = pnd->msg;
    pnd->msg = NULL;
    pmix_ptl_base_uncount_payload(pnd);

    /* The replies to this connect-ack are a few words written into a
     * socket nothing else has written to, so they are written as blocking
     * sends. Nothing below reads from the socket */
    pmix_ptl_base_set_blocking(pnd->sd);

    cnt = pnd->hdr.nbytes;
    mg = msg;

    if (local_peer(pnd)) {
        /* the credential that follows a local-socket peer's offer */
        rc = read_credential(pnd, msg, cnt);
        pmix_ptl_base_wipe(msg, pnd->hdr.nbytes);
        free(msg);
        msg = NULL;
        if (PMIX_SUCCESS != rc) {
            goto error;
        }
        goto dispatch;
    }

    /* a field that is missing or malformed is refused as such */
    rc = PMIX_ERR_BAD_PARAM;
    /* extract the name of the sec module they used */
    PMIX_PTL_GET_STRING(pnd->psec);

    /* extract any credential so we can validate this connection
     * before doing anything else */
    PMIX_PTL_GET_U32(pnd->len);
    if (PMIX_TAINT_UINT_LIMIT < pnd->len) {    // a credential is no longer than this
        rc = PMIX_ERR_BAD_PARAM;
        goto error;
    }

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
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto error;
    }

    /* extract their VERSION */
    PMIX_PTL_GET_STRING(pnd->version);
    vrc = pmix_ptl_base_parse_version(pnd->version, &major, &minor, &release);
    PMIX_SET_PROC_MAJOR(&pnd->proc_type, major);
    PMIX_SET_PROC_MINOR(&pnd->proc_type, minor);
    PMIX_SET_PROC_RELEASE(&pnd->proc_type, release);

    /* no release is numbered 0, and none has a component past 254 - this
     * is not a version at all */
    if (PMIX_SUCCESS != vrc || 0 == major) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: connect-ack version \"%s\" is "
                            "not a PMIx version",
                            (NULL == pnd->version) ? "(none)" : pnd->version);
        rc = PMIX_ERR_BAD_PARAM;
        goto error;
    }

    /* The oldest peer we serve is v2.1. A v1.x peer cannot reach us at all
     * (it speaks only the usock transport, which is gone), and a v2.0
     * peer's handshake ends here, without the wire format, buffer type or
     * datastore that everything below needs - its buffer type in
     * particular cannot be inferred, so its very first message is
     * misread. Say so rather than fail on its traffic. */
    if (1 == major || (2 == major && 0 == minor)) {
        pmix_show_help("help-ptl-base.txt", "unsupported-client-version", true,
                       pnd->version);
        /* It cannot name the code, but it will fail instead of carrying
         * on as though no server were there */
        rc = PMIX_ERR_OUTDATED;
        goto error;
    }

    /* A client or tool of an earlier release is taken only when this
     * server takes them */
    if (PMIX_PTL_LOCAL_MAJOR > major && !pmix_ptl_base.legacy_clients) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: refusing a peer of release %s - "
                            "this server takes no clients or tools of earlier releases",
                            pnd->version);
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto error;
    }
    /* and only over TCP: no earlier release has the local transport */
    if (PMIX_PTL_LOCAL_MAJOR > major && local_peer(pnd)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: refusing a peer of release %s on "
                            "the local socket, which no earlier release uses",
                            pnd->version);
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto error;
    }
    /* ...while a peer of this release uses the local socket, where the
     * kernel names it. The TCP listener exists only to take peers of
     * earlier releases, and takes them on their claim where it cannot
     * name them - so a peer of this release is not taken there. It is
     * told why, so it can say which address to use instead */
    if (PMIX_PTL_LOCAL_MAJOR <= major && !local_peer(pnd)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base:connection_handler: refusing a peer of release %s on "
                            "TCP - a peer of this release uses the local socket",
                            pnd->version);
        rc = PMIX_ERR_LOCAL_URI_REQUIRED;
        goto error;
    }

    rc = check_named(pnd);
    if (PMIX_SUCCESS != rc) {
        goto error;
    }
    rc = PMIX_ERR_BAD_PARAM;

    /* extract the name of the bfrops module they used */
    PMIX_PTL_GET_STRING(pnd->bfrops);

    /* extract the type of buffer they used - one of the two, as on the
     * local socket: the first peer of a namespace sets the namespace's */
    PMIX_PTL_GET_U8(pnd->buffer_type);
    if (PMIX_BFROP_BUFFER_NON_DESC != pnd->buffer_type &&
        PMIX_BFROP_BUFFER_FULLY_DESC != pnd->buffer_type) {
        goto error;
    }

    /* extract the name of the gds module they used */
    PMIX_PTL_GET_STRING(pnd->gds);

    /* keep the trailing info until the peer is validated - it is read
     * with the wire format the peer named */
    if (0 < cnt) {
        pnd->bloblen = cnt;
        PMIX_PTL_GET_BLOB(pnd->blob, pnd->bloblen);
    }
    /* the info it holds may carry a connection token */
    pmix_ptl_base_wipe(msg, pnd->hdr.nbytes);
    free(msg);
    msg = NULL;

dispatch:
    if (PMIX_SIMPLE_CLIENT == pnd->flag || PMIX_SINGLETON_CLIENT == pnd->flag) {
        accept_client(pnd);
    } else {
        accept_tool(pnd);
    }
    return;

error:
    if (NULL != msg) {
        pmix_ptl_base_wipe(msg, pnd->hdr.nbytes);
        free(msg);
    }
    refuse(pnd, rc);
}

/* What a client's connect-ack info says: its pid and real ids, as its
 * PMIx library sent them, recorded only once the connection is accepted.
 * A uid or gid in it is ignored - the identity is the one the security
 * module settles, and nothing a peer states can add to that */
static pmix_status_t read_client_info(pmix_pending_connection_t *pnd)
{
    pmix_bfrops_module_t *bfrops = (pmix_bfrops_module_t *) pnd->bfropsmod;
    pmix_buffer_t buf;
    pmix_info_t *iblob = NULL;
    size_t nblob = 0, n;
    int32_t i32;
    pmix_status_t rc;

    if (NULL == pnd->blob || PMIX_PTL_LEGACY_PAD_ONLY(pnd)) {
        return PMIX_SUCCESS;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_LOAD_BUFFER_NON_DESTRUCT(pmix_globals.mypeer, &buf, pnd->blob, pnd->bloblen);
    buf.type = pnd->buffer_type;
    i32 = 1;
    rc = bfrops->unpack(&buf, &nblob, &i32, PMIX_SIZE);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        /* too short to hold even the count - see PMIX_PTL_LEGACY_PAD */
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* the blob must still hold nblob packed pmix_info_t. This mirrors the
     * check on the tool path */
    if (!pmix_bfrop_count_fits(&buf, nblob, PMIX_INFO)) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 == nblob) {
        return PMIX_SUCCESS;
    }
    PMIX_INFO_CREATE(iblob, nblob);
    if (NULL == iblob) {
        return PMIX_ERR_NOMEM;
    }
    i32 = (int32_t) nblob;
    rc = bfrops->unpack(&buf, iblob, &i32, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        pmix_ptl_base_wipe_token_info(iblob, nblob);
        PMIX_INFO_FREE(iblob, nblob);
        return rc;
    }
    /* a value of another type than its key's is ignored */
    for (n = 0; n < nblob; n++) {
        if (PMIx_Check_key(iblob[n].key, PMIX_PROC_PID)) {
            if (PMIX_PID == iblob[n].value.type) {
                pnd->pid = iblob[n].value.data.pid;
            }
        } else if (PMIx_Check_key(iblob[n].key, PMIX_REALUID)) {
            if (PMIX_UINT32 == iblob[n].value.type) {
                pnd->realuid = iblob[n].value.data.uint32;
                pnd->realuid_given = true;
            }
        } else if (PMIx_Check_key(iblob[n].key, PMIX_REALGID)) {
            if (PMIX_UINT32 == iblob[n].value.type) {
                pnd->realgid = iblob[n].value.data.uint32;
                pnd->realgid_given = true;
            }
        } else if (PMIx_Check_key(iblob[n].key, PMIX_PTL_TOKEN_KEY) && NULL == pnd->token &&
                   PMIX_STRING == iblob[n].value.type && NULL != iblob[n].value.data.string) {
            pnd->token = strdup(iblob[n].value.data.string);
        }
    }
    pmix_ptl_base_wipe_token_info(iblob, nblob);
    PMIX_INFO_FREE(iblob, nblob);
    return rc;
}

/* A client: a process the host registered, before it started, under the
 * namespace and rank it names.
 *
 * A client naming a namespace or rank that takes no client is refused
 * here, before its credential and token are checked - there is no
 * registration to check them against. It is answered
 * PMIX_ERR_INVALID_CRED, as a registered rank with a credential or token
 * that does not match it is. The modules it names are checked first, and
 * the namespace's wire format once the client has been validated */
static void accept_client(pmix_pending_connection_t *pnd)
{
    pmix_namespace_t *nptr;
    pmix_rank_info_t *info;
    pmix_info_t ginfo;

    /* the modules it asked for - a local-socket peer has them from the
     * server's choice */
    if (!pnd->offered) {
        pnd->psecmod = pmix_psec_base_assign_module(pnd->psec);
        pnd->bfropsmod = pmix_bfrops_base_assign_module(pnd->bfrops);
        if (NULL != pnd->gds) {
            PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, pnd->gds, PMIX_STRING);
            pnd->gdsmod = pmix_gds_base_assign_module_for(&ginfo, 1, on_local_socket(pnd));
            PMIX_INFO_DESTRUCT(&ginfo);
        } else {
            pnd->gdsmod = pmix_gds_base_assign_module_for(NULL, 0, on_local_socket(pnd));
        }
    }
    if (NULL == pnd->psecmod || NULL == pnd->bfropsmod || NULL == pnd->gdsmod) {
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    if (!wire_format_predates(pnd)) {
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }
#endif

    nptr = find_nspace(pnd->proc.nspace);
    if (NULL == nptr) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing client %s:%u - no such namespace is registered",
                            pnd->proc.nspace, pnd->proc.rank);
        refuse(pnd, PMIX_ERR_INVALID_CRED);
        return;
    }
    /* a namespace whose clients alone were registered (the host has not
     * yet called PMIx_server_register_nspace for it) takes no client */
    if (SIZE_MAX == nptr->nlocalprocs && !nptr->self_started) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing client %s:%u - its namespace is not registered",
                            pnd->proc.nspace, pnd->proc.rank);
        refuse(pnd, PMIX_ERR_INVALID_CRED);
        return;
    }
    info = find_rank(nptr, pnd->proc.rank);
    /* only a rank registered before its process started takes a client -
     * never one a self-started tool's connection made, nor any rank of a
     * self-started tool's namespace */
    if (NULL == info || !info->host_registered || nptr->self_started) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing client %s:%u - %s", pnd->proc.nspace, pnd->proc.rank,
                            (NULL == info) ? "no such rank is registered"
                                           : "the rank belongs to a self-started tool");
        refuse(pnd, PMIX_ERR_INVALID_CRED);
        return;
    }
    /* on the local socket the kernel's uid and gid for the peer must be
     * the rank's, whichever security module then validates it */
    if (local_peer(pnd) && (pnd->uid != info->uid || pnd->gid != info->gid)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing client %s:%u - it is uid %lu gid %lu, the rank is "
                            "registered as uid %lu gid %lu",
                            pnd->proc.nspace, pnd->proc.rank, (unsigned long) pnd->uid,
                            (unsigned long) pnd->gid, (unsigned long) info->uid,
                            (unsigned long) info->gid);
        refuse(pnd, PMIX_ERR_INVALID_CRED);
        return;
    }
    /* every client of a namespace uses its datastore: one that named its
     * modules is given the namespace's if it named that one too. choose()
     * has done this for one that offered them, but the namespace may have
     * switched datastore since, so that one is checked against what it
     * offered, not what it was sent. One sent shmem3 and given hash finds
     * no segment in its job data and reports hash, which then agrees */
    if (NULL != nptr->compat.gds && pnd->gdsmod != nptr->compat.gds) {
        const char *list = (NULL != pnd->gds_offered) ? pnd->gds_offered : pnd->gds;
        char **named = (NULL == list) ? NULL : PMIx_Argv_split(list, ',');

        if (nptr->compat.gds->local_only && !on_local_socket(pnd)) {
            PMIx_Argv_free(named);
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing client %s:%u - it is not on the local socket, "
                                "which its namespace's datastore %s needs",
                                pnd->proc.nspace, pnd->proc.rank, nptr->compat.gds->name);
            refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
            return;
        }
        if (!offered(named, nptr->compat.gds->name)) {
            PMIx_Argv_free(named);
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing client %s:%u - it does not have its namespace's "
                                "datastore %s", pnd->proc.nspace, pnd->proc.rank,
                                nptr->compat.gds->name);
            refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
            return;
        }
        PMIx_Argv_free(named);
        pnd->gdsmod = nptr->compat.gds;
    }
    PMIX_RETAIN(nptr);
    pnd->nptr = nptr;
    PMIX_RETAIN(info);
    pnd->rinfo = info;

    /* The rank's entry is the identity the client must have, whoever made
     * it - the host, or this server for a singleton that started it - so
     * it is validated as a registration, on a copy: a module settling an
     * identity must never rewrite the entry itself */
    pnd->peer = scratch_peer(pnd, nptr->nspace, info->pname.rank, info->uid, info->gid, true);
    if (NULL == pnd->peer) {
        refuse(pnd, PMIX_ERR_NOMEM);
        return;
    }
    identify(pnd, client_settled);
}

/* Whether a rank already has a live connection, or one waiting on the
 * host's answer. A finalized connection is a tombstone the rank left
 * behind, and one whose socket has closed is a connection that was lost -
 * a process may connect again after either.
 *
 * A socket can have closed before its receive handler has run to see it:
 * the close is read on the progress thread and a new connection arrives
 * on it too, perhaps first, so a rank whose process died can connect again
 * - a process the host started again, say - before the server has seen
 * the first one go. Such a connection is handled as lost here, first, so
 * the new one is not refused as a second connection for the rank */
static bool rank_connected(pmix_rank_info_t *info)
{
    pmix_peer_t *pr;
    int n;

    if (0 < info->connecting) {
        return true;
    }
    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL != pr && pr->info == info && !pr->finalized && 0 <= pr->sd) {
            if (pmix_ptl_base_reap_if_closed(pr)) {
                continue;
            }
            return true;
        }
    }
    return false;
}

/* The host answers a connection up-call exactly once: either an error
 * from the up-call, or PMIX_SUCCESS and then the callback. A host that
 * gets this wrong must not cost the server its memory, so the two cases
 * that can be caught are: a second call of the callback, ignored while
 * the connection is still waiting for the first to be acted on; and a
 * callback followed by an error return, which is then the answer. A
 * callback that comes after the connection was refused cannot be told
 * from any other use of freed memory - see pmix_server_module_t(5). */
static bool first_answer(pmix_pending_connection_t *pnd)
{
    if (atomic_exchange(&pnd->answered, true)) {
        pmix_output(0, "PMIX ERROR: the host answered a connection request on socket %d "
                       "more than once - ignoring all but the first answer",
                    pnd->sd);
        return false;
    }
    return true;
}

/* The host's answer, on whatever thread it gave it, for the progress thread
 * to act on in `handler` - or, for a server finalized since it asked, for
 * nobody. `proc` is the name it gives a tool */
static void take_answer(host_request_t *req, pmix_status_t status, const pmix_proc_t *proc,
                        void (*handler)(int sd, short args, void *cbdata))
{
    pmix_pending_connection_t *pnd;

    pthread_mutex_lock(&host_requests_lock);
    pnd = req->pnd;
    if (NULL == pnd) {
        pthread_mutex_unlock(&host_requests_lock);
        free(req);
        return;
    }
    if (first_answer(pnd)) {
        pnd->status = status;
        if (NULL != proc) {
            PMIX_LOAD_PROCID(&pnd->assigned, proc->nspace, proc->rank);
        }
        req->posted = true;
        PMIX_THREADSHIFT(pnd, handler);
    }
    pthread_mutex_unlock(&host_requests_lock);
}

/* What the up-call returned. The host answers through the callback when it
 * returns PMIX_SUCCESS (or, for a client, PMIX_OPERATION_SUCCEEDED with no
 * callback). Returns true if the caller is to act on `rc` itself */
static bool upcall_returned(pmix_pending_connection_t *pnd, pmix_status_t rc)
{
    if (PMIX_SUCCESS == rc) {
        return false;
    }
    if (pmix_atomic_check_bool(&pnd->answered)) {
        /* it answered through the callback as well - that answer is
         * queued, and acts on this one */
        pmix_output(0, "PMIX ERROR: the host both called back and returned %s for a "
                       "connection request on socket %d",
                    PMIx_Error_string(rc), pnd->sd);
        pnd->upcall_rc = (PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc;
        return false;
    }
    return true;
}

/* the host's answer for a client, on whatever thread it gave it */
static void client_host_cbfunc(pmix_status_t status, void *cbdata)
{
    take_answer((host_request_t *) cbdata, status, NULL, client_answered);
}

/* The client is who its registration says. Ask the host */
static void client_settled(pmix_pending_connection_t *pnd, void *none, pmix_status_t status)
{
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(none);

    if (PMIX_SUCCESS != status) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "validation of client connection failed");
        refuse(pnd, status);
        return;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "client connection validated");

    /* what its info says - read only now that it is who it says */
    rc = read_client_info(pnd);
    if (PMIX_SUCCESS != rc) {
        refuse(pnd, rc);
        return;
    }

    /* The process's pid, as the kernel reports it for this socket, is the
     * one this host can act on - it is in our pid namespace - and the
     * only one used: a client whose kernel gives none has none. Over TCP,
     * where only a client of an earlier release connects, the kernel is
     * asked which process holds the connection, and the rank's token is
     * looked for in that process's environment */
    if (local_peer(pnd)) {
        pnd->pid = kernel_pid(pnd);
        pnd->pid_from_kernel = (0 < pnd->pid);
    } else {
#if PMIX_ENABLE_LEGACY_CLIENTS
        /* it had its place among those waiting for the search thread as
         * its owner was looked up, and keeps it - see identify() */
        legacy_search(pnd, true, true, client_identified, NULL);
        return;
#else
        pnd->pid = 0;
#endif
    }
    client_identified(pnd, NULL, PMIX_SUCCESS);
}

/* The client's process is known - or there is none to know */
static void client_identified(pmix_pending_connection_t *pnd, void *none, pmix_status_t status)
{
    pmix_rank_info_t *info = (pmix_rank_info_t *) pnd->rinfo;
    pmix_peer_t *peer = (pmix_peer_t *) pnd->peer;
    pmix_proc_t proc;
    void *ilist;
    pmix_data_array_t darray;
    int tmo;
    bool kernel_id;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(none);

    if (PMIX_SUCCESS != status) {
        refuse(pnd, status);
        return;
    }

    /* A process its host prepared with PMIx_server_setup_fork was given a
     * token for its rank, which a client of this release presents - an
     * earlier release has none to present, and legacy_identity() read it
     * from its process's environment above. Once a client connection has
     * been accepted with it, the token is taken from a client only from
     * that connection's process. Only the kernel's pid is compared: on the
     * local socket where the kernel reports none, the token alone is
     * checked */
    if (PMIX_PTL_LOCAL_MAJOR <= pnd->proc_type.major) {
        rc = pmix_ptl_base_check_token_from(info->pname.nspace, info->pname.rank, pnd->token,
                                            local_peer(pnd) ? pnd->pid : 0);
        if (PMIX_SUCCESS != rc) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing %s:%u - it did not present its rank's token, or "
                                "presented it from another pid",
                                info->pname.nspace, info->pname.rank);
            refuse(pnd, rc);
            return;
        }
        pnd->token_checked = true;
    }
    /* A token not yet bound is bound to the start of the client's
     * process too, which the search read as it found the pid - only for a
     * client of an earlier release, which keeps the token in its
     * environment for as long as it runs: one of this release takes it
     * out as it initializes, and its token is bound to the pid alone */
    if (local_peer(pnd) || !pnd->token_checked || !pnd->pid_from_kernel ||
        0 != pmix_ptl_base_token_pid(info->pname.nspace, info->pname.rank)) {
        pnd->pid_start_known = false;
    }

    /* its namespace's wire format, if a peer of it has set one */
    if (!wire_format_fits(pnd, (pmix_namespace_t *) pnd->nptr)) {
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }

    /* A rank has one connection at a time. A second one - from a process
     * the client forked, or the program it exec'd, say - is refused, and
     * the host is not asked about it */
    if (rank_connected(info)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing a second connection for %s:%u",
                            info->pname.nspace, info->pname.rank);
        refuse(pnd, PMIX_ERR_EXISTS);
        return;
    }

    /* The host has what is left of the time the client waits for its
     * answer. A client with none left is not worth asking about */
    if (0 > (tmo = host_timeout(pnd))) {
        refuse(pnd, PMIX_ERR_TIMEOUT);
        return;
    }
    pnd->host_tmo = tmo;

    kernel_id = local_peer(pnd);
    ilist = PMIx_Info_list_start();
    if (0 < pnd->pid) {
        PMIx_Info_list_add(ilist, PMIX_PROC_PID, &pnd->pid, PMIX_PID);
        /* and as every up-call made for a requester carries it */
        if (pnd->pid_from_kernel) {
            PMIx_Info_list_add(ilist, PMIX_REQUESTOR_PID, &pnd->pid, PMIX_PID);
        }
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    /* a client of an earlier release is named as one, so the host can tell
     * it apart: it was identified by its pid and environment, not by a
     * token it presented */
    if (PMIX_PTL_LOCAL_MAJOR > pnd->proc_type.major) {
        PMIx_Info_list_add(ilist, PMIX_VERSION_INFO, pnd->version, PMIX_STRING);
    }
#endif
    PMIx_Info_list_add(ilist, PMIX_USERID, &peer->info->uid, PMIX_UINT32);
    PMIx_Info_list_add(ilist, PMIX_GRPID, &peer->info->gid, PMIX_UINT32);
    /* whether the kernel gave them, for a socket of this host's */
    PMIx_Info_list_add(ilist, PMIX_IDENTITY_FROM_KERNEL, &kernel_id, PMIX_BOOL);
    /* the security module that settled them */
    PMIx_Info_list_add(ilist, PMIX_CRED_TYPE, ((pmix_psec_module_t *) pnd->psecmod)->name,
                       PMIX_STRING);
    if (pnd->realuid_given) {
        PMIx_Info_list_add(ilist, PMIX_REALUID, &pnd->realuid, PMIX_UINT32);
    }
    if (pnd->realgid_given) {
        PMIx_Info_list_add(ilist, PMIX_REALGID, &pnd->realgid, PMIX_UINT32);
    }
    /* the time the host is asked to answer in */
    if (0 < tmo) {
        PMIx_Info_list_add(ilist, PMIX_TIMEOUT, &tmo, PMIX_INT);
    }
    rc = PMIx_Info_list_convert(ilist, &darray);
    PMIx_Info_list_release(ilist);
    if (PMIX_SUCCESS != rc) {
        /* the conversion creates its array before filling it */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        refuse(pnd, rc);
        return;
    }
    pnd->info = (pmix_info_t *) darray.array;
    pnd->ninfo = darray.size;

    /* let the host server know that this client has connected. Until it
     * answers, this connection holds the rank: another arriving meanwhile
     * is refused */
    ++info->connecting;
    pnd->connecting = true;
    PMIX_LOAD_PROCID(&proc, info->pname.nspace, info->pname.rank);
    if (NULL != pmix_host_server.client_connected2 || NULL != pmix_host_server.client_connected) {
        rc = add_host_request(pnd);
        if (PMIX_SUCCESS != rc) {
            refuse(pnd, rc);
            return;
        }
        await_host(pnd);
    }
    if (NULL != pmix_host_server.client_connected2) {
        rc = pmix_host_server.client_connected2(&proc, info->server_object, pnd->info,
                                                pnd->ninfo, client_host_cbfunc, pnd->host_req);
    } else if (NULL != pmix_host_server.client_connected) {
        rc = pmix_host_server.client_connected(&proc, info->server_object, client_host_cbfunc,
                                               pnd->host_req);
    } else {
        /* if neither is provided, then we simply assume the host is ready */
        rc = PMIX_OPERATION_SUCCEEDED;
    }
    if (!upcall_returned(pnd, rc)) {
        /* the host answers through the callback */
        return;
    }
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        pmix_atomic_set_bool(&pnd->answered);
        pnd->status = PMIX_SUCCESS;
        client_answered(0, 0, pnd);
        return;
    }
    refuse(pnd, rc);
}

/* The host has answered */
static void client_answered(int sd, short args, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;
    pmix_namespace_t *nptr = (pmix_namespace_t *) pnd->nptr;
    pmix_rank_info_t *info = (pmix_rank_info_t *) pnd->rinfo;
    pmix_peer_t *peer = (pmix_peer_t *) pnd->peer;
    pmix_proc_t id;
    uint32_t u32;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(pnd);
    host_answered(pnd);
    PMIX_LOAD_PROCID(&id, info->pname.nspace, info->pname.rank);

    if (pnd->abandoned) {
        /* the client was refused when the host took too long - its rank
         * is free again once this is released */
        late_answer(pnd, &id);
        return;
    }
    /* the connection holds the rank until it is accepted, or until the
     * host has been told it was not */
    if (PMIX_SUCCESS != pnd->upcall_rc) {
        refuse(pnd, pnd->upcall_rc);
        return;
    }
    if (PMIX_SUCCESS != pnd->status) {
        refuse(pnd, pnd->status);
        return;
    }
    /* The host has accepted the client. From here, a client that cannot
     * be connected after all is one the host is told of */

    /* The host may have deregistered the client, or the job, while it
     * decided - and another client of the job may have connected
     * meanwhile and fixed its wire format */
    if (!nspace_listed(nptr) || info != find_rank(nptr, info->pname.rank)) {
        refuse_accepted(pnd, &id, PMIX_ERR_NOT_FOUND);
        return;
    }
    if (!wire_format_fits(pnd, nptr)) {
        refuse_accepted(pnd, &id, PMIX_ERR_NOT_SUPPORTED);
        return;
    }

    /* The connection is accepted. Take its place in the clients array
     * first, so that the index we are about to send is the one it has */
    reclaim_tombstone(info);
    peer->index = pmix_pointer_array_add(&pmix_server_globals.clients, peer);
    if (0 > peer->index) {
        refuse_accepted(pnd, &id, PMIX_ERR_NOMEM);
        return;
    }
    /* tell the client all is good, and send its array index */
    u32 = htonl((uint32_t) PMIX_SUCCESS);
    if (PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t)) ||
        (u32 = htonl((uint32_t) peer->index),
         PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t)))) {
        /* the client has gone */
        pmix_pointer_array_set_item(&pmix_server_globals.clients, peer->index, NULL);
        peer->index = -1;
        release_not_connected(pnd, &id);
        return;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "connect-ack from client completed");

    /* It is connected: the rank is held by its connection from here */
    if (pnd->connecting) {
        pnd->connecting = false;
        if (0 < info->connecting) {
            --info->connecting;
        }
    }

    /* now everything else the connection changes */
    if (0 == nptr->version.major) {
        nptr->version.major = pnd->proc_type.major;
        nptr->version.minor = pnd->proc_type.minor;
        nptr->version.release = pnd->proc_type.release;
    }
    /* a peer can connect on multiple sockets since it can fork/exec a
     * child that also calls PMIx_Init. Assign the upper half of the tag
     * space for sendrecvs */
    peer->dyn_tags_start = PMIX_PTL_TAG_DYNAMIC + (UINT32_MAX - PMIX_PTL_TAG_DYNAMIC) / 2 + 1;
    peer->dyn_tags_end = UINT32_MAX;
    peer->dyn_tags_current = peer->dyn_tags_start;
    /* the peer takes the references the connection held, on the real
     * namespace and rank entry in place of the scratch identity it was
     * validated with */
    peer->nptr = nptr;
    pnd->nptr = NULL;
    PMIX_RELEASE(peer->info);
    peer->info = info;
    pnd->rinfo = NULL;
    adopt_modules(pnd, nptr);
    info->pid = pnd->pid;
    info->pid_from_kernel = pnd->pid_from_kernel;
    /* the first client connection accepted with the rank's token binds the
     * token to its pid, when the kernel named it - over the local socket,
     * or found for a client of an earlier release. A tool's connection
     * never does */
    if (pnd->token_checked && pnd->pid_from_kernel) {
        pmix_ptl_base_bind_token(info->pname.nspace, info->pname.rank, pnd->token, pnd->pid,
                                 pnd->pid_start_known ? &pnd->pid_start : NULL);
    }
    if (pnd->realuid_given) {
        info->realuid = pnd->realuid;
    }
    if (pnd->realgid_given) {
        info->realgid = pnd->realgid;
    }
    info->proc_cnt++; /* increase number of processes on this rank */
    info->peerid = peer->index;
    /* a rank whose connection was lost without a finalize - a process the
     * host has started again on it - is back, and its job's collectives wait
     * for it again */
    pmix_server_rank_returned(nptr, info);

    activate(pnd, peer);
}

/* A tool, launcher or scheduler: a process that may or may not have been
 * registered, and may or may not bring an identity. Its credential is
 * checked first, against the uid and gid it claimed - and a module that
 * establishes the identity some other way (the owner of its socket)
 * replaces the claim with what it found */
static void accept_tool(pmix_pending_connection_t *pnd)
{
    pmix_psec_module_t *psec;

    /* A server takes tools only when its host said it would serve them,
     * with PMIX_SERVER_TOOL_SUPPORT - however the tool came by the
     * server's address */
    if (!pmix_ptl_base.tool_support) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing a tool - this server does not support tools");
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }

    if (pnd->offered) {
        /* a local-socket peer has its modules from the server's choice */
        goto chosen;
    }
    psec = pmix_psec_base_assign_module(pnd->psec);
    if (NULL == psec) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "tool asked for security module \"%s\", which is not available",
                            (NULL == pnd->psec) ? "(none)" : pnd->psec);
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }
    pnd->psecmod = psec;
    pnd->bfropsmod = pmix_bfrops_base_assign_module(pnd->bfrops);
    if (NULL == pnd->bfropsmod) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "tool asked for wire format \"%s\", which is not available",
                            (NULL == pnd->bfrops) ? "(none)" : pnd->bfrops);
        refuse(pnd, PMIX_ERR_NOT_AVAILABLE);
        return;
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    if (!wire_format_predates(pnd)) {
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }
#endif
chosen:
    pnd->peer = scratch_peer(pnd, pnd->proc.nspace, pnd->proc.rank, pnd->uid, pnd->gid, false);
    if (NULL == pnd->peer) {
        refuse(pnd, PMIX_ERR_NOMEM);
        return;
    }
    identify(pnd, tool_settled);
}

static bool nspace_is_users(pmix_namespace_t *nptr, uid_t uid, gid_t gid);

/* Whether a namespace is this uid and gid's: its owner - our own identity
 * where no owner was named - and every process in it */
static bool nspace_is_tools(pmix_namespace_t *nptr, uid_t uid, gid_t gid)
{
    uid_t ouid;
    gid_t ogid;

    if (PMIX_OWNER_UNKNOWN == nptr->access.source) {
        ouid = geteuid();
        ogid = getegid();
    } else {
        ouid = nptr->access.uid;
        ogid = nptr->access.gid;
    }
    return ouid == uid && ogid == gid && nspace_is_users(nptr, uid, gid);
}

/* Where a tool belongs: the namespace and rank entry it will join, when
 * either already exists, or ones built for it - which are not listed
 * until the connection is accepted. Returns the reason for a refusal */
/* A namespace of a self-started tool's own, named `name` (NULL until the
 * host names the tool): it belongs to the user the tool connected as, and
 * holds self-started tools only */
static pmix_namespace_t *new_tool_nspace(pmix_pending_connection_t *pnd, const char *name)
{
    pmix_namespace_t *nptr = PMIX_NEW(pmix_namespace_t);

    if (NULL == nptr) {
        return NULL;
    }
    if (NULL != name && NULL == (nptr->nspace = strdup(name))) {
        PMIX_RELEASE(nptr);
        return NULL;
    }
    pmix_server_access_set_owner(nptr, pnd->uid, pnd->gid, PMIX_OWNER_REGISTERED);
    nptr->self_started = true;
    nptr->version.major = pnd->proc_type.major;
    nptr->version.minor = pnd->proc_type.minor;
    nptr->version.release = pnd->proc_type.release;
    return nptr;
}

static pmix_status_t place_tool(pmix_pending_connection_t *pnd)
{
    pmix_namespace_t *nptr = NULL;
    pmix_rank_info_t *info;

    if (!host_names_tool(pnd)) {
        nptr = find_nspace(pnd->proc.nspace);
    }

    if (PMIX_TOOL_CLIENT == pnd->flag || PMIX_LAUNCHER_CLIENT == pnd->flag) {
        /* A tool-client - a tool the host, or this server, started - was
         * registered before it started, as every client is: its namespace
         * and rank are already here, and it has to be the identity they
         * were registered with. Nothing is built for one that was not, as
         * nothing is for a client: its registration lasts until the host
         * deregisters it, so a tool-client that finalizes and comes back
         * finds its rank still there */
        if (NULL == nptr || nptr->self_started) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing tool-client %s:%u - %s", pnd->proc.nspace,
                                pnd->proc.rank,
                                (NULL == nptr) ? "its namespace is not registered"
                                               : "the namespace belongs to a self-started tool");
            return (NULL == nptr) ? PMIX_ERR_NOT_FOUND : PMIX_ERR_NOT_SUPPORTED;
        }
        info = find_rank(nptr, pnd->proc.rank);
        if (NULL == info || !info->host_registered) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing tool-client %s:%u - its rank is not registered",
                                pnd->proc.nspace, pnd->proc.rank);
            return PMIX_ERR_NOT_FOUND;
        }
        /* it must be the identity its rank was registered with */
        if (info->uid != pnd->uid || info->gid != pnd->gid) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "tool %s:%u is uid %lu gid %lu - its rank is uid %lu gid %lu",
                                pnd->proc.nspace, pnd->proc.rank, (unsigned long) pnd->uid,
                                (unsigned long) pnd->gid, (unsigned long) info->uid,
                                (unsigned long) info->gid);
            return PMIX_ERR_INVALID_CRED;
        }
        PMIX_RETAIN(nptr);
        pnd->nptr = nptr;
        PMIX_RETAIN(info);
        pnd->rinfo = info;
        return PMIX_SUCCESS;
    }

    if (NULL != nptr && !nptr->self_started) {
        /* A tool naming a namespace whose processes the host or this
         * server started. It may be one of them - a launcher this server
         * fork/exec'd connects back under the identity pfexec registered
         * for it - and then it takes the rank registered for it, as that
         * rank's uid and gid. The rank's token, checked once the tool is
         * read, says it is that process. Any other rank of such a
         * namespace is not a self-started tool's to take - nor is one the
         * server would give a tool that named no valid rank */
        if (pnd->rank_to_assign) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing tool %s with no valid rank - the namespace is "
                                "not a self-started tool's",
                                pnd->proc.nspace);
            return PMIX_ERR_EXISTS;
        }
        info = find_rank(nptr, pnd->proc.rank);
        if (NULL == info || !info->host_registered) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing tool %s:%u - the namespace is not a self-started "
                                "tool's, and the rank was not registered for it",
                                pnd->proc.nspace, pnd->proc.rank);
            return PMIX_ERR_EXISTS;
        }
        if (info->uid != pnd->uid || info->gid != pnd->gid) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "tool %s:%u is uid %lu gid %lu - its rank is uid %lu gid %lu",
                                pnd->proc.nspace, pnd->proc.rank, (unsigned long) pnd->uid,
                                (unsigned long) pnd->gid, (unsigned long) info->uid,
                                (unsigned long) info->gid);
            return PMIX_ERR_INVALID_CRED;
        }
        PMIX_RETAIN(nptr);
        pnd->nptr = nptr;
        PMIX_RETAIN(info);
        pnd->rinfo = info;
        return PMIX_SUCCESS;
    }

    if (NULL != nptr) {
        /* A self-started tool naming the namespace of other self-started
         * tools. It must be the user that job belongs to, as every process
         * in it is */
        if (!nspace_is_tools(nptr, pnd->uid, pnd->gid)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "tool %s:%u is uid %lu gid %lu - the namespace is not "
                                "that user's",
                                pnd->proc.nspace, pnd->proc.rank,
                                (unsigned long) pnd->uid, (unsigned long) pnd->gid);
            return PMIX_ERR_NOT_SUPPORTED;
        }
        PMIX_RETAIN(nptr);
        pnd->nptr = nptr;
        /* its rank entry is found, or built, once its identity is final */
        return PMIX_SUCCESS;
    }

    /* a namespace of its own - named now if the tool named it, else once
     * the host has given it an identity */
    nptr = new_tool_nspace(pnd, host_names_tool(pnd) ? NULL : pnd->proc.nspace);
    if (NULL == nptr) {
        return PMIX_ERR_NOMEM;
    }
    pnd->nspace_created = true;
    pnd->nptr = nptr;
    return PMIX_SUCCESS;
}

/* The keys the server sets in what the host is given for a tool. Every
 * copy the tool sent of any of them is dropped - one it sent twice would
 * otherwise reach the host beside the server's value. The pid is the
 * exception: over TCP the first copy that holds a pid is kept, and replaced
 * by the kernel's where there is one; on the local transport only the
 * kernel's is given */
static bool server_sets(const char *key)
{
    return PMIx_Check_key(key, PMIX_USERID) || PMIx_Check_key(key, PMIX_GRPID) ||
           PMIx_Check_key(key, PMIX_IDENTITY_FROM_KERNEL) ||
           PMIx_Check_key(key, PMIX_CRED_TYPE) || PMIx_Check_key(key, PMIX_VERSION_INFO) ||
           PMIx_Check_key(key, PMIX_NSPACE) || PMIx_Check_key(key, PMIX_RANK) ||
           PMIx_Check_key(key, PMIX_TIMEOUT) || PMIx_Check_key(key, PMIX_LAUNCHER) ||
           PMIx_Check_key(key, PMIX_SERVER_SCHEDULER);
}

/* The keys that say who is asking, or for whom - PMIX_REQUESTOR_PID,
 * PMIX_REQUESTED_GRPID and PMIX_REQUESTOR - which a
 * connecting tool does not pass to the host: its connection is the only
 * identity the host is given for it */
static bool tool_drops(const char *key)
{
    return pmix_server_is_identity_key(key) || PMIx_Check_key(key, PMIX_REQUESTOR);
}

/* What a tool's connect-ack info says, for the host - less what the
 * server sets itself, and what tool_drops names */
static pmix_status_t read_tool_info(pmix_pending_connection_t *pnd, void *ilist)
{
    pmix_bfrops_module_t *bfrops = (pmix_bfrops_module_t *) pnd->bfropsmod;
    pmix_buffer_t buf;
    pmix_info_t *iptr;
    size_t sz, n;
    int32_t foo;
    bool havepid = false;
    pmix_status_t rc;

    if (NULL == pnd->blob || PMIX_PTL_LEGACY_PAD_ONLY(pnd)) {
        return PMIX_SUCCESS;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_LOAD_BUFFER_NON_DESTRUCT(pmix_globals.mypeer, &buf, pnd->blob, pnd->bloblen);
    buf.type = pnd->buffer_type;
    foo = 1;
    rc = bfrops->unpack(&buf, &sz, &foo, PMIX_SIZE);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        /* too short to hold even the count - see PMIX_PTL_LEGACY_PAD */
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* the payload must still hold sz packed pmix_info_t */
    if (!pmix_bfrop_count_fits(&buf, sz, PMIX_INFO)) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (0 == sz) {
        return PMIX_SUCCESS;
    }
    PMIX_INFO_CREATE(iptr, sz);
    if (NULL == iptr) {
        return PMIX_ERR_NOMEM;
    }
    foo = (int32_t) sz;
    rc = bfrops->unpack(&buf, iptr, &foo, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        pmix_ptl_base_wipe_token_info(iptr, sz);
        PMIX_INFO_FREE(iptr, sz);
        return rc;
    }
    for (n = 0; n < sz; n++) {
        if (server_sets(iptr[n].key) || tool_drops(iptr[n].key)) {
            continue;
        }
        /* the token is checked here, and goes no further */
        if (PMIx_Check_key(iptr[n].key, PMIX_PTL_TOKEN_KEY)) {
            if (NULL == pnd->token && PMIX_STRING == iptr[n].value.type &&
                NULL != iptr[n].value.data.string) {
                pnd->token = strdup(iptr[n].value.data.string);
            }
            continue;
        }
        if (PMIx_Check_key(iptr[n].key, PMIX_PROC_PID)) {
            /* the host is given only a pid the kernel names. Over TCP
             * the pid the tool names is where the kernel is asked first
             * for the process of a tool of an earlier release */
            if (!havepid && PMIX_PID == iptr[n].value.type && !local_peer(pnd)) {
                havepid = true;
                pnd->pid = iptr[n].value.data.pid;
            }
            continue;
        }
        if ((PMIx_Check_key(iptr[n].key, PMIX_REALUID) ||
             PMIx_Check_key(iptr[n].key, PMIX_REALGID)) &&
            PMIX_UINT32 != iptr[n].value.type) {
            /* not a uid or gid: the host is not given it */
            continue;
        }
        PMIx_Info_list_xfer(ilist, &iptr[n]);
    }
    pmix_ptl_base_wipe_token_info(iptr, sz);
    PMIX_INFO_FREE(iptr, sz);
    return PMIX_SUCCESS;
}

/* The most tools of a uid not on the host's side
 * (pmix_ptl_base_host_side_uid) that may wait on the host at once: a
 * quarter of the cap on all waiting tools, rounded down, but at least
 * one. Only meaningful with a cap */
static size_t tool_share(void)
{
    size_t share = (size_t) pmix_ptl_base.pending_cap / 4;

    return (0 == share) ? 1 : share;
}

/* The most tools of all such uids together: the cap less a quarter of
 * it, rounded down, kept for the host's side - at least one kept once
 * the cap is two or more, so that a host-side tool always has room. Only
 * meaningful with a cap */
static size_t foreign_tool_cap(void)
{
    size_t cap = (size_t) pmix_ptl_base.pending_cap;
    size_t kept = cap / 4;

    if (0 == kept && 1 < cap) {
        kept = 1;
    }
    return cap - kept;
}

/* Every removal from tool_queue is counted, so next_tool can tell whether
 * asking about a tool took any other off the queue */
static size_t tool_queue_removals = 0;

static void dequeue_tool(pmix_pending_connection_t *pnd)
{
    pmix_list_remove_item(&pmix_ptl_base.tool_queue, &pnd->super);
    ++tool_queue_removals;
}

/* The tool is who its credential says. Check that it may connect at all,
 * then put it in the queue for the host */
static void tool_settled(pmix_pending_connection_t *pnd, void *none, pmix_status_t status)
{
    pmix_peer_t *vpeer = (pmix_peer_t *) pnd->peer;
    PMIX_HIDE_UNUSED_PARAMS(none);

    if (PMIX_SUCCESS != status) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "validation of tool credentials failed: %s",
                            PMIx_Error_string(status));
        refuse(pnd, status);
        return;
    }
    /* the identity validation settled on - the scratch peer has served
     * its purpose */
    pnd->uid = vpeer->info->uid;
    pnd->gid = vpeer->info->gid;
    pnd->kgroups = vpeer->kgroups;
    memset(&vpeer->kgroups, 0, sizeof(vpeer->kgroups));
    PMIX_RELEASE(vpeer);
    pnd->peer = NULL;

    /* validate() has asked this of the uid the kernel gives; it holds of
     * the identity settled on, too */
    if (!tool_user_ok(pnd->uid)) {
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }

    /* A tool waiting on the host holds its connection as one still sending
     * its connect-ack does. Waiting tools have a cap of their own, the
     * same size as that on connections still sending: at it, a further
     * tool is refused */
    if (0 < pmix_ptl_base.pending_cap &&
        (size_t) pmix_ptl_base.pending_cap <= pmix_ptl_base_waiting_tools()) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing a tool - %d tools are waiting on the host",
                            pmix_ptl_base.pending_cap);
        refuse(pnd, PMIX_ERR_OUT_OF_RESOURCE);
        return;
    }
    /* A uid other than the server's, root's and the host's PMIX_USERID may
     * have at most a quarter of that cap waiting (at least one): a tool of
     * a uid at its share is refused as one beyond the cap is */
    if (0 < pmix_ptl_base.pending_cap && !pmix_ptl_base_host_side_uid(pnd->uid) &&
        tool_share() <= pmix_ptl_base_waiting_tools_of(pnd->uid)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing a tool of uid %lu - %lu tools of that uid are waiting "
                            "on the host",
                            (unsigned long) pnd->uid, (unsigned long) tool_share());
        refuse(pnd, PMIX_ERR_OUT_OF_RESOURCE);
        return;
    }
    /* and such uids together may have no more than three quarters of the
     * cap waiting: the rest is kept for the host's side, so that tools of
     * other users cannot between them keep out those of the users the
     * host runs as */
    if (0 < pmix_ptl_base.pending_cap && !pmix_ptl_base_host_side_uid(pnd->uid) &&
        foreign_tool_cap() <= pmix_ptl_base.foreign_tools) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing a tool of uid %lu - %lu tools of users other than the "
                            "host's are waiting on the host",
                            (unsigned long) pnd->uid, (unsigned long) foreign_tool_cap());
        refuse(pnd, PMIX_ERR_OUT_OF_RESOURCE);
        return;
    }

    /* The host is asked about one tool of a name at a time, so that it
     * never decides on two tools for one name at once; tools of other
     * names, and tools it is to name, it is asked about together. Where
     * the tool belongs is worked out when its turn comes - by then the
     * tool of its name ahead of it has been decided on */
    pmix_list_append(&pmix_ptl_base.tool_queue, &pnd->super);
    pmix_ptl_base_count_tool(pnd);
    next_tool();
}

/* The host is no longer deciding on this tool: ask about the next one -
 * from an event of its own, so that one answer never runs the queue from
 * inside another */
static size_t tool_queue_kicks = 0;

static void kick_tool_queue(void)
{
    ++tool_queue_kicks;
    pmix_shift_caddy_t *scd;

    if (pmix_list_is_empty(&pmix_ptl_base.tool_queue)) {
        return;
    }
    scd = PMIX_NEW(pmix_shift_caddy_t);
    if (NULL == scd) {
        /* the next tool to settle runs the queue */
        return;
    }
    PMIX_THREADSHIFT(scd, next_tool_cb);
}

static void tool_decided(pmix_pending_connection_t *pnd)
{
    if (!pnd->asking) {
        return;
    }
    pmix_list_remove_item(&pmix_ptl_base.tool_asking, &pnd->super);
    pnd->asking = false;
    /* it is waiting on the host no longer */
    pmix_ptl_base_uncount_tool(pnd);
    kick_tool_queue();
}

/* Whether a tool of this tool's name is ahead of it: one the host is
 * deciding on, or one not yet done with - the server stopped waiting on
 * the host's answer for it, or the host accepted it and is being told it
 * is not connected, which must not name a tool accepted since. A tool
 * that needs an identity has no name yet, and nothing is ahead of it: the
 * host keeps the names it gives unique */
static bool name_held(const char *nspace, pmix_rank_t rank)
{
    pmix_pending_connection_t *ahead;
    const pmix_proc_t *held;

    PMIX_LIST_FOREACH (ahead, &pmix_ptl_base.tool_asking, pmix_pending_connection_t) {
        if (!host_names_tool(ahead) && ahead->proc.rank == rank &&
            PMIx_Check_nspace(ahead->proc.nspace, nspace)) {
            return true;
        }
    }
    PMIX_LIST_FOREACH (ahead, &pmix_ptl_base.tool_late, pmix_pending_connection_t) {
        held = tool_name(ahead);
        if (held->rank == rank && PMIx_Check_nspace(held->nspace, nspace)) {
            return true;
        }
    }
    return false;
}

bool pmix_ptl_base_nspace_waiting(const char *nspace)
{
    pmix_list_t *lists[] = {&pmix_ptl_base.tool_queue, &pmix_ptl_base.tool_asking,
                            &pmix_ptl_base.tool_late};
    pmix_pending_connection_t *pnd;
    size_t n;

    for (n = 0; n < sizeof(lists) / sizeof(lists[0]); n++) {
        PMIX_LIST_FOREACH (pnd, lists[n], pmix_pending_connection_t) {
            if (0 == strncmp(tool_name(pnd)->nspace, nspace, PMIX_MAX_NSLEN)) {
                return true;
            }
        }
    }
    return false;
}

static bool name_busy(pmix_pending_connection_t *pnd)
{
    if (host_names_tool(pnd)) {
        return false;
    }
    return name_held(pnd->proc.nspace, pnd->proc.rank);
}

/* A tool that named a namespace and no valid rank is given the lowest
 * rank of it that no process has - none listed in the namespace, and
 * none held by a tool ahead - so that nothing is ahead of it by name.
 * Whether it may join the namespace at all is place_tool's to say */
static void assign_rank(pmix_pending_connection_t *pnd)
{
    pmix_namespace_t *nptr;
    pmix_rank_t rank;

    if (!pnd->rank_to_assign || PMIX_RANK_IS_VALID(pnd->proc.rank)) {
        return;
    }
    nptr = find_nspace(pnd->proc.nspace);
    for (rank = 0; PMIX_RANK_IS_VALID(rank); rank++) {
        if ((NULL == nptr || NULL == find_rank(nptr, rank)) &&
            !name_held(pnd->proc.nspace, rank)) {
            break;
        }
    }
    pnd->proc.rank = rank;
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: a tool named namespace %s and no valid rank - giving it "
                        "rank %u", pnd->proc.nspace, rank);
}

static void next_tool_cb(int sd, short args, void *cbdata)
{
    pmix_shift_caddy_t *scd = (pmix_shift_caddy_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(scd);
    PMIX_RELEASE(scd);
    next_tool();
}

/* Ask the host about every queued tool with no tool of its name ahead of
 * it, in the order they arrived. A tool that is refused before the host
 * is asked makes way at once. One that has closed its connection while it
 * waited - its own connect timed out, say - is dropped: there is nobody to
 * accept.
 *
 * The queue is passed over once. After a tool is asked about, the pass
 * goes on from the tool after it: asking about a tool may add it to
 * tool_asking, and takes no other tool off that list or tool_late, so a
 * tool passed over before it - one with a tool of its name ahead - still
 * has. Only if asking took some other tool off the queue - which the count
 * of removals shows - may the next one be gone, and the pass starts again
 * from the head */
static void next_tool(void)
{
    pmix_pending_connection_t *pnd, *pnext;
    size_t removals;

    pnd = (pmix_pending_connection_t *) pmix_list_get_first(&pmix_ptl_base.tool_queue);
    while ((pmix_list_item_t *) pnd != pmix_list_get_end(&pmix_ptl_base.tool_queue)) {
        pnext = (pmix_pending_connection_t *) pmix_list_get_next(&pnd->super);
        ++pmix_ptl_base.tool_queue_visits;
        if (pmix_ptl_base_sd_closed(pnd->sd)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "ptl:base: the tool on socket %d went away while it "
                                "waited for the host - dropping it",
                                pnd->sd);
            dequeue_tool(pnd);
            PMIX_RELEASE(pnd);
            pnd = pnext;
            continue;
        }
        assign_rank(pnd);
        if (name_busy(pnd)) {
            /* it waits on, behind the tool of its name */
            pnd = pnext;
            continue;
        }
        dequeue_tool(pnd);
        removals = tool_queue_removals;
        ask_about_tool(pnd);
        if (removals != tool_queue_removals) {
            /* asking, or a refusal, took other tools off the queue - the
             * next one may be among them */
            pnd = (pmix_pending_connection_t *) pmix_list_get_first(&pmix_ptl_base.tool_queue);
        } else {
            pnd = pnext;
        }
    }
}

/* Two tools that cannot both be accepted: the one the host has just
 * accepted, as `id` and of `uid` and `gid`, and a queued one that names
 * the same rank, or the same namespace as another user. The queued one
 * is refused now, without asking the host */
static void refuse_queued_conflicts(const pmix_proc_t *id, uid_t uid, gid_t gid)
{
    pmix_pending_connection_t *q, *qnext;

    PMIX_LIST_FOREACH_SAFE (q, qnext, &pmix_ptl_base.tool_queue, pmix_pending_connection_t) {
        if (host_names_tool(q) || !PMIx_Check_nspace(q->proc.nspace, id->nspace)) {
            continue;
        }
        if (q->proc.rank == id->rank) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing a queued tool connecting as %s:%u - the host has "
                                "accepted a tool of that name",
                                q->proc.nspace, q->proc.rank);
            dequeue_tool(q);
            refuse(q, PMIX_ERR_EXISTS);
        } else if (q->uid != uid || q->gid != gid) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing a queued tool of uid %lu joining %s - the host has "
                                "accepted a tool of uid %lu into it",
                                (unsigned long) q->uid, q->proc.nspace, (unsigned long) uid);
            dequeue_tool(q);
            refuse(q, PMIX_ERR_NOT_SUPPORTED);
        }
    }
}

/* The host has not answered in the time it was asked to answer in, and
 * the process has stopped waiting too. Refuse it, and keep the connection
 * only for the host's answer when it comes - the host holds it until then.
 * A client's rank, and a tool's name, stay held until the answer: if it
 * is yes, the host is told the process is not connected, and that must
 * not name a process accepted since. The next tool is asked about */
static void host_expired(int sd, short args, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;
    bool tool = pnd->asking;
    uint32_t u32;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(pnd);
    pnd->timer_active = false;
    if (pmix_atomic_check_bool(&pnd->answered)) {
        /* the answer is on its way to us */
        return;
    }
    pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                        "ptl:base: the host has not answered for the connection on socket %d "
                        "in %d seconds - refusing it",
                        pnd->sd, pnd->host_tmo + PMIX_PTL_HOST_GRACE_SEC);
    pnd->abandoned = true;
    if (0 <= pnd->sd) {
        u32 = htonl((uint32_t) PMIX_ERR_TIMEOUT);
        (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));
        CLOSE_THE_SOCKET(pnd->sd);
        pnd->sd = -1;
    }
    if (tool) {
        tool_decided(pnd);
        if (!host_names_tool(pnd)) {
            pmix_list_append(&pmix_ptl_base.tool_late, &pnd->super);
            pnd->late_listed = true;
        }
    }
}

/* The tool's turn: check where it belongs, then ask the host. Until the
 * host answers, the tool is on pmix_ptl_base.tool_asking */
static void ask_about_tool(pmix_pending_connection_t *pnd)
{
    void *ilist;
    pmix_status_t rc;

    rc = place_tool(pnd);
    if (PMIX_SUCCESS != rc) {
        refuse(pnd, rc);
        return;
    }
    /* A tool that joins a namespace takes its datastore, as a client
     * does - and like a client it cannot have one that hands out
     * descriptors unless it is on the local socket that carries them */
    {
        pmix_namespace_t *joined = (pmix_namespace_t *) pnd->nptr;

        if (NULL != joined && NULL != joined->compat.gds && joined->compat.gds->local_only &&
            !on_local_socket(pnd)) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing tool %s:%u - it is not on the local socket, "
                                "which its namespace's datastore %s needs",
                                pnd->proc.nspace, pnd->proc.rank, joined->compat.gds->name);
            refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
            return;
        }
    }
    if (NULL == pnd->gdsmod) {
        pmix_info_t ginfo;

        PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, pnd->gds, PMIX_STRING);
        pnd->gdsmod = pmix_gds_base_assign_module_for(&ginfo, 1, on_local_socket(pnd));
        PMIX_INFO_DESTRUCT(&ginfo);
        if (NULL == pnd->gdsmod) {
            refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
            return;
        }
    }

    ilist = PMIx_Info_list_start();
    rc = read_tool_info(pnd, ilist);
    if (PMIX_SUCCESS != rc) {
        PMIx_Info_list_release(ilist);
        refuse(pnd, rc);
        return;
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    /* A tool of an earlier release - over TCP - is identified as a client
     * of one is: its pid by the kernel, and the token of a rank it names
     * from its environment. While its process is looked for it counts as
     * a tool the host is deciding on, so no tool of its name is asked
     * about meanwhile */
    if (!local_peer(pnd)) {
        pmix_list_append(&pmix_ptl_base.tool_asking, &pnd->super);
        pnd->asking = true;
        legacy_search(pnd, !host_names_tool(pnd), false, tool_searched, ilist);
        return;
    }
#endif
    tool_identified(pnd, ilist, PMIX_SUCCESS);
}

#if PMIX_ENABLE_LEGACY_CLIENTS
/* A tool of an earlier release has been looked for. It goes on as any
 * tool does from here - and, if it was refused, a tool of its name that
 * waited behind it is asked about now */
static void tool_searched(pmix_pending_connection_t *pnd, void *ilist, pmix_status_t status)
{
    pmix_pending_connection_t *q;
    pmix_proc_t name;
    bool named = !host_names_tool(pnd);
    size_t kicks = tool_queue_kicks;

    pmix_list_remove_item(&pmix_ptl_base.tool_asking, &pnd->super);
    pnd->asking = false;
    PMIX_LOAD_PROCID(&name, pnd->proc.nspace, pnd->proc.rank);
    tool_identified(pnd, ilist, status);
    if (!named || kicks != tool_queue_kicks) {
        /* nothing waits on it by name, or the queue is to run already */
        return;
    }
    PMIX_LIST_FOREACH (q, &pmix_ptl_base.tool_queue, pmix_pending_connection_t) {
        if (!host_names_tool(q) && q->proc.rank == name.rank &&
            PMIx_Check_nspace(q->proc.nspace, name.nspace)) {
            if (!name_busy(q)) {
                kick_tool_queue();
            }
            return;
        }
    }
}
#endif

/* The tool's process is known - or there is none to know. `ilist` is what
 * its info said, and is the host's to be told */
static void tool_identified(pmix_pending_connection_t *pnd, void *ilist, pmix_status_t status)
{
    pmix_namespace_t *nptr = (pmix_namespace_t *) pnd->nptr;
    pmix_rank_info_t *info;
    pmix_data_array_t darray;
    pid_t kpid, bpid;
    size_t n;
    int tmo;
    bool kernel_id;
    pmix_status_t rc;

    if (PMIX_SUCCESS != status) {
        PMIx_Info_list_release(ilist);
        refuse(pnd, status);
        return;
    }
    /* A tool that has waited - in the queue, and for its process to be
     * found - for as long as it waits for a reply has given up: it is not
     * worth asking about. The host has what is left of the wait */
    if (0 > (tmo = host_timeout(pnd))) {
        PMIx_Info_list_release(ilist);
        refuse(pnd, PMIX_ERR_TIMEOUT);
        return;
    }
    pnd->host_tmo = tmo;
    /* A tool of this release that names a rank its host prepared a process
     * for with PMIx_server_setup_fork - one started on a client's rank -
     * presents that rank's token. Once a client's connection has bound the
     * token to its pid, a tool on the local socket is taken on it only
     * from that pid; a tool in another process is refused with
     * PMIX_ERR_EXISTS, as it is while the rank is connected, so one that
     * took the rank from its environment connects again with an identity
     * of its own. A token bound to no pid is checked alone, and a tool's
     * connection binds nothing. A tool of an earlier release had its token
     * checked from its environment, above, and is held to the bound pid
     * the same way */
    if (PMIX_PTL_LOCAL_MAJOR <= pnd->proc_type.major && !host_names_tool(pnd)) {
        rc = pmix_ptl_base_check_token(pnd->proc.nspace, pnd->proc.rank, pnd->token);
        if (PMIX_SUCCESS != rc) {
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "refusing a tool as %s:%u - it did not present the rank's token",
                                pnd->proc.nspace, pnd->proc.rank);
            PMIx_Info_list_release(ilist);
            refuse(pnd, rc);
            return;
        }
        pnd->token_checked = true;
    }
    if (pnd->token_checked) {
        /* the token was just checked, so a failure here is the binding: to
         * another pid, or to a process that had this one before */
        bpid = pmix_ptl_base_token_pid(pnd->proc.nspace, pnd->proc.rank);
        kpid = local_peer(pnd) ? kernel_pid(pnd) : (pnd->pid_from_kernel ? pnd->pid : 0);
        rc = pmix_ptl_base_check_token_from(pnd->proc.nspace, pnd->proc.rank, pnd->token, kpid);
        if (PMIX_SUCCESS != rc) {
            if (PMIX_ERR_OUT_OF_RESOURCE != rc) {
                pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                    "refusing a tool as %s:%u - the rank's token is bound to "
                                    "%s pid %ld",
                                    pnd->proc.nspace, pnd->proc.rank,
                                    (bpid == kpid) ? "the process that had" : "the process of",
                                    (long) bpid);
                rc = PMIX_ERR_EXISTS;
            }
            PMIx_Info_list_release(ilist);
            refuse(pnd, rc);
            return;
        }
    }
    /* provide the version, and the identity validation settled - and
     * the pid, where the kernel reports one for this socket, in place of
     * the one the tool sent, as PMIX_REQUESTOR_PID too, as every up-call
     * made for a requester carries it. Any other the tool put in its own
     * info was dropped as it was read */
    PMIx_Info_list_add_unique(ilist, PMIX_VERSION_INFO, pnd->version, PMIX_STRING, true);
    PMIx_Info_list_add_unique(ilist, PMIX_USERID, &pnd->uid, PMIX_UINT32, true);
    kpid = 0;
    if (local_peer(pnd)) {
        kpid = kernel_pid(pnd);
    } else if (pnd->pid_from_kernel) {
        kpid = pnd->pid;
    }
    if (0 < kpid) {
        PMIx_Info_list_add_unique(ilist, PMIX_PROC_PID, &kpid, PMIX_PID, true);
        PMIx_Info_list_add_unique(ilist, PMIX_REQUESTOR_PID, &kpid, PMIX_PID, true);
        pnd->pid_from_kernel = true;
    }
    PMIx_Info_list_add_unique(ilist, PMIX_GRPID, &pnd->gid, PMIX_UINT32, true);
    /* whether the kernel gave them, for a socket of this host's */
    kernel_id = local_peer(pnd);
    PMIx_Info_list_add_unique(ilist, PMIX_IDENTITY_FROM_KERNEL, &kernel_id, PMIX_BOOL, true);
    /* the security module that settled them */
    PMIx_Info_list_add_unique(ilist, PMIX_CRED_TYPE, ((pmix_psec_module_t *) pnd->psecmod)->name,
                              PMIX_STRING, true);
    /* the role the server took from the tool's connect flag - the only
     * one the host is given: any the tool put in its own info was dropped
     * as it was read, so the host and the server agree on it */
    if (PMIX_PROC_IS_LAUNCHER(&pnd->proc_type)) {
        PMIx_Info_list_add_unique(ilist, PMIX_LAUNCHER, NULL, PMIX_BOOL, true);
    }
    if (PMIX_PROC_IS_SCHEDULER(&pnd->proc_type)) {
        PMIx_Info_list_add_unique(ilist, PMIX_SERVER_SCHEDULER, NULL, PMIX_BOOL, true);
    }
    /* if we have it, pass along their ID */
    if (!host_names_tool(pnd)) {
        PMIx_Info_list_add_unique(ilist, PMIX_NSPACE, pnd->proc.nspace, PMIX_STRING, true);
        PMIx_Info_list_add_unique(ilist, PMIX_RANK, &pnd->proc.rank, PMIX_PROC_RANK, true);
    }
    /* the time the host is asked to answer in */
    if (0 < tmo) {
        PMIx_Info_list_add_unique(ilist, PMIX_TIMEOUT, &tmo, PMIX_INT, true);
    }
    rc = PMIx_Info_list_convert(ilist, &darray);
    PMIx_Info_list_release(ilist);
    if (PMIX_SUCCESS != rc) {
        /* the conversion creates its array before filling it */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        refuse(pnd, rc);
        return;
    }
    pnd->info = (pmix_info_t *) darray.array;
    pnd->ninfo = darray.size;
    /* the tool's pid: the kernel's, the only one the list carries - or
     * none */
    pnd->pid = 0;
    for (n = 0; n < pnd->ninfo; n++) {
        if (PMIx_Check_key(pnd->info[n].key, PMIX_PROC_PID) &&
            PMIX_PID == pnd->info[n].value.type) {
            pnd->pid = pnd->info[n].value.data.pid;
            break;
        }
    }

    /* A rank has one connection at a time, so a tool joining a rank that
     * already has one is refused, as a client is. The rank entry it joins
     * is known now if it was found for a tool the host launched, or is the
     * one its namespace already lists for the rank it named */
    info = pnd->rinfo_created ? NULL : (pmix_rank_info_t *) pnd->rinfo;
    if (NULL == info && NULL == pnd->rinfo && !host_names_tool(pnd)) {
        info = find_rank(nptr, pnd->proc.rank);
        if (NULL != info) {
            /* the entry it joins, held while the host decides */
            PMIX_RETAIN(info);
            pnd->rinfo = info;
        }
    }
    if (NULL != info && rank_connected(info)) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing a tool connecting as %s:%u - the rank is connected",
                            info->pname.nspace, info->pname.rank);
        refuse(pnd, PMIX_ERR_EXISTS);
        return;
    }
    /* That check handles as lost a connection of the rank's that has
     * closed but not yet been read. If it was the last process of a
     * self-started tool's namespace, the namespace and the rank entry went
     * with it: the tool then has a namespace of its own, under the name it
     * chose, as though it had found none */
    if (!pnd->nspace_created && nptr->self_started && !nspace_listed(nptr)) {
        pmix_namespace_t *fresh = new_tool_nspace(pnd, pnd->proc.nspace);

        if (NULL == fresh) {
            refuse(pnd, PMIX_ERR_NOMEM);
            return;
        }
        /* the entry it found was that namespace's, and is gone with it -
         * its own is built once its identity is final */
        if (NULL != info) {
            PMIX_RELEASE(info);
            pnd->rinfo = NULL;
        }
        PMIX_RELEASE(nptr);
        pnd->nptr = nptr = fresh;
        pnd->nspace_created = true;
    }
    /* A namespace on another datastore is one of clients. The tool is told
     * what it is where a client has the rank, and falls back likewise to a
     * namespace of its own */
    if (!datastore_fits(pnd, nptr)) {
        refuse(pnd, PMIX_ERR_EXISTS);
        return;
    }
    /* Its wire format must be its namespace's - checked after the rank, so
     * that a tool whose rank is taken is told that, and not that its
     * format does not fit: a tool started on a client's rank falls back
     * to a namespace of its own on the one, where it can use its own
     * format, and not on the other */
    if (!wire_format_fits(pnd, nptr)) {
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }

    /* does the host support tool connections? */
    if (NULL == pmix_host_server.tool_connected &&
        NULL == pmix_host_server.tool_connected2 && host_names_tool(pnd)) {
        /* someone must give the tool an identity, and nobody can */
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "refusing a tool that needs an identity - the host "
                            "provides no tool_connected upcall");
        refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
        return;
    }

    pmix_list_append(&pmix_ptl_base.tool_asking, &pnd->super);
    pnd->asking = true;
    if (NULL != info) {
        /* until it is accepted, or refused, this connection holds the
         * rank */
        ++info->connecting;
        pnd->connecting = true;
    }
    rc = add_host_request(pnd);
    if (PMIX_SUCCESS != rc) {
        tool_decided(pnd);
        refuse(pnd, rc);
        return;
    }
    if (NULL == pmix_host_server.tool_connected && NULL == pmix_host_server.tool_connected2) {
        /* nothing to ask: a host that takes every tool */
        cnct_cbfunc(PMIX_SUCCESS, &pnd->proc, pnd->host_req);
        return;
    }

    await_host(pnd);
    if (NULL != pmix_host_server.tool_connected2) {
        rc = pmix_host_server.tool_connected2(pnd->info, pnd->ninfo, cnct_cbfunc,
                                              pnd->host_req);
        if (PMIX_OPERATION_SUCCEEDED == rc && !pmix_atomic_check_bool(&pnd->answered)) {
            /* a tool's identity can only come back through the callback */
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "tool_connected2 returned PMIX_OPERATION_SUCCEEDED, which "
                                "gives the tool no identity - refusing it");
            tool_decided(pnd);
            refuse(pnd, PMIX_ERR_NOT_SUPPORTED);
            return;
        }
        if (upcall_returned(pnd, rc)) {
            tool_decided(pnd);
            refuse(pnd, rc);
        }
        return;
    }
    pmix_host_server.tool_connected(pnd->info, pnd->ninfo, cnct_cbfunc, pnd->host_req);
}

/* receive the host's answer for a tool, on whatever thread it gave it */
static void cnct_cbfunc(pmix_status_t status, pmix_proc_t *proc, void *cbdata)
{
    take_answer((host_request_t *) cbdata, status, proc, tool_answered);
}

/* Whether every process of a namespace is of this uid and gid */
static bool nspace_is_users(pmix_namespace_t *nptr, uid_t uid, gid_t gid)
{
    pmix_rank_info_t *info;

    PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
        if (info->uid != uid || info->gid != gid) {
            return false;
        }
    }
    return true;
}

/* The tool's namespace has its final name now. If a namespace of that
 * name was registered while the host decided, the tool joins that one
 * or none: the server resolves a namespace by scanning its list, so two
 * objects for one name would leave half the library reaching the tool
 * through each */
static pmix_namespace_t *consolidate_nspace(pmix_pending_connection_t *pnd,
                                            pmix_namespace_t *nptr)
{
    pmix_namespace_t *existing;

    existing = find_nspace(nptr->nspace);
    if (NULL == existing) {
        return nptr;
    }
    /* Someone got there first. A namespace the host registered is a job
     * of the host's. A tool that named itself never joins one: the host
     * does not register such a tool's namespace (docs/hosts), so this is
     * a job that took the name meanwhile, whether or not its ranks are
     * registered yet. A full registration that comes after the tool takes
     * the name back
     * (_register_nspace), so the host has the name in either order.
     *
     * A tool the host named may join the namespace the host registered
     * for it, which has no ranks yet: the name came from the host. One
     * with ranks is a job of the host's processes all the same.
     *
     * One a self-started tool made is joined by that tool's user only:
     * the caller checks */
    if (!existing->self_started &&
        (!host_names_tool(pnd) || !pmix_list_is_empty(&existing->ranks))) {
        return NULL;
    }
    existing->self_started = true;
    /* use their object, and drop ours */
    PMIX_RETAIN(existing);
    PMIX_RELEASE(nptr);
    pnd->nptr = existing;
    pnd->nspace_created = false;
    return existing;
}

/* The host has answered for the tool */
static void tool_answered(int sd, short args, void *cbdata)
{
    pmix_pending_connection_t *pnd = (pmix_pending_connection_t *) cbdata;
    pmix_namespace_t *nptr = (pmix_namespace_t *) pnd->nptr;
    pmix_rank_info_t *info;
    pmix_peer_t *peer;
    pmix_iof_req_t *req;
    pmix_proc_t id;
    uint32_t u32;
    bool named, accepted;
    pmix_status_t reply = PMIX_SUCCESS;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(pnd);
    host_answered(pnd);

    /* the host has answered - the next tool may be asked about. This
     * connection holds its rank until it is accepted, or until the host
     * has been told it was not */
    tool_decided(pnd);
    /* A tool that brought its own identity keeps it - the host's answer is
     * not sent to it, so it is not what the tool will use. One that did not
     * is known by the host's, which is sent to one that asked for it */
    named = !host_names_tool(pnd) ||
            ('\0' != pnd->assigned.nspace[0] && PMIX_RANK_IS_VALID(pnd->assigned.rank));
    if (host_names_tool(pnd)) {
        PMIX_LOAD_PROCID(&id, pnd->assigned.nspace, pnd->assigned.rank);
    } else {
        PMIX_LOAD_PROCID(&id, pnd->proc.nspace, pnd->proc.rank);
    }
    if (pnd->abandoned) {
        /* the tool was refused when the host took too long - its name is
         * free again once this is released */
        late_answer(pnd, named ? &id : NULL);
        return;
    }
    if (PMIX_SUCCESS != pnd->upcall_rc) {
        pnd->status = pnd->upcall_rc;
    }
    /* a tool that brings no identity must be given one */
    if (PMIX_SUCCESS == pnd->status && !named) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "the host accepted a tool without giving it an identity - "
                            "refusing it");
        pnd->status = PMIX_ERR_NOT_SUPPORTED;
    }
    /* the host's answer is the status the tool reads now */
    accepted = (PMIX_SUCCESS == pnd->status);
    if (!accepted) {
        refuse(pnd, pnd->status);
        return;
    }
    u32 = htonl((uint32_t) pnd->status);
    if (PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t))) {
        /* the tool has gone */
        release_not_connected(pnd, &id);
        return;
    }
    /* The host has accepted the tool. From here, a tool that cannot be
     * connected after all is one the host is told of */
    if (host_names_tool(pnd) && !pnd->id_unsent) {
        if (PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, id.nspace, PMIX_MAX_NSLEN + 1) ||
            (pnd->need_id &&
             (u32 = htonl((uint32_t) id.rank),
              PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32,
                                                          sizeof(uint32_t))))) {
            release_not_connected(pnd, &id);
            return;
        }
    }
    /* A tool of this release that named no valid rank reads the one it was
     * given. One of an earlier release reads none */
    if (pnd->rank_to_assign && PMIX_PTL_LOCAL_MAJOR <= pnd->proc_type.major) {
        u32 = htonl((uint32_t) id.rank);
        if (PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t))) {
            release_not_connected(pnd, &id);
            return;
        }
    }
    /* send my nspace and rank back to the tool */
    u32 = htonl((uint32_t) pmix_globals.myid.rank);
    if (PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, pmix_globals.myid.nspace,
                                                    PMIX_MAX_NSLEN + 1) ||
        PMIX_SUCCESS != pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t))) {
        release_not_connected(pnd, &id);
        return;
    }
    /* What is left for the tool to read is the last status: anything that
     * turns it away from here on is reported there */

    /* A self-started tool joining a namespace that went while the host
     * decided - the host deregistered it, or its last process left - is
     * where it would have been had it found none: in a namespace of its
     * own, under the name it chose */
    if (!pnd->nspace_created && !nspace_listed(nptr) && NULL == pnd->rinfo &&
        PMIX_TOOL_CLIENT != pnd->flag && PMIX_LAUNCHER_CLIENT != pnd->flag) {
        pmix_namespace_t *fresh = new_tool_nspace(pnd, id.nspace);

        if (NULL == fresh) {
            refuse_accepted(pnd, &id, PMIX_ERR_NOMEM);
            return;
        }
        PMIX_RELEASE(nptr);
        pnd->nptr = nptr = fresh;
        pnd->nspace_created = true;
    }

    if (pnd->nspace_created) {
        if (NULL == nptr->nspace) {
            nptr->nspace = strdup(id.nspace);
            if (NULL == nptr->nspace) {
                refuse_accepted(pnd, &id, PMIX_ERR_NOMEM);
                return;
            }
        }
        nptr = consolidate_nspace(pnd, nptr);
        if (NULL == nptr) {
            /* the name is a job the host registered meanwhile */
            nptr = (pmix_namespace_t *) pnd->nptr;
            pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                                "tool %s:%u may not join namespace %s - it is a job of "
                                "the host's", id.nspace, id.rank, id.nspace);
            refuse_accepted(pnd, &id, PMIX_ERR_EXISTS);
            return;
        }
        /* one that appeared while the host decided - another tool's,
         * decided on at the same time - is joined only by its own user, as
         * a namespace known before the host was asked is */
        if (!pnd->nspace_created && !nspace_is_users(nptr, pnd->uid, pnd->gid)) {
            refuse_accepted(pnd, &id, PMIX_ERR_NOT_SUPPORTED);
            return;
        }
    } else if (!nspace_listed(nptr)) {
        /* the host deregistered it while it decided */
        refuse_accepted(pnd, &id, PMIX_ERR_NOT_FOUND);
        return;
    }
    if (!datastore_fits(pnd, nptr)) {
        refuse_accepted(pnd, &id, PMIX_ERR_EXISTS);
        return;
    }
    if (!wire_format_fits(pnd, nptr)) {
        refuse_accepted(pnd, &id, PMIX_ERR_NOT_SUPPORTED);
        return;
    }

    /* its rank entry: the one found or built for a tool the host
     * launched, else the namespace's entry for this rank - one already
     * there is shared, not duplicated - or a new one */
    info = (pmix_rank_info_t *) pnd->rinfo;
    if (NULL != info && !pnd->rinfo_created && info != find_rank(nptr, info->pname.rank)) {
        /* the host deregistered the rank while it decided */
        refuse_accepted(pnd, &id, PMIX_ERR_NOT_FOUND);
        return;
    }
    if (NULL != info && pnd->rinfo_created && !pnd->nspace_created) {
        /* built before we knew whether the namespace would have one */
        pmix_rank_info_t *found = find_rank(nptr, info->pname.rank);
        if (NULL != found) {
            /* the rank's identity is its entry's */
            if (found->uid != pnd->uid || found->gid != pnd->gid) {
                refuse_accepted(pnd, &id, PMIX_ERR_NOT_SUPPORTED);
                return;
            }
            PMIX_RELEASE(info);
            PMIX_RETAIN(found);
            pnd->rinfo = info = found;
            pnd->rinfo_created = false;
        }
    }
    if (NULL == info) {
        info = find_rank(nptr, id.rank);
        if (NULL != info) {
            if (info->uid != pnd->uid || info->gid != pnd->gid) {
                refuse_accepted(pnd, &id, PMIX_ERR_NOT_SUPPORTED);
                return;
            }
            PMIX_RETAIN(info);
        } else {
            info = PMIX_NEW(pmix_rank_info_t);
            if (NULL == info) {
                refuse_accepted(pnd, &id, PMIX_ERR_NOMEM);
                return;
            }
            info->pname.nspace = strdup(nptr->nspace);
            info->pname.rank = id.rank;
            info->uid = pnd->uid;
            info->gid = pnd->gid;
            pnd->rinfo_created = true;
        }
        pnd->rinfo = info;
    }
    /* The connection no longer holds the rank by waiting on it: it is about
     * to hold it by being accepted. Another connection for the rank may
     * have been accepted while the host decided on a tool it did not hold
     * the rank for */
    if (pnd->connecting) {
        pnd->connecting = false;
        if (0 < info->connecting) {
            --info->connecting;
        }
    }
    if (!pnd->rinfo_created && rank_connected(info)) {
        refuse_accepted(pnd, &id, PMIX_ERR_EXISTS);
        return;
    }

    /* the peer, and the output forwarding every tool gets */
    peer = PMIX_NEW(pmix_peer_t);
    req = PMIX_NEW(pmix_iof_req_t);
    if (NULL == peer || NULL == req) {
        if (NULL != peer) {
            PMIX_RELEASE(peer);
        }
        if (NULL != req) {
            PMIX_RELEASE(req);
        }
        refuse_accepted(pnd, &id, PMIX_ERR_NOMEM);
        return;
    }
    peer->index = -1;
    pnd->peer = peer;
    reclaim_tombstone(info);
    peer->index = pmix_pointer_array_add(&pmix_server_globals.clients, peer);
    if (0 > peer->index) {
        PMIX_RELEASE(req);
        refuse_accepted(pnd, &id, PMIX_ERR_NOMEM);
        return;
    }

    /* The tool is accepted. Its namespace and rank entry join their lists
     * - the references the connection held become the lists' - and the
     * peer takes references of its own */
    if (pnd->nspace_created) {
        pmix_list_append(&pmix_globals.nspaces, &nptr->super);
        PMIX_RETAIN(nptr);
    }
    pnd->nptr = NULL;
    peer->nptr = nptr;
    if (pnd->rinfo_created) {
        pmix_list_append(&nptr->ranks, &info->super);
        PMIX_RETAIN(info);
    }
    pnd->rinfo = NULL;
    peer->info = info;
    info->peerid = peer->index;
    info->pid = pnd->pid;
    info->pid_from_kernel = pnd->pid_from_kernel;
    /* a live process on the rank - the count every departure gives back,
     * and the one a reconnect's tombstone reclaim waits on */
    info->proc_cnt++;
    /* and one that was lost without a finalize is counted back in */
    pmix_server_rank_returned(nptr, info);

    memcpy(&peer->proc_type, &pnd->proc_type, sizeof(pmix_proc_type_t));
    peer->protocol = pnd->protocol;
    peer->transport = pnd->transport;
    peer->kgroups = pnd->kgroups;
    memset(&pnd->kgroups, 0, sizeof(pnd->kgroups));
    peer->proc_cnt = 1;
    peer->dyn_tags_start = PMIX_PTL_TAG_DYNAMIC + (UINT32_MAX - PMIX_PTL_TAG_DYNAMIC) / 2 + 1;
    peer->dyn_tags_end = UINT32_MAX;
    peer->dyn_tags_current = peer->dyn_tags_start;
    adopt_modules(pnd, nptr);

    /* automatically setup to forward output to the tool */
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

    /* the last status the tool reads. If it is not there to read it, its
     * connection closing is handled as a lost connection */
    u32 = htonl((uint32_t) reply);
    (void) pmix_ptl_base_send_blocking(pnd->sd, (char *) &u32, sizeof(uint32_t));

    /* tools still waiting their turn that can no longer be accepted are
     * refused now, rather than put to the host */
    refuse_queued_conflicts(&id, pnd->uid, pnd->gid);
    activate(pnd, peer);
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
                    break;
                }
            }
            if (!matched) {
                /* do not notify this one */
                continue;
            }
        }

        /* an event a user raised reaches only the jobs that user may
         * access. A target refused here is done with, as in the live
         * dispatch: it counts toward the targets left to notify */
        if (!pmix_server_event_may_reach(cd, peer)) {
            if (!pmix_notify_mark_notified(cd, &proc) && NULL != cd->targets &&
                0 < cd->nleft) {
                --cd->nleft;
                if (0 == cd->nleft) {
                    pmix_hotel_checkout(&pmix_globals.notifications, cd->room);
                    PMIX_RELEASE(cd);
                }
            }
            continue;
        }

        /* a peer can reach a replay of the same cached event more than
         * once - this one, and again from the registration replay in
         * pmix_server_events.c every time it registers another handler -
         * so skip anything it has already been sent rather than
         * delivering it twice and decrementing "nleft" twice */
        if (pmix_notify_mark_notified(cd, &proc)) {
            continue;
        }
        if (NULL != cd->targets && 0 < cd->nleft) {
            /* track the number of targets we have left to notify */
            --cd->nleft;
            /* if this is the last one, then evict this event
             * from the cache */
            if (0 == cd->nleft) {
                pmix_hotel_checkout(&pmix_globals.notifications, cd->room);
                found = true; // mark that we should release cd
            }
        }

        /* all matches - notify */
        relay = PMIX_NEW(pmix_buffer_t);
        if (NULL == relay) {
            /* nothing we can do */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            if (found) {
                PMIX_RELEASE(cd);
            }
            break;
        }
        /* pack the info data stored in the event */
        PMIX_BFROPS_PACK(ret, peer, relay, &cmd, 1, PMIX_COMMAND);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_RELEASE(relay);
            if (found) {
                /* we already checked this event out of the cache, so
                 * nothing else will ever release it */
                PMIX_RELEASE(cd);
            }
            break;
        }
        PMIX_BFROPS_PACK(ret, peer, relay, &cd->status, 1, PMIX_STATUS);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_RELEASE(relay);
            if (found) {
                /* we already checked this event out of the cache, so
                 * nothing else will ever release it */
                PMIX_RELEASE(cd);
            }
            break;
        }
        PMIX_BFROPS_PACK(ret, peer, relay, &cd->source, 1, PMIX_PROC);
        if (PMIX_SUCCESS != ret) {
            PMIX_RELEASE(relay);
            PMIX_ERROR_LOG(ret);
            if (found) {
                /* we already checked this event out of the cache, so
                 * nothing else will ever release it */
                PMIX_RELEASE(cd);
            }
            break;
        }
        PMIX_BFROPS_PACK(ret, peer, relay, &cd->ninfo, 1, PMIX_SIZE);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_RELEASE(relay);
            if (found) {
                /* we already checked this event out of the cache, so
                 * nothing else will ever release it */
                PMIX_RELEASE(cd);
            }
            break;
        }
        if (0 < cd->ninfo) {
            PMIX_BFROPS_PACK(ret, peer, relay, cd->info, cd->ninfo, PMIX_INFO);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_RELEASE(relay);
                if (found) {
                    /* we already checked this event out of the cache, so
                     * nothing else will ever release it */
                    PMIX_RELEASE(cd);
                }
                break;
            }
        }
        /* the range travels last, as it does on every other path that
         * sends a PMIX_NOTIFY_CMD - a tool recipient reads it to decide
         * whether to carry the event onward, and defaults a missing one
         * to PMIX_RANGE_LOCAL */
        PMIX_BFROPS_PACK(ret, peer, relay, &cd->range, 1, PMIX_DATA_RANGE);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_RELEASE(relay);
            if (found) {
                PMIX_RELEASE(cd);
            }
            break;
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
