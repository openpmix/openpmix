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
#include "src/include/pmix_globals.h"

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

#include "src/class/pmix_hotel.h"
#include "src/class/pmix_list.h"
#include "src/common/pmix_attributes.h"
#include "src/common/pmix_iof.h"
#include "src/hwloc/pmix_hwloc.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/plog/plog.h"
#include "src/mca/pnet/pnet.h"
#include "src/mca/psensor/psensor.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"

#include "src/client/pmix_client_ops.h"
#include "pmix_server_ops.h"

/* Timeout for either collective in this file. The local-collection phase
 * is ours to bound: until every local participant has contributed we
 * have not called the host, so nothing the host might do about
 * PMIX_TIMEOUT can help a participant that never arrives. */
static void collective_timeout(int sd, short args, void *cbdata)
{
    pmix_server_trkr_t *trk = (pmix_server_trkr_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.connect_output,
                        "ALERT: %s timeout fired",
                        (PMIX_CONNECTNB_CMD == trk->type) ? "connect" : "disconnect");

    /* the timer has fired, so it is no longer armed, and the completion
     * and the tracker destructor both read this to decide whether they
     * still owe libevent a delete. Clear it once, before any arm can
     * return - see the matching line in fence_timeout */
    trk->event_active = false;

    /* already spoken for - see the matching guard in fence_timeout */
    if (trk->completion_fired) {
        return;
    }

    /* with a host, it goes up as it stands - see pmix_server_trk_expire */
    if (PMIX_SUCCESS == pmix_server_trk_expire(trk)) {
        return;
    }

    /* execute the provided callback function with the error */
    if (NULL != trk->op_cbfunc) {
        trk->op_cbfunc(PMIX_ERR_TIMEOUT, trk);
        return; // the cbfunc will have cleaned up the tracker
    }
    /* no completion function was ever attached, so tear the tracker down
     * ourselves - which means unlinking it from the collectives list first.
     * Being on that list is not a reference; releasing while still linked
     * leaves a dangling entry that the next sweep walks into. */
    pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
    PMIX_RELEASE(trk);
}

/* Pull a PMIX_TIMEOUT out of the directives the client sent, if it gave
 * one. Use the type-tolerant accessor rather than a raw union read so any
 * integer type is accepted, and convert through a uint32_t of its own:
 * the accessor writes exactly the width of the requested type, so handing
 * it the address of a wider time_t would fill only half the field - the
 * wrong half on a big-endian host. */
