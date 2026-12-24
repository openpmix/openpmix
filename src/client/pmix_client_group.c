/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014      Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2024      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "src/include/pmix_prefetch.h"

#include "src/include/pmix_stdint.h"

#include "include/pmix.h"

#include "src/include/pmix_globals.h"
#include "src/mca/gds/base/base.h"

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
#include <event.h>

#include "src/class/pmix_list.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/gds.h"
#include "src/mca/ptl/ptl.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"

#include "src/server/pmix_server_ops.h"
#include "src/client/pmix_client_ops.h"

/* define a tracking object for group operations */
typedef struct pmix_group_tracker {
    pmix_list_item_t super;
    pmix_lock_t lock;
    pmix_status_t status;
    size_t ref;
    char *grpid;
    /* for the leader watch, the one process being watched: the leader whose
     * loss would strand a pending PMIx_Group_join (see setup_leader_watch) */
    pmix_proc_t *members;
    size_t nmembers;
    /* whether PMIX_GROUP_NOTIFY_TERMINATION was requested at construct time;
     * carried into the persistent pmix_group_t so it can be re-applied to the
     * later destruct (see add_group / PMIx_Group_destruct_nb). */
    bool notterm;
    /* set once a watch has completed its caller, so neither a second
     * matching event nor the registration ack completes it again */
    bool completed;
    pmix_info_t *info;
    size_t ninfo;
    pmix_info_t *results;
    size_t nresults;
    pmix_op_cbfunc_t opcbfunc;
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
    /* for a request that a watch completes the caller of, that watch, with
     * a reference on it: the server may refuse the request */
    struct pmix_group_tracker *watch;
} pmix_group_tracker_t;

static void gtcon(pmix_group_tracker_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->status = PMIX_SUCCESS;
    p->ref = SIZE_MAX;
    p->grpid = NULL;
    p->members = NULL;
    p->nmembers = 0;
    p->notterm = false;
    p->completed = false;
    p->info = NULL;
    p->ninfo = 0;
    p->results = NULL;
    p->nresults = 0;
    p->cbfunc = NULL;
    p->opcbfunc = NULL;
    p->cbdata = NULL;
    p->watch = NULL;
}
static void gtdes(pmix_group_tracker_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    if (NULL != p->members) {
        PMIX_PROC_FREE(p->members, p->nmembers);
    }
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (NULL != p->results) {
        PMIX_INFO_FREE(p->results, p->nresults);
    }
    if (NULL != p->grpid) {
        free(p->grpid);
        p->grpid = NULL;
    }
    if (NULL != p->watch) {
        PMIX_RELEASE(p->watch);
    }
}
PMIX_CLASS_INSTANCE(pmix_group_tracker_t, pmix_list_item_t, gtcon, gtdes);

/* A request that must not reach our server until the construct watch that
 * completes its caller is live - see setup_leader_watch. It owns nothing:
 * whoever last holds it releases the message and send cbdata explicitly. */
typedef struct {
    pmix_object_t super;
    /* the watch this request waits behind - valid only in a successful
     * registration callback, since a failed registration releases it */
    pmix_group_tracker_t *watch;
    pmix_buffer_t *msg;
    pmix_ptl_cbfunc_t sendfn;
    pmix_group_tracker_t *sendcbdata;
    /* the caller's completion, copied so a failed registration can still
     * report to it after the watch holding the original is gone */
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
} watch_send_t;

static void wscon(watch_send_t *p)
{
    p->watch = NULL;
    p->msg = NULL;
    p->sendfn = NULL;
    p->sendcbdata = NULL;
    p->cbfunc = NULL;
    p->cbdata = NULL;
}
static PMIX_CLASS_INSTANCE(watch_send_t, pmix_object_t, wscon, NULL);

/* callback for wait completion */
static bool names_nonparticipants(const pmix_info_t *results, size_t nresults);
static void construct_cbfunc(struct pmix_peer_t *pr,
                             pmix_ptl_hdr_t *hdr,
                             pmix_buffer_t *buf,
                             void *cbdata);
static void destruct_cbfunc(struct pmix_peer_t *pr,
                            pmix_ptl_hdr_t *hdr,
                            pmix_buffer_t *buf,
                            void *cbdata);
static void op_cbfunc(pmix_status_t status, void *cbdata);
static void op_cbfunc_rel(pmix_status_t status, void *cbdata);
static void join_cbfunc(struct pmix_peer_t *pr, pmix_ptl_hdr_t *hdr,
                        pmix_buffer_t *buf, void *cbdata);
static void invite_cbfunc(struct pmix_peer_t *pr, pmix_ptl_hdr_t *hdr,
                          pmix_buffer_t *buf, void *cbdata);
static pmix_status_t setup_leader_watch(const char *grp, const pmix_proc_t *leader,
                                        pmix_info_cbfunc_t cbfunc, void *cbdata,
                                        watch_send_t *send);

static void info_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                        pmix_release_cbfunc_t release_fn, void *release_cbdata);
static pmix_status_t add_group(const char *grpid,
                               size_t ctxid, bool notterm,
                               pmix_proc_t *members, size_t nmembers);

/* Store the endpoint data a group's members contributed - the inverse of
 * get_endpts() above, and the client-side twin of
 * pmix_server_process_grpinfo(), which does this job on the server for the
 * collective construct path.
 *
 * Each contribution is one PMIX_PROC_INFO_ARRAY shaped exactly as
 * get_endpts() built it: the contributor's PMIX_PROCID first, the
 * PMIX_DATA_SCOPE its values were fetched at second, and that process's own
 * puts after. Anything else in the array we are handed is ignored.
 *
 * When the group was assigned a context ID, each value is stored as a
 * PMIX_QUALIFIED_VALUE tagged with it, so the same key from the same process
 * in two different groups does not collide - the shape the collective path
 * already stores. Without an ID there is nothing to qualify with, so the
 * values are stored plain, which is where a PMIx_Get carrying no group
 * qualifier looks for them.
 *
 * All of this arrived in an event from another process, so no part of its
 * shape is ours to assume. A contribution we cannot make sense of is skipped
 * rather than failed: the construct has already completed by the time we are
 * called, and the members that did send usable data should stay usable. */
static bool in_membership(const pmix_proc_t *proc, const pmix_proc_t *members,
                          size_t nmembers);

static void store_endpts(const pmix_info_t info[], size_t ninfo, size_t ctxid,
                         const pmix_proc_t *members, size_t nmembers)
{
    size_t n, m, nel;
    pmix_info_t *iptr, *piptr;
    pmix_proc_t procid;
    pmix_kval_t kp;
    pmix_value_t val;
    pmix_data_array_t darray;
    pmix_status_t rc;

    if (NULL == info) {
        return;
    }
    /* a stack kval whose key and value are borrowed on both arms below - the
     * datastore deep-copies what it is given, so nothing here is handed over
     * and this must never be destructed */
    PMIX_CONSTRUCT(&kp, pmix_kval_t);

    for (n = 0; n < ninfo; n++) {
        if (!PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY)) {
            continue;
        }
        if (PMIX_DATA_ARRAY != info[n].value.type ||
            NULL == info[n].value.data.darray ||
            PMIX_INFO != info[n].value.data.darray->type ||
            NULL == info[n].value.data.darray->array ||
            0 == info[n].value.data.darray->size) {
            continue;
        }
        iptr = (pmix_info_t *) info[n].value.data.darray->array;
        nel = info[n].value.data.darray->size;
        /* the contributor names itself in the first position */
        if (!PMIX_CHECK_KEY(&iptr[0], PMIX_PROCID) ||
            PMIX_PROC != iptr[0].value.type ||
            NULL == iptr[0].value.data.proc) {
            continue;
        }
        memcpy(&procid, iptr[0].value.data.proc, sizeof(pmix_proc_t));
        /* only a member of the group contributes to it */
        if (!in_membership(&procid, members, nmembers)) {
            continue;
        }
        if (PMIX_CHECK_PROCID(&procid, &pmix_globals.myid) && SIZE_MAX == ctxid) {
            /* our own contribution, and with no ID to qualify it there is
             * nothing to add: it is already in our store, plain, exactly as
             * PMIx_Put left it. With an ID there is something to add - the
             * qualified copy - and pmix_server_process_grpinfo() makes it for
             * every contributor on the collective path, our own process
             * included. Skipping ourselves here left a member able to fetch
             * every peer's key under the group qualifier but not its own. */
            continue;
        }
        for (m = 1; m < nel; m++) {
            if (PMIX_CHECK_KEY(&iptr[m], PMIX_DATA_SCOPE)) {
                /* describes the contribution rather than being part of it */
                continue;
            }
            if (SIZE_MAX == ctxid) {
                kp.key = iptr[m].key;
                kp.value = &iptr[m].value;
                PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &procid, PMIX_GLOBAL, &kp);
            } else {
                PMIX_DATA_ARRAY_CONSTRUCT(&darray, 2, PMIX_INFO);
                piptr = (pmix_info_t *) darray.array;
                if (NULL == piptr) {
                    PMIX_DATA_ARRAY_DESTRUCT(&darray);
                    continue;
                }
                /* the value itself first, then the qualifier that scopes it */
                PMIX_INFO_XFER(&piptr[0], &iptr[m]);
                PMIX_INFO_LOAD(&piptr[1], PMIX_GROUP_CONTEXT_ID, &ctxid, PMIX_SIZE);
                PMIX_INFO_SET_QUALIFIER(&piptr[1]);
                kp.key = PMIX_QUALIFIED_VALUE;
                kp.value = &val;
                val.type = PMIX_DATA_ARRAY;
                val.data.darray = &darray;
                PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &procid, PMIX_GLOBAL, &kp);
                PMIX_DATA_ARRAY_DESTRUCT(&darray);
            }
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
            }
        }
    }
}

