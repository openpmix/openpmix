/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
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

#include "include/pmix.h"
#include "pmix_common.h"
#include "include/pmix_server.h"

#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/psensor/psensor.h"
#include "src/mca/pstat/pstat.h"
#include "src/mca/ptl/ptl.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/util/pmix_output.h"

#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"
#include "src/common/pmix_monitor.h"

static void query_cbfunc(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                         pmix_buffer_t *buf, void *cbdata);
static void acb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                pmix_release_cbfunc_t release_fn, void *release_cbdata);

/* The caddy's info array starts out as the monitor argument. A caller's
 * own argument is only borrowed, but one the server unpacked from a
 * client's request belongs to the caddy (infocopy) - so it has to be
 * freed, not just dropped, before the array is replaced by the results. */
static void drop_monitor_arg(pmix_cb_t *cb)
{
    if (cb->infocopy && NULL != cb->info) {
        PMIX_INFO_FREE(cb->info, cb->ninfo);
    }
    cb->info = NULL;
    cb->ninfo = 0;
    cb->infocopy = false;
}

static void relcbfunc(void *cbdata)
{
    pmix_cb_t *cd = (pmix_cb_t *) cbdata;

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix:monitor release callback");
    /* the caddy's proc array is not freed by the pmix_cb_t destructor,
     * so release it here - this is the common completion point for all
     * paths that hand the caddy to a callback (PMIX_PROC_FREE NULLs the
     * pointer, so it is safe against the error paths that already freed
     * it) */
    if (NULL != cd->proc) {
        PMIX_PROC_FREE(cd->proc, 1);
    }
    PMIX_RELEASE(cd);
}

/* terminal callback for the fire-and-forget case (server-side _nb call
 * with a NULL user cbfunc). It behaves as a well-mannered user callback
 * that ignores the returned info and simply invokes the release
 * function, which releases the caddy. We must NOT substitute acb here:
 * acb is the blocking copy-out callback, and pointing the caddy's
 * cbfunc at acb while setting cbdata to the caddy itself causes acb to
 * re-invoke itself (recursion / use-after-free) since acb only reaches
 * its PMIX_WAKEUP_THREAD terminal when cbfunc.infofn is NULL. */
static void mon_relcb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                      pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, info, ninfo, cbdata);

    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

pmix_status_t PMIx_Process_monitor(const pmix_info_t *monitor, pmix_status_t error,
                                   const pmix_info_t directives[], size_t ndirs,
                                   pmix_info_t **results, size_t *nresults)
{
    pmix_cb_t cb;
    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "%s pmix:monitor called",
                        PMIX_NAME_PRINT(&pmix_globals.myid));

    // init return values - screen the caller's pointers first, since
    // this is where we write through them
    if (NULL == results || NULL == nresults) {
        return PMIX_ERR_BAD_PARAM;
    }
    *results = NULL;
    *nresults = 0;

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Process_monitor"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    rc = PMIx_Process_monitor_nb(monitor, error, directives, ndirs, acb, &cb);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&cb);
        return rc;
    }

    /* wait for the operation to complete */
    PMIX_WAIT_THREAD(&cb.lock);
    rc = cb.status;
    if (0 < cb.ninfo) {
        *results = cb.info;
        *nresults = cb.ninfo;
        cb.info = NULL;
        cb.ninfo = 0;
    }
    PMIX_DESTRUCT(&cb);

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix:monitor completed");

    return rc;
}

/* The value carried by a target directive comes straight from the
 * caller, so its type must be confirmed before the union is read as a
 * data array - a mismatched type would otherwise be dereferenced as a
 * pointer. An absent array is legal and means "everywhere"; a value
 * that is not an array of the expected type is a bad parameter. */
