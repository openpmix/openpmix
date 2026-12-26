/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016-2019 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016-2020 IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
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
#include "src/mca/pcompress/pcompress.h"
#include "src/include/pmix_globals.h"
#include "src/runtime/pmix_rte.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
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
#ifdef HAVE_TIME_H
#    include <time.h>
#endif
#include <event.h>

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_hotel.h"
#include "src/class/pmix_list.h"
#include "src/common/pmix_attributes.h"
#include "src/common/pmix_iof.h"
#include "src/common/pmix_pfexec.h"
#include "src/common/pmix_monitor.h"
#include "src/hwloc/pmix_hwloc.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/plog/base/base.h"
#include "src/mca/pnet/pnet.h"
#include "src/mca/psensor/psensor.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_idname.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"

#include "src/client/pmix_client_ops.h"
#include "pmix_server_ops.h"

size_t pmix_server_info_bytes(const pmix_info_t info[], size_t ninfo)
{
    size_t n, sz, total = 0;

    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIX_SUCCESS != PMIx_Info_get_size(&info[n], &sz)) {
            /* a key with no value */
            sz = sizeof(pmix_info_t);
        }
        total += sz;
    }
    return total;
}

pmix_server_module_t pmix_host_server = {
    .client_connected = NULL,
    .client_finalized = NULL,
    .abort = NULL,
    .fence_nb = NULL,
    .direct_modex = NULL,
    .publish = NULL,
    .lookup = NULL,
    .unpublish = NULL,
    .spawn = NULL,
    .connect = NULL,
    .disconnect = NULL,
    .register_events = NULL,
    .deregister_events = NULL,
    .listener = NULL,
    .notify_event = NULL,
    .query = NULL,
    .tool_connected = NULL,
    .log = NULL,
    .allocate = NULL,
    .job_control = NULL,
    .monitor = NULL,
    .get_credential = NULL,
    .validate_credential = NULL,
    .iof_pull = NULL,
    .push_stdin = NULL,
    .group = NULL,
    .fabric = NULL,
    .client_connected2 = NULL,
    .session_control = NULL,
    .resource_block = NULL,
    .tool_connected2 = NULL,
    .log2 = NULL,
    .abort2 = NULL
};

void pmix_server_set_host_module(const pmix_server_module_t *module, size_t modsize)
{
    /* every member is a function pointer of the same size, so taking
     * whole members means rounding down to a multiple of one - a size
     * that ends partway into a member does not give us part of it */
    size_t slot = sizeof(pmix_host_server.client_connected);

    memset(&pmix_host_server, 0, sizeof(pmix_host_server));
    if (sizeof(pmix_host_server) < modsize) {
        /* a host built against a later release: it has members we do
         * not know, and will never call */
        modsize = sizeof(pmix_host_server);
    }
    modsize -= modsize % slot;
    memcpy(&pmix_host_server, module, modsize);
}

static void abcbfn(pmix_status_t status, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t*)cbdata;

    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(status, cd->cbdata);
    }
    /* the abort message was unpacked into the caddy, and the caddy's
     * destructor does not free that member - it is borrowed as often
     * as it is owned */
    if (NULL != cd->nspace) {
        free(cd->nspace);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_abort(pmix_peer_t *peer, pmix_buffer_t *buf,
                                pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_setup_caddy_t *cd;
    int32_t cnt;
    pmix_status_t rc;
    pmix_proc_t proc;

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "recvd ABORT");

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* unpack the status */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->status, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }
    /* unpack the message - this allocates, and from here on every path
     * that discards the caddy owes it a free */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->nspace, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }
    /* unpack the number of procs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    /* check the count before it sizes an allocation - scaddes walks
     * the same size_t when it frees. See pmix_bfrop_count_fits() */
    cnt = cd->nprocs;
    if (!pmix_bfrop_count_fits(buf, cd->nprocs, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    /* unpack any provided procs - these are the procs the caller
     * wants aborted */
    if (0 < cd->nprocs) {
        PMIX_PROC_CREATE(cd->procs, cd->nprocs);
        if (NULL == cd->procs) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            goto error;
        }
        cnt = cd->nprocs;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->procs, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }
    }

    /* let the local host's server execute it */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;
    if (NULL != pmix_host_server.abort2) {
        /* tell the host who is asking - the caddy owns the array */
        cd->copied = true;
        rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
        if (PMIX_SUCCESS != rc) {
            goto error;
        }
        PMIX_HOST_UPCALL(rc, op, abort2, abcbfn, cd, &proc, peer->info->server_object,
                         cd->status, cd->nspace, cd->procs, cd->nprocs, cd->info, cd->ninfo);
    } else if (NULL != pmix_host_server.abort) {
        PMIX_HOST_UPCALL(rc, op, abort, abcbfn, cd, &proc, peer->info->server_object,
                         cd->status, cd->nspace, cd->procs, cd->nprocs);
    } else {
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto error;
    }
    if (PMIX_SUCCESS != rc) {
        goto error;
    }

    return rc;

error:
    if (NULL != cd->nspace) {
        free(cd->nspace);
    }
    PMIX_RELEASE(cd);
    return rc;
}

static void opcbfunc(pmix_status_t status, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;

    if (NULL != cd->keys) {
        PMIx_Argv_free(cd->keys);
    }
    if (NULL != cd->codes) {
        free(cd->codes);
    }
    if (NULL != cd->info) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
    }
    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(status, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

/* The identity keys a requester may not set for itself: the server's
 * library says who the requester is, from its connection */
static bool is_stamped_key(const char *key)
{
    return (PMIx_Check_key(key, PMIX_USERID) || PMIx_Check_key(key, PMIX_GRPID) ||
            PMIx_Check_key(key, PMIX_REQUESTOR_PID) ||
            PMIx_Check_key(key, PMIX_REQUESTED_GRPID) ||
            PMIx_Check_key(key, PMIX_IDENTITY_FROM_KERNEL));
}

bool pmix_server_is_identity_key(const char *key)
{
    return is_stamped_key(key);
}

bool pmix_server_is_stamped_key(const char *key)
{
    return is_stamped_key(key);
}

/* May this peer hand us a request with the identity of the process that
 * first made it already stamped - a server relaying what one of its own
 * clients asked? Only a process running as root or as our own user, which
 * we take at its word as we take our own: it can already act as we can.
 * What kind of process it is makes no difference. The uid is the one the
 * connection established, never one the peer stated. */
bool pmix_server_peer_may_relay(const pmix_peer_t *peer)
{
    if (NULL == peer || NULL == peer->info) {
        return false;
    }
    return (0 == peer->info->uid || geteuid() == peer->info->uid);
}

/* The pid the kernel reported for the peer's connection: on the local
 * transport, the one it reports for the socket, and over TCP, where only
 * a peer of an earlier release connects, the process the server found
 * holding the connection. A pid the peer's library sent - a tool's, where
 * the kernel reports none - is not one a host may take for a fact */
bool pmix_server_verified_pid(const pmix_peer_t *peer, pid_t *pid)
{
    if (0 >= peer->info->pid || !peer->info->pid_from_kernel) {
        return false;
    }
    *pid = peer->info->pid;
    return true;
}

bool pmix_server_request_relayed(const pmix_peer_t *peer, const pmix_info_t *info,
                                 size_t ninfo)
{
    bool uid = false, gid = false;
    size_t n;

    if (!pmix_server_peer_may_relay(peer)) {
        return false;
    }
    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_USERID)) {
            uid = true;
        } else if (PMIx_Check_key(info[n].key, PMIX_GRPID)) {
            gid = true;
        }
    }
    return uid && gid;
}