static pmix_status_t construct_msg(pmix_buffer_t *msg,
                                   const char *grp,
                                   const pmix_proc_t *procs, size_t nprocs,
                                   const pmix_info_t *info, size_t ninfo)
{
    pmix_status_t rc;
    pmix_cmd_t cmd = PMIX_GROUP_CONSTRUCT_CMD;
    pmix_info_t *icopy, *iarray, *iptr;
    pmix_data_array_t *darray;
    size_t sz, n, m, niarray;

    /* pack the cmd */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* pack the group ID */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &grp, 1, PMIX_STRING);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* pack the number of procs */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &nprocs, 1, PMIX_SIZE);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    if (0 < nprocs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, procs, nprocs, PMIX_PROC);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }

    /* Our own puts are no longer sent from here. What a process has made
     * public is what it committed, and our server holds that on this
     * rank's modex log - it builds our contribution from there when it
     * handles this request, which also keeps anything we never committed
     * out of the exchange. */
    sz = ninfo;
    PMIX_INFO_CREATE(icopy, sz);
    if (PMIX_UNLIKELY(0 < sz && NULL == icopy)) {
        return PMIX_ERR_NOMEM;
    }

    // check for group info
    for (n=0; n < ninfo; n++) {
        /* PMIX_GROUP_INFO carries an array of pmix_info_t, but it comes
         * straight from the caller, so verify that is really what is in it
         * before indexing - the "is the first entry our procID?" test below
         * used to read iarray[0] out of whatever the union happened to hold,
         * including a NULL darray or a zero-length array */
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_INFO) &&
            PMIX_DATA_ARRAY == info[n].value.type &&
            NULL != info[n].value.data.darray &&
            PMIX_INFO == info[n].value.data.darray->type &&
            NULL != info[n].value.data.darray->array &&
            0 < info[n].value.data.darray->size) {
            iarray = (pmix_info_t*)info[n].value.data.darray->array;
            niarray = info[n].value.data.darray->size;
            // check if the first entry is our procID
            if (PMIX_PROC != iarray[0].value.type) {
                // we need to add our ID to the beginning of the array
                PMIX_INFO_CREATE(iptr, niarray+1);
                if (PMIX_UNLIKELY(NULL == iptr)) {
                    PMIX_INFO_FREE(icopy, sz);
                    return PMIX_ERR_NOMEM;
                }
                PMIX_INFO_LOAD(&iptr[0], PMIX_PROCID, &pmix_globals.myid, PMIX_PROC);
                for (m=0; m < niarray; m++) {
                    PMIX_INFO_XFER(&iptr[m+1], &iarray[m]);
                }
                darray = (pmix_data_array_t*)pmix_malloc(sizeof(pmix_data_array_t));
                if (PMIX_UNLIKELY(NULL == darray)) {
                    PMIX_INFO_FREE(iptr, niarray + 1);
                    PMIX_INFO_FREE(icopy, sz);
                    return PMIX_ERR_NOMEM;
                }
                PMIx_Load_key(icopy[n].key, PMIX_GROUP_INFO);
                icopy[n].value.type = PMIX_DATA_ARRAY;
                icopy[n].value.data.darray = darray;
                darray->type = PMIX_INFO;
                darray->array = iptr;
                darray->size = niarray + 1;
            } else {
                PMIX_INFO_XFER(&icopy[n], &info[n]);
            }
        } else {
            PMIX_INFO_XFER(&icopy[n], &info[n]);
        }
    }

    /* pack the info structs */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &sz, 1, PMIX_SIZE);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_INFO_FREE(icopy, sz);
        return rc;
    }
    if (0 < sz) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, icopy, sz, PMIX_INFO);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            PMIX_INFO_FREE(icopy, sz);
            return rc;
        }
        PMIX_INFO_FREE(icopy, sz);
    }

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_construct(const char grp[], const pmix_proc_t procs[],
                                               size_t nprocs, const pmix_info_t info[],
                                               size_t ninfo, pmix_info_t **results,
                                               size_t *nresults)
{
    pmix_status_t rc;
    pmix_group_tracker_t *cb;

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix: group_construct called");

    /* both are documented as optional OUT parameters, so honor a NULL for
     * either - and define them before anything can fail, so the caller can
     * read them on an error return too */
    if (NULL != results) {
        *results = NULL;
    }
    if (NULL != nresults) {
        *nresults = 0;
    }

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, don't attempt to send */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Group_construct"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    cb = PMIX_NEW(pmix_group_tracker_t);
    if (PMIX_UNLIKELY(NULL == cb)) {
        return PMIX_ERR_NOMEM;
    }

    /* push the message into our event base to send to the server */
    rc = PMIx_Group_construct_nb(grp, procs, nprocs, info, ninfo, info_cbfunc, cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_RELEASE(cb);
        return rc;
    }

    /* wait for the group construct to complete */
    PMIX_WAIT_THREAD(&cb->lock);
    rc = cb->status;
    /* Results come back on success - and on failure only when they name
     * the members that never took part (PMIX_COLLECTIVE_NONPARTICIPANTS),
     * which is what a caller most needs after a construct that timed out.
     * A failure that carries no such list returns nothing, as it always
     * has, so a caller that frees results only on success is unaffected
     * unless its host reports non-participants. */
    if (NULL != results && NULL != nresults &&
        (PMIX_SUCCESS == rc || names_nonparticipants(cb->results, cb->nresults))) {
        /* user takes responsibility for releasing any results */
        *results = cb->results;
        *nresults = cb->nresults;
        cb->results = NULL;
        cb->nresults = 0;
    }
    PMIX_RELEASE(cb);

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_construct_nb(const char grp[], const pmix_proc_t procs[],
                                                  size_t nprocs, const pmix_info_t info[],
                                                  size_t ninfo, pmix_info_cbfunc_t cbfunc,
                                                  void *cbdata)
{
    pmix_buffer_t *msg = NULL;
    pmix_status_t rc;
    pmix_group_tracker_t *cb = NULL;
    pmix_proc_t *rgs = NULL;
    size_t nrg = 0, n;
    bool partial = false;

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix:group_construct_nb called");

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, don't attempt to send */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* check for bozo input - the group ID names the collective and is
     * strdup'd onto the tracker below. A NULL procs array is legal (an
     * "add members" or bootstrap participant supplies the membership
     * separately), but only when it is declared empty: construct_msg()
     * walks it for any positive count. */
    if (PMIX_UNLIKELY(NULL == grp || (NULL == procs && 0 < nprocs))) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* An "add members" or "bootstrap" construct does not list all
     * participants in the procs array - the remaining members are
     * supplied separately (via PMIX_GROUP_ADD_MEMBERS) or join later,
     * and an individual caller (e.g., a non-bootstrap participant that
     * passes a NULL procs array) may not appear in its own procs array.
     * We therefore cannot validate membership for those operations. */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ADD_MEMBERS) ||
            PMIX_CHECK_KEY(&info[n], PMIX_GROUP_BOOTSTRAP)) {
            partial = true;
            break;
        }
    }

    if (!partial && NULL != procs && 0 < nprocs) {
        /* every participant must be listed in the procs array, so
         * replace any PMIx group reference with its actual member
         * proc(s) and verify that the caller is among them */
        rc = pmix_client_convert_group_procs(procs, nprocs, &rgs, &nrg);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            return rc;
        }
        if (!pmix_client_server_has_groups() &&
            !pmix_client_proc_is_included(rgs, nrg)) {
            PMIX_PROC_FREE(rgs, nrg);
            return PMIX_ERR_NOT_A_MEMBER;
        }
    } else if (partial && NULL != procs && 0 < nprocs &&
               !pmix_client_server_has_groups()) {
        /* A leader of a bootstrap or "add members" construct still names
         * itself - a bootstrap leader its own ID, an "add members" leader
         * the leaders - so it must be among the procs it names. Those
         * procs are sent as given, so a group among them is converted for
         * the check alone, and only when the caller is not named outright.
         * A server of v7.0 on makes this check itself */
        if (!pmix_client_proc_is_included(procs, nprocs)) {
            pmix_proc_t *xprocs = NULL;
            size_t nxprocs = 0;
            bool named = false;

            /* a group rank past the membership names nobody, which is
             * answered as not being named - as the server does */
            rc = pmix_client_convert_group_procs(procs, nprocs, &xprocs, &nxprocs);
            if (PMIX_SUCCESS == rc) {
                named = pmix_client_proc_is_included(xprocs, nxprocs);
                PMIX_PROC_FREE(xprocs, nxprocs);
            } else if (PMIX_ERR_NOT_FOUND != rc) {
                return rc;
            }
            if (!named) {
                return PMIX_ERR_NOT_A_MEMBER;
            }
        }
    }

    // send any data to our server
    msg = PMIX_NEW(pmix_buffer_t);
    if (PMIX_UNLIKELY(NULL == msg)) {
        /* PMIX_BFROPS_PACK reads (b)->type in the macro body before it
         * reaches any pack routine, so a NULL buffer faults here rather
         * than being reported - every allocation of one has to be checked */
        if (NULL != rgs) {
            PMIX_PROC_FREE(rgs, nrg);
        }
        return PMIX_ERR_NOMEM;
    }
    if (NULL != rgs) {
        rc = construct_msg(msg, grp, rgs, nrg, info, ninfo);
        PMIX_PROC_FREE(rgs, nrg);
    } else {
        rc = construct_msg(msg, grp, procs, nprocs, info, ninfo);
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    cb = PMIX_NEW(pmix_group_tracker_t);
    if (PMIX_UNLIKELY(NULL == cb)) {
        PMIX_RELEASE(msg);
        return PMIX_ERR_NOMEM;
    }
    cb->cbfunc = cbfunc;
    cb->cbdata = cbdata;
    /* construct_cbfunc hands this to add_group(), which strcmp's it against
     * every group on the list and strdup's it into the new one */
    cb->grpid = strdup(grp);
    if (PMIX_UNLIKELY(NULL == cb->grpid)) {
        PMIX_RELEASE(cb);
        PMIX_RELEASE(msg);
        return PMIX_ERR_NOMEM;
    }
    /* Capture the group's failure policy while we still have the construct
     * directives, so construct_cbfunc can record it in the persistent group
     * and the later destruct can re-apply PMIX_GROUP_NOTIFY_TERMINATION on
     * the caller's behalf (the server keeps no group state between the two
     * collectives).
     *
     * This belongs here, on the tracker construct_cbfunc actually reads.
     * The blocking wrapper used to record it on its own tracker instead -
     * which construct_cbfunc never sees - so add_group() was always told
     * "false", and because add_group() ignores a repeat request for a group
     * it already holds, the correctly-flagged call that followed could not
     * correct it. The policy was therefore never honored by any caller. */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_NOTIFY_TERMINATION)) {
            cb->notterm = PMIX_INFO_TRUE(&info[n]);
            break;
        }
    }

    /* push the message into our event base to send to the server */
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, construct_cbfunc, (void*)cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cb);
        PMIX_RELEASE(msg);
    }

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_destruct(const char grp[],
                                              const pmix_info_t info[],
                                              size_t ninfo)
{
    pmix_status_t rc;
    pmix_group_tracker_t cb;

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix: group_destruct called");

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, don't attempt to send */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Group_destruct"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    PMIX_CONSTRUCT(&cb, pmix_group_tracker_t);

    /* use the non-blocking version */
    if (PMIX_UNLIKELY(PMIX_SUCCESS != (rc = PMIx_Group_destruct_nb(grp, info, ninfo,
                                                                    op_cbfunc, (void *) &cb)))) {
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&cb);
        return rc;
    }

    /* wait for the destruct to complete */
    PMIX_WAIT_THREAD(&cb.lock);
    rc = cb.status;
    PMIX_DESTRUCT(&cb);

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix: group destruct completed");

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_destruct_nb(const char grpid[], const pmix_info_t info[],
                                                 size_t ninfo, pmix_op_cbfunc_t cbfunc,
                                                 void *cbdata)
{
    pmix_buffer_t *msg = NULL;
    pmix_cmd_t cmd = PMIX_GROUP_DESTRUCT_CMD;
    pmix_status_t rc;
    pmix_group_tracker_t *cb = NULL;
    pmix_group_t *grp, *pgrp;
    pmix_info_t *dinfo = (pmix_info_t *) info;
    size_t ndinfo = ninfo, n;
    bool freeinfo = false, notterm = false;
    /* snapshot of the group taken under the lock - see below */
    pmix_proc_t *mbrs = NULL;
    size_t nmbrs = 0;
    bool grpnotterm = false;

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix:group_destruct_nb called");

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, don't attempt to send */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* check for bozo input */
    if (PMIX_UNLIKELY(NULL == grpid)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* A server that holds our groups supplies the membership and the
     * failure policy itself - we name only the group, and it tells us if
     * we are not in one by that name */
    if (pmix_client_server_has_groups()) {
        goto pack;
    }

    /* Find this group and take a copy of what we need from it. We hold the
     * lock only for the lookup and the copy: the progress thread can append
     * to this list, remove from it, and trim a departed proc out of a
     * group's membership, so neither the list nor grp->members can be
     * relied on once we let go. Packing from a copy also keeps the lock off
     * the bfrops path entirely. */
    pmix_mutex_lock(&pmix_client_globals.grouplock);
    grp = NULL;
    PMIX_LIST_FOREACH(pgrp, &pmix_client_globals.groups, pmix_group_t) {
        if (0 == strcmp(grpid, pgrp->grpid)) {
            grp = pgrp;
            break;
        }
    }
    if (PMIX_UNLIKELY(NULL == grp)) {
        pmix_mutex_unlock(&pmix_client_globals.grouplock);
        return PMIX_ERR_NOT_FOUND;
    }
    grpnotterm = grp->notterm;
    nmbrs = grp->nmbrs;
    if (0 < nmbrs) {
        PMIX_PROC_CREATE(mbrs, nmbrs);
        if (PMIX_UNLIKELY(NULL == mbrs)) {
            pmix_mutex_unlock(&pmix_client_globals.grouplock);
            return PMIX_ERR_NOMEM;
        }
        memcpy(mbrs, grp->members, nmbrs * sizeof(pmix_proc_t));
    }
    pmix_mutex_unlock(&pmix_client_globals.grouplock);

    /* the group's failure policy was chosen at construct time; re-apply
     * PMIX_GROUP_NOTIFY_TERMINATION here so the server (which keeps no group
     * state between the two collectives) honors it for this destruct. If the
     * group was constructed with the flag and the caller did not itself provide
     * it, append it to the info we send. A caller that explicitly passes the
     * attribute overrides the remembered policy. */
    if (grpnotterm) {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_NOTIFY_TERMINATION)) {
                notterm = true;
                break;
            }
        }
        if (!notterm) {
            bool flag = true;
            ndinfo = ninfo + 1;
            PMIX_INFO_CREATE(dinfo, ndinfo);
            if (PMIX_UNLIKELY(NULL == dinfo)) {
                if (NULL != mbrs) {
                    PMIX_PROC_FREE(mbrs, nmbrs);
                }
                return PMIX_ERR_NOMEM;
            }
            for (n = 0; n < ninfo; n++) {
                PMIX_INFO_XFER(&dinfo[n], (pmix_info_t *) &info[n]);
            }
            PMIX_INFO_LOAD(&dinfo[ninfo], PMIX_GROUP_NOTIFY_TERMINATION, &flag, PMIX_BOOL);
            freeinfo = true;
        }
    }