static pmix_status_t target_array(const pmix_info_t *dir,
                                  pmix_data_type_t type,
                                  void **array, size_t *sz)
{
    *array = NULL;
    *sz = 0;

    if (PMIX_DATA_ARRAY != dir->value.type) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (NULL == dir->value.data.darray ||
        NULL == dir->value.data.darray->array ||
        0 == dir->value.data.darray->size) {
        /* nothing specified - the request covers everything */
        return PMIX_SUCCESS;
    }
    if (type != dir->value.data.darray->type) {
        return PMIX_ERR_BAD_PARAM;
    }
    *array = dir->value.data.darray->array;
    *sz = dir->value.data.darray->size;
    return PMIX_SUCCESS;
}

/* Did the host do its part of this request? One that takes no cancel
 * started nothing on other nodes either, so has none to end. It can say so
 * by what its function returns or in its answer */
static bool host_did_its_part(const pmix_cb_t *cb, pmix_status_t status)
{
    return PMIX_SUCCESS == status || PMIX_OPERATION_SUCCEEDED == status ||
           (PMIX_ERR_NOT_SUPPORTED == status &&
            PMIx_Check_key(cb->info->key, PMIX_MONITOR_CANCEL));
}

static void hostprocess(int sd, short args, void *cbdata)
{
    pmix_shift_caddy_t *scd = (pmix_shift_caddy_t*)cbdata;
    pmix_cb_t *cb2 = (pmix_cb_t*)scd->cbdata;
    pmix_cb_t *cb;
    pmix_info_t *info;
    size_t n, k, ninfo;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    if (cb2->copy) {
        // the local results are stored in cb2's info array
        cb = (pmix_cb_t*)cb2->cbdata;
        // combine the cached data with the new returned data
        ninfo = cb2->ninfo + scd->ninfo;
        PMIX_INFO_CREATE(info, ninfo);
        k = 0;
        for (n=0; n < cb2->ninfo; n++) {
            PMIX_INFO_XFER(&info[k], &cb2->info[n]);
            ++k;
        }
        for (n=0; n < scd->ninfo; n++) {
            PMIX_INFO_XFER(&info[k], &scd->info[n]);
            ++k;
        }
        // our part is good, but it is not all that was asked for
        if (!host_did_its_part(cb, scd->status)) {
            cb->status = PMIX_ERR_PARTIAL_SUCCESS;
        }

        // cb carries the original monitor argument, which the results
        // replace; it also carries all the user provided cbdata etc, so
        // let that continue along
        drop_monitor_arg(cb);
        cb->infocopy = true;
        cb->info = info;
        cb->ninfo = ninfo;

        PMIX_RELEASE(cb2);
        if (NULL != scd->cbfunc.relfn) {
            scd->cbfunc.relfn(scd->relcbdata);
        }
        if (NULL == cb->cbfunc.infofn) {
            PMIX_WAKEUP_THREAD(&cb->lock);
        } else {
            cb->cbfunc.infofn(cb->status, cb->info, cb->ninfo, cb->cbdata,
                              relcbfunc, (void*)cb);
        }
        PMIX_RELEASE(scd);
        return;
    }

    // if this isn't a local/remote op, then just locally process the data
    acb(scd->status, scd->info, scd->ninfo, scd->cbdata,
        scd->cbfunc.relfn, scd->relcbdata);

    PMIX_RELEASE(scd);
}

static void hostcb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                   pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    pmix_shift_caddy_t *scd;

    // this is in the host's thread, so we need to shift it
    scd = PMIX_NEW(pmix_shift_caddy_t);
    scd->status = status;
    scd->cbdata = cbdata;
    scd->info = info;
    scd->ninfo = ninfo;
    scd->cbfunc.relfn = release_fn;
    scd->relcbdata = release_cbdata;

    PMIX_THREADSHIFT(scd, hostprocess);
}

/* Answer the request, with whatever its caddy holds */
static void complete_request(pmix_cb_t *cb)
{
    if (NULL != cb->cbfunc.infofn) {
        /* relcbfunc holds the caddy's only reference and releases it */
        cb->cbfunc.infofn(cb->status, cb->info, cb->ninfo, cb->cbdata, relcbfunc, (void *) cb);
    } else {
        PMIX_WAKEUP_THREAD(&cb->lock);
    }
}