static pmix_status_t check_timeout(pmix_info_t *info, size_t ninfo, struct timeval *tv)
{
    size_t n;
    uint32_t tmo;
    pmix_status_t rc;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_TIMEOUT)) {
            /* A value that will not convert is reported, not dropped. It
             * used to be swallowed here, which is the worst answer
             * available: the caller asked to be released after a bounded
             * wait and instead got an unbounded one - a hang produced by
             * the very directive meant to prevent it, with nothing said
             * anywhere. pmix_server_fence rejects the request on this
             * arm; the two families now agree. */
            rc = PMIx_Value_get_number(&info[n].value, &tmo, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }
            tv->tv_sec = tmo;
            return PMIX_SUCCESS;
        }
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_disconnect(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                     pmix_op_cbfunc_t cbfunc)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_info_t *info = NULL;
    size_t nprocs, ninfo, ninf, nstrip;
    pmix_server_trkr_t *trk;
    pmix_proc_t *procs = NULL;
    struct timeval tv = {0, 0};

    /* unpack the number of procs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* there must be at least one proc - we do not allow the client
     * to send us NULL proc as the server has no idea what to do
     * with that situation. Instead, the client should at least send
     * us their own namespace for the use-case where the connection
     * spans all procs in that namespace */
    /* the buffer must hold that many packed procs before the count
     * sizes the allocation below. The qsort and the free below walk the
     * same count */
    cnt = nprocs;
    if (nprocs < 1 || !pmix_bfrop_count_fits(buf, nprocs, PMIX_PROC)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        rc = PMIX_ERR_BAD_PARAM;
        goto cleanup;
    }

    /* unpack the procs */
    PMIX_PROC_CREATE(procs, nprocs);
    if (NULL == procs) {
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }
    cnt = nprocs;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, procs, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* a participant may be named as a group we hold - see
     * pmix_server_grpmbr.c */
    rc = pmix_server_grp_expand_procs(&procs, &nprocs);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }
    /* the requester must be one of the participants. The client library
     * checks this too, except when it relies on us for its groups */
    if (!pmix_server_grp_is_participant(cd->peer, procs, nprocs)) {
        rc = PMIX_ERR_NOT_A_MEMBER;
        goto cleanup;
    }
    /* sort the procs */
    qsort(procs, nprocs, sizeof(pmix_proc_t), pmix_util_compare_proc);

    /* unpack the number of provided info structs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &ninf, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* two slots are seeded at info[ninf] and info[ninf+1] before
     * anything is unpacked, so check the count here: the buffer must
     * hold that many packed infos */
    cnt = ninf;
    if (!pmix_bfrop_count_fits(buf, ninf, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    ninfo = ninf + 2;
    PMIX_INFO_CREATE(info, ninfo);
    if (NULL == info) {
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }
    /* store the default response */
    rc = PMIX_SUCCESS;
    PMIX_INFO_LOAD(&info[ninf+1], PMIX_LOCAL_COLLECTIVE_STATUS, &rc, PMIX_STATUS);
    PMIX_INFO_LOAD(&info[ninf], PMIX_SORTED_PROC_ARRAY, NULL, PMIX_BOOL);
    if (0 < ninf) {
        /* unpack the info */
        cnt = ninf;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        /* a collective is made for all of its participants, not for
         * one requester, so it carries no requester's identity - nor a
         * collective status but the one seeded above */
        nstrip = pmix_server_strip_collective_keys(info, ninf, ninfo);
        ninf -= nstrip;
        ninfo -= nstrip;
        /* check for a timeout */
        rc = check_timeout(info, ninf, &tv);
        if (PMIX_SUCCESS != rc) {
            goto cleanup;
        }
    }

    /* find/create the local tracker for this operation */
    if (NULL == (trk = pmix_server_get_tracker(NULL, procs, nprocs, PMIX_DISCONNECTNB_CMD))) {
        /* we don't have this tracker yet, so get a new one */
        if (NULL == (trk = pmix_server_new_tracker(NULL, procs, nprocs, PMIX_DISCONNECTNB_CMD))) {
            /* only if a bozo error occurs */
            PMIX_ERROR_LOG(PMIX_ERROR);
            rc = PMIX_ERROR;
            goto cleanup;
        }
        trk->op_cbfunc = cbfunc;
    }

    /* already handed to the host after it ran out of time: this caller
     * missed the deadline - see pmix_server_trk_expire */
    if (trk->expired) {
        rc = PMIX_ERR_TIMEOUT;
        goto cleanup;
    }

    /* if the info keys have not been provided yet, pass
     * them along here */
    if (NULL == trk->info && NULL != info) {
        trk->info = info;
        trk->ninfo = ninfo;
        info = NULL;
        ninfo = 0;
    }

    /* add this contributor to the tracker so they get
     * notified when we are done. Count its namespace first, in case the
     * tracker was built before we had heard of it - see
     * pmix_server_trk_join. */
    pmix_server_trk_join(trk, cd->peer);
    pmix_list_append(&trk->local_cbs, &cd->super);

    /* if a timeout was specified, arm it once - guard against re-arming for
     * each contributor. Do not retain the tracker: its collectives-list
     * reference persists until completion, and completion deletes the timer
     * before releasing (mirroring the fence family). */
    if (0 < tv.tv_sec && !trk->event_active) {
        PMIX_THREADSHIFT_DELAY(trk, collective_timeout, tv.tv_sec);
        trk->event_active = true;
    }

    /* If all local contributions have been received, let the local host's
     * server know that we are at the "fence" point - they will callback
     * once the [dis]connect across all participants has been completed.
     *
     * A tracker the host already owns is excluded for the reason spelled
     * out in pmix_server_fence: get_tracker matches on the participant
     * set, so a second non-blocking call over the same set - or a call from
     * a rank that reconnected - is handed the in-flight tracker, and completing it again gives the
     * host two operations against one cbdata and ends in a double
     * release. */
    if (!trk->host_called && pmix_server_trk_complete(trk)) {
        /* delete the local-phase timer before handing the tracker to the
         * host, so a late internal timeout cannot race the host completion
         * (which could return the tracker after we released it). Once handed
         * up, the host owns any further timeout. */
        if (trk->event_active) {
            pmix_event_del(&trk->ev);
            trk->event_active = false;
        }
        if (NULL == pmix_host_server.disconnect) {
            if (trk->local) {
                /* Nobody outside this node is involved and the host offers no
                 * way to be told, so complete the operation here.  This is the
                 * ONLY case in which an all-local operation is finished
                 * without the host: see the connect path below for why
                 * locality on its own is not a reason to skip it.
                 * The cbfunc thread-shifts the call prior to processing, so it
                 * is okay to call it directly from here. */
                trk->host_called = false; // the host will not be calling us back
                cbfunc(PMIX_SUCCESS, trk);
                /* ensure that the switchyard doesn't release the caddy */
                rc = PMIX_SUCCESS;
                goto cleanup;
            }
            /* the host cannot execute this operation. Detach this caddy so
             * the switchyard can send the error to this caller, and drive the
             * op completion function to notify all other participants and tear
             * down the tracker (unlink from collectives + release, exactly
             * once). Releasing the still-linked tracker directly here would
             * leave a dangling collectives entry and double-free this caddy. */
            pmix_list_remove_item(&trk->local_cbs, &cd->super);
            cd->trk = NULL;
            trk->host_called = false;
            cbfunc(PMIX_ERR_NOT_SUPPORTED, trk);
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto cleanup;
        } else {
            trk->host_called = true;
            if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
                /* the host is told less, not nothing - see
                 * pmix_server_set_participants() */
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            }
            PMIX_HOST_UPCALL(rc, op, disconnect, cbfunc, trk, trk->pcs, trk->npcs, trk->info,
                             trk->ninfo);
            if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
                /* clear the caddy from this tracker so it can be
                 * released upon return - the switchyard will send an
                 * error to this caller, and so the op completion
                 * function doesn't need to do so */
                pmix_list_remove_item(&trk->local_cbs, &cd->super);
                cd->trk = NULL;
                /* we need to ensure that all other local participants don't
                 * just hang waiting for the error return, so execute
                 * the op completion function - it threadshifts the call
                 * prior to processing, so it is okay to call it directly
                 * from here */
                trk->host_called = false; // the host will not be calling us back
                cbfunc(rc, trk);
            } else if (PMIX_OPERATION_SUCCEEDED == rc) {
                /* the operation was atomically completed and the host will
                 * not be calling us back - ensure we notify all participants.
                 * the cbfunc thread-shifts the call prior to processing,
                 * so it is okay to call it directly from here */
                trk->host_called = false; // the host will not be calling us back
                cbfunc(PMIX_SUCCESS, trk);
                /* ensure that the switchyard doesn't release the caddy */
                rc = PMIX_SUCCESS;
            }
        }
    } else {
        rc = PMIX_SUCCESS;
    }