pack:
    msg = PMIX_NEW(pmix_buffer_t);
    if (PMIX_UNLIKELY(NULL == msg)) {
        /* PMIX_BFROPS_PACK reads (b)->type in the macro body, so the pack
         * below would fault rather than report - see PMIx_Group_construct_nb */
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    /* pack the cmd */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }

    /* pack the group ID */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &grpid, 1, PMIX_STRING);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }

    /* pack the membership - none when the server holds it; an older
     * server does not, and has to be told so that it can track when all
     * local procs have participated */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &nmbrs, 1, PMIX_SIZE);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    /* Only pack the array when there is one, exactly as construct_msg() does.
     * Both commands are unpacked by the same server routine
     * (pmix_server_group), and it reads this field only under "0 < nprocs" -
     * but PMIX_BFROPS_PACK writes an element count even for a zero-length
     * array, so packing unconditionally put bytes on the wire that the server
     * never consumes. Its next unpack then read that stray count as the
     * directive count, succeeded having unpacked nothing, and left the
     * server's ninf uninitialized. */
    if (0 < nmbrs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, mbrs, nmbrs, PMIX_PROC);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }

    /* pack the info structs */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &ndinfo, 1, PMIX_SIZE);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    if (0 < ndinfo) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, dinfo, ndinfo, PMIX_INFO);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    cb = PMIX_NEW(pmix_group_tracker_t);
    if (PMIX_UNLIKELY(NULL == cb)) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    cb->opcbfunc = cbfunc;
    cb->cbdata = cbdata;
    cb->grpid  = strdup(grpid);
    if (PMIX_UNLIKELY(NULL == cb->grpid)) {
        PMIX_RELEASE(cb);
        rc = PMIX_ERR_NOMEM;
        goto done;
    }

    /* push the message into our event base to send to the server */
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, destruct_cbfunc, (void *) cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_RELEASE(cb);
    }

done:
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc) && NULL != msg) {
        PMIX_RELEASE(msg);
    }
    if (freeinfo) {
        PMIX_INFO_FREE(dinfo, ndinfo);
    }
    if (NULL != mbrs) {
        PMIX_PROC_FREE(mbrs, nmbrs);
    }
    return rc;
}

/* ---- the invitation ------------------------------------------------------
 *
 * Resolving an invitation - expanding the membership, collecting each
 * invitee's answer, timing them out, and announcing the outcome as
 * PMIX_GROUP_INVITE_FAILED / PMIX_GROUP_CONSTRUCT_COMPLETE /
 * PMIX_GROUP_CONSTRUCT_ABORT - is the server's job, in
 * pmix_server_group_invite(). The leader used to run all of it here, but it
 * cannot assemble a member's endpoint contribution, not even its own: what a
 * process has made public is what it has *committed*, and only its server
 * knows that. So the two entry points below just hand the invitation over,
 * and the leader learns the outcome the same way every other member does -
 * from the completion event, through the watch armed at the end of
 * PMIx_Group_invite_nb. */

PMIX_EXPORT pmix_status_t PMIx_Group_invite(const char grp[], const pmix_proc_t procs[],
                                            size_t nprocs, const pmix_info_t info[], size_t ninfo,
                                            pmix_info_t **results, size_t *nresults)
{
    pmix_group_tracker_t cb2;
    pmix_status_t rc;

    /* optional OUT parameters - set them before anything can fail so the
     * caller can read them on an error return, and honor a NULL for either */
    if (NULL != results) {
        *results = NULL;
    }
    if (NULL != nresults) {
        *nresults = 0;
    }

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, then we cannot notify */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* check for bozo input */
    if (PMIX_UNLIKELY(NULL == grp || NULL == procs || 0 == nprocs)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Group_invite"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* Delegate to the non-blocking form and wait. This used to run the
     * invitation itself, in parallel with the _nb path - which meant two
     * implementations of one operation, and after the operation moved to
     * the server it would have meant the two forms sourcing a member's
     * contribution differently. */
    PMIX_CONSTRUCT(&cb2, pmix_group_tracker_t);
    rc = PMIx_Group_invite_nb(grp, procs, nprocs, info, ninfo,
                              info_cbfunc, (void *) &cb2);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_DESTRUCT(&cb2);
        return rc;
    }

    PMIX_WAIT_THREAD(&cb2.lock);
    rc = cb2.status;
    /* hand over whatever the announcement reported about the group - the
     * group id, its final membership, and the context id if one was
     * assigned */
    if (PMIX_SUCCESS == rc && NULL != results && NULL != nresults) {
        *results = cb2.results;
        *nresults = cb2.nresults;
        cb2.results = NULL;
        cb2.nresults = 0;
    }
    PMIX_DESTRUCT(&cb2);
    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_invite_nb(const char grp[], const pmix_proc_t procs[],
                                               size_t nprocs, const pmix_info_t info[],
                                               size_t ninfo, pmix_info_cbfunc_t cbfunc,
                                               void *cbdata)
{
    pmix_group_tracker_t *cb;
    watch_send_t *ws;
    pmix_status_t rc;
    pmix_buffer_t *msg;
    pmix_cmd_t cmd;
    size_t n;
    uint32_t timeout = 0;
    bool optional = false, assignid = false;

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, then we cannot notify */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* check for bozo input. A NULL cbfunc is rejected rather than treated as
     * the blocking form: there would be no way to report the outcome, and
     * nothing would ever release the tracker or the observer. */
    if (PMIX_UNLIKELY(NULL == grp || NULL == procs || 0 == nprocs || NULL == cbfunc)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* A process may not form a group it does not belong to. Reject it here,
     * before anything is sent, exactly as PMIx_Group_construct does - and
     * with the same status, since it is the same rule. This is the
     * detection openpmix#3850 asked for: unenforced, the leader waits out a
     * completion event addressed to a group it is not in, reporting
     * nothing, which is very hard to chase down from the outside. */
    if (!pmix_client_proc_is_included(procs, nprocs)) {
        return PMIX_ERR_NOT_A_MEMBER;
    }

    /* Hand the invitation to our server and let it run the operation.
     *
     * The leader used to run this itself - expanding the membership,
     * watching for answers, timing them out and announcing the outcome -
     * but it cannot assemble a member's contribution, not even its own:
     * what a process has made public is what it has *committed*, and only
     * its server knows that. So the operation moves to where that is
     * known, and the leader learns its outcome the same way every other
     * member does, from the completion event. */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_TIMEOUT)) {
            /* A value that will not convert is reported, not dropped. Left
             * silent it becomes a timeout of zero, which is "no bound" - an
             * unbounded wait produced by the very directive asked for to
             * prevent one, with nothing said anywhere. The server's group
             * handler and the fence and connect families all reject it. */
            rc = PMIx_Value_get_number(&info[n].value, &timeout, PMIX_UINT32);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_OPTIONAL)) {
            optional = PMIX_INFO_TRUE(&info[n]);
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ASSIGN_CONTEXT_ID)) {
            assignid = PMIX_INFO_TRUE(&info[n]);
        }
    }

    msg = PMIX_NEW(pmix_buffer_t);
    if (PMIX_UNLIKELY(NULL == msg)) {
        return PMIX_ERR_NOMEM;
    }
    cmd = PMIX_GROUP_INVITE_CMD;
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &grp, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &nprocs, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, (pmix_proc_t *) procs,
                         nprocs, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &timeout, 1, PMIX_UINT32);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &optional, 1, PMIX_BOOL);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &assignid, 1, PMIX_BOOL);
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    cb = PMIX_NEW(pmix_group_tracker_t);
    ws = PMIX_NEW(watch_send_t);
    if (PMIX_UNLIKELY(NULL == cb || NULL == ws)) {
        PMIX_RELEASE(msg);
        if (NULL != cb) {
            PMIX_RELEASE(cb);
        }
        if (NULL != ws) {
            PMIX_RELEASE(ws);
        }
        return PMIX_ERR_NOMEM;
    }

    /* Arm the watch that completes this call BEFORE the invitation goes
     * out, and send the invitation from the watch's registration callback.
     *
     * The order matters because the send starts work at once. The
     * invitation is written by the progress thread the moment it is
     * thread-shifted, and the whole construct - our server inviting every
     * member, collecting their answers, and announcing the outcome - can
     * then complete while this thread has not yet been scheduled to arm the
     * watch. The outcome reaches the application's handlers, the watch
     * that would have completed the caller is registered after it, and the
     * caller waits forever. It happened on loaded CI machines; a 300 ms
     * pause between the two calls made it happen every time. Registration
     * does replay cached notifications, but a construct outcome that was
     * delivered to a handler is not cached.
     *
     * Sending from the registration callback keeps the other rule intact:
     * once the watch is handed to the registry it belongs to the progress
     * thread, so no error may follow it here. Everything after this call -
     * a failed registration, a failed send - is reported through cbfunc,
     * which is what our success return promises.
     *
     * Watching ourselves as "leader" is deliberate: the watch completes on
     * the construct's outcome, and its leader-failure arm has nothing to
     * fire on when the leader is us. */
    ws->msg = msg;
    ws->sendfn = invite_cbfunc;
    ws->sendcbdata = cb;
    rc = setup_leader_watch(grp, &pmix_globals.myid, cbfunc, cbdata, ws);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        /* nothing was handed off, so nothing will complete - and an error
         * return from an _nb entry point means no callback is coming */
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        PMIX_RELEASE(cb);
        PMIX_RELEASE(ws);
    }
    return rc;
}