/* Our own part of a request is over. "cbdata" has the request, the event
 * code its monitor raises, and whether other nodes have a part in it too */
static void local_results(pmix_status_t status, pmix_info_t *results, size_t nresults,
                          void *cbdata)
{
    pmix_cb_t *cb2 = (pmix_cb_t *) cbdata;
    pmix_cb_t *cb = (pmix_cb_t *) cb2->cbdata;
    pmix_status_t error = cb2->status;

    if (PMIX_OPERATION_SUCCEEDED == status) {
        /* there is a sample, but the monitor it was the first of is over
         * already: started on other nodes now, nothing would end it there */
        status = PMIX_SUCCESS;
        cb2->copy = false;
    }
    cb->status = status;
    if (cb2->copy && (PMIX_SUCCESS == status || PMIX_ERR_PARTIAL_SUCCESS == status)) {
        // hold our results while the host collects the others - hostprocess()
        // puts them together
        cb2->infocopy = true;
        cb2->info = results;
        cb2->ninfo = nresults;
        PMIX_HOST_UPCALL(cb2->status, info, monitor, hostcb, cb2, cb->proc, cb->info, error,
                         cb->directives, cb->ndirs);
        if (PMIX_SUCCESS == cb2->status) {
            return;
        }
        /* it has nothing to add - our own part still answers the request */
        if (!host_did_its_part(cb, cb2->status)) {
            cb->status = PMIX_ERR_PARTIAL_SUCCESS;
        }
        cb2->infocopy = false;
        cb2->info = NULL;
        cb2->ninfo = 0;
    }
    PMIX_RELEASE(cb2);
    // the results, if any, replace the monitor argument
    drop_monitor_arg(cb);
    cb->infocopy = true;
    cb->info = results;
    cb->ninfo = nresults;
    complete_request(cb);
}

/* Are all processes of this job on our node? One that has ended is not
 * counted here any more, but puts none of the others elsewhere */
static bool job_is_local(const char *nspace)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE_STRICT(ns->nspace, nspace)) {
            return 0 < ns->nprocs && (ns->was_all_here || ns->nprocs == ns->nlocalprocs);
        }
    }
    return false;
}

/* Of the processes a request names, is any on our node, and is any not?
 * Ours are our clients, and the processes the host registered as such that
 * have not connected - one that never calls PMIx_Init is sampled as well.
 * They are gone through once, however many are named */
static pmix_status_t find_targets(const pmix_proc_t *procs, size_t nprocs, bool *local,
                                  bool *remote)
{
    pmix_proc_set_t clients;
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    pmix_peer_t *peer;
    pmix_status_t rc;
    size_t n;
    int k;

    rc = pmix_proc_set_init(&clients, pmix_server_globals.clients.size, true);
    for (k = 0; PMIX_SUCCESS == rc && k < pmix_server_globals.clients.size; k++) {
        peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, k);
        if (NULL != peer) {
            rc = pmix_proc_set_add(&clients, peer->info->pname.nspace, peer->info->pname.rank, k);
        }
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL == ns->nspace) {
            continue;
        }
        PMIX_LIST_FOREACH (info, &ns->ranks, pmix_rank_info_t) {
            if (PMIX_SUCCESS == rc) {
                rc = pmix_proc_set_add(&clients, ns->nspace, info->pname.rank, 0);
            }
        }
    }
    for (n = 0; PMIX_SUCCESS == rc && n < nprocs && (!*local || !*remote); n++) {
        if (!pmix_proc_set_match(&clients, procs[n].nspace, procs[n].rank, NULL)) {
            *remote = true;
            continue;
        }
        *local = true;
        /* "every rank" takes in those on other nodes */
        if (PMIx_Nspace_invalid(procs[n].nspace) ||
            (PMIX_RANK_WILDCARD == procs[n].rank && !job_is_local(procs[n].nspace))) {
            *remote = true;
        }
    }
    pmix_proc_set_fini(&clients);
    return rc;
}