/* Stamp the requester's identity - with its pid and the group it asked
 * for when "all", and only its uid and gid when not */
static pmix_status_t stamp_requester(pmix_peer_t *peer, pmix_info_t **info, size_t *ninfo,
                                     bool all)
{
    pmix_info_t *old = *info, *new;
    size_t n, m, nold = *ninfo;
    size_t nuid = 0, ngid = 0, npid = 0, nreq = 0;
    const pmix_info_t *cuid = NULL, *cgid = NULL, *cpid = NULL, *creq = NULL;
    uint32_t id, gid, reqgid = 0;
    bool have_req = false, have_pid = false, relayed;
    pid_t pid = 0;
    pmix_status_t rc;

    if (NULL == peer || NULL == peer->info) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* each identity key at most once: two would let the host and a check
     * read different ones */
    for (n = 0; n < nold; n++) {
        if (PMIx_Check_key(old[n].key, PMIX_USERID)) {
            cuid = &old[n];
            ++nuid;
        } else if (PMIx_Check_key(old[n].key, PMIX_GRPID)) {
            cgid = &old[n];
            ++ngid;
        } else if (PMIx_Check_key(old[n].key, PMIX_REQUESTOR_PID)) {
            cpid = &old[n];
            ++npid;
        } else if (PMIx_Check_key(old[n].key, PMIX_REQUESTED_GRPID)) {
            creq = &old[n];
            ++nreq;
        }
    }
    if (1 < nuid || 1 < ngid || 1 < npid || 1 < nreq) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* PMIX_USERID and PMIX_GRPID are the identity of the process that made
     * the request, stamped by the server it connected to and passed on
     * unchanged by every server since. We keep them only from a peer
     * running as root or as our own user (pmix_server_peer_may_relay), and
     * only together; from any other peer, or given one alone, the
     * connection's identity replaces them */
    relayed = pmix_server_request_relayed(peer, old, nold);
    if (relayed) {
        /* relayed ids are numbers, as the first server stamped them:
         * PMIx_Value_get_number takes no name, so none is looked up here */
        if (PMIX_SUCCESS != PMIx_Value_get_number(&cuid->value, &id, PMIX_UINT32) ||
            PMIX_SUCCESS != PMIx_Value_get_number(&cgid->value, &gid, PMIX_UINT32)) {
            return PMIX_ERR_BAD_PARAM;
        }
        if (all && NULL != cpid) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&cpid->value, &pid, PMIX_PID) ||
                0 >= pid) {
                return PMIX_ERR_BAD_PARAM;
            }
            have_pid = true;
        }
    } else {
        id = (uint32_t) peer->info->uid;
        gid = (uint32_t) peer->info->gid;
        have_pid = all && pmix_server_verified_pid(peer, &pid);
    }
    /* A group the request asks to have the work charged to - by number or
     * by name - goes to the host as a request, for the host to judge,
     * whoever sent it. A name that cannot be resolved refuses the request
     * rather than quietly charging it to another group. PMIX_GRPID is
     * always identity, never a request */
    if (all && NULL != creq) {
        rc = pmix_util_gid_from_value(&creq->value, &reqgid);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        have_req = true;
    }

    new = PMIx_Info_create(nold + 4);
    if (NULL == new) {
        return PMIX_ERR_NOMEM;
    }
    /* move every entry except the identity keys - the entries are moved,
     * not copied, so the old block is released below without destructing
     * them */
    m = 0;
    for (n = 0; n < nold; n++) {
        if (is_stamped_key(old[n].key)) {
            PMIx_Info_destruct(&old[n]);
            continue;
        }
        memcpy(&new[m], &old[n], sizeof(pmix_info_t));
        ++m;
    }
    PMIx_Info_load(&new[m], PMIX_USERID, &id, PMIX_UINT32);
    ++m;
    PMIx_Info_load(&new[m], PMIX_GRPID, &gid, PMIX_UINT32);
    ++m;
    if (have_pid) {
        PMIx_Info_load(&new[m], PMIX_REQUESTOR_PID, &pid, PMIX_PID);
        ++m;
    }
    if (have_req) {
        PMIx_Info_load(&new[m], PMIX_REQUESTED_GRPID, &reqgid, PMIX_UINT32);
        ++m;
    }
    /* only the block is left to release - its entries were moved or
     * destructed above. PMIx_Info_free will not do it: given no
     * elements, it frees nothing */
    free(old);
    *info = new;
    *ninfo = m;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_add_requester_id(pmix_peer_t *peer, pmix_info_t **info,
                                           size_t *ninfo)
{
    return stamp_requester(peer, info, ninfo, true);
}

pmix_status_t pmix_server_add_requester_publisher(pmix_peer_t *peer, pmix_info_t **info,
                                                  size_t *ninfo)
{
    return stamp_requester(peer, info, ninfo, false);
}

pmix_status_t pmix_server_add_requester_type(pmix_peer_t *peer, pmix_info_t **info,
                                             size_t *ninfo, bool relayed)
{
    pmix_info_t *old = *info, *new;
    size_t n, m, nold = *ninfo;
    bool tool, client;
    const pmix_info_t *rtool = NULL, *rclient = NULL;
    size_t ntool = 0, nclient = 0;

    if (NULL == peer || NULL == peer->info) {
        return PMIX_ERR_BAD_PARAM;
    }
    for (n = 0; n < nold; n++) {
        if (PMIx_Check_key(old[n].key, PMIX_REQUESTOR_IS_TOOL)) {
            rtool = &old[n];
            ++ntool;
        } else if (PMIx_Check_key(old[n].key, PMIX_REQUESTOR_IS_CLIENT)) {
            rclient = &old[n];
            ++nclient;
        }
    }
    if (relayed && (1 < ntool || 1 < nclient)) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* what the connection says the requester is - or, for a request whose
     * identity was relayed (pmix_server_request_relayed, judged before the
     * identity was stamped), the pair the relay passes on with it, given
     * both, as booleans. What any other requester says about itself is
     * dropped */
    tool = PMIX_PEER_IS_TOOL(peer) ? true : false;
    client = PMIX_PEER_IS_CLIENT(peer) ? true : false;
    if (relayed && NULL != rtool && NULL != rclient) {
        if (PMIX_BOOL != rtool->value.type || PMIX_BOOL != rclient->value.type) {
            return PMIX_ERR_BAD_PARAM;
        }
        tool = rtool->value.data.flag;
        client = rclient->value.data.flag;
    }
    new = PMIx_Info_create(nold + 2);
    if (NULL == new) {
        return PMIX_ERR_NOMEM;
    }
    /* move every entry except the ones the requester supplied about itself */
    m = 0;
    for (n = 0; n < nold; n++) {
        if (PMIx_Check_key(old[n].key, PMIX_REQUESTOR_IS_TOOL) ||
            PMIx_Check_key(old[n].key, PMIX_REQUESTOR_IS_CLIENT)) {
            PMIx_Info_destruct(&old[n]);
            continue;
        }
        memcpy(&new[m], &old[n], sizeof(pmix_info_t));
        ++m;
    }
    PMIx_Info_load(&new[m], PMIX_REQUESTOR_IS_TOOL, &tool, PMIX_BOOL);
    ++m;
    PMIx_Info_load(&new[m], PMIX_REQUESTOR_IS_CLIENT, &client, PMIX_BOOL);
    ++m;
    /* only the block is left to release - see pmix_server_add_requester_id */
    free(old);
    *info = new;
    *ninfo = m;
    return PMIX_SUCCESS;
}