/* ---- invitee-side construct watch ---------------------------------------
 *
 * A process that accepts an invitation is depending on the leader to drive the
 * construct to completion. This watch is what connects it to that outcome, and
 * it does two jobs.
 *
 * First, it completes the pending PMIx_Group_join. The man page says the call
 * returns "once the group has been completely constructed or its construction
 * has failed (as determined by the leader)", with the construct's results
 * available - and the construct's outcome reaches an acceptor as an event, so
 * this is where the join is completed: PMIX_GROUP_CONSTRUCT_COMPLETE completes
 * it successfully and hands back the group id and membership,
 * PMIX_GROUP_CONSTRUCT_ABORT completes it with PMIX_GROUP_CONSTRUCT_ABORT, and
 * losing the leader completes it with PMIX_GROUP_LEADER_FAILED. Before this,
 * join completed as soon as its accept/decline notification had been handed to
 * the local event system, which is much earlier and carries no group data, so
 * results/nresults always came back empty.
 *
 * Second, if the leader is lost before the construct resolves - the acceptor
 * would otherwise wait forever - it delivers a PMIX_GROUP_LEADER_FAILED event
 * to this process's own handlers. Reselection of a new leader is left to the
 * application (it declares a replacement via PMIX_GROUP_LEADER and announces it
 * with PMIX_GROUP_LEADER_SELECTED); the library's job is only to surface the
 * loss.
 *
 * The watch is a pmix_group_tracker_t carrying the group id, the leader (in
 * members[0]) and the join's completion callback; it is handed to its own
 * callback as the return object, so no global registry is needed. The callback
 * runs on the progress thread.
 *
 * It is registered as an internal *observer* (pmix_event_register_observer),
 * not as an event handler. As a handler it was silently suppressible: any
 * application handler for the construct or termination codes that returned
 * PMIX_EVENT_ACTION_COMPLETE - the normal way to say "handled" - ended the
 * chain before the watch was reached, so the safety net never fired and the
 * watch accumulated until finalize. See openpmix#4059. Observers run ahead
 * of the chain and cannot be pre-empted, so the watch now always sees its
 * teardown event and releases on its own terms.
 *
 * The registry owns the tracker: watch_relcb is handed to the registration
 * as the release function, and is called exactly once when the observer goes
 * away - on deregistration, on a failed registration, or at finalize when
 * the event lists are destructed. That is why there is no longer a private
 * list of surviving watches to drain. */

/* Free the heap info used to carry a locally-injected event; used as the
 * completion callback so the info outlives the non-blocking notification. */
static void leader_failed_relcb(pmix_status_t status, void *cbdata)
{
    pmix_info_t *info = (pmix_info_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(status);
    PMIX_INFO_FREE(info, 2);
}

/* Deliver PMIX_GROUP_LEADER_FAILED to this process's own handlers, naming the
 * failed leader and the group. Runs on the progress thread (from the watch
 * handler), so it must use the non-blocking form of PMIx_Notify_event - the
 * blocking form would deadlock here - and let leader_failed_relcb free the info
 * once the local delivery completes. */
static void emit_leader_failed(const char *grpid, const pmix_proc_t *leader)
{
    pmix_info_t *info;
    pmix_status_t rc;

    PMIX_INFO_CREATE(info, 2);
    if (PMIX_UNLIKELY(NULL == info)) {
        return;
    }
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, leader, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_GROUP_ID, grpid, PMIX_STRING);
    rc = PMIx_Notify_event(PMIX_GROUP_LEADER_FAILED, &pmix_globals.myid,
                           PMIX_RANGE_PROC_LOCAL, info, 2, leader_failed_relcb, info);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_INFO_FREE(info, 2);
    }
}

/* Release the watch tracker. Handed to the observer registry as the release
 * function, so it is called exactly once when the registration goes away -
 * including at finalize, which is what retires the old survivor list. */
static void watch_relcb(void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;

    PMIX_RELEASE(cb);
}

/* Tear down the watch. Deregistration threadshifts, so it is safe to call
 * from inside the observer callback; the tracker is released by watch_relcb
 * when the registration is actually removed. */
static void watch_teardown(pmix_group_tracker_t *cb)
{
    if (SIZE_MAX != cb->ref) {
        pmix_event_deregister_observer(cb->ref, NULL, NULL);
        cb->ref = SIZE_MAX;
    }
    /* if the registration id is not known yet, the ack has not come back -
     * watch_regcb sees cb->completed and tears down as soon as it can name
     * the observer */
}

/* Complete the PMIx_Group_join this watch was set up for, if it has not been
 * completed already, handing back whatever the construct reported about the
 * group. Only the entries that describe the group are passed on - the event
 * also carries our own plumbing (the custom range that aimed it at the
 * members, and the non-default marker), and presenting those to the caller as
 * "results" of the join would be presenting event directives as group data. */
static void join_complete(pmix_group_tracker_t *cb, pmix_status_t status,
                          const pmix_info_t info[], size_t ninfo)
{
    pmix_info_t *results = NULL;
    size_t n, nresults = 0;

    if (NULL == cb->cbfunc) {
        return;
    }

    if (NULL != info && 0 < ninfo) {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID) ||
                PMIX_CHECK_KEY(&info[n], PMIX_GROUP_MEMBERSHIP) ||
                PMIX_CHECK_KEY(&info[n], PMIX_GROUP_CONTEXT_ID)) {
                ++nresults;
            }
        }
    }
    if (0 < nresults) {
        PMIX_INFO_CREATE(results, nresults);
        if (PMIX_UNLIKELY(NULL == results)) {
            nresults = 0;
        }
    }
    if (NULL != results) {
        nresults = 0;
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID) ||
                PMIX_CHECK_KEY(&info[n], PMIX_GROUP_MEMBERSHIP) ||
                PMIX_CHECK_KEY(&info[n], PMIX_GROUP_CONTEXT_ID)) {
                PMIX_INFO_XFER(&results[nresults], &info[n]);
                ++nresults;
            }
        }
    }

    /* the callback copies what it wants; free our copy once it returns */
    cb->cbfunc(status, results, nresults, cb->cbdata, NULL, NULL);
    cb->cbfunc = NULL;
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
}

/* The construct will have no outcome for this watch to see: complete the
 * caller with the reason, unless an outcome was here first */
static void watch_failed(pmix_group_tracker_t *cb, pmix_status_t status)
{
    if (cb->completed) {
        return;
    }
    cb->completed = true;
    join_complete(cb, status, NULL, 0);
    watch_teardown(cb);
}

/* Exactly this process: a wildcard nspace or rank names nobody in
 * particular, so PMIX_CHECK_PROCID's leniency is wrong here */
static bool same_proc(const pmix_proc_t *a, const pmix_proc_t *b)
{
    return (0 == strncmp(a->nspace, b->nspace, PMIX_MAX_NSLEN) && a->rank == b->rank);
}

static bool in_membership(const pmix_proc_t *proc, const pmix_proc_t *members,
                          size_t nmembers)
{
    size_t m;

    for (m = 0; NULL != members && m < nmembers; m++) {
        if (same_proc(proc, &members[m])) {
            return true;
        }
    }
    return false;
}

/* Did this group event come from the watched operation's leader, or from
 * our own server? Those are the only two that raise one. */
static bool from_leader_or_server(const pmix_proc_t *source, const pmix_proc_t *leader)
{
    pmix_proc_t server;

    if (NULL == source) {
        return false;
    }
    if (same_proc(source, leader)) {
        return true;
    }
    if (NULL == pmix_client_globals.myserver || NULL == pmix_client_globals.myserver->info ||
        NULL == pmix_client_globals.myserver->info->pname.nspace) {
        return false;
    }
    PMIX_LOAD_PROCID(&server, pmix_client_globals.myserver->info->pname.nspace,
                     pmix_client_globals.myserver->info->pname.rank);
    return same_proc(source, &server);
}

/* The group a PMIX_GROUP_CONSTRUCT_COMPLETE describes, as members of it
 * record it: the membership sorted, so every member holds the same view.
 * The members are returned for store_endpts; they point into info. */
static void record_group(const pmix_info_t info[], size_t ninfo, size_t ctxid,
                         const pmix_proc_t **membersp, size_t *nmembersp)
{
    const pmix_proc_t *members = NULL;
    size_t n, nmembers = 0;
    const char *grpid = NULL;
    pmix_group_t *grp, *gp;

    *membersp = NULL;
    *nmembersp = 0;
    /* the key does not establish the type - check it before reading the
     * union */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_MEMBERSHIP)) {
            if (PMIX_DATA_ARRAY == info[n].value.type &&
                NULL != info[n].value.data.darray &&
                PMIX_PROC == info[n].value.data.darray->type &&
                NULL != info[n].value.data.darray->array) {
                members = (const pmix_proc_t *) info[n].value.data.darray->array;
                nmembers = info[n].value.data.darray->size;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID)) {
            if (PMIX_STRING == info[n].value.type && NULL != info[n].value.data.string) {
                grpid = info[n].value.data.string;
            }
        }
    }
    if (NULL == members || 0 == nmembers || NULL == grpid) {
        return;
    }
    *membersp = members;
    *nmembersp = nmembers;
    /* our server holds the membership - see pmix_client_server_has_groups() */
    if (pmix_client_server_has_groups()) {
        return;
    }

    /* the caller's thread reads this list - see the grouplock note in
     * src/client/pmix_client_ops.h */
    pmix_mutex_lock(&pmix_client_globals.grouplock);
    grp = NULL;
    PMIX_LIST_FOREACH(gp, &pmix_client_globals.groups, pmix_group_t) {
        if (NULL != gp->grpid && 0 == strcmp(grpid, gp->grpid)) {
            grp = gp;
            break;
        }
    }
    if (NULL == grp) {
        grp = PMIX_NEW(pmix_group_t);
        if (NULL != grp) {
            PMIX_PROC_CREATE(grp->members, nmembers);
            grp->grpid = strdup(grpid);
            if (NULL == grp->members || NULL == grp->grpid) {
                /* better to know nothing of the group than to record it
                 * half-built for every later operation to read */
                PMIX_RELEASE(grp);
            } else {
                memcpy(grp->members, members, nmembers * sizeof(pmix_proc_t));
                qsort(grp->members, nmembers, sizeof(pmix_proc_t), pmix_util_compare_proc);
                grp->nmbrs = nmembers;
                grp->ctxid = ctxid;
                pmix_list_append(&pmix_client_globals.groups, &grp->super);
            }
        }
    }
    pmix_mutex_unlock(&pmix_client_globals.grouplock);
}