cleanup:
    if (NULL != procs) {
        PMIX_PROC_FREE(procs, nprocs);
    }
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    return rc;
}

/* The endpoint keys are filled by this server, not by the caller's
 * directives.
 *
 * PMIX_PROC_INFO_ARRAY and PMIX_JOB_INFO_ARRAY are how the exchange carries
 * one participant's data to the others: the host registers each entry it
 * finds under them, as an update to the namespace the entry's first element
 * names, on every node that hosts a participant. This server builds the
 * process entries itself from what each rank committed, and the job-level
 * ones from what it holds of each job - but the host receives them
 * in the SAME array as the caller's directives, so a directive under either
 * key was indistinguishable from an endpoint entry, though nothing here
 * built or checked it. Remove them, in the place and the
 * manner pmix_server_strip_collective_keys() removes its keys: only
 * the first "nfrom" entries are the caller's, and the survivors are moved
 * down. Returns the number removed. */
static size_t strip_endpoint_directives(pmix_info_t *info, size_t nfrom, size_t ninfo)
{
    size_t n, m = 0;

    for (n = 0; n < ninfo; n++) {
        if (n < nfrom &&
            (PMIx_Check_key(info[n].key, PMIX_PROC_INFO_ARRAY) ||
             PMIx_Check_key(info[n].key, PMIX_JOB_INFO_ARRAY))) {
            PMIx_Info_destruct(&info[n]);
            continue;
        }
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

/* Does a job-level entry from the optional tail describe the sender's own
 * namespace? The client library builds it as a data array of info whose
 * first element is PMIX_NSPACE, holding the sender's namespace (see
 * pmix_client_connect.c). We build the entry the host is given ourselves
 * (build_job_info), for the sender's namespace, so one naming any other
 * namespace asks for something we do not do, and is refused along with one
 * that is not that shape at all. */
static bool job_info_is_senders(const pmix_info_t *endpt, const pmix_peer_t *peer)
{
    const pmix_data_array_t *darray;
    const pmix_info_t *first;

    if (PMIX_DATA_ARRAY != endpt->value.type) {
        return false;
    }
    darray = endpt->value.data.darray;
    if (NULL == darray || PMIX_INFO != darray->type ||
        0 == darray->size || NULL == darray->array) {
        return false;
    }
    first = (const pmix_info_t *) darray->array;
    if (!PMIx_Check_key(first->key, PMIX_NSPACE) ||
        PMIX_PROC_NSPACE != first->value.type ||
        NULL == first->value.data.nspace) {
        return false;
    }
    if (NULL == peer->info || NULL == peer->info->pname.nspace) {
        return false;
    }
    return PMIx_Check_nspace_strict(*first->value.data.nspace, peer->info->pname.nspace);
}

/* Is this one of the values a job's registration alone decides - its owner
 * and the owner's groups, who else may access it, and what its session
 * holds? Every server hosting a participant has them from its own host */
static bool registration_only(const char *key)
{
    return (pmix_server_is_identity_key(key) ||
            PMIx_Check_key(key, PMIX_USER_GRPIDS) ||
            PMIx_Check_key(key, PMIX_ACCESS_PERMISSIONS) ||
            PMIx_Check_key(key, PMIX_ACCESS_USERIDS) ||
            PMIx_Check_key(key, PMIX_ACCESS_GRPIDS) ||
            PMIx_Check_key(key, PMIX_SESSION_ID) ||
            PMIx_Check_key(key, PMIX_SESSION_INFO_ARRAY) ||
            pmix_check_session_info(key));
}

/* Does the tracker already carry the job-level entry of this namespace? */
static bool have_job_info(const pmix_server_trkr_t *trk, const char *nspace)
{
    const pmix_info_t *first;
    size_t n;

    for (n = 0; n < trk->ninfo; n++) {
        /* only build_job_info makes these, so the shape is known */
        if (PMIx_Check_key(trk->info[n].key, PMIX_JOB_INFO_ARRAY)) {
            first = (const pmix_info_t *) trk->info[n].value.data.darray->array;
            if (PMIx_Check_nspace_strict(*first->value.data.nspace, nspace)) {
                return true;
            }
        }
    }
    return false;
}

/* Build the job-level entry of a participant's namespace from what this
 * server holds of the job: a PMIX_JOB_INFO_ARRAY whose first element is the
 * namespace, then the job's data less what registration_only names. Sets
 * *have false, and leaves xfer untouched, when we hold none; that is not an
 * error. */
static pmix_status_t build_job_info(pmix_peer_t *peer, pmix_info_t *xfer, bool *have)
{
    pmix_data_array_t darray;
    pmix_status_t rc;
    pmix_kval_t *kv;
    pmix_proc_t proc;
    pmix_cb_t cb;
    void *ilist;

    *have = false;
    PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, PMIX_RANK_WILDCARD);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &proc;
    cb.scope = PMIX_SCOPE_UNDEF;
    cb.copy = false;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS != rc) {
        /* a fetch may append and then fail - start the second from an
         * empty list */
        PMIX_LIST_DESTRUCT(&cb.kvs);
        PMIX_CONSTRUCT(&cb.kvs, pmix_list_t);
        PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    }
    if (PMIX_SUCCESS != rc || 0 == pmix_list_get_size(&cb.kvs)) {
        PMIX_DESTRUCT(&cb);
        return (PMIX_ERR_NOMEM == rc) ? rc : PMIX_SUCCESS;
    }

    ilist = PMIx_Info_list_start();
    if (NULL == ilist) {
        PMIX_DESTRUCT(&cb);
        return PMIX_ERR_NOMEM;
    }
    rc = PMIx_Info_list_add(ilist, PMIX_NSPACE, proc.nspace, PMIX_PROC_NSPACE);
    PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
        if (PMIX_SUCCESS != rc) {
            break;
        }
        if (PMIx_Check_key(kv->key, PMIX_NSPACE) || registration_only(kv->key)) {
            continue;
        }
        /* one entry for each key, as the client library builds its own: a
         * job has an array for every node and process, and each server has
         * them all from its registration of the job */
        rc = PMIx_Info_list_add_value_unique(ilist, kv->key, kv->value, true);
    }
    PMIX_DESTRUCT(&cb);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Info_list_convert(ilist, &darray);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Info_load(xfer, PMIX_JOB_INFO_ARRAY, &darray, PMIX_DATA_ARRAY);
            *have = (PMIX_SUCCESS == rc);
        }
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
    }
    PMIx_Info_list_release(ilist);
    return rc;
}