void pmix_monitor_processing(int sd, short args, void *cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t*)cbdata, *cb2;
    pmix_status_t rc, error;
    pmix_proc_t *procs;
    size_t sz, m, n;
    pmix_peer_t *ptr;
    pmix_node_pid_t *ppid;
    char **hostnames;
    uint32_t *nids;
    bool local, remote, local_only;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    // the monitor argument is in cb->info
    // directives are in cb->directives

    local = false;
    remote = false;
    local_only = false;
    error = cb->status;

    // Liveness monitoring (heartbeat/file) is serviced by the psensor
    // framework rather than by pstat's resource-usage sampling, and it
    // watches the requesting process itself, so it has no local/remote
    // target to resolve. Offer the request to psensor first: it claims a
    // liveness monitor and returns the start status, or returns
    // PMIX_ERR_NOT_SUPPORTED when the monitor is none of its keys - in
    // which case we fall through to the resource-usage path below. The
    // sensors track the requesting peer, which must be one of our local
    // clients (recovered here from the requestor's procid).
    ptr = pmix_get_peer_object(&cb->proc[0]);
    if (NULL != ptr) {
        rc = pmix_psensor.start(ptr, error, cb->info, cb->directives, cb->ndirs);
        if (PMIX_ERR_NOT_SUPPORTED != rc) {
            // psensor claimed the request (started it, or failed trying).
            // A start returns only a status - there are no info results.
            cb->status = rc;
            if (NULL != cb->proc) {
                PMIX_PROC_FREE(cb->proc, 1);
            }
            if (cb->infocopy) {
                PMIX_INFO_FREE(cb->info, cb->ninfo);
                cb->info = NULL;
                cb->ninfo = 0;
                cb->infocopy = false;
            }
            goto complete;
        }
        // not a liveness monitor - fall through to the pstat path
    }

    /* A cancel names a monitor, not where it runs: the request that started
     * it may have reached other nodes, and only the host knows which. So
     * end what is ours, and let the host end the rest - unless it is the
     * host that is asking, for this node alone */
    if (PMIx_Check_key(cb->info->key, PMIX_MONITOR_CANCEL)) {
        local = true;
        remote = (NULL != pmix_host_server.monitor);
    }

    // see if the requested targets involve our node, or processes on
    // our local node
    for (n=0; n < cb->ndirs; n++) {
        if (PMIx_Check_key(cb->directives[n].key, PMIX_MONITOR_LOCAL_ONLY)) {
            local_only = PMIX_INFO_TRUE(&cb->directives[n]);
            continue;
        }

        if (PMIx_Check_key(cb->directives[n].key, PMIX_MONITOR_TARGET_PROCS)) {
            cb->status = target_array(&cb->directives[n], PMIX_PROC,
                                      (void**)&procs, &sz);
            if (PMIX_SUCCESS != cb->status) {
                goto complete;
            }
            // if there are no procs specified, then it is all procs everywhere
            if (NULL == procs) {
                local = true;
                remote = true;
                continue;
            }
            // are any of the procs local?
            cb->status = find_targets(procs, sz, &local, &remote);
            if (PMIX_SUCCESS != cb->status) {
                goto complete;
            }
            if (local && remote) {
                continue;
            }
            continue;
        }

        if (PMIx_Check_key(cb->directives[n].key, PMIX_MONITOR_TARGET_NODES)) {
            cb->status = target_array(&cb->directives[n], PMIX_STRING,
                                      (void**)&hostnames, &sz);
            if (PMIX_SUCCESS != cb->status) {
                goto complete;
            }
            // if there are no hosts specified, then it is all hosts everywhere
            if (NULL == hostnames) {
                local = true;
                remote = true;
                continue;
            }
            // is our node included?
            for (m=0; (!local || !remote) && m < sz; m++) {
                // see if this node is us
                if (NULL == hostnames[m]) {
                    continue;
                }
                if (pmix_check_local(hostnames[m])) {
                    local = true;
                } else {
                    remote = true;
                }
            }
            if (local && remote) {
                continue;
            }
            continue;
        }

        if (PMIx_Check_key(cb->directives[n].key, PMIX_MONITOR_TARGET_NODEIDS)) {
            cb->status = target_array(&cb->directives[n], PMIX_UINT32,
                                      (void**)&nids, &sz);
            if (PMIX_SUCCESS != cb->status) {
                goto complete;
            }
            // if there are no nodeIDs specified, then it is all hosts everywhere
            if (NULL == nids) {
                local = true;
                remote = true;
                continue;
            }
            // is our node included?
            for (m=0; (!local || !remote) && m < sz; m++) {
                // see if this node is us
                if (UINT32_MAX != nids[m] && nids[m] == pmix_globals.nodeid) {
                    local = true;
                } else {
                    remote = true;
                }
            }
            if (local && remote) {
                continue;
            }
            continue;
        }

        if (PMIx_Check_key(cb->directives[n].key, PMIX_MONITOR_TARGET_PIDS)) {
            cb->status = target_array(&cb->directives[n], PMIX_NODE_PID,
                                      (void**)&ppid, &sz);
            if (PMIX_SUCCESS != cb->status) {
                goto complete;
            }
            // if there are no host/pids specified, then it is all host/pids everywhere
            if (NULL == ppid) {
                local = true;
                remote = true;
                continue;
            }
            // is our node included?
            for (m=0; (!local || !remote) && m < sz; m++) {
                // see if this node is us
                // the nodeid of either may not have been given
                if ((UINT32_MAX != ppid[m].nodeid && ppid[m].nodeid == pmix_globals.nodeid) ||
                    pmix_check_local(ppid[m].hostname)) {
                    local = true;
                } else {
                    remote = true;
                }
            }
            if (local && remote) {
                continue;
            }
        }

    }

    // regardless of any targets, wherever among the directives they are
    if (local_only) {
        local = true;
        remote = false;
    }

    // if it involves other nodes or processes on other nodes,
    // then we must pass it to the host - check if we can do so
    if (remote && NULL == pmix_host_server.monitor) {
        /* nothing we can do */
        rc = PMIX_ERR_NOT_SUPPORTED;
        cb->status = rc;
        goto complete;
    }

    if (local || !remote) {
        // sample our own part first - the rest is done in local_results()
        cb2 = PMIX_NEW(pmix_cb_t);
        cb2->cbdata = cb;
        cb2->status = error;
        cb2->copy = remote;
        rc = pmix_pstat.query(cb->proc, cb->info, error, cb->directives, cb->ndirs,
                              local_results, cb2);
        if (PMIX_SUCCESS != rc) {
            // a cancel is done at once, and has nothing to report
            local_results((PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc, NULL, 0, cb2);
        }

    } else {
        // strictly remote participation, so pass it up - we already checked
        // for host-level support
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "pmix:monitor handed to RM");
        PMIX_HOST_UPCALL(cb->status, info, monitor, hostcb, cb, cb->proc, cb->info, error,
                         cb->directives, cb->ndirs);
        if (PMIX_SUCCESS != cb->status) {
            if (NULL != cb->proc) {
                PMIX_PROC_FREE(cb->proc, 1);
            }
            if (cb->infocopy) {
                PMIX_INFO_FREE(cb->info, cb->ninfo);
                cb->info = NULL;
                cb->ninfo = 0;
                cb->infocopy = false;
            }
            goto complete;
        }

    }

    // wait for callback
    return;