/* Watch observer: fires on a termination-type event (to catch the leader's
 * loss) or on the construct resolving (to complete the join and end the
 * watch). Runs ahead of the event chain, so unlike the handler this replaced
 * it cannot be pre-empted - and, having no return value, it cannot suppress
 * the application's own handlers for the same event either. */
static void leader_watch_observer(pmix_status_t status, const pmix_proc_t *source,
                                  const pmix_info_t info[], size_t ninfo,
                                  const pmix_proc_t *affected, size_t naffected,
                                  void *cbobject)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbobject;
    const pmix_proc_t *departed = NULL;
    const char *grpid = NULL;
    size_t n, ctxid = SIZE_MAX;
    const pmix_proc_t *members = NULL;
    size_t nmembers = 0;

    if (PMIX_UNLIKELY(NULL == cb || cb->completed)) {
        return;
    }

    /* the outcome comes through our server, so without it there is none */
    if (PMIX_ERR_LOST_CONNECTION == status) {
        if (!pmix_atomic_check_bool(&pmix_globals.connected)) {
            watch_failed(cb, PMIX_ERR_UNREACH);
        }
        return;
    }

    /* the affected proc reaches us either as the chain's affected list or as
     * a directive in the info array, depending on how it was generated */
    if (NULL != affected && 0 < naffected) {
        departed = affected;
    }
    for (n = 0; n < ninfo; n++) {
        /* as in invite_observer: these come off the wire, so check the type
         * before trusting the union. A mistyped PMIX_GROUP_ID reached strcmp()
         * below as a garbage pointer, and a mistyped affected proc reached
         * PMIX_CHECK_PROCID as one. */
        if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC)) {
            if (PMIX_PROC == info[n].value.type && NULL != info[n].value.data.proc) {
                departed = info[n].value.data.proc;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID)) {
            if (PMIX_STRING == info[n].value.type && NULL != info[n].value.data.string) {
                grpid = info[n].value.data.string;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_CONTEXT_ID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &ctxid, PMIX_SIZE)) {
                ctxid = SIZE_MAX;
            }
        }
    }

    /* the construct resolved - this is what the join was waiting for, and the
     * leader is no longer critical, so complete the caller and end the watch.
     * The outcome counts only if it names this group and comes from its
     * leader or our server: any other process can raise an event with these
     * codes, and one naming no group is nobody's outcome. */
    if (PMIX_GROUP_CONSTRUCT_COMPLETE == status || PMIX_GROUP_CONSTRUCT_ABORT == status) {
        if (NULL != grpid && 0 == strcmp(grpid, cb->grpid) &&
            from_leader_or_server(source, &cb->members[0])) {
            cb->completed = true;
            if (PMIX_GROUP_CONSTRUCT_COMPLETE == status) {
                /* record the group, then absorb the endpoint data its members
                 * contributed. The data is deliberately not passed on to the
                 * caller as a "result" of the join - it is not something the
                 * join produced, it is group data to be found later through
                 * PMIx_Get */
                record_group(info, ninfo, ctxid, &members, &nmembers);
                store_endpts(info, ninfo, ctxid, members, nmembers);
            }
            join_complete(cb,
                          (PMIX_GROUP_CONSTRUCT_COMPLETE == status) ? PMIX_SUCCESS
                                                                    : PMIX_GROUP_CONSTRUCT_ABORT,
                          info, ninfo);
            watch_teardown(cb);
        }
        return;
    }

    /* a termination-type event - if the departed proc is our leader, surface
     * the loss as PMIX_GROUP_LEADER_FAILED, complete the join with that same
     * status (the construct will never resolve now, and the man page's "or
     * its construction has failed" is exactly this case), and end the watch */
    if (PMIX_PROC_TERMINATED == status || PMIX_ERR_PROC_ABORTED == status ||
        PMIX_ERR_PROC_TERM_WO_SYNC == status) {
        /* the leader's host reports its loss on the leader's behalf, so
         * the leader is the source - or our server reports it */
        if (NULL != departed && same_proc(departed, &cb->members[0]) &&
            from_leader_or_server(source, &cb->members[0])) {
            cb->completed = true;
            emit_leader_failed(cb->grpid, &cb->members[0]);
            join_complete(cb, PMIX_GROUP_LEADER_FAILED, NULL, 0);
            watch_teardown(cb);
        }
    }
}

/* Registration callback for the leader watch. Runs on the progress thread
 * when the observer has been registered; caches the returned id on the
 * tracker so it can later be deregistered. On failure there is nothing to
 * release - the registry has already discharged watch_relcb. */
static void watch_regcb(pmix_status_t status, size_t refid, void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;

    if (PMIX_UNLIKELY(PMIX_SUCCESS != status)) {
        return;
    }
    cb->ref = refid;
    /* the watch can fire in the window between being placed on the observer
     * list and this ack arriving. If it already finished, tear it down now
     * that we can name it - watch_teardown could not do so at the time. */
    if (cb->completed) {
        watch_teardown(cb);
    }
    PMIX_POST_OBJECT(cb);
}

/* Registration callback for a watch that has a request waiting behind it.
 * The observer is on its list by the time this runs, so this is the first
 * moment the request can go out without its outcome being able to arrive
 * unwatched. Everything from here on is reported through the caller's
 * callback: the entry point has already returned success. */
static void watch_send_regcb(pmix_status_t status, size_t refid, void *cbdata)
{
    watch_send_t *ws = (watch_send_t *) cbdata;
    pmix_group_tracker_t *cb = ws->watch;
    pmix_status_t rc;

    if (PMIX_UNLIKELY(PMIX_SUCCESS != status)) {
        /* the registry has already released the watch, so the request has
         * nothing to complete its caller - report the failure directly */
        PMIX_RELEASE(ws->msg);
        PMIX_RELEASE(ws->sendcbdata);
        ws->cbfunc(status, NULL, 0, ws->cbdata, NULL, NULL);
        PMIX_RELEASE(ws);
        return;
    }

    /* the reply completes the caller if the server refuses the request */
    PMIX_RETAIN(cb);
    ws->sendcbdata->watch = cb;
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, ws->msg, ws->sendfn,
                       (void *) ws->sendcbdata);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_RELEASE(ws->msg);
        PMIX_RELEASE(ws->sendcbdata);
        watch_failed(cb, rc);
    }
    PMIX_RELEASE(ws);
    /* the rest is the ordinary acknowledgement */
    watch_regcb(PMIX_SUCCESS, refid, cb);
}

/* Register the construct watch for a process that has accepted an invitation,
 * carrying the join's completion callback so the construct's outcome can be
 * reported to it. This is normally reached from within the application's
 * PMIX_GROUP_INVITED handler (PMIx_Group_join_nb called from an event
 * handler), so it runs on the progress thread - the registration MUST
 * therefore be non-blocking; a blocking wait here would deadlock the progress
 * thread. Ownership of the tracker passes to the observer registry, which
 * discharges watch_relcb on every exit including finalize.
 *
 * Returns an error only if the watch could not be handed to the registry at
 * all, because the caller hands it responsibility for completing the join:
 * if this fails the caller must complete the join itself rather than leave
 * it pending forever. Note that PMIX_SUCCESS here means the registration was
 * accepted for processing, not that it has completed - it thread-shifts, and
 * whether the observer was really installed is reported later to
 * watch_regcb. There is no failure of that second step to report to a
 * caller that has already returned, which is the other reason this must be
 * the last thing an entry point does. */