/* nested info arrays are followed no deeper than this */
#define PMIX_SERVER_IDS_MAXDEPTH 8

static bool is_id_key(const pmix_info_t *info)
{
    return (PMIx_Check_key(info->key, PMIX_USERID) || PMIx_Check_key(info->key, PMIX_GRPID));
}

/* PMIX_ACCESS_USERIDS / PMIX_ACCESS_GRPIDS - a list of ids, each of which
 * may be a name */
static bool is_id_list_key(const pmix_info_t *info)
{
    return (PMIx_Check_key(info->key, PMIX_ACCESS_USERIDS) ||
            PMIx_Check_key(info->key, PMIX_ACCESS_GRPIDS));
}

static bool is_user_key(const pmix_info_t *info)
{
    return (PMIx_Check_key(info->key, PMIX_USERID) ||
            PMIx_Check_key(info->key, PMIX_ACCESS_USERIDS));
}

/* an id list given by name: one string, or a data array of strings */
static bool is_named_id_list(const pmix_info_t *info)
{
    if (!is_id_list_key(info)) {
        return false;
    }
    if (PMIX_STRING == info->value.type) {
        return true;
    }
    return (PMIX_DATA_ARRAY == info->value.type && NULL != info->value.data.darray &&
            PMIX_STRING == info->value.data.darray->type);
}

/* The names resolved so far in one request. Asking the system for one can
 * mean asking a server elsewhere, so each is asked for once however often
 * the request gives it. */
typedef struct {
    pmix_hash_table_t users;
    pmix_hash_table_t groups;
} id_names_t;

static pmix_status_t resolve_name(id_names_t *known, bool user, const char *name, uint32_t *id)
{
    pmix_hash_table_t *ht = user ? &known->users : &known->groups;
    pmix_status_t rc;
    void *val;

    if (NULL != name &&
        PMIX_SUCCESS == pmix_hash_table_get_value_ptr(ht, name, strlen(name) + 1, &val)) {
        *id = (uint32_t) (uintptr_t) val;
        return PMIX_SUCCESS;
    }
    rc = user ? pmix_util_uid_from_string(name, id) : pmix_util_gid_from_string(name, id);
    if (PMIX_SUCCESS == rc && NULL != name) {
        /* if it cannot be kept it is asked for again */
        (void) pmix_hash_table_set_value_ptr(ht, name, strlen(name) + 1,
                                             (void *) (uintptr_t) *id);
    }
    return rc;
}

/* replace an id list given by name with the same list as numbers */
static pmix_status_t resolve_id_list(id_names_t *known, pmix_info_t *info)
{
    pmix_data_array_t *da, *nda;
    char **names;
    uint32_t *ids, id;
    pmix_status_t rc;
    size_t n;

    if (PMIX_STRING == info->value.type) {
        rc = resolve_name(known, is_user_key(info), info->value.data.string, &id);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        PMIx_Value_destruct(&info->value);
        return PMIx_Value_load(&info->value, &id, PMIX_UINT32);
    }
    da = info->value.data.darray;
    nda = PMIx_Data_array_create(da->size, PMIX_UINT32);
    if (NULL == nda) {
        return PMIX_ERR_NOMEM;
    }
    names = (char **) da->array;
    ids = (uint32_t *) nda->array;
    for (n = 0; n < da->size; n++) {
        rc = resolve_name(known, is_user_key(info), (NULL == names) ? NULL : names[n], &ids[n]);
        if (PMIX_SUCCESS != rc) {
            PMIx_Data_array_free(nda);
            return rc;
        }
    }
    PMIx_Value_destruct(&info->value);
    info->value.type = PMIX_DATA_ARRAY;
    info->value.data.darray = nda;
    return PMIX_SUCCESS;
}

static bool is_info_array(const pmix_info_t *info)
{
    return (PMIX_DATA_ARRAY == info->value.type && NULL != info->value.data.darray &&
            PMIX_INFO == info->value.data.darray->type && NULL != info->value.data.darray->array);
}

/* true if the array, or an info array nested in it, gives a user or group
 * by name - PMIX_USERID, PMIX_GRPID, or an entry of PMIX_ACCESS_USERIDS or
 * PMIX_ACCESS_GRPIDS */
static bool has_id_name(const pmix_info_t *info, size_t ninfo, int depth)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if ((is_id_key(&info[n]) && PMIX_STRING == info[n].value.type) ||
            is_named_id_list(&info[n])) {
            return true;
        }
        if (depth < PMIX_SERVER_IDS_MAXDEPTH && is_info_array(&info[n]) &&
            has_id_name((pmix_info_t *) info[n].value.data.darray->array,
                        info[n].value.data.darray->size, depth + 1)) {
            return true;
        }
    }
    return false;
}

/* resolve every user and group given by name, in an array we own */
static pmix_status_t resolve_id_names(id_names_t *known, pmix_info_t *info, size_t ninfo,
                                      int depth)
{
    pmix_status_t rc;
    uint32_t id;
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (is_id_key(&info[n]) && PMIX_STRING == info[n].value.type) {
            rc = resolve_name(known, PMIx_Check_key(info[n].key, PMIX_USERID),
                              info[n].value.data.string, &id);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            PMIx_Value_destruct(&info[n].value);
            PMIx_Value_load(&info[n].value, &id, PMIX_UINT32);
        } else if (is_named_id_list(&info[n])) {
            rc = resolve_id_list(known, &info[n]);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        } else if (depth < PMIX_SERVER_IDS_MAXDEPTH && is_info_array(&info[n])) {
            rc = resolve_id_names(known, (pmix_info_t *) info[n].value.data.darray->array,
                                  info[n].value.data.darray->size, depth + 1);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_normalize_ids(const pmix_info_t *info, size_t ninfo,
                                        pmix_info_t **out, size_t *nout)
{
    id_names_t known;
    pmix_info_t *copy;
    pmix_status_t rc;
    size_t n;

    *out = NULL;
    *nout = 0;
    if (NULL == info || 0 == ninfo || !has_id_name(info, ninfo, 0)) {
        return PMIX_SUCCESS;
    }
    copy = PMIx_Info_create(ninfo);
    if (NULL == copy) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < ninfo; n++) {
        rc = PMIx_Info_xfer(&copy[n], &info[n]);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_free(copy, ninfo);
            return rc;
        }
    }
    PMIX_CONSTRUCT(&known.users, pmix_hash_table_t);
    pmix_hash_table_init(&known.users, 16);
    PMIX_CONSTRUCT(&known.groups, pmix_hash_table_t);
    pmix_hash_table_init(&known.groups, 16);
    rc = resolve_id_names(&known, copy, ninfo, 0);
    PMIX_DESTRUCT(&known.users);
    PMIX_DESTRUCT(&known.groups);
    if (PMIX_SUCCESS != rc) {
        PMIx_Info_free(copy, ninfo);
        return rc;
    }
    *out = copy;
    *nout = ninfo;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_add_requester_proc(pmix_peer_t *peer, pmix_info_t **info,
                                             size_t *ninfo)
{
    pmix_info_t *old = *info, *new;
    size_t n, m, nold = *ninfo;
    pmix_proc_t proc;

    if (NULL == peer || NULL == peer->info) {
        return PMIX_ERR_BAD_PARAM;
    }
    new = PMIx_Info_create(nold + 1);
    if (NULL == new) {
        return PMIX_ERR_NOMEM;
    }
    /* move every entry except a PMIX_REQUESTOR the requester supplied -
     * moved, not copied, as in pmix_server_add_requester_id */
    m = 0;
    for (n = 0; n < nold; n++) {
        if (PMIx_Check_key(old[n].key, PMIX_REQUESTOR)) {
            PMIx_Info_destruct(&old[n]);
            continue;
        }
        memcpy(&new[m], &old[n], sizeof(pmix_info_t));
        ++m;
    }
    PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, peer->info->pname.rank);
    PMIx_Info_load(&new[m], PMIX_REQUESTOR, &proc, PMIX_PROC);
    ++m;
    /* only the block is left to release - its entries were moved or
     * destructed above. PMIx_Info_free will not do it: given no
     * elements, it frees nothing */
    free(old);
    *info = new;
    *ninfo = m;
    return PMIX_SUCCESS;
}