complete:
    complete_request(cb);
}

pmix_status_t PMIx_Process_monitor_nb(const pmix_info_t *monitor, pmix_status_t error,
                                       const pmix_info_t directives[], size_t ndirs,
                                       pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_buffer_t *msg;
    pmix_cmd_t cmd = PMIX_MONITOR_CMD;
    pmix_status_t rc;
    pmix_query_caddy_t *qcd;
    pmix_cb_t *cb;
    bool proxy;
    size_t n;

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix: monitor_nb called with status %s",
                        PMIx_Error_string(error));

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* sanity check */
    if (NULL == monitor) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* if we are the server, then we locally handle this */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {

        // makes no sense for server to send heartbeat
        if (PMIx_Check_key(monitor->key, PMIX_SEND_HEARTBEAT)) {
            return PMIX_ERR_BAD_PARAM;
        }
        // threadshift for internal access
        cb = PMIX_NEW(pmix_cb_t);
        PMIX_PROC_CREATE(cb->proc, 1);
        proxy = false;
        for (n=0; n < ndirs; n++) {
            if (PMIx_Check_key(directives[n].key, PMIX_MONITOR_PROXY)) {
                /* the value's type is under the caller's control, so
                 * confirm it before reading the union as a proc */
                if (PMIX_PROC != directives[n].value.type ||
                    NULL == directives[n].value.data.proc) {
                    PMIX_PROC_FREE(cb->proc, 1);
                    PMIX_RELEASE(cb);
                    return PMIX_ERR_BAD_PARAM;
                }
                memcpy(&cb->proc[0], directives[n].value.data.proc, sizeof(pmix_proc_t));
                proxy = true;
                break;
            }
        }
        if (!proxy) {
            memcpy(&cb->proc[0], &pmix_globals.myid, sizeof(pmix_proc_t));
        }
        cb->nprocs = 1;
        cb->infocopy = false;
        cb->info = (pmix_info_t*)monitor;
        cb->ninfo = 1;
        cb->status = error;
        cb->directives = (pmix_info_t*)directives;
        cb->ndirs = ndirs;
        if (NULL != cbfunc) {
            cb->cbfunc.infofn = cbfunc;
            cb->cbdata = cbdata;
        } else {
            cb->cbfunc.infofn = mon_relcb;
            cb->cbdata = NULL;
        }
        PMIX_THREADSHIFT(cb, pmix_monitor_processing);
        return PMIX_SUCCESS;
    }

    /* non-servers cannot perform the monitoring - we need to send
     * the request to our server, so check for connection */
    if (!pmix_atomic_check_bool(&pmix_globals.connected)) {
        return PMIX_ERR_UNREACH;
    }

    /* if the monitor is PMIX_SEND_HEARTBEAT, then send it. This
     * completes immediately, but the _nb contract still requires that
     * we report completion through the callback - without it a
     * blocking caller waits forever for a wakeup nobody will deliver */
    if (PMIX_CHECK_KEY(monitor, PMIX_SEND_HEARTBEAT)) {
        PMIx_Heartbeat();
        if (NULL != cbfunc) {
            cbfunc(PMIX_SUCCESS, NULL, 0, cbdata, NULL, NULL);
        }
        return PMIX_SUCCESS;
    }

    /* if we are a client, then relay this request to the server */
    msg = PMIX_NEW(pmix_buffer_t);
    /* pack the cmd */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* pack the monitor */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, monitor, 1, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* pack the error */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &error, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* pack the directives */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    if (0 < ndirs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, directives, ndirs, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            return rc;
        }
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    qcd = PMIX_NEW(pmix_query_caddy_t);
    qcd->cbfunc = cbfunc;
    qcd->cbdata = cbdata;

    /* threadshift to push the message into our event base to send to the server */
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, query_cbfunc, (void *) qcd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(msg);
        PMIX_RELEASE(qcd);
    }

    return rc;
}

