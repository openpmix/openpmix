/*
 * Copyright (c) 2010      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2012      Los Alamos National Security, Inc. All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"
#include "pmix_common.h"

#include "src/event/pmix_event.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_output.h"

#include "src/mca/psensor/base/base.h"

pmix_status_t pmix_psensor_base_start(pmix_peer_t *requestor, pmix_status_t error,
                                      const pmix_info_t *monitor, const pmix_info_t directives[],
                                      size_t ndirs)
{
    pmix_psensor_active_module_t *mod;
    pmix_status_t rc;
    bool serviced = false;

    pmix_output_verbose(5, pmix_psensor_base_framework.framework_output,
                        "%s:%d sensor:base: starting sensors", pmix_globals.myid.nspace,
                        pmix_globals.myid.rank);

    /* offer the request to the start function of all modules in
     * priority order. A module that recognizes the monitor claims it by
     * returning PMIX_SUCCESS; one that does not declines with
     * PMIX_ERR_TAKE_NEXT_OPTION so the next module gets a chance. */
    PMIX_LIST_FOREACH (mod, &pmix_psensor_base.actives, pmix_psensor_active_module_t) {
        if (NULL == mod->module->start) {
            continue;
        }
        rc = mod->module->start(requestor, error, monitor, directives, ndirs);
        if (PMIX_SUCCESS == rc) {
            /* a module claimed and started the request */
            serviced = true;
        } else if (PMIX_ERR_TAKE_NEXT_OPTION != rc) {
            /* the module claimed the request but hit a hard error */
            return rc;
        }
    }

    /* if no module could service the request, report not supported
     * upwards so the server knows to ask the host to try. This matches
     * the convention pstat uses (its unsupported module returns
     * PMIX_ERR_NOT_SUPPORTED) when nothing can meet the request. */
    if (!serviced) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    return PMIX_SUCCESS;
}

pmix_status_t pmix_psensor_base_stop(pmix_peer_t *requestor, char *id)
{
    pmix_psensor_active_module_t *mod;
    pmix_status_t rc, ret = PMIX_SUCCESS;

    pmix_output_verbose(5, pmix_psensor_base_framework.framework_output,
                        "%s:%d sensor:base: stopping sensors", pmix_globals.myid.nspace,
                        pmix_globals.myid.rank);

    /* call the stop function of all modules in priority order */
    PMIX_LIST_FOREACH (mod, &pmix_psensor_base.actives, pmix_psensor_active_module_t) {
        if (NULL != mod->module->stop) {
            rc = mod->module->stop(requestor, id);
            if (PMIX_SUCCESS != rc && PMIX_ERR_TAKE_NEXT_OPTION != rc) {
                if (PMIX_SUCCESS == ret) {
                    ret = rc;
                }
                /* need to continue to ensure that all
                 * sensors have been stopped */
            }
        }
    }

    return ret;
}

/* one peer's count of live monitors */
typedef struct {
    pmix_list_item_t super;
    pmix_peer_t *peer; // not retained - each claim's tracker holds it
    int count;
} psensor_claim_t;
static PMIX_CLASS_INSTANCE(psensor_claim_t, pmix_list_item_t, NULL, NULL);

pmix_status_t pmix_psensor_base_claim(pmix_peer_t *peer)
{
    psensor_claim_t *cl, *found = NULL;
    pmix_status_t rc = PMIX_SUCCESS;

    /* its monitors were stopped when its connection closed, and nothing
     * would stop this one */
    if (peer->closed) {
        return PMIX_ERR_LOST_CONNECTION;
    }
    pmix_mutex_lock(&pmix_psensor_base.lock);
    PMIX_LIST_FOREACH (cl, &pmix_psensor_base.claims, psensor_claim_t) {
        if (cl->peer == peer) {
            found = cl;
            break;
        }
    }
    if (NULL == found) {
        found = PMIX_NEW(psensor_claim_t);
        if (NULL == found) {
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        found->peer = peer;
        found->count = 0;
        pmix_list_append(&pmix_psensor_base.claims, &found->super);
    }
    if (found->count >= pmix_psensor_base.max_per_peer) {
        pmix_output_verbose(2, pmix_psensor_base_framework.framework_output,
                            "psensor: %s already holds %d monitors - refused",
                            PMIX_PEER_PRINT(peer), found->count);
        if (0 == found->count) {
            pmix_list_remove_item(&pmix_psensor_base.claims, &found->super);
            PMIX_RELEASE(found);
        }
        rc = PMIX_ERR_OUT_OF_RESOURCE;
        goto done;
    }
    ++found->count;

done:
    pmix_mutex_unlock(&pmix_psensor_base.lock);
    return rc;
}

void pmix_psensor_base_unclaim(pmix_peer_t *peer)
{
    psensor_claim_t *cl;

    pmix_mutex_lock(&pmix_psensor_base.lock);
    PMIX_LIST_FOREACH (cl, &pmix_psensor_base.claims, psensor_claim_t) {
        if (cl->peer == peer) {
            if (0 == --cl->count) {
                pmix_list_remove_item(&pmix_psensor_base.claims, &cl->super);
                PMIX_RELEASE(cl);
            }
            break;
        }
    }
    pmix_mutex_unlock(&pmix_psensor_base.lock);
}

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_peer_t *peer;
} psensor_peer_t;
static PMIX_CLASS_INSTANCE(psensor_peer_t, pmix_object_t, NULL, NULL);