static pmix_status_t setup_leader_watch(const char *grp, const pmix_proc_t *leader,
                                        pmix_info_cbfunc_t cbfunc, void *cbdata,
                                        watch_send_t *send)
{
    pmix_group_tracker_t *cb;
    pmix_status_t codes[] = {
        PMIX_PROC_TERMINATED,
        PMIX_ERR_PROC_ABORTED,
        PMIX_ERR_PROC_TERM_WO_SYNC,
        PMIX_GROUP_CONSTRUCT_COMPLETE,
        PMIX_GROUP_CONSTRUCT_ABORT,
        PMIX_ERR_LOST_CONNECTION
    };
    size_t ncodes = sizeof(codes) / sizeof(codes[0]);
    pmix_status_t rc;

    cb = PMIX_NEW(pmix_group_tracker_t);
    if (PMIX_UNLIKELY(NULL == cb)) {
        return PMIX_ERR_NOMEM;
    }
    /* leader_watch_observer strcmp's this against the group id every
     * matching event names, without a NULL check of its own */
    cb->grpid = strdup(grp);
    if (PMIX_UNLIKELY(NULL == cb->grpid)) {
        PMIX_RELEASE(cb);
        return PMIX_ERR_NOMEM;
    }
    PMIX_PROC_CREATE(cb->members, 1);
    if (PMIX_UNLIKELY(NULL == cb->members)) {
        PMIX_RELEASE(cb);
        return PMIX_ERR_NOMEM;
    }
    cb->nmembers = 1;
    PMIX_LOAD_PROCID(&cb->members[0], leader->nspace, leader->rank);
    /* the join is completed from the watch, once the construct resolves */
    cb->cbfunc = cbfunc;
    cb->cbdata = cbdata;

    if (NULL == send) {
        rc = pmix_event_register_observer("pmix-group-construct-watch", codes, ncodes,
                                          leader_watch_observer, cb, watch_relcb,
                                          watch_regcb, cb);
    } else {
        send->watch = cb;
        send->cbfunc = cbfunc;
        send->cbdata = cbdata;
        rc = pmix_event_register_observer("pmix-group-construct-watch", codes, ncodes,
                                          leader_watch_observer, cb, watch_relcb,
                                          watch_send_regcb, send);
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        /* the registration was never accepted, so watch_relcb was not
         * discharged and the tracker is still ours */
        PMIX_RELEASE(cb);
    }
    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_join(const char grp[], const pmix_proc_t *leader,
                                          pmix_group_opt_t opt, const pmix_info_t info[],
                                          size_t ninfo, pmix_info_t **results, size_t *nresults)
{
    pmix_status_t rc;
    pmix_group_tracker_t *cb;

    /* Set the default response before anything can fail. These are OUT
     * parameters the caller is entitled to read on return, and both are
     * documented as optional, so honor a NULL for either.
     *
     * An accepted join now returns when the construct resolves, as the man
     * page has always said it should, so on success these carry the group id
     * and membership the leader announced. A declined join, or one that named
     * no leader, still returns as soon as its notification is away - there is
     * no construct outcome for it to wait on - and returns them empty. */
    if (NULL != results) {
        *results = NULL;
    }
    if (NULL != nresults) {
        *nresults = 0;
    }

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, don't attempt to send */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* check for bozo input - the group ID names the group we are joining */
    if (PMIX_UNLIKELY(NULL == grp)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Group_join"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which lock to release when
     * the return message is recvd */
    cb = PMIX_NEW(pmix_group_tracker_t);
    if (PMIX_UNLIKELY(NULL == cb)) {
        return PMIX_ERR_NOMEM;
    }

    rc = PMIx_Group_join_nb(grp, leader, opt, info, ninfo, info_cbfunc, cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_RELEASE(cb);
        return rc;
    }

    /* wait for the group construction to complete */
    PMIX_WAIT_THREAD(&cb->lock);
    rc = cb->status;
    /* hand over whatever the construct reported about the group */
    if (PMIX_SUCCESS == rc && NULL != results && NULL != nresults) {
        *results = cb->results;
        *nresults = cb->nresults;
        cb->results = NULL;
        cb->nresults = 0;
    }
    PMIX_RELEASE(cb);

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix: group construction completed");

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_join_nb(const char grp[], const pmix_proc_t *leader,
                                             pmix_group_opt_t opt, const pmix_info_t info[],
                                             size_t ninfo, pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_status_t rc;
    pmix_group_tracker_t *cb;
    watch_send_t *ws;
    pmix_status_t code;
    pmix_buffer_t *msg;
    pmix_cmd_t cmd;
    bool haveleader;
    bool waitsconstruct;
    /* join accepts no directives today - the accept/decline response it
     * sends carries the leader's address and this process's committed
     * data, neither of which the caller supplies. A PMIX_TIMEOUT here used
     * to be recognized and then discarded by a loop that did nothing with
     * it; saying so plainly is better than pretending to honor it. */
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "[%s:%d] pmix: join nb called",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank);

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, then we cannot notify */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* check for bozo input - setup_leader_watch() below strdup's this, and
     * every sibling group API screens it */
    if (PMIX_UNLIKELY(NULL == grp)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which lock to release when
     * the notification is done */
    cb = PMIX_NEW(pmix_group_tracker_t);
    if (PMIX_UNLIKELY(NULL == cb)) {
        return PMIX_ERR_NOMEM;
    }

    /* set the code according to their request */
    if (PMIX_GROUP_ACCEPT == opt) {
        code = PMIX_GROUP_INVITE_ACCEPTED;
    } else {
        code = PMIX_GROUP_INVITE_DECLINED;
    }

    /* Decide up front who completes the caller, because once the notification
     * below is away its completion can fire at any moment and we can no
     * longer safely change our mind.
     *
     * An acceptor that named a leader depends on that leader to drive the
     * construct, and the man page says this call completes when the construct
     * does - so the *watch* completes it, from the construct event or from
     * the leader's loss, and this tracker is left with nothing to complete.
     * A decline is not waiting for anything, and neither is an acceptance
     * with no leader to watch; those complete when the notification is away,
     * as they always did. */
    waitsconstruct = (PMIX_GROUP_ACCEPT == opt && NULL != leader);
    if (!waitsconstruct) {
        cb->cbfunc = cbfunc;
        cb->cbdata = cbdata;
    }

    /* Hand the response to our server rather than notifying the leader
     * ourselves.
     *
     * An acceptance is this process joining the group, so it is also this
     * process's opportunity to contribute its endpoint data - and what a
     * process has made public is what it has *committed*, which only its
     * server knows: pmix_server_commit records it on the rank's modex log,
     * while this process's own store holds everything it ever put, along
     * with data that arrived by other routes entirely. So the server
     * assembles the contribution and raises the accept/decline event on
     * our behalf, naming us as the source. The leader sees exactly the
     * event it saw before. A decline joins nothing and contributes
     * nothing. */
    msg = PMIX_NEW(pmix_buffer_t);
    if (PMIX_UNLIKELY(NULL == msg)) {
        PMIX_RELEASE(cb);
        return PMIX_ERR_NOMEM;
    }
    cmd = PMIX_GROUP_JOIN_CMD;
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &grp, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &code, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        haveleader = (NULL != leader);
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &haveleader, 1, PMIX_BOOL);
    }
    if (PMIX_SUCCESS == rc && NULL != leader) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, (pmix_proc_t *) leader,
                         1, PMIX_PROC);
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        PMIX_RELEASE(cb);
        return rc;
    }

    if (!waitsconstruct) {
        PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, join_cbfunc, (void *) cb);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            /* nothing was sent, so nothing will complete - and an error return
             * from an _nb entry point means no callback is coming */
            PMIX_RELEASE(msg);
            PMIX_RELEASE(cb);
            return rc;
        }
    } else {
        /* Arm the watch that completes this join before the acceptance goes
         * out, and send the acceptance from the watch's registration
         * callback - see PMIx_Group_invite_nb for why the other order loses
         * the construct's outcome. Our acceptance may be the last answer the
         * leader was waiting for, so the outcome can follow it at once. */
        ws = PMIX_NEW(watch_send_t);
        if (PMIX_UNLIKELY(NULL == ws)) {
            PMIX_RELEASE(msg);
            PMIX_RELEASE(cb);
            return PMIX_ERR_NOMEM;
        }
        ws->msg = msg;
        ws->sendfn = join_cbfunc;
        ws->sendcbdata = cb;
        rc = setup_leader_watch(grp, leader, cbfunc, cbdata, ws);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            /* nothing was handed off, so nothing will complete - report the
             * failure through the return value */
            PMIX_RELEASE(msg);
            PMIX_RELEASE(cb);
            PMIX_RELEASE(ws);
            return rc;
        }
    }

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "[%s:%d] pmix: group invite %s",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank,
                        (PMIX_GROUP_INVITE_ACCEPTED == code) ? "ACCEPTED" : "DECLINED");

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Group_leave(const char grp[],
                                           const pmix_info_t info[], size_t ninfo)
{
    pmix_status_t rc;
    pmix_group_tracker_t cb;

    pmix_output_verbose(2, pmix_client_globals.group_output, "pmix: group_leave called");

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, don't attempt to send */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Group_leave"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    PMIX_CONSTRUCT(&cb, pmix_group_tracker_t);

    /* push the message into our event base to send to the server */
    if (PMIX_UNLIKELY(PMIX_SUCCESS != (rc = PMIx_Group_leave_nb(grp, info, ninfo,
                                                                 op_cbfunc, (void *) &cb)))) {
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&cb);
        return rc;
    }

    /* wait for the operation to complete */
    PMIX_WAIT_THREAD(&cb.lock);
    rc = cb.status;
    PMIX_DESTRUCT(&cb);

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix: group leave completed");

    return rc;
}

/* callback fired once the PMIX_GROUP_LEFT event has been locally
 * generated - per the API contract, that is when the leave operation
 * is considered complete (it is not indicative of remote receipt) */
static void leave_cbfunc(pmix_status_t status, void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;

    if (NULL != cb->opcbfunc) {
        cb->opcbfunc(status, cb->cbdata);
    }
    PMIX_RELEASE(cb);
}

PMIX_EXPORT pmix_status_t PMIx_Group_leave_nb(const char grp[],
                                              const pmix_info_t info[], size_t ninfo,
                                              pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_status_t rc;
    pmix_group_tracker_t *cb = NULL;
    pmix_group_t *grpobj, *pgrp;
    pmix_proc_t *range = NULL;
    pmix_data_array_t darray;
    size_t n, m, nrange, nmbrs;

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix:group_leave_nb called");

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    /* if we aren't connected, then we cannot notify */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* check for bozo input */
    if (PMIX_UNLIKELY(NULL == grp)) {
        return PMIX_ERR_BAD_PARAM;
    }

    cb = PMIX_NEW(pmix_group_tracker_t);
    if (PMIX_UNLIKELY(NULL == cb)) {
        return PMIX_ERR_NOMEM;
    }
    cb->opcbfunc = cbfunc;
    cb->cbdata = cbdata;

    /* Per the API contract, leaving generates a PMIX_GROUP_LEFT event
     * that notifies all members of the group of our departure. Build the
     * event's info array: a custom range limited to the other members,
     * the identity of the departing proc, the group ID, and any
     * directives the caller provided. */
    /* A server that holds our groups aims the event at the rest of the
     * group itself, and tells us if we are not in one by that name - we
     * send no range. Otherwise the range comes from our own record */
    cb->ninfo = (pmix_client_server_has_groups() ? 2 : 3) + ninfo;
    PMIX_INFO_CREATE(cb->info, cb->ninfo);
    if (PMIX_UNLIKELY(NULL == cb->info)) {
        PMIX_RELEASE(cb);
        return PMIX_ERR_NOMEM;
    }

    /* Find this group in our local list - we can only leave a group we
     * belong to, and we need its membership to know who to notify - copy
     * that membership out, and drop the group, all under the lock. The
     * progress thread owns this list too, and the PMIX_GROUP_LEFT handler
     * on that side shifts members out of exactly this array.
     *
     * Everything that can fail and everything that can block is kept
     * outside the lock: the allocations above are already done, and the
     * notification below must not be issued while holding it - the handler
     * it drives needs this same lock. */
    n = 0;
    nmbrs = 0;
    if (pmix_client_server_has_groups()) {
        goto notify;
    }

    pmix_mutex_lock(&pmix_client_globals.grouplock);
    grpobj = NULL;
    PMIX_LIST_FOREACH(pgrp, &pmix_client_globals.groups, pmix_group_t) {
        if (0 == strcmp(grp, pgrp->grpid)) {
            grpobj = pgrp;
            break;
        }
    }
    if (PMIX_UNLIKELY(NULL == grpobj)) {
        pmix_mutex_unlock(&pmix_client_globals.grouplock);
        PMIX_RELEASE(cb);
        return PMIX_ERR_NOT_FOUND;
    }

    /* The custom range is the membership, excluding ourselves. A group whose
     * membership has drained is a reachable state - the PMIX_GROUP_LEFT
     * handler decrements the count as members depart and does not drop the
     * group when it hits zero - and PMIX_PROC_CREATE(0) returns NULL, so
     * treating that NULL as an allocation failure reported PMIX_ERR_NOMEM for
     * a group that is simply empty, and returned without dropping it: the
     * caller could then never leave it. There is nobody to notify in that
     * case, which is not an error. */
    nmbrs = grpobj->nmbrs;
    if (0 < nmbrs) {
        PMIX_PROC_CREATE(range, nmbrs);
        if (PMIX_UNLIKELY(NULL == range)) {
            pmix_mutex_unlock(&pmix_client_globals.grouplock);
            PMIX_RELEASE(cb);
            return PMIX_ERR_NOMEM;
        }
    }
    nrange = 0;
    for (m = 0; m < nmbrs; m++) {
        if (PMIX_CHECK_PROCID(&grpobj->members[m], &pmix_globals.myid)) {
            continue;
        }
        PMIX_XFER_PROCID(&range[nrange], &grpobj->members[m]);
        ++nrange;
    }

    /* we are no longer a member - drop the group from our local list */
    pmix_list_remove_item(&pmix_client_globals.groups, &grpobj->super);
    PMIX_RELEASE(grpobj);
    pmix_mutex_unlock(&pmix_client_globals.grouplock);

    n = 0;
    darray.type = PMIX_PROC;
    darray.array = range;
    darray.size = nrange;
    /* PMIX_INFO_LOAD deep-copies the array into the info */
    PMIX_INFO_LOAD(&cb->info[n], PMIX_EVENT_CUSTOM_RANGE, &darray, PMIX_DATA_ARRAY);
    ++n;

notify:
    /* identify the departing process */
    PMIX_INFO_LOAD(&cb->info[n], PMIX_EVENT_AFFECTED_PROC, &pmix_globals.myid, PMIX_PROC);
    ++n;
    /* identify the group being left */
    PMIX_INFO_LOAD(&cb->info[n], PMIX_GROUP_ID, grp, PMIX_STRING);
    ++n;
    /* carry along any caller-provided directives */
    for (m = 0; m < ninfo; m++) {
        PMIX_INFO_XFER(&cb->info[n], &info[m]);
        ++n;
    }
    if (NULL != range) {
        PMIX_PROC_FREE(range, nmbrs);
    }

    /* generate the event - the callback fires once it has been locally
     * generated, which is when the operation is complete */
    rc = PMIx_Notify_event(PMIX_GROUP_LEFT, &pmix_globals.myid, PMIX_RANGE_CUSTOM,
                           cb->info, cb->ninfo, leave_cbfunc, (void *) cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cb);
    }

    return rc;
}