void PMIx_Heartbeat(void)
{
    pmix_buffer_t *msg;
    pmix_status_t rc;

    /* we have no server to send to until we have been initialized, and
     * the send macro dereferences the peer without checking it */
    if (!pmix_atomic_check_bool(&pmix_globals.initialized) ||
        NULL == pmix_client_globals.myserver) {
        return;
    }

    /* a heartbeat is something a process sends *up* to the server that
     * is watching it. A server - and a tool that has not attached to
     * one - is its own "server", so there is nobody to hear it. The
     * message would loop back into our own matching code, find no
     * posted receive for the heartbeat tag, and be reported as an
     * unexpected message */
    if (pmix_globals.mypeer == pmix_client_globals.myserver) {
        return;
    }

    /* likewise if the connection to our server has been lost */
    if (!pmix_atomic_check_bool(&pmix_globals.connected)) {
        return;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return;
    }

    msg = PMIX_NEW(pmix_buffer_t);
    if (NULL == msg) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    // threadshift to push msg into our event base for transmission
    PMIX_PTL_SEND_ONEWAY(rc, pmix_client_globals.myserver, msg, PMIX_PTL_TAG_HEARTBEAT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
    }
}

static void query_cbfunc(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                         pmix_buffer_t *buf, void *cbdata)
{
    pmix_query_caddy_t *cd = (pmix_query_caddy_t *) cbdata;
    pmix_status_t rc;
    pmix_cb_t *results;
    int cnt;
    PMIX_HIDE_UNUSED_PARAMS(hdr);

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix:monitor cback from server with %d bytes",
                        (int) buf->bytes_used);

    /* a zero-byte buffer indicates that this recv is being
     * completed due to a lost connection */
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        /* release the caller */
        if (NULL != cd->cbfunc) {
            cd->cbfunc(PMIX_ERR_COMM_FAILURE, NULL, 0, cd->cbdata, NULL, NULL);
        }
        PMIX_RELEASE(cd);
        return;
    }

    results = PMIX_NEW(pmix_cb_t);

    /* unpack the status */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &results->status, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        results->status = rc;
        goto complete;
    }
    if (PMIX_SUCCESS != results->status &&
        PMIX_ERR_PARTIAL_SUCCESS != results->status) {
        goto complete;
    }

    /* unpack any returned data */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &results->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc && PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_ERROR_LOG(rc);
        results->status = rc;
        results->ninfo = 0;
        goto complete;
    }
    /* the buffer must hold that many packed infos before the count
     * sizes an allocation */
    cnt = results->ninfo;
    if (!pmix_bfrop_count_fits(buf, results->ninfo, PMIX_INFO)) {
        results->status = PMIX_ERR_BAD_PARAM;
        results->ninfo = 0;
        goto complete;
    }
    if (0 < results->ninfo) {
        results->infocopy = true;
        PMIX_INFO_CREATE(results->info, results->ninfo);
        if (NULL == results->info) {
            results->status = PMIX_ERR_NOMEM;
            results->ninfo = 0;
            goto complete;
        }
        cnt = results->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, results->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            results->status = rc;
            goto complete;
        }
    }

complete:
    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix:monitor cback from server releasing");
    /* release the caller */
    if (NULL != cd->cbfunc) {
        cd->cbfunc(results->status, results->info, results->ninfo,
                   cd->cbdata, relcbfunc, results);
    } else {
        PMIX_RELEASE(results);
    }
    PMIX_RELEASE(cd);
}

static void acb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t *) cbdata;
    size_t n;

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix:monitor acb cback");

    cb->status = status;
    /* the monitor argument is replaced by the results */
    drop_monitor_arg(cb);
    if (0 < ninfo && NULL != info) {
        // we ignore the info that was provided as that data belongs
        // to the original caller
        cb->infocopy = true;
        PMIX_INFO_CREATE(cb->info, ninfo);
        cb->ninfo = (NULL == cb->info) ? 0 : ninfo;
        for (n = 0; n < cb->ninfo; n++) {
            PMIX_INFO_XFER(&cb->info[n], &info[n]);
        }
    }

    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    if (NULL == cb->cbfunc.infofn) {
        PMIX_WAKEUP_THREAD(&cb->lock);
    } else {
        cb->cbfunc.infofn(cb->status, cb->info, cb->ninfo, cb->cbdata,
                          relcbfunc, (void*)cb);
    }
}