/* Append one info to a tracker's array. The array is rebuilt rather than
 * grown in place because it is handed to the host as a unit.
 *
 * The new one is copied first and its status checked, so a value that will
 * not copy leaves the tracker as it was. Those already there are moved, not
 * copied: each contributor adds one, and copying them all each time costs
 * the square of the number of contributors. */
static pmix_status_t add_trk_info(pmix_server_trkr_t *trk, pmix_info_t *src)
{
    pmix_info_t *iptr;
    size_t ninf;
    pmix_status_t rc;

    ninf = trk->ninfo + 1;
    PMIX_INFO_CREATE(iptr, ninf);
    if (NULL == iptr) {
        return PMIX_ERR_NOMEM;
    }
    rc = PMIx_Info_xfer(&iptr[trk->ninfo], src);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_INFO_FREE(iptr, ninf);
        return rc;
    }
    /* the ones it has move over as they are */
    if (NULL != trk->info) {
        memcpy(iptr, trk->info, trk->ninfo * sizeof(pmix_info_t));
        free(trk->info);
    }
    trk->info = iptr;
    trk->ninfo = ninf;
    return PMIX_SUCCESS;
}

/* Whether a call of this rank is on the tracker already, on this
 * connection or an earlier one */
static bool has_contributed(pmix_server_trkr_t *trk, pmix_peer_t *peer)
{
    pmix_server_caddy_t *cd;

    PMIX_LIST_FOREACH (cd, &trk->local_cbs, pmix_server_caddy_t) {
        if (NULL != cd->peer && cd->peer->info == peer->info) {
            return true;
        }
    }
    return false;
}