static void release_peer(int sd, short args, void *cbdata)
{
    psensor_peer_t *p = (psensor_peer_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_ACQUIRE_OBJECT(p);

    PMIX_RELEASE(p->peer);
    PMIX_RELEASE(p);
}

void pmix_psensor_base_release_peer(pmix_peer_t *peer)
{
    psensor_peer_t *p;

    /* finalize stops the progress thread, and what is posted to it then
     * never runs - but nothing else is using the peer by then either */
    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        PMIX_RELEASE(peer);
        return;
    }
    p = PMIX_NEW(psensor_peer_t);
    if (NULL == p) {
        /* keep the peer rather than destruct it on this thread */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    p->peer = peer;
    PMIX_THREADSHIFT(p, release_peer);
}

/* An alert on its way from the monitor thread to the progress thread.
 * Everything it points at is the component's, held until cbfunc */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_peer_t *requestor;
    pmix_status_t status;
    pmix_data_range_t range;
    pmix_info_t **info;
    size_t *ninfo;
    pmix_op_cbfunc_t cbfunc;
    void *cbdata;
} psensor_alert_t;
static PMIX_CLASS_INSTANCE(psensor_alert_t, pmix_object_t, NULL, NULL);

static void raise_alert(int sd, short args, void *cbdata)
{
    psensor_alert_t *al = (psensor_alert_t *) cbdata;
    pmix_data_range_t range = al->range;
    pmix_info_t *grown;
    pmix_proc_t source;
    bool stays = true;
    size_t n;
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_ACQUIRE_OBJECT(al);

    PMIX_LOAD_PROCID(&source, al->requestor->info->pname.nspace,
                     al->requestor->info->pname.rank);
    /* the user and groups of the process that asked: who the alert may
     * reach is decided by them, as for an event of its own */
    rc = pmix_server_add_requester_id(al->requestor, al->info, al->ninfo);
    if (PMIX_SUCCESS != rc) {
        goto done;
    }
    if (PMIX_RANGE_UNDEF == range || PMIX_RANGE_PROC_LOCAL == range) {
        /* no range asked for, or the requester's own process: the
         * requester alone, and not beyond this node - it is a client or
         * tool of ours */
        n = *al->ninfo;
        grown = PMIx_Info_create(n + 2);
        if (NULL == grown) {
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        if (0 < n) {
            /* moved, not copied - only the old block is left to release */
            memcpy(grown, *al->info, n * sizeof(pmix_info_t));
            free(*al->info);
        }
        PMIX_INFO_LOAD(&grown[n], PMIX_EVENT_CUSTOM_RANGE, &source, PMIX_PROC);
        PMIX_INFO_LOAD(&grown[n + 1], PMIX_EVENT_STAYS_LOCAL, &stays, PMIX_BOOL);
        *al->info = grown;
        *al->ninfo = n + 2;
        range = PMIX_RANGE_CUSTOM;
    }
    rc = pmix_server_notify_event_for_peer(al->requestor, al->status, &source, range,
                                           *al->info, *al->ninfo, al->cbfunc, al->cbdata);

done:
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        al->cbfunc(rc, al->cbdata);
    }
    PMIX_RELEASE(al);
}

pmix_status_t pmix_psensor_base_alert(pmix_peer_t *requestor, pmix_status_t status,
                                      pmix_data_range_t range, pmix_info_t **info,
                                      size_t *ninfo, pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    psensor_alert_t *al;

    if (NULL == requestor || NULL == requestor->info || NULL == cbfunc) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* finalize stops the progress thread while a monitor may still fire,
     * and an event posted to it then never runs */
    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }
    al = PMIX_NEW(psensor_alert_t);
    if (NULL == al) {
        return PMIX_ERR_NOMEM;
    }
    al->requestor = requestor;
    al->status = status;
    al->range = range;
    al->info = info;
    al->ninfo = ninfo;
    al->cbfunc = cbfunc;
    al->cbdata = cbdata;
    PMIX_THREADSHIFT(al, raise_alert);
    return PMIX_SUCCESS;
}