static void op_cbfunc(pmix_status_t status, void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;

    cb->status = status;
    if (NULL != cb->cbfunc) {
        cb->cbfunc(status, cb->info, cb->ninfo, cb->cbdata, NULL, NULL);
    }
    PMIX_POST_OBJECT(cb);
    PMIX_WAKEUP_THREAD(&cb->lock);
}

static void relfn(void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;
    PMIX_RELEASE(cb);
}

static void op_cbfunc_rel(pmix_status_t status, void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;

    cb->status = status;
    if (NULL != cb->cbfunc) {
        /* Report no results, not cb->info: the info on this tracker is the
         * custom range we used to aim the accept/decline notification at the
         * leader. That is our own event plumbing, and handing it back as the
         * "results" of the join would present a PMIX_EVENT_CUSTOM_RANGE to
         * the caller as if it were group data. There genuinely are no
         * results at this point - see PMIx_Group_join. */
        cb->cbfunc(status, NULL, 0, cb->cbdata, relfn, cb);
    } else {
        PMIX_RELEASE(cb);
    }
}

/* The members that never took part (PMIX_COLLECTIVE_NONPARTICIPANTS), which a
 * server appends after the rest of a construct's reply when its host names
 * them - after the status alone, when the construct failed. A server or host
 * that does not send it leaves us at the end of the buffer, which is not an
 * error. */
static void unpack_nonparticipants(pmix_buffer_t *buf, pmix_proc_t **procs, size_t *nprocs)
{
    pmix_status_t rc;
    int32_t cnt;
    size_t n = 0;
    pmix_proc_t *p;

    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &n, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
            PMIX_ERROR_LOG(rc);
        }
        return;
    }
    if (0 == n) {
        return;
    }
    if (!pmix_bfrop_count_fits(buf, n, PMIX_PROC)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return;
    }
    PMIX_PROC_CREATE(p, n);
    if (NULL == p) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    cnt = (int32_t) n;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, p, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_PROC_FREE(p, n);
        return;
    }
    *procs = p;
    *nprocs = n;
}

/* do these results name the members that never took part? */
static bool names_nonparticipants(const pmix_info_t *results, size_t nresults)
{
    size_t n;

    for (n = 0; NULL != results && n < nresults; n++) {
        if (PMIX_CHECK_KEY(&results[n], PMIX_COLLECTIVE_NONPARTICIPANTS)) {
            return true;
        }
    }
    return false;
}

static void construct_cbfunc(struct pmix_peer_t *pr,
                             pmix_ptl_hdr_t *hdr,
                             pmix_buffer_t *buf,
                             void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;
    pmix_status_t rc;
    pmix_status_t ret;
    int32_t cnt;
    size_t ctxid = SIZE_MAX;
    bool gotctxid = false;
    pmix_proc_t *members = NULL, *nonpart = NULL;
    size_t nmembers = 0, nnonpart = 0;
    size_t ngrpinfo = 0;
    size_t n, m, ninfo, npinfo;
    pmix_info_t grpinfo, *iptr, *pinfo;
    pmix_data_array_t darray;
    void *ilist;

    PMIX_HIDE_UNUSED_PARAMS(pr, hdr);

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "%s pmix:client construct callback activated with %d bytes",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        (NULL == buf) ? -1 : (int) buf->bytes_used);

    if (PMIX_UNLIKELY(NULL == buf)) {
        ret = PMIX_ERR_BAD_PARAM;
        goto report;
    }

    /* a zero-byte buffer indicates that this recv is being
     * completed due to a lost connection */
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        ret = PMIX_ERR_UNREACH;
        goto report;
    }

    /* unpack the returned status */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &ret, &cnt, PMIX_STATUS);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
    }

    if (PMIX_UNLIKELY(PMIX_SUCCESS != ret)) {
        if (PMIX_SUCCESS == rc) {
            unpack_nonparticipants(buf, &nonpart, &nnonpart);
        }
        goto report;
    }

    /* unpack the final membership */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &nmembers, &cnt, PMIX_SIZE);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        goto report;
    } else if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
        goto report;
    }
    if (PMIX_UNLIKELY(!pmix_bfrop_count_fits(buf, nmembers, PMIX_PROC))) {
        ret = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(ret);
        nmembers = 0;
        goto report;
    }
    if (0 < nmembers) {
        PMIX_PROC_CREATE(members, nmembers);
        if (PMIX_UNLIKELY(NULL == members)) {
            ret = PMIX_ERR_NOMEM;
            goto report;
        }
        cnt = nmembers;
        PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, members, &cnt, PMIX_PROC);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            ret = rc;
            goto report;
        }
    }

    /* unpack any ctxid that was provided */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &gotctxid, &cnt, PMIX_BOOL);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        goto report;
    } else if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
        goto report;
    }
    if (gotctxid) {
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &ctxid, &cnt, PMIX_SIZE);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            ret = rc;
            goto report;
        }
    }

    // unpack any group info that was provided
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &ngrpinfo, &cnt, PMIX_SIZE);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        goto report;
    } else if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
        goto report;
    }
    if (0 < ngrpinfo && gotctxid) {
        for (n=0; n < ngrpinfo; n++) {
            PMIX_INFO_CONSTRUCT(&grpinfo);
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &grpinfo, &cnt, PMIX_INFO);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                ret = rc;
                PMIX_INFO_DESTRUCT(&grpinfo);
                goto report;
            }
            /* store the info locally. This came off the wire, so the type is
             * the sending server's word rather than ours - a peer that sends
             * anything but a data array here (an older one, or a broken one)
             * used to have us dereference whatever shared the union. The
             * length is that peer's word too: pmix_server_process_grpinfo()
             * reads element [0] as the contributor's procID, so an empty
             * array reaches it as a read past the end of the allocation */
            if (PMIX_DATA_ARRAY != grpinfo.value.type ||
                NULL == grpinfo.value.data.darray ||
                PMIX_INFO != grpinfo.value.data.darray->type ||
                NULL == grpinfo.value.data.darray->array ||
                0 == grpinfo.value.data.darray->size) {
                PMIX_ERROR_LOG(PMIX_ERR_INVALID_VAL);
                ret = PMIX_ERR_INVALID_VAL;
                PMIX_INFO_DESTRUCT(&grpinfo);
                goto report;
            }
            iptr = (pmix_info_t*)grpinfo.value.data.darray->array;
            ninfo = grpinfo.value.data.darray->size;

            if (PMIX_CHECK_KEY(&grpinfo, PMIX_GROUP_INFO)) {
                // this is just a single array of group info
                rc = pmix_server_process_grpinfo(ctxid, iptr, ninfo);
                if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                    PMIX_ERROR_LOG(rc);
                    ret = rc;
                    PMIX_INFO_DESTRUCT(&grpinfo);
                    goto report;
                }

            } else {
                // contains an array of group info arrays
                for (m=0; m < ninfo; m++) {
                    /* each element is itself an array - same caveat as above,
                     * per entry */
                    if (PMIX_DATA_ARRAY != iptr[m].value.type ||
                        NULL == iptr[m].value.data.darray ||
                        PMIX_INFO != iptr[m].value.data.darray->type ||
                        NULL == iptr[m].value.data.darray->array ||
                        0 == iptr[m].value.data.darray->size) {
                        PMIX_ERROR_LOG(PMIX_ERR_INVALID_VAL);
                        ret = PMIX_ERR_INVALID_VAL;
                        PMIX_INFO_DESTRUCT(&grpinfo);
                        goto report;
                    }
                    pinfo = (pmix_info_t*)iptr[m].value.data.darray->array;
                    npinfo = iptr[m].value.data.darray->size;
                    rc = pmix_server_process_grpinfo(ctxid, pinfo, npinfo);
                    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                        PMIX_ERROR_LOG(rc);
                        ret = rc;
                        PMIX_INFO_DESTRUCT(&grpinfo);
                        goto report;
                    }
                }
            }
            PMIX_INFO_DESTRUCT(&grpinfo);
        }
    }
    unpack_nonparticipants(buf, &nonpart, &nnonpart);

report:
    /* Record the group locally before anything else, and before anything
     * else can fail. This must happen on the completion path shared by both
     * forms of the API, and not in the callback the blocking wrapper
     * installs - a caller of PMIx_Group_construct_nb supplies its own
     * callback, and would otherwise never get the group registered, leaving
     * every subsequent leave/destruct to fail with PMIX_ERR_NOT_FOUND.
     *
     * It also has to come ahead of the results assembly below, whose every
     * failure path jumps to "done". Those failures are not reported to the
     * caller - "ret" is what it sees, and the construct did succeed - so
     * skipping the registration on the way past left the caller told its
     * group was built while nothing here knew about it, with the same
     * PMIX_ERR_NOT_FOUND waiting for it later. */
    if (PMIX_SUCCESS == ret && NULL != members) {
        rc = add_group(cb->grpid, ctxid, cb->notterm, members, nmembers);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
        }
    }

    ilist = PMIx_Info_list_start();

    rc = PMIx_Info_list_add(ilist, PMIX_GROUP_ID, cb->grpid, PMIX_STRING);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIx_Info_list_release(ilist);
        goto done;
    }
    if (NULL != members) {
        darray.array = members;
        darray.size = nmembers;
        darray.type = PMIX_PROC;
        rc = PMIx_Info_list_add(ilist, PMIX_GROUP_MEMBERSHIP, &darray, PMIX_DATA_ARRAY);
        // data was copied into the info
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIx_Info_list_release(ilist);
            goto done;
        }
    }
    if (gotctxid) {
        rc = PMIx_Info_list_add(ilist, PMIX_GROUP_CONTEXT_ID, &ctxid, PMIX_SIZE);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIx_Info_list_release(ilist);
            goto done;
        }
    }
    if (NULL != nonpart) {
        darray.array = nonpart;
        darray.size = nnonpart;
        darray.type = PMIX_PROC;
        rc = PMIx_Info_list_add(ilist, PMIX_COLLECTIVE_NONPARTICIPANTS, &darray, PMIX_DATA_ARRAY);
        // data was copied into the info
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIx_Info_list_release(ilist);
            goto done;
        }
    }
    /* on failure darray is left untouched, so adopting it unchecked handed
     * the tracker an uninitialized pointer that its destructor then freed */
    rc = PMIx_Info_list_convert(ilist, &darray);
    if (PMIX_SUCCESS == rc) {
        cb->info = (pmix_info_t*)darray.array;
        cb->ninfo = darray.size;
    } else {
        /* a conversion that failed partway still created the array it was
         * filling, and nothing adopted it */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
    }
    PMIx_Info_list_release(ilist);