/* A rank's entry on the tracker, as pmix_server_build_proc_info() makes
 * them: the process, then its data */
static pmix_info_t *find_proc_info(pmix_server_trkr_t *trk, const pmix_name_t *name)
{
    const pmix_data_array_t *array;
    const pmix_info_t *first;
    size_t n;

    for (n = 0; n < trk->ninfo; n++) {
        if (!PMIx_Check_key(trk->info[n].key, PMIX_PROC_INFO_ARRAY) ||
            PMIX_DATA_ARRAY != trk->info[n].value.type) {
            continue;
        }
        array = trk->info[n].value.data.darray;
        if (NULL == array || PMIX_INFO != array->type || 0 == array->size ||
            NULL == array->array) {
            continue;
        }
        first = (const pmix_info_t *) array->array;
        if (PMIx_Check_key(first->key, PMIX_PROCID) && PMIX_PROC == first->value.type &&
            NULL != first->value.data.proc && first->value.data.proc->rank == name->rank &&
            PMIx_Check_nspace_strict(first->value.data.proc->nspace, name->nspace)) {
            return &trk->info[n];
        }
    }
    return NULL;
}

pmix_status_t pmix_server_connect(pmix_server_caddy_t *cd,
                                  pmix_buffer_t *buf,
                                  pmix_op_cbfunc_t cbfunc)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_proc_t *procs = NULL;
    pmix_info_t *info = NULL, endpt, *earlier;
    size_t nprocs, ninfo, ninf, nstrip;
    bool haveendpt, wantjob = false;
    pmix_server_trkr_t *trk;
    struct timeval tv = {0, 0};

    pmix_output_verbose(2, pmix_server_globals.connect_output,
                        "recvd CONNECT from peer %s:%d",
                        cd->peer->info->pname.nspace, cd->peer->info->pname.rank);

    /* unpack the number of procs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* there must be at least one proc - we do not allow the client
     * to send us NULL proc as the server has no idea what to do
     * with that situation. Instead, the client should at least send
     * us their own namespace for the use-case where the connection
     * spans all procs in that namespace */
    /* the buffer must hold that many packed procs before the count
     * sizes the allocation below. The qsort and the free below walk the
     * same count */
    cnt = nprocs;
    if (nprocs < 1 || !pmix_bfrop_count_fits(buf, nprocs, PMIX_PROC)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        rc = PMIX_ERR_BAD_PARAM;
        goto cleanup;
    }

    /* unpack the procs */
    PMIX_PROC_CREATE(procs, nprocs);
    if (NULL == procs) {
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }
    cnt = nprocs;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, procs, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* a participant may be named as a group we hold - see
     * pmix_server_grpmbr.c */
    rc = pmix_server_grp_expand_procs(&procs, &nprocs);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }
    /* the requester must be one of the participants. The client library
     * checks this too, except when it relies on us for its groups */
    if (!pmix_server_grp_is_participant(cd->peer, procs, nprocs)) {
        rc = PMIX_ERR_NOT_A_MEMBER;
        goto cleanup;
    }
    /* sort the procs */
    qsort(procs, nprocs, sizeof(pmix_proc_t), pmix_util_compare_proc);

    /* unpack the number of provided info structs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &ninf, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* two slots are seeded at info[ninf] and info[ninf+1] before
     * anything is unpacked, so check the count here: the buffer must
     * hold that many packed infos */
    cnt = ninf;
    if (!pmix_bfrop_count_fits(buf, ninf, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    ninfo = ninf + 2;
    PMIX_INFO_CREATE(info, ninfo);
    if (NULL == info) {
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }
    /* store the default response */
    rc = PMIX_SUCCESS;
    PMIX_INFO_LOAD(&info[ninf+1], PMIX_LOCAL_COLLECTIVE_STATUS, &rc, PMIX_STATUS);
    PMIX_INFO_LOAD(&info[ninf], PMIX_SORTED_PROC_ARRAY, NULL, PMIX_BOOL);
    if (0 < ninf) {
        /* unpack the info */
        cnt = ninf;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        /* a collective is made for all of its participants, not for
         * one requester, so it carries no requester's identity - nor a
         * collective status but the one seeded above */
        nstrip = pmix_server_strip_collective_keys(info, ninf, ninfo);
        ninf -= nstrip;
        ninfo -= nstrip;
        /* ...nor any endpoint data of the caller's own making */
        nstrip = strip_endpoint_directives(info, ninf, ninfo);
        ninf -= nstrip;
        ninfo -= nstrip;
        /* check for a timeout */
        rc = check_timeout(info, ninf, &tv);
        if (PMIX_SUCCESS != rc) {
            goto cleanup;
        }
    }

    /* find/create the local tracker for this operation */
    if (NULL == (trk = pmix_server_get_tracker(NULL, procs, nprocs, PMIX_CONNECTNB_CMD))) {
        /* we don't have this tracker yet, so get a new one */
        if (NULL == (trk = pmix_server_new_tracker(NULL, procs, nprocs, PMIX_CONNECTNB_CMD))) {
            /* only if a bozo error occurs. Do NOT drive the completion
             * function here: it takes a tracker, not this caddy, and there
             * is no tracker to give it. Returning the error is enough - the
             * switchyard answers this caller and releases the caddy, so the
             * client cannot hang. Handing it the caddy read a
             * pmix_server_caddy_t as a pmix_server_trkr_t and then released
             * the caddy a second time. */
            PMIX_ERROR_LOG(PMIX_ERROR);
            rc = PMIX_ERROR;
            goto cleanup;
        }
        trk->op_cbfunc = cbfunc;
    }

    /* already handed to the host after it ran out of time: this caller
     * missed the deadline - see pmix_server_trk_expire */
    if (trk->expired) {
        rc = PMIX_ERR_TIMEOUT;
        goto cleanup;
    }

    /* if the info keys have not been provided yet, pass
     * them along here */
    if (NULL == trk->info && NULL != info) {
        trk->info = info;
        trk->ninfo = ninfo;
        info = NULL;
        ninfo = 0;
    }

    /* Everything between here and the local_cbs append MODIFIES the
     * tracker, and a tracker the host already owns must not be modified.
     *
     * That state is reachable: pmix_server_get_tracker matches on the
     * participant set, so a second call from a rank that already called
     * in - a second non-blocking call, or one made after the rank
     * reconnected - joins the in-flight tracker, which the rank's first
     * call helped complete (pmix_server_trk_join counts a rank once,
     * however many calls it makes). Two things then
     * go wrong. add_trk_info rebuilds trk->info and frees the old array -
     * the very array this server handed to pmix_host_server.connect,
     * which the host may read until it calls back. And a failure in here
     * jumps to trkerr, which drives the completion: that replies to every
     * participant, unlinks the tracker and releases it, while the host
     * still holds it as cbdata - so the host's callback then runs
     * pmix_server_cnct_cbfunc on freed memory.
     *
     * A late contributor loses nothing by being skipped. Its endpoint
     * data is built from cd->peer->info, and every connection of a rank
     * shares its pmix_rank_info_t - so what it would contribute is
     * precisely what the rank already contributed. All it needs is to be on local_cbs,
     * which the pending completion drains. */
    if (!trk->host_called) {
        /* Drain whatever optional blobs this client sent, and route them by
         * key rather than by position. They used to be read positionally -
         * endpoint first, job-level second - which only works while a client
         * sends both or neither. A client that sends just one would have had
         * it taken for the other, and a client that has stopped sending its
         * own endpoint data (this server now builds that itself, below) is
         * exactly that case. Unknown keys are dropped rather than refused:
         * this is an optional tail, and a peer of another release may put
         * something here we have no use for.
         *
         * The one we act on is PMIX_JOB_INFO_ARRAY, and only as a request.
         * A client sends its job's data when it is the one to provide it
         * for its namespace, but it was given that data by this server, so
         * the entry is built from what we hold (build_job_info) and the
         * client's copy is let go. */
        while (true) {
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &endpt, &cnt, PMIX_INFO);
            if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
                break;
            }
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                /* the unpack zeroes the key and value before it reads
                 * anything, so this element is a valid pmix_info_t
                 * whatever point it failed at - and it may already hold
                 * an allocation, since the value unpack can fail partway
                 * through a data array */
                PMIX_INFO_DESTRUCT(&endpt);
                goto trkerr;
            }
            /* An older client still sends its own puts, as a
             * PMIX_PROC_INFO_ARRAY. We no longer take them, so they go the
             * way of an unknown key: what a process has made public is what
             * it committed, and this server has that on the rank's modex
             * log - reading it there also keeps data the client never
             * committed out of the exchange. */
            if (PMIX_CHECK_KEY(&endpt, PMIX_JOB_INFO_ARRAY) &&
                !job_info_is_senders(&endpt, cd->peer)) {
                /* not dropped like an unknown key: the key is known and the
                 * entry is not what the client library builds, which no
                 * client built from this library sends */
                pmix_output_verbose(2, pmix_server_globals.connect_output,
                                    "connect: refusing job-level data that is "
                                    "not for the sender's own namespace");
                PMIX_INFO_DESTRUCT(&endpt);
                rc = PMIX_ERR_BAD_PARAM;
                goto trkerr;
            }
            if (PMIX_CHECK_KEY(&endpt, PMIX_JOB_INFO_ARRAY)) {
                wantjob = true;
            }
            PMIX_INFO_DESTRUCT(&endpt);
        }

        /* this job's data, once for the namespace */
        if (wantjob && !have_job_info(trk, cd->peer->info->pname.nspace)) {
            rc = build_job_info(cd->peer, &endpt, &haveendpt);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto trkerr;
            }
            if (haveendpt) {
                rc = add_trk_info(trk, &endpt);
                PMIX_INFO_DESTRUCT(&endpt);
                if (PMIX_SUCCESS != rc) {
                    goto trkerr;
                }
            }
        }

        /* This process's own contribution, built from what it has
         * committed. There is one for the rank, however many calls it
         * makes, and it is the newest: it may have committed more since,
         * or been lost and started again */
        rc = pmix_server_build_proc_info(cd->peer->info, false, &endpt, &haveendpt);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto trkerr;
        }
        if (haveendpt) {
            earlier = has_contributed(trk, cd->peer)
                          ? find_proc_info(trk, &cd->peer->info->pname) : NULL;
            if (NULL != earlier && !trk->host_called) {
                PMIX_INFO_DESTRUCT(earlier);
                memcpy(earlier, &endpt, sizeof(pmix_info_t));
                rc = PMIX_SUCCESS;
            } else if (NULL == earlier) {
                rc = add_trk_info(trk, &endpt);
                PMIX_INFO_DESTRUCT(&endpt);
            } else {
                PMIX_INFO_DESTRUCT(&endpt);
            }
            if (PMIX_SUCCESS != rc) {
                goto trkerr;
            }
        }
    }

    /* add this contributor to the tracker so they get
     * notified when we are done. Count its namespace first, in case the
     * tracker was built before we had heard of it - see
     * pmix_server_trk_join. */
    pmix_server_trk_join(trk, cd->peer);
    pmix_list_append(&trk->local_cbs, &cd->super);

    /* if a timeout was specified, arm it once - guard against re-arming for
     * each contributor. Do not retain the tracker: its collectives-list
     * reference persists until completion, and completion deletes the timer
     * before releasing (mirroring the fence family). */
    if (0 < tv.tv_sec && !trk->event_active) {
        PMIX_THREADSHIFT_DELAY(trk, collective_timeout, tv.tv_sec);
        trk->event_active = true;
    }

    /* If all local contributions have been received, let the local host's
     * server know that we are at the "fence" point - they will callback
     * once the [dis]connect across all participants has been completed.
     *
     * A tracker the host already owns is excluded for the reason spelled
     * out in pmix_server_fence: get_tracker matches on the participant
     * set, so a second non-blocking call over the same set - or a call from
     * a rank that reconnected - is handed the in-flight tracker, and completing it again gives the
     * host two operations against one cbdata and ends in a double
     * release. */
    if (!trk->host_called && pmix_server_trk_complete(trk)) {
        /* delete the local-phase timer before handing the tracker to the
         * host, so a late internal timeout cannot race the host completion
         * (which could return the tracker after we released it). Once handed
         * up, the host owns any further timeout. */
        if (trk->event_active) {
            pmix_event_del(&trk->ev);
            trk->event_active = false;
        }
        if (NULL == pmix_host_server.connect) {
            if (trk->local) {
                /* Nobody outside this node is involved and the host offers no
                 * way to be told, so complete the operation here.
                 *
                 * Note what is NOT a reason to take this path: that every
                 * participant happens to be local.  Being "connected" is not
                 * a property of this server - it is a request that the HOST
                 * treat the participants as one application for fault
                 * purposes, and the host is the only thing that sees a member
                 * terminate and can notify the rest of the assemblage.  A
                 * host told nothing about an assemblage cannot keep that
                 * promise for it, and neither can we: the obligation outlives
                 * this call, and this library does not watch for a member's
                 * death.  Skipping the host for a single-node assemblage
                 * therefore did not save work, it silently dropped the only
                 * thing the operation was for.  The deferred path in
                 * pmix_server_registration.c has always called the host
                 * regardless of locality, so the two halves of the same
                 * operation did not even agree.
                 * The cbfunc thread-shifts the call prior to processing, so it
                 * is okay to call it directly from here. */
                trk->host_called = false; // the host will not be calling us back
                cbfunc(PMIX_SUCCESS, trk);
                /* ensure that the switchyard doesn't release the caddy */
                rc = PMIX_SUCCESS;
                goto cleanup;
            }
            /* the host cannot execute this operation. Detach this caddy so
             * the switchyard can send the error to this caller, and drive the
             * op completion function to notify all other participants and tear
             * down the tracker (unlink from collectives + release, exactly
             * once). Releasing the still-linked tracker directly here would
             * leave a dangling collectives entry and double-free this caddy. */
            pmix_list_remove_item(&trk->local_cbs, &cd->super);
            cd->trk = NULL;
            trk->host_called = false;
            cbfunc(PMIX_ERR_NOT_SUPPORTED, trk);
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto cleanup;
        } else {
            trk->host_called = true;
            if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
                /* the host is told less, not nothing - see
                 * pmix_server_set_participants() */
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            }
            PMIX_HOST_UPCALL(rc, op, connect, cbfunc, trk, trk->pcs, trk->npcs, trk->info,
                             trk->ninfo);
            if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
                /* clear the caddy from this tracker so it can be
                 * released upon return - the switchyard will send an
                 * error to this caller, and so the op completion
                 * function doesn't need to do so */
                pmix_list_remove_item(&trk->local_cbs, &cd->super);
                cd->trk = NULL;
                /* we need to ensure that all other local participants don't
                 * just hang waiting for the error return, so execute
                 * the op completion function - it threadshifts the call
                 * prior to processing, so it is okay to call it directly
                 * from here */
                trk->host_called = false; // the host will not be calling us back
                cbfunc(rc, trk);
            } else if (PMIX_OPERATION_SUCCEEDED == rc) {
                /* the operation was atomically completed and the host will
                 * not be calling us back - ensure we notify all participants.
                 * the cbfunc thread-shifts the call prior to processing,
                 * so it is okay to call it directly from here */
                trk->host_called = false; // the host will not be calling us back
                cbfunc(PMIX_SUCCESS, trk);
                /* ensure that the switchyard doesn't release the caddy */
                rc = PMIX_SUCCESS;
            }
        }
    } else {
        rc = PMIX_SUCCESS;
    }
    goto cleanup;

trkerr:
    /* We have a tracker and this caddy never joined it, so nothing left in
     * the tree will ever complete it: it would sit on the collectives list
     * for the life of the server, and any participant that contributed
     * ahead of us would wait in PMIx_Connect forever. (A later connect
     * over the same participant set finds and reuses the stranded tracker,
     * carrying the stale info we half-assembled onto it.)
     *
     * Fail the whole collective instead, exactly as the host-refusal arm
     * above does: cbfunc replies to every caddy on local_cbs, unlinks the
     * tracker from collectives and releases it. This caddy is not on that
     * list, so the switchyard still owns it and answers this caller with
     * rc - which is why there is no detach to do here.
     *
     * These arms sit between the tracker lookup and the local_cbs append
     * only because the endpoint and job-info blocks were threaded in
     * between the two; pmix_server_disconnect has no such window.
     *
     * Only a tracker the host does NOT own can reach here - the guard
     * above keeps a late contributor out of the block that jumps to this
     * label - which is what makes clearing host_called and driving the
     * completion safe. */
    trk->host_called = false;
    cbfunc(rc, trk);

cleanup:
    if (NULL != procs) {
        PMIX_PROC_FREE(procs, nprocs);
    }
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    return rc;
}