bool pmix_server_is_collective_key(const char *key)
{
    return (pmix_server_is_identity_key(key) ||
            PMIx_Check_key(key, PMIX_LOCAL_COLLECTIVE_STATUS));
}

size_t pmix_server_strip_collective_keys(pmix_info_t *info, size_t nfrom, size_t ninfo)
{
    size_t n, m = 0;

    for (n = 0; n < ninfo; n++) {
        if (n < nfrom && pmix_server_is_collective_key(info[n].key)) {
            PMIx_Info_destruct(&info[n]);
            continue;
        }
        /* moved, not copied - the source slot is emptied below or
         * overwritten by a later move */
        if (m != n) {
            memcpy(&info[m], &info[n], sizeof(pmix_info_t));
        }
        ++m;
    }
    for (n = m; n < ninfo; n++) {
        PMIx_Info_construct(&info[n]);
    }
    return ninfo - m;
}

pmix_status_t pmix_server_publish(pmix_peer_t *peer, pmix_buffer_t *buf,
                                  pmix_op_cbfunc_t cbfunc,
                                  void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_status_t rc;
    int32_t cnt;
    size_t ninfo;
    pmix_proc_t proc;
    uint32_t uid;

    pmix_output_verbose(2, pmix_server_globals.pub_output, "recvd PUBLISH");

    if (NULL == pmix_host_server.publish) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* consume the effective user id the message carries, and discard what
     * it says.  Access to published data is decided in terms of this pair,
     * so neither half may be a claim the requestor restates per command:
     * the connection handshake already carried both ids and the peer was
     * refused at that point if it claimed a uid or gid other than the one
     * it was registered with, which makes peer->info the pair the host
     * itself vouched for.  The field stays on the wire because the message
     * format is frozen - there is no version number that distinguishes a
     * peer built before its removal from one built after - and for that
     * same reason the group id never joined it there. */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &uid, &cnt, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* unpack the number of info objects */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* the buffer must hold that many packed elements before the count
     * sizes an allocation - see pmix_bfrop_count_fits() */
    cnt = ninfo;
    if (!pmix_bfrop_count_fits(buf, ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;
    cd->ninfo = ninfo;
    if (0 < ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
    }
    /* unpack the array of info objects */
    if (0 < ninfo) {
        cnt = ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }
    /* the host decides access to published data by the requester's
     * identity, so pass the pair recorded for this peer at connection,
     * in place of any the requester supplied. Only the pair: what a
     * publish carries is the data being published, and a host keeps every
     * key it does not know as part of it - a pid there was published as a
     * key of its own, and the requester's next publish collided with it */
    rc = pmix_server_add_requester_publisher(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    /* call the local server */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;
    PMIX_HOST_UPCALL(rc, op, publish, opcbfunc, cd, &proc, cd->info, cd->ninfo);

cleanup:
    if (PMIX_SUCCESS != rc) {
        if (NULL != cd->info) {
            PMIX_INFO_FREE(cd->info, cd->ninfo);
        }
        PMIX_RELEASE(cd);
    }
    return rc;
}

static void lkcbfunc(pmix_status_t status, pmix_pdata_t data[],
                     size_t ndata, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;

    /* cleanup the caddy */
    if (NULL != cd->keys) {
        PMIx_Argv_free(cd->keys);
    }
    if (NULL != cd->info) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
    }

    /* return the results */
    if (NULL != cd->lkcbfunc) {
        cd->lkcbfunc(status, data, ndata, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

/* The keys of a lookup or unpublish, as a NULL-terminated array - NULL if
 * there are none */
static pmix_status_t unpack_keys(pmix_peer_t *peer, pmix_buffer_t *buf, char ***out)
{
    char **keys;
    size_t nkeys, n;
    pmix_status_t rc;
    int32_t cnt = 1;

    *out = NULL;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &nkeys, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    if (0 == nkeys) {
        return PMIX_SUCCESS;
    }
    /* the buffer must hold that many before the count sizes the array */
    if (!pmix_bfrop_count_fits(buf, nkeys, PMIX_STRING)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    keys = (char **) calloc(nkeys + 1, sizeof(char *));
    if (NULL == keys) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < nkeys; n++) {
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, peer, buf, &keys[n], &cnt, PMIX_STRING);
        if (PMIX_SUCCESS == rc && NULL == keys[n]) {
            rc = PMIX_ERR_BAD_PARAM;
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIx_Argv_free(keys);
            return rc;
        }
    }
    *out = keys;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_lookup(pmix_peer_t *peer, pmix_buffer_t *buf,
                                 pmix_lookup_cbfunc_t cbfunc,
                                 void *cbdata)
{
    pmix_setup_caddy_t *cd;
    int32_t cnt;
    pmix_status_t rc;
    size_t ninfo;
    pmix_proc_t proc;
    uint32_t uid;

    pmix_output_verbose(2, pmix_server_globals.pub_output, "recvd LOOKUP");

    if (NULL == pmix_host_server.lookup) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* consume the effective user id the message carries, and discard what
     * it says.  Access to published data is decided in terms of this pair,
     * so neither half may be a claim the requestor restates per command:
     * the connection handshake already carried both ids and the peer was
     * refused at that point if it claimed a uid or gid other than the one
     * it was registered with, which makes peer->info the pair the host
     * itself vouched for.  The field stays on the wire because the message
     * format is frozen - there is no version number that distinguishes a
     * peer built before its removal from one built after - and for that
     * same reason the group id never joined it there. */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &uid, &cnt, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* setup the caddy */
    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->lkcbfunc = cbfunc;
    cd->cbdata = cbdata;
    rc = unpack_keys(peer, buf, &cd->keys);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }
    /* unpack the number of info objects */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* screen the count before it sizes an allocation - see the note in
     * pmix_server_publish */
    cnt = ninfo;
    if (!pmix_bfrop_count_fits(buf, ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    cd->ninfo = ninfo;
    if (0 < ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
    }
    /* unpack the array of info objects */
    if (0 < ninfo) {
        cnt = ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }
    /* the host decides access to published data by the requester's
     * identity, so pass the pair recorded for this peer at connection,
     * in place of any the requester supplied */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    /* call the local server */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;
    PMIX_HOST_UPCALL(rc, lookup, lookup, lkcbfunc, cd, &proc, cd->keys, cd->info, cd->ninfo);
    /* PMIX_OPERATION_SUCCEEDED cannot express this operation's result -
     * the published data that was asked for, which comes back through the
     * callback we always supply. Left alone it would reach the requesting
     * client as a synthesized status-only reply, and the client reads the
     * value count out of the bytes that follow a successful status, so it
     * would end up reporting an unpack error for a lookup its host said
     * had succeeded */
    if (PMIX_UNLIKELY(PMIX_OPERATION_SUCCEEDED == rc)) {
        pmix_show_help("help-pmix-server.txt", "atomic-completion-unsupported",
                       true, "PMIx_Lookup from a client");
        rc = PMIX_ERR_NOT_SUPPORTED;
    }

cleanup:
    if (PMIX_SUCCESS != rc) {
        if (NULL != cd->keys) {
            PMIx_Argv_free(cd->keys);
        }
        if (NULL != cd->info) {
            PMIX_INFO_FREE(cd->info, cd->ninfo);
        }
        PMIX_RELEASE(cd);
    }
    return rc;
}

pmix_status_t pmix_server_unpublish(pmix_peer_t *peer, pmix_buffer_t *buf,
                                    pmix_op_cbfunc_t cbfunc,
                                    void *cbdata)
{
    pmix_setup_caddy_t *cd;
    int32_t cnt;
    pmix_status_t rc;
    size_t ninfo;
    pmix_proc_t proc;
    uint32_t uid;

    pmix_output_verbose(2, pmix_server_globals.pub_output, "recvd UNPUBLISH");

    if (NULL == pmix_host_server.unpublish) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* consume the effective user id the message carries, and discard what
     * it says.  Access to published data is decided in terms of this pair,
     * so neither half may be a claim the requestor restates per command:
     * the connection handshake already carried both ids and the peer was
     * refused at that point if it claimed a uid or gid other than the one
     * it was registered with, which makes peer->info the pair the host
     * itself vouched for.  The field stays on the wire because the message
     * format is frozen - there is no version number that distinguishes a
     * peer built before its removal from one built after - and for that
     * same reason the group id never joined it there. */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &uid, &cnt, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* setup the caddy */
    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;
    rc = unpack_keys(peer, buf, &cd->keys);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }
    /* unpack the number of info objects */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* screen the count before it sizes an allocation - see the note in
     * pmix_server_publish */
    cnt = ninfo;
    if (!pmix_bfrop_count_fits(buf, ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    cd->ninfo = ninfo;
    if (0 < ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
    }
    /* unpack the array of info objects */
    if (0 < ninfo) {
        cnt = ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }
    /* the host decides access to published data by the requester's
     * identity, so pass the pair recorded for this peer at connection,
     * in place of any the requester supplied */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    /* call the local server */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;
    PMIX_HOST_UPCALL(rc, op, unpublish, opcbfunc, cd, &proc, cd->keys, cd->info, cd->ninfo);

cleanup:
    if (PMIX_SUCCESS != rc) {
        if (NULL != cd->keys) {
            PMIx_Argv_free(cd->keys);
        }
        if (NULL != cd->info) {
            PMIX_INFO_FREE(cd->info, cd->ninfo);
        }
        PMIX_RELEASE(cd);
    }
    return rc;
}

static void _spcbfunc(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    // pass along default status
    rc = cd->status;

    /* if it was successful, and there are IOF requests, then
     * register them now */
    if (PMIX_SUCCESS == cd->status) {
        rc = pmix_server_process_iof(cd, cd->nspace);
    }

    if (NULL != cd->spcbfunc) {
        cd->spcbfunc(rc, cd->nspace, cd->cbdata);
    }
    if (NULL != cd->nspace) {
        free(cd->nspace);
    }
    PMIX_RELEASE(cd);
}

void pmix_server_spcbfunc(pmix_status_t status, char nspace[], void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_server_caddy_t *scd;

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        /* the switchyard's caddy is parked on cbdata and scaddes does not
         * reach it, so releasing only this caddy strands it and the
         * retain it holds on the requesting peer. _spcbfunc, the arm that
         * would otherwise hand it to the spawn completion, never runs. */
        scd = (pmix_server_caddy_t *) cd->cbdata;
        if (NULL != scd) {
            PMIX_RELEASE(scd);
        }
        PMIX_RELEASE(cd);
        return;
    }

    cd->status = status;
    if (NULL != nspace) {
        cd->nspace = strdup(nspace);
    }
    PMIX_THREADSHIFT(cd, _spcbfunc);
}

/* May the writer of the requester's own output files write those of a job
 * the requester spawns? The names are the requester's to choose, and the
 * files are made as the writer's user, so the two have to be one user: an
 * access list says who may have the job's output, not whose files it may
 * name. We know who the writer is only when it is connected to us;
 * otherwise the server that sends it the output decides */
static bool writer_permitted(pmix_peer_t *peer)
{
    pmix_peer_t *writer = pmix_get_peer_object(&peer->nptr->iof_flags.writer);

    return NULL == writer || NULL == writer->info || writer->info->uid == peer->info->uid;
}

/* PMIX_IOF_FILE_WRITER names the process that writes a job's output
 * files, as itself - see pmix_common.h. A requester may name only itself,
 * and only as a tool the job's output is sent to: what it names is who
 * the servers leave the files to. It is kept for a job with no output
 * files too, to be passed on: a job's process that spawns a job with
 * output files passes its own job's writer on, whether or not the new job's
 * output is to be forwarded - it is sent there for the files. The spawn is
 * refused if we know already that the writer may not write them. */
static pmix_status_t screen_file_writer(pmix_peer_t *peer, pmix_setup_caddy_t *cd)
{
    pmix_info_t *old = cd->info, *new;
    size_t n, m, nold = cd->ninfo, named = 0;
    bool self = false, keep, files;

    files = (NULL != cd->flags.file || NULL != cd->flags.directory);
    for (n = 0; n < nold; n++) {
        if (PMIx_Check_key(old[n].key, PMIX_IOF_FILE_WRITER)) {
            ++named;
            self = (PMIX_PROC == old[n].value.type && NULL != old[n].value.data.proc &&
                    PMIX_CHECK_NAMES(old[n].value.data.proc, &peer->info->pname));
        }
    }
    if (0 < named) {
        keep = (1 == named && self && PMIX_PEER_IS_TOOL(peer) && !cd->inherit_iof &&
                0 != (cd->channels & (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL)));
        if (keep) {
            return PMIX_SUCCESS;
        }
        /* the servers write the files, as without it */
        m = 0;
        for (n = 0; n < nold; n++) {
            if (PMIx_Check_key(old[n].key, PMIX_IOF_FILE_WRITER)) {
                PMIx_Info_destruct(&old[n]);
                continue;
            }
            if (m != n) {
                memcpy(&old[m], &old[n], sizeof(pmix_info_t));
            }
            ++m;
        }
        cd->ninfo = m;
        if (0 == m) {
            free(old);
            cd->info = NULL;
        }
        return PMIX_SUCCESS;
    }
    if (!files || !PMIX_PEER_IS_CLIENT(peer) || NULL == peer->nptr ||
        !peer->nptr->iof_flags.writer_given) {
        return PMIX_SUCCESS;
    }
    if (!writer_permitted(peer)) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    new = PMIx_Info_create(nold + 1);
    if (NULL == new) {
        return PMIX_ERR_NOMEM;
    }
    /* moved, not copied - see stamp_requester */
    if (0 < nold) {
        memcpy(new, old, nold * sizeof(pmix_info_t));
    }
    PMIx_Info_load(&new[nold], PMIX_IOF_FILE_WRITER, &peer->nptr->iof_flags.writer, PMIX_PROC);
    free(old);
    cd->info = new;
    cd->ninfo = nold + 1;
    return PMIX_SUCCESS;
}

/* Refuse a spawn whose job-level directives carry an identity key below
 * the top level - inside an access list or a job-info array - or an
 * access list nested inside another. stamp_requester replaces the
 * requester's PMIX_USERID and PMIX_GRPID at the top level only, and a
 * host may read these arrays itself, so they are checked here, where
 * the requester can be told why */
static pmix_status_t screen_nested_identity(const pmix_info_t *info, size_t ninfo, bool nested,
                                            bool in_perms)
{
    pmix_data_array_t *da;
    pmix_status_t rc;
    bool perms;
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (nested && pmix_server_is_identity_key(info[n].key)) {
            return PMIX_ERR_BAD_PARAM;
        }
        perms = PMIx_Check_key(info[n].key, PMIX_ACCESS_PERMISSIONS);
        if (!perms && (nested || !PMIx_Check_key(info[n].key, PMIX_JOB_INFO_ARRAY))) {
            continue;
        }
        if (in_perms) {
            return PMIX_ERR_BAD_PARAM;
        }
        /* a malformed array is the registration's to refuse */
        if (PMIX_DATA_ARRAY != info[n].value.type ||
            NULL == (da = info[n].value.data.darray) || PMIX_INFO != da->type ||
            NULL == da->array) {
            continue;
        }
        rc = screen_nested_identity((const pmix_info_t *) da->array, da->size, true, perms);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

void pmix_server_spawn_parser(pmix_peer_t *peer,
                              pmix_iof_channel_t *channels,
                              pmix_iof_flags_t *flags,
                              bool *inherit,
                              pmix_info_t *info,
                              size_t ninfo)
{
    size_t n;
    bool stdout_found = false, stderr_found = false, stddiag_found = false;

    /* run a quick check of the directives to see if any IOF
     * requests were included so we can set that up now - helps
     * to catch any early output - and a request for notification
     * of job termination so we can setup the event registration */
    *channels = PMIX_FWD_NO_CHANNELS;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_FWD_STDIN)) {
            if (PMIX_INFO_TRUE(&info[n])) {
                *channels |= PMIX_FWD_STDIN_CHANNEL;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_FWD_STDOUT)) {
            stdout_found = true;
            if (PMIX_INFO_TRUE(&info[n])) {
                *channels |= PMIX_FWD_STDOUT_CHANNEL;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_FWD_STDERR)) {
            stderr_found = true;
            if (PMIX_INFO_TRUE(&info[n])) {
                *channels |= PMIX_FWD_STDERR_CHANNEL;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_FWD_STDDIAG)) {
            stddiag_found = true;
            if (PMIX_INFO_TRUE(&info[n])) {
                *channels |= PMIX_FWD_STDDIAG_CHANNEL;
            }
        } else {
            pmix_iof_check_flags(&info[n], flags);
        }
    }
    /* we will construct any required iof request tracker upon completion of the spawn
     * as we need the nspace of the spawned application! */

    /* Naming ANY output channel decides the matter for all of them: the
     * request is taken verbatim, including a channel the requestor
     * explicitly turned off, and a channel it did not name is not
     * forwarded. For a process of a job, the channels named true are the
     * ones that follow its own job's output - see
     * pmix_server_process_iof(). */
    *inherit = !(stdout_found || stderr_found || stddiag_found);

    if (PMIX_PEER_IS_TOOL(peer)) {
        /* if the requestor is a tool, we default to forwarding all
         * output IO channels. A tool is not a member of a job, so it has
         * no parent whose settings it could inherit - this default IS its
         * setting, and it is what a launcher such as prun relies on. */
        if (!stdout_found) {
            *channels |= PMIX_FWD_STDOUT_CHANNEL;
        }
        if (!stderr_found) {
            *channels |= PMIX_FWD_STDERR_CHANNEL;
        }
        if (!stddiag_found) {
            *channels |= PMIX_FWD_STDDIAG_CHANNEL;
        }
        *inherit = false;
    }
}

static const struct {
    const char *key;
    pmix_iof_channel_t channel;
} output_channels[] = {
    {PMIX_FWD_STDOUT, PMIX_FWD_STDOUT_CHANNEL},
    {PMIX_FWD_STDERR, PMIX_FWD_STDERR_CHANNEL},
    {PMIX_FWD_STDDIAG, PMIX_FWD_STDDIAG_CHANNEL},
};
#define PMIX_NUM_OUTPUT_CHANNELS (sizeof(output_channels) / sizeof(output_channels[0]))

static bool is_output_channel(const char *key)
{
    size_t k;

    for (k = 0; k < PMIX_NUM_OUTPUT_CHANNELS; k++) {
        if (PMIx_Check_key(key, output_channels[k].key)) {
            return true;
        }
    }
    return false;
}

pmix_status_t pmix_server_state_channels(pmix_iof_channel_t channels,
                                         pmix_info_t **info, size_t *ninfo)
{
    pmix_info_t *old = *info, *new;
    size_t n, m, k, nold = *ninfo;
    bool named = false, flag;

    for (n = 0; n < nold && !named; n++) {
        named = is_output_channel(old[n].key);
    }
    if (!named) {
        return PMIX_SUCCESS;
    }
    new = PMIx_Info_create(nold + PMIX_NUM_OUTPUT_CHANNELS);
    if (NULL == new) {
        return PMIX_ERR_NOMEM;
    }
    /* moved, not copied - see stamp_requester */
    m = 0;
    for (n = 0; n < nold; n++) {
        if (is_output_channel(old[n].key)) {
            PMIx_Info_destruct(&old[n]);
            continue;
        }
        memcpy(&new[m], &old[n], sizeof(pmix_info_t));
        ++m;
    }
    for (k = 0; k < PMIX_NUM_OUTPUT_CHANNELS; k++) {
        flag = (0 != (channels & output_channels[k].channel));
        PMIx_Info_load(&new[m], output_channels[k].key, &flag, PMIX_BOOL);
        ++m;
    }
    free(old);
    *info = new;
    *ninfo = m;
    return PMIX_SUCCESS;
}

/* Completion callback for a spawn we fork/exec'd ourselves. pfexec calls
 * this with the caddy IT owns (and releases on return), so all it does is
 * hand the result to the normal server completion path, which owns the
 * caddy holding the requester's callback and does the IOF registration
 * the requester asked for. */
static void pfexec_spcbfunc(pmix_status_t status, char nspace[], void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;

    pmix_server_spcbfunc(status, nspace, cd);
}

pmix_status_t pmix_server_spawn(pmix_peer_t *peer, pmix_buffer_t *buf,
                                pmix_spawn_cbfunc_t cbfunc,
                                void *cbdata)
{
    pmix_setup_caddy_t *cd, *fcd;
    int32_t cnt;
    pmix_status_t rc;
    pmix_proc_t proc;

    pmix_output_verbose(2, pmix_server_globals.spawn_output,
                        "recvd SPAWN from %s",
                        PMIX_PNAME_PRINT(&peer->info->pname));

    /* Our host is the first choice. Failing that we can still service the
     * request if we are able to fork/exec it ourselves: a launcher that
     * has no server attached is expected to launch locally rather than
     * refuse (the same rule PMIx_Spawn applies to a launcher's own
     * requests). pfexec is opened only by a launcher or scheduler tool,
     * so this flag is exactly the "can I fork/exec" question - a plain
     * PMIx server never has it set and its behavior is unchanged. */
    if (NULL == pmix_host_server.spawn && !pmix_pfexec_globals.initialized) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    /* A launcher attached to a server of its own once relayed the request
     * there, under its own identity and with nobody deciding whether it
     * should. It no longer does: passing a request on is the host's
     * policy, and with no host to ask there is nobody to make it. Nor
     * does it start the job here instead - the requester asked for the
     * system the launcher is attached to, not for a local launch */
    if (NULL == pmix_host_server.spawn && pmix_atomic_check_bool(&pmix_globals.connected)) {
        pmix_output_verbose(2, pmix_server_globals.spawn_output,
                            "refusing SPAWN: no host to pass it to");
        return PMIX_ERR_NOT_SUPPORTED;
    }
    /* Without a host, the children are started by this process, as this
     * process's user - so only a peer of that same user may ask for it */
    if (NULL == pmix_host_server.spawn &&
        (NULL == peer->info || peer->info->uid != geteuid())) {
        pmix_output_verbose(2, pmix_server_globals.spawn_output,
                            "refusing SPAWN: requestor is not our user");
        return PMIX_ERR_NO_PERMISSIONS;
    }

    /* setup */
    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(peer);
    cd->peer = peer;
    cd->spcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* unpack the number of job-level directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }
    /* screen the count before it sizes an allocation - see the note in
     * pmix_server_publish. The parser below also walks this size_t rather
     * than the int32_t the unpack consumed */
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        rc = screen_nested_identity(cd->info, cd->ninfo, false, false);
        if (PMIX_SUCCESS != rc) {
            pmix_output_verbose(2, pmix_server_globals.spawn_output,
                                "refusing SPAWN: an identity below the top level");
            goto cleanup;
        }
        /* a user or group given by name - an owner, or an entry of the
         * job's access list - is resolved here, where it enters */
        {
            pmix_info_t *resolved = NULL;
            size_t nresolved = 0;

            rc = pmix_server_normalize_ids(cd->info, cd->ninfo, &resolved, &nresolved);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto cleanup;
            }
            if (NULL != resolved) {
                PMIX_INFO_FREE(cd->info, cd->ninfo);
                cd->info = resolved;
                cd->ninfo = nresolved;
            }
        }
    }
    /* run a quick check of the directives to see if any IOF
     * requests were included so we can set that up now - helps
     * to catch any early output - and a request for notification
     * of job termination so we can setup the event registration.
     *
     * This runs even when the request carried no directives at all,
     * which is a legal spawn (PMIx_Spawn(NULL, 0, ...)) and NOT the
     * same thing as a request that asked for no forwarding. Naming no
     * channel is precisely what decides the two defaults the parser
     * exists to apply: a client's child inherits its parent's
     * forwarding, and a tool's child gets every output channel because
     * a tool has no parent to inherit from. Skipping the parse left
     * both at the caddy's constructed state - forward nothing, inherit
     * nothing - so a tool such as prun that spawned without directives
     * never saw a line of its job's output. Both call sites in
     * PMIx_Spawn_nb parse unconditionally for the same reason. */
    pmix_server_spawn_parser(peer, &cd->channels, &cd->flags,
                             &cd->inherit_iof, cd->info, cd->ninfo);
    cd->iof_to_requester = PMIX_PEER_IS_TOOL(peer);
    rc = screen_file_writer(peer, cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    rc = pmix_server_state_channels(cd->channels, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    /* unpack the number of apps */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->napps, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* the same screen: PMIx_App_create multiplies and constructs exactly
     * as PMIx_Info_create does, and scaddes walks this size_t when it
     * frees the array */
    cnt = cd->napps;
    if (!pmix_bfrop_count_fits(buf, cd->napps, PMIX_APP)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* unpack the array of apps */
    if (0 < cd->napps) {
        PMIX_APP_CREATE(cd->apps, cd->napps);
        if (NULL == cd->apps) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        cnt = cd->napps;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->apps, &cnt, PMIX_APP);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }
    /* mark that we created the data */
    cd->copied = true;

    if (NULL != pmix_host_server.spawn) {
        /* whether the identity is one a relay passes on - judged before it
         * is stamped */
        bool relayed = pmix_server_request_relayed(peer, cd->info, cd->ninfo);

        /* pass the requester's identity to the host */
        rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        /* ...and whether it is a tool or a client. The name alone cannot
         * say: a tool started by one of a job's processes inherits that
         * process's identity, and its launch is not that process's spawn */
        rc = pmix_server_add_requester_type(peer, &cd->info, &cd->ninfo, relayed);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        /* call the local server */
        PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, peer->info->pname.rank);
        PMIX_HOST_UPCALL(rc, spawn, spawn, pmix_server_spcbfunc, cd, &proc, cd->info,
                         cd->ninfo, cd->apps, cd->napps);
        /* PMIX_OPERATION_SUCCEEDED cannot express this operation's result -
         * the namespace of the job that was started, which comes back
         * through the callback we always supply. Left alone it would reach
         * the requesting client as a synthesized status-only reply, which
         * that client reads as a success carrying no namespace */
        if (PMIX_UNLIKELY(PMIX_OPERATION_SUCCEEDED == rc)) {
            pmix_show_help("help-pmix-server.txt", "atomic-completion-unsupported",
                           true, "PMIx_Spawn from a client");
            rc = PMIX_ERR_NOT_SUPPORTED;
        }
    } else {
        /* No host to ask, so fork/exec it ourselves. pfexec takes a caddy
         * of its own and releases it when the spawn completes, so give it
         * a second one that BORROWS this one's apps and directives -
         * "copied" stays false on it so its destructor leaves them to
         * "cd", which owns them and outlives it. */
        fcd = PMIX_NEW(pmix_setup_caddy_t);
        if (NULL == fcd) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        fcd->info = cd->info;
        fcd->ninfo = cd->ninfo;
        fcd->apps = cd->apps;
        fcd->napps = cd->napps;
        /* what the parser above worked out about output - pfexec reads
         * it to decide which of the child's streams to write, which the
         * request asked to be silent, and whether it named any channel
         * at all. Only these two: the formatting flags reach the spawned
         * namespace through the job description pfexec registers, and
         * copying them here would hand a second caddy the file and
         * directory strings this one frees. */
        fcd->channels = cd->channels;
        fcd->inherit_iof = cd->inherit_iof;
        fcd->spcbfunc = pfexec_spcbfunc;
        fcd->cbdata = cd;
        rc = pmix_pfexec_base_spawn_job(fcd);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(fcd);
        }
    }

cleanup:
    if (PMIX_SUCCESS != rc) {
        if (NULL != cd->info) {
            PMIX_INFO_FREE(cd->info, cd->ninfo);
        }
        if (NULL != cd->apps) {
            PMIX_APP_FREE(cd->apps, cd->napps);
        }
        PMIX_RELEASE(cd);
    }
    return rc;
}

/**** WHAT THE HOST IS ASKED - see pmix_server_ops.h ****/

typedef struct {
    union {
        pmix_op_cbfunc_t op;
        pmix_info_cbfunc_t info;
        pmix_modex_cbfunc_t modex;
        pmix_lookup_cbfunc_t lookup;
        pmix_spawn_cbfunc_t spawn;
        pmix_credential_cbfunc_t cred;
        pmix_validation_cbfunc_t valid;
    } cbfunc;
    void *cbdata;
} host_request_t;

/* an answer being delivered, on the stack of the thread delivering it */
typedef struct host_answer {
    struct host_answer *next;
    pthread_t thread;
    host_request_t req;
} host_answer_t;

static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t host_cond = PTHREAD_COND_INITIALIZER;
static host_answer_t *host_answers = NULL;
static pmix_hash_table_t host_requests;
static bool host_requests_open = false;
/* never starts over, so that an old answer cannot find a new record */
static uintptr_t host_last_request = 0;

void pmix_host_requests_open(void)
{
    pthread_mutex_lock(&host_lock);
    if (!host_requests_open) {
        PMIX_CONSTRUCT(&host_requests, pmix_hash_table_t);
        pmix_hash_table_init(&host_requests, 256);
        host_requests_open = true;
    }
    pthread_mutex_unlock(&host_lock);
}

/* with the lock held: is another thread delivering an answer? */
static bool answers_elsewhere(void)
{
    host_answer_t *ans;

    for (ans = host_answers; NULL != ans; ans = ans->next) {
        if (!pthread_equal(ans->thread, pthread_self())) {
            return true;
        }
    }
    return false;
}

void pmix_host_requests_close(void)
{
    uint64_t key;
    void *value, *node;
    int rc;

    pthread_mutex_lock(&host_lock);
    if (host_requests_open) {
        host_requests_open = false;
        rc = pmix_hash_table_get_first_key_uint64(&host_requests, &key, &value, &node);
        while (PMIX_SUCCESS == rc) {
            free(value);
            rc = pmix_hash_table_get_next_key_uint64(&host_requests, &key, &value, node, &node);
        }
        PMIX_DESTRUCT(&host_requests);
    }
    /* not for one on our own thread: that is the callback we were called
     * from */
    while (answers_elsewhere()) {
        pthread_cond_wait(&host_cond, &host_lock);
    }
    pthread_mutex_unlock(&host_lock);
}

/* Where a request's record goes in the table. A number is its own hash, and
 * these are consecutive: in one unbroken run of slots, taking the first out
 * moves all of the others. No two numbers give the same key */
static uint64_t request_key(uint64_t id)
{
    id = (id ^ (id >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    id = (id ^ (id >> 27)) * UINT64_C(0x94d049bb133111eb);
    return id ^ (id >> 31);
}

static void *add_request(const host_request_t *request)
{
    host_request_t *req = (host_request_t *) malloc(sizeof(*req));
    uintptr_t id;

    if (NULL == req) {
        return NULL;
    }
    *req = *request;
    pthread_mutex_lock(&host_lock);
    if (0 == ++host_last_request) {
        ++host_last_request;
    }
    id = host_last_request;
    if (!host_requests_open) {
        /* being finalized: the answer will find nothing */
        free(req);
    } else if (PMIX_SUCCESS != pmix_hash_table_set_value_uint64(&host_requests,
                                                                request_key(id), req)) {
        free(req);
        id = 0;
    }
    pthread_mutex_unlock(&host_lock);
    return (void *) id;
}

#define HOST_REQUEST(_kind, _type)                                                        \
    void *pmix_host_request_##_kind(_type cbfunc, void *cbdata)                           \
    {                                                                                     \
        host_request_t req = {.cbfunc._kind = cbfunc, .cbdata = cbdata};                  \
        return add_request(&req);                                                         \
    }

HOST_REQUEST(op, pmix_op_cbfunc_t)
HOST_REQUEST(info, pmix_info_cbfunc_t)
HOST_REQUEST(modex, pmix_modex_cbfunc_t)
HOST_REQUEST(lookup, pmix_lookup_cbfunc_t)
HOST_REQUEST(spawn, pmix_spawn_cbfunc_t)
HOST_REQUEST(cred, pmix_credential_cbfunc_t)
HOST_REQUEST(valid, pmix_validation_cbfunc_t)

/* with the lock held: take a request's record, if there is one */
static bool take_request(void *cbdata, host_request_t *req)
{
    void *value;
    const uint64_t key = request_key((uintptr_t) cbdata);

    if (!host_requests_open || NULL == cbdata ||
        PMIX_SUCCESS != pmix_hash_table_get_value_uint64(&host_requests, key, &value)) {
        return false;
    }
    pmix_hash_table_remove_value_uint64(&host_requests, key);
    *req = *(host_request_t *) value;
    free(value);
    return true;
}

pmix_status_t pmix_host_requested(void *hostreq, pmix_status_t rc)
{
    host_request_t req;

    if (PMIX_SUCCESS == rc) {
        /* the record may be gone: the host may have answered already */
        return PMIX_SUCCESS;
    }
    pthread_mutex_lock(&host_lock);
    (void) take_request(hostreq, &req);
    pthread_mutex_unlock(&host_lock);
    return rc;
}

/* the host has answered: is there still somebody to tell? */
static bool begin_answer(void *cbdata, host_answer_t *ans)
{
    bool found;

    pthread_mutex_lock(&host_lock);
    found = take_request(cbdata, &ans->req);
    if (found) {
        ans->thread = pthread_self();
        ans->next = host_answers;
        host_answers = ans;
    }
    pthread_mutex_unlock(&host_lock);
    return found;
}

static void end_answer(host_answer_t *ans)
{
    host_answer_t **ptr;

    pthread_mutex_lock(&host_lock);
    for (ptr = &host_answers; ans != *ptr; ptr = &(*ptr)->next) {
        continue;
    }
    *ptr = ans->next;
    pthread_cond_broadcast(&host_cond);
    pthread_mutex_unlock(&host_lock);
}

void pmix_host_answer_op(pmix_status_t status, void *cbdata)
{
    host_answer_t ans;

    if (begin_answer(cbdata, &ans)) {
        if (NULL != ans.req.cbfunc.op) {
            ans.req.cbfunc.op(status, ans.req.cbdata);
        }
        end_answer(&ans);
    }
}

void pmix_host_answer_info(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                           pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    host_answer_t ans;
    bool found = begin_answer(cbdata, &ans);

    if (found && NULL != ans.req.cbfunc.info) {
        ans.req.cbfunc.info(status, info, ninfo, ans.req.cbdata, release_fn, release_cbdata);
    } else if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    if (found) {
        end_answer(&ans);
    }
}

void pmix_host_answer_modex(pmix_status_t status, const char *data, size_t ndata, void *cbdata,
                            pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    host_answer_t ans;
    bool found = begin_answer(cbdata, &ans);

    if (found && NULL != ans.req.cbfunc.modex) {
        ans.req.cbfunc.modex(status, data, ndata, ans.req.cbdata, release_fn, release_cbdata);
    } else if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    if (found) {
        end_answer(&ans);
    }
}

void pmix_host_answer_lookup(pmix_status_t status, pmix_pdata_t data[], size_t ndata,
                             void *cbdata)
{
    host_answer_t ans;

    if (begin_answer(cbdata, &ans)) {
        if (NULL != ans.req.cbfunc.lookup) {
            ans.req.cbfunc.lookup(status, data, ndata, ans.req.cbdata);
        }
        end_answer(&ans);
    }
}

void pmix_host_answer_spawn(pmix_status_t status, pmix_nspace_t nspace, void *cbdata)
{
    host_answer_t ans;

    if (begin_answer(cbdata, &ans)) {
        if (NULL != ans.req.cbfunc.spawn) {
            ans.req.cbfunc.spawn(status, nspace, ans.req.cbdata);
        }
        end_answer(&ans);
    }
}

void pmix_host_answer_cred(pmix_status_t status, pmix_byte_object_t *credential,
                           pmix_info_t info[], size_t ninfo, void *cbdata)
{
    host_answer_t ans;

    if (begin_answer(cbdata, &ans)) {
        if (NULL != ans.req.cbfunc.cred) {
            ans.req.cbfunc.cred(status, credential, info, ninfo, ans.req.cbdata);
        }
        end_answer(&ans);
    }
}

void pmix_host_answer_valid(pmix_status_t status, pmix_info_t info[], size_t ninfo,
                            void *cbdata)
{
    host_answer_t ans;

    if (begin_answer(cbdata, &ans)) {
        if (NULL != ans.req.cbfunc.valid) {
            ans.req.cbfunc.valid(status, info, ninfo, ans.req.cbdata);
        }
        end_answer(&ans);
    }
}