done:
    if (NULL != members) {
        PMIX_PROC_FREE(members, nmembers);
    }
    if (NULL != nonpart) {
        PMIX_PROC_FREE(nonpart, nnonpart);
    }
    if (NULL != cb->cbfunc) {
        cb->cbfunc(ret, cb->info, cb->ninfo, cb->cbdata, relfn, cb);
        return;
    }
    PMIX_RELEASE(cb);
}

/* The status our server answered a request with - or that it did not: a
 * zero-byte buffer means the connection was lost */
static pmix_status_t reply_status(pmix_buffer_t *buf)
{
    pmix_status_t rc, ret;
    int32_t cnt = 1;

    if (PMIX_UNLIKELY(NULL == buf)) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        return PMIX_ERR_UNREACH;
    }
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &ret, &cnt, PMIX_STATUS);
    return (PMIX_SUCCESS == rc) ? ret : rc;
}

/* The server has taken the invitation, and its outcome arrives later as an
 * event, which the watch armed above completes the caller from. If the
 * server did not take it there is no outcome, so complete the caller here. */
static void invite_cbfunc(struct pmix_peer_t *pr, pmix_ptl_hdr_t *hdr,
                          pmix_buffer_t *buf, void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;
    pmix_status_t ret;

    PMIX_HIDE_UNUSED_PARAMS(pr, hdr);

    ret = reply_status(buf);
    if (PMIX_SUCCESS != ret && NULL != cb->watch) {
        watch_failed(cb->watch, ret);
    }
    PMIX_RELEASE(cb);
}

/* The server has taken our accept/decline and raised the event for us. The
 * caller is completed here only when it is not waiting on the construct -
 * an acceptor that named a leader is completed by the leader watch, exactly
 * as it was when this response went out as our own notification - or when
 * the server did not take the answer, so the leader will not hear of it. */
static void join_cbfunc(struct pmix_peer_t *pr, pmix_ptl_hdr_t *hdr,
                        pmix_buffer_t *buf, void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;
    pmix_status_t ret;

    PMIX_HIDE_UNUSED_PARAMS(pr, hdr);

    ret = reply_status(buf);
    if (PMIX_SUCCESS != ret && NULL != cb->watch) {
        watch_failed(cb->watch, ret);
    }
    op_cbfunc_rel(ret, cb);
}

static void destruct_cbfunc(struct pmix_peer_t *pr,
                            pmix_ptl_hdr_t *hdr,
                            pmix_buffer_t *buf,
                            void *cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;
    pmix_status_t rc;
    pmix_status_t ret;
    int32_t cnt;
    pmix_group_t *grp;

    PMIX_HIDE_UNUSED_PARAMS(pr, hdr);

    pmix_output_verbose(2, pmix_client_globals.group_output,
                        "pmix:client recv callback activated with %d bytes",
                        (NULL == buf) ? -1 : (int) buf->bytes_used);

    /* Find this group and drop it - the caller's thread reads this list too
     * (see the grouplock note in pmix_client_ops.h). This happens whatever
     * the reply turns out to be: we asked to destruct, so we are done with
     * the group either way, and leaving it registered on one failure path
     * but not the other left the two disagreeing. */
    pmix_mutex_lock(&pmix_client_globals.grouplock);
    PMIX_LIST_FOREACH(grp, &pmix_client_globals.groups, pmix_group_t) {
        if (0 == strcmp(cb->grpid, grp->grpid)) {
            pmix_list_remove_item(&pmix_client_globals.groups, &grp->super);
            PMIX_RELEASE(grp);
            break;
        }
    }
    pmix_mutex_unlock(&pmix_client_globals.grouplock);

    if (PMIX_UNLIKELY(NULL == buf)) {
        ret = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(ret);
        goto report;
    }

    /* a zero-byte buffer indicates that this recv is being
     * completed due to a lost connection */
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        ret = PMIX_ERR_UNREACH;
        goto report;
    }

    /* unpack the returned status */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &ret, &cnt, PMIX_STATUS);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        ret = rc;
    }

report:
    if (NULL != cb->opcbfunc) {
        cb->opcbfunc(ret, cb->cbdata);
    }
    PMIX_RELEASE(cb);
}

static void info_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                        pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    pmix_group_tracker_t *cb = (pmix_group_tracker_t *) cbdata;
    size_t n, nmembers = 0;
    pmix_proc_t *members = NULL;
    char *grpid = NULL;
    size_t ctxid = SIZE_MAX;
    pmix_status_t rc;

    /* see if anything was returned - e.g., a context id */
    cb->status = status;
    /* copy/save any returned info */
    if (NULL != info && 0 < ninfo) {
        /* the count is set only once there is an array to describe, so a
         * failed allocation leaves the pair agreeing that there is nothing
         * here rather than sending the destructor at a NULL. The scan below
         * still runs either way: the group has been formed and recording it
         * matters more than reporting it. */
        PMIX_INFO_CREATE(cb->results, ninfo);
        if (PMIX_UNLIKELY(NULL == cb->results)) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        } else {
            cb->nresults = ninfo;
        }
        for (n = 0; n < ninfo; n++) {
            /* On the join path this array is a copy of the leader's
             * PMIX_GROUP_CONSTRUCT_COMPLETE event (see join_complete), so
             * these are another process's word for what they contain -
             * check the tags before add_group() is handed the results */
            if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_MEMBERSHIP)) {
                if (PMIX_DATA_ARRAY == info[n].value.type &&
                    NULL != info[n].value.data.darray &&
                    PMIX_PROC == info[n].value.data.darray->type &&
                    NULL != info[n].value.data.darray->array) {
                    members = (pmix_proc_t*)info[n].value.data.darray->array;
                    nmembers = info[n].value.data.darray->size;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID)) {
                if (PMIX_STRING == info[n].value.type &&
                    NULL != info[n].value.data.string) {
                    grpid = info[n].value.data.string;
                }

            } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_CONTEXT_ID)) {
                rc = PMIx_Value_get_number(&info[n].value, &ctxid, PMIX_SIZE);
                if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                    PMIX_ERROR_LOG(rc);
                }
            }
            if (NULL != cb->results) {
                PMIX_INFO_XFER(&cb->results[n], &info[n]);
            }
        }
    }
    if (NULL != members && NULL != grpid) {
        rc = add_group(grpid, ctxid, cb->notterm, members, nmembers);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            /* the group is formed either way; failing to record it here is
             * what makes the later leave/destruct report PMIX_ERR_NOT_FOUND,
             * so it must not pass silently */
            PMIX_ERROR_LOG(rc);
        }
    }

    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    PMIX_POST_OBJECT(cb);
    PMIX_WAKEUP_THREAD(&cb->lock);
}

static pmix_status_t add_group(const char *grpid,
                               size_t ctxid, bool notterm,
                               pmix_proc_t *members, size_t nmembers)
{
    pmix_group_t *grp;

    /* our server holds the membership - see pmix_client_server_has_groups() */
    if (pmix_client_server_has_groups()) {
        return PMIX_SUCCESS;
    }

    /* the caller's thread reads this list, so the lookup and the append have
     * to be one atomic step - two racing completions would otherwise both
     * miss and both append */
    pmix_mutex_lock(&pmix_client_globals.grouplock);

    /* the construct completion path registers the group for every caller,
     * while the callback the blocking wrapper installs still does so for
     * the join path - so tolerate being asked twice for the same group
     * rather than leaving a duplicate on the list */
    PMIX_LIST_FOREACH(grp, &pmix_client_globals.groups, pmix_group_t) {
        if (NULL != grp->grpid && 0 == strcmp(grpid, grp->grpid)) {
            pmix_mutex_unlock(&pmix_client_globals.grouplock);
            return PMIX_SUCCESS;
        }
    }

    /* since the group construction has finished, we can add
     * the group to out list of groups. Always sort the
     * the array to maintain the same view across participants.
     *
     * Nothing here may be left half-built. A group on this list with a
     * NULL grpid is compared against by every caller expanding a group
     * reference, and one with a NULL members array is indexed by them -
     * so a failed allocation has to leave the list as it found it rather
     * than publish a tracker that cannot be read. */
    grp = PMIX_NEW(pmix_group_t);
    if (PMIX_UNLIKELY(NULL == grp)) {
        pmix_mutex_unlock(&pmix_client_globals.grouplock);
        return PMIX_ERR_NOMEM;
    }
    grp->grpid = strdup(grpid);
    if (PMIX_UNLIKELY(NULL == grp->grpid)) {
        pmix_mutex_unlock(&pmix_client_globals.grouplock);
        PMIX_RELEASE(grp);
        return PMIX_ERR_NOMEM;
    }
    if (0 < nmembers) {
        /* the count first: PMIX_PROC_CREATE(0) returns the same NULL an
         * allocation failure does, and a group whose membership has
         * drained is a state this list holds (see the PMIX_GROUP_LEFT
         * handler, which decrements nmbrs and does not drop the group) */
        PMIX_PROC_CREATE(grp->members, nmembers);
        if (PMIX_UNLIKELY(NULL == grp->members)) {
            pmix_mutex_unlock(&pmix_client_globals.grouplock);
            PMIX_RELEASE(grp);
            return PMIX_ERR_NOMEM;
        }
        /* keep the host's order - it is the membership order the caller
         * was handed, and a group reference by rank counts across these
         * members, so sorting here would give group ranks an order
         * different from the one PMIX_GROUP_MEMBERSHIP reports. Every
         * member receives the same array from the host, so their group
         * ranks agree without it. */
        memcpy(grp->members, members, nmembers * sizeof(pmix_proc_t));
    }
    grp->nmbrs = nmembers;
    grp->ctxid = ctxid;
    /* remember the construct-time failure policy so the later destruct can
     * re-apply PMIX_GROUP_NOTIFY_TERMINATION on the caller's behalf */
    grp->notterm = notterm;
    pmix_list_append(&pmix_client_globals.groups, &grp->super);
    pmix_mutex_unlock(&pmix_client_globals.grouplock);

    return PMIX_SUCCESS;
}

