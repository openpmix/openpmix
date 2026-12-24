/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2017      IBM Corporation. All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "pmix_common.h"
#include "include/pmix_server.h"

#include "src/threads/pmix_threads.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/util/pmix_output.h"

#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/server/pmix_server_ops.h"

static pmix_status_t notify_event(pmix_status_t status, const pmix_proc_t *source,
                                  pmix_data_range_t range, const pmix_info_t info[],
                                  size_t ninfo, bool proxy, const pmix_peer_t *raiser,
                                  pmix_op_cbfunc_t cbfunc, void *cbdata);

static void progress_local_event_hdlr(pmix_status_t status, pmix_info_t *results, size_t nresults,
                                      pmix_op_cbfunc_t cbfunc, void *thiscbdata,
                                      void *notification_cbdata);

static void _ntfy_done(pmix_status_t status, void *cbdata)
{
    pmix_shift_caddy_t *scd = (pmix_shift_caddy_t*)cbdata;

    if (NULL != scd->cbfunc.opcbfn) {
        scd->cbfunc.opcbfn(status, scd->cbdata);
        PMIX_RELEASE(scd);
    } else {
        scd->status = status;
        PMIX_WAKEUP_THREAD(&scd->lock);
    }
}

void pmix_internal_notify_event(int sd, short args, void *cbdata)
{
    pmix_shift_caddy_t *scd = (pmix_shift_caddy_t*)cbdata;
    int rc;
    pmix_proc_t *source = scd->proc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {

        pmix_output_verbose(2, pmix_server_globals.event_output,
                            "pmix_server_notify_event source = %s:%d event_status = %s",
                            (NULL == source) ? "UNKNOWN" : source->nspace,
                            (NULL == source) ? PMIX_RANK_WILDCARD : source->rank,
                            PMIx_Error_string(scd->status));

        /* a group forming, or losing a member, changes the membership
         * this server holds for its clients - see pmix_server_grpmbr.c */
        pmix_server_grp_host_event(scd->status, source, scd->info, scd->ninfo);

        rc = pmix_server_notify_client_of_event(scd->status, source, scd->range,
                                                scd->info, scd->ninfo,
                                                _ntfy_done, scd);

        if (PMIX_OPERATION_SUCCEEDED == rc) {
            /* the request was completed atomically - no callback
             * will be made, so complete the caller ourselves */
            _ntfy_done(PMIX_SUCCESS, scd);
        } else if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            _ntfy_done(rc, scd);
        }
        /* on success, let the completion function cleanup */
        return;
    }

    /* if we aren't connected, don't attempt to send */
    if (!pmix_atomic_check_bool(&pmix_globals.connected) &&
        PMIX_RANGE_PROC_LOCAL != scd->range) {
        _ntfy_done(PMIX_ERR_UNREACH, scd);
        return;
    }
    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "pmix_client_notify_event source = %s:%d event_status =%d",
                        (NULL == source) ? pmix_globals.myid.nspace : source->nspace,
                        (NULL == source) ? pmix_globals.myid.rank : source->rank, scd->status);

    rc = pmix_notify_server_of_event(scd->status, source, scd->range,
                                     scd->info, scd->ninfo, _ntfy_done, scd, true);
    if (PMIX_SUCCESS != rc) {
        _ntfy_done(rc, scd);
    }
    return;
}

/* if we are a client, we call this function to notify the server of
 * an event. If we are a server, our host RM will call this function
 * to notify us of an event */
PMIX_EXPORT pmix_status_t PMIx_Notify_event(pmix_status_t status, const pmix_proc_t *source,
                                            pmix_data_range_t range, const pmix_info_t info[],
                                            size_t ninfo, pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_shift_caddy_t *scd;
    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* a NULL cbfunc asks for the blocking form, and what would release
     * it runs on the progress thread. With a callback this entry point
     * is meant to be driven from a handler and is unaffected */
    if (NULL == cbfunc && pmix_progress_thread_check_blocking("PMIx_Notify_event")) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    scd = PMIX_NEW(pmix_shift_caddy_t);
    if (NULL == scd) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return PMIX_ERR_NOMEM;
    }
    scd->status = status;
    scd->proc = (pmix_proc_t*)source;
    scd->range = range;
    scd->info = (pmix_info_t*)info;
    scd->ninfo = ninfo;
    scd->cbfunc.opcbfn = cbfunc;
    scd->cbdata = cbdata;
    PMIX_THREADSHIFT(scd, pmix_internal_notify_event);
    if (NULL == cbfunc) {
        PMIX_WAIT_THREAD(&scd->lock);
        rc = scd->status;
        PMIX_RELEASE(scd);
        return rc;
    }

    return PMIX_SUCCESS;
}

static void notify_event_cbfunc(struct pmix_peer_t *pr,
                                pmix_ptl_hdr_t *hdr,
                                pmix_buffer_t *buf,
                                void *cbdata)
{
    (void) hdr;
    pmix_status_t rc, ret = PMIX_ERR_LOST_CONNECTION;
    int32_t cnt = 1;
    pmix_cb_t *cb = (pmix_cb_t *) cbdata;

    if (0 < buf->bytes_used) {
        /* unpack the status */
        PMIX_BFROPS_UNPACK(rc, pr, buf, &ret, &cnt, PMIX_STATUS);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            ret = rc;
        }
    }
    /* do the cback */
    if (NULL != cb->cbfunc.opfn) {
        cb->cbfunc.opfn(ret, cb->cbdata);
    }
    PMIX_RELEASE(cb);
}

/* In a server, an event from any source other than this server itself
 * counts against its source namespace's share of the cache. One with no
 * source ("UNDEF") or with our own namespace is the host's or ours. */
static bool counts_against_share(const pmix_notify_caddy_t *cd)
{
    if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
        return false;
    }
    if (PMIx_Nspace_invalid(cd->source.nspace) ||
        0 == strncmp(cd->source.nspace, "UNDEF", PMIX_MAX_NSLEN) ||
        0 == strncmp(cd->source.nspace, pmix_globals.myid.nspace, PMIX_MAX_NSLEN)) {
        return false;
    }
    return true;
}

/* how many cached entries one source namespace may hold */
static int source_share(void)
{
    int share = pmix_globals.max_events_per_source;

    if (0 >= share) {
        share = pmix_globals.max_events / 4;
    }
    if (1 > share) {
        share = 1;
    }
    return share;
}

/* The memory the cached events may hold, and how much of it, in a server,
 * those raised by any one user may */
#define EVENT_CACHE_BYTES (16 * 1024 * 1024)
#define EVENT_USER_BYTES  (EVENT_CACHE_BYTES / 4)

static size_t event_size(const pmix_notify_caddy_t *cd)
{
    size_t n, sz, size;
    pmix_status_t rc;

    size = sizeof(*cd) + cd->ninfo * sizeof(pmix_info_t) +
           (cd->ntargets + cd->naffected) * sizeof(pmix_proc_t) +
           cd->raiser_ngids * sizeof(gid_t);
    for (n = 0; n < cd->ninfo; n++) {
        rc = PMIx_Info_get_size(&cd->info[n], &sz);
        if (PMIX_SUCCESS == rc) {
            size += sz;
        } else if (PMIX_UNDEF != cd->info[n].value.type) {
            /* something in it cannot be measured, so it is not cached */
            return SIZE_MAX;
        }
    }
    return size;
}

/* the user a server's event counts against, if any */
static bool event_user(const pmix_notify_caddy_t *cd, uid_t *uid)
{
    bool found = false;
    gid_t gid;

    return counts_against_share(cd) &&
           PMIX_SUCCESS == pmix_server_event_raiser(cd->info, cd->ninfo, &found, uid, &gid) &&
           found;
}

static void evict(pmix_notify_caddy_t *cd)
{
    pmix_hotel_checkout(&pmix_globals.notifications, cd->room);
    PMIX_RELEASE(cd);
}

/* Make room for this event by taking out the oldest: of those from its own
 * source or its own user while they hold their share, and otherwise of them
 * all. False if it is too large to be held at all */
static bool make_room(pmix_notify_caddy_t *cd)
{
    pmix_notify_caddy_t *pk, *oldest, *src_oldest, *user_oldest;
    size_t bytes, user_bytes;
    uid_t uid = 0, pkuid;
    bool shared, user;
    int j, held, count;

    shared = counts_against_share(cd);
    user = event_user(cd, &uid);
    cd->size = event_size(cd);
    if ((user ? EVENT_USER_BYTES : EVENT_CACHE_BYTES) < cd->size) {
        return false;
    }
    do {
        oldest = src_oldest = user_oldest = NULL;
        bytes = user_bytes = cd->size;
        held = count = 0;
        for (j = 0; j < pmix_globals.max_events; j++) {
            pmix_hotel_knock(&pmix_globals.notifications, j, (void **) &pk);
            if (NULL == pk) {
                continue;
            }
            ++count;
            bytes += pk->size;
            if (NULL == oldest || pk->order < oldest->order) {
                oldest = pk;
            }
            if (shared && 0 == strncmp(pk->source.nspace, cd->source.nspace, PMIX_MAX_NSLEN)) {
                ++held;
                if (NULL == src_oldest || pk->order < src_oldest->order) {
                    src_oldest = pk;
                }
            }
            if (user && event_user(pk, &pkuid) && pkuid == uid) {
                user_bytes += pk->size;
                if (NULL == user_oldest || pk->order < user_oldest->order) {
                    user_oldest = pk;
                }
            }
        }
        if (NULL != src_oldest && held >= source_share()) {
            oldest = src_oldest;
        } else if (NULL != user_oldest && EVENT_USER_BYTES < user_bytes) {
            oldest = user_oldest;
        } else if (EVENT_CACHE_BYTES >= bytes && count < pmix_globals.max_events) {
            oldest = NULL;
        }
        if (NULL != oldest) {
            evict(oldest);
        }
    } while (NULL != oldest);
    return true;
}

pmix_status_t pmix_notify_event_cache(pmix_notify_caddy_t *cd)
{
    static uint64_t order = 0;

    if (!make_room(cd)) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    cd->order = ++order;
    return pmix_hotel_checkin(&pmix_globals.notifications, cd, &cd->room);
}

/* Completion of a chain built from an event our server forwarded to us -
 * see the declaration in pmix_event.h for where it is used and why it
 * lives here.
 *
 * A forwarded event that matched no local handler is parked in the
 * notification cache so a handler registering a moment later still gets
 * it, exactly as the server parks the events it fans out. That an event
 * can arrive here unmatched at all is not a corner case: the server's
 * fan-out filters on the code alone, while this process filters each
 * handler on the event's source range and affected procs as well, and
 * the handler's range is never sent to the server (see the note in
 * _notify_client_event). So an event no handler accepts is an ordinary
 * outcome of a registration that named a range, and dropping it here
 * cost a later registrant an event the cache exists to preserve. */
void pmix_event_notify_complete(pmix_status_t status, void *cbdata)
{
    pmix_event_chain_t *chain = (pmix_event_chain_t *) cbdata;
    pmix_notify_caddy_t *cd;
    size_t n;
    pmix_status_t rc;

    PMIX_ACQUIRE_OBJECT(chain);

    if (PMIX_ERR_NOT_FOUND != status || chain->cached) {
        PMIX_RELEASE(chain);
        return;
    }

    cd = PMIX_NEW(pmix_notify_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(chain);
        return;
    }
    cd->status = chain->status;
    PMIX_LOAD_PROCID(&cd->source, chain->source.nspace, chain->source.rank);
    cd->range = chain->range;
    /* nondefault can only have come from a directive in the info array,
     * so this is a no-op when there is none - but read it unconditionally
     * rather than from inside the guard below, where it looked like a
     * defect every time somebody read this function */
    cd->nondefault = chain->nondefault;
    if (0 < chain->ninfo) {
        cd->ninfo = chain->ninfo;
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            cd->ninfo = 0;
            goto relcd;
        }
        for (n = 0; n < cd->ninfo; n++) {
            PMIX_INFO_XFER(&cd->info[n], &chain->info[n]);
        }
    }
    if (NULL != chain->targets) {
        cd->ntargets = chain->ntargets;
        PMIX_PROC_CREATE(cd->targets, cd->ntargets);
        if (NULL == cd->targets) {
            cd->ntargets = 0;
            goto relcd;
        }
        memcpy(cd->targets, chain->targets, cd->ntargets * sizeof(pmix_proc_t));
    }
    if (NULL != chain->affected) {
        cd->naffected = chain->naffected;
        PMIX_PROC_CREATE(cd->affected, cd->naffected);
        if (NULL == cd->affected) {
            cd->naffected = 0;
            goto relcd;
        }
        memcpy(cd->affected, chain->affected, cd->naffected * sizeof(pmix_proc_t));
    }
    rc = pmix_notify_event_cache(cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto relcd;
    }
    chain->cached = true;
    PMIX_RELEASE(chain);
    return;

relcd:
    /* the caddy never reached the cache, so nothing else will free it -
     * releasing only the chain would leak everything already copied in */
    PMIX_RELEASE(cd);
    PMIX_RELEASE(chain);
}

/* Verify the datatype of the proc-valued directives in an event
 * notification - see pmix_event.h */
static pmix_status_t screen_proc_directives(const pmix_info_t info[], size_t ninfo)
{
    size_t n;

    if (NULL == info) {
        return PMIX_SUCCESS;
    }
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC)) {
            if (!PMIX_EVENT_VALUE_IS_PROC(&info[n].value)) {
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROCS)) {
            if (!PMIX_EVENT_VALUE_IS_PROC_ARRAY(&info[n].value)) {
                return PMIX_ERR_BAD_PARAM;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_CUSTOM_RANGE)) {
            if (!PMIX_EVENT_VALUE_IS_PROC(&info[n].value) &&
                !PMIX_EVENT_VALUE_IS_PROC_ARRAY(&info[n].value)) {
                return PMIX_ERR_BAD_PARAM;
            }
        }
    }
    return PMIX_SUCCESS;
}

/* as a client, we pass the notification to our server */
pmix_status_t pmix_notify_server_of_event(pmix_status_t status, const pmix_proc_t *source,
                                          pmix_data_range_t range, const pmix_info_t info[],
                                          size_t ninfo, pmix_op_cbfunc_t cbfunc, void *cbdata,
                                          bool dolocal)
{
    pmix_status_t rc;
    pmix_buffer_t *msg = NULL;
    pmix_cmd_t cmd = PMIX_NOTIFY_CMD;
    pmix_cb_t *cb;
    pmix_event_chain_t *chain = NULL;
    size_t n;
    bool holdcd;
    pmix_notify_caddy_t *cd;

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "[%s:%d] client: notifying server %s:%d of status %s for range %s",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank,
                        pmix_client_globals.myserver->info->pname.nspace,
                        pmix_client_globals.myserver->info->pname.rank, PMIx_Error_string(status),
                        PMIx_Data_range_string(range));

    rc = screen_proc_directives(info, ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    holdcd = true;
    if (0 < ninfo) {
        /* check for caching instructions */
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_DO_NOT_CACHE)) {
                if (PMIX_INFO_TRUE(&info[n])) {
                    holdcd = false;
                }
                break;
            }
        }
    }

    if (PMIX_RANGE_PROC_LOCAL != range) {
        /* create the msg object */
        msg = PMIX_NEW(pmix_buffer_t);
        if (NULL == msg) {
            return PMIX_ERR_NOMEM;
        }
        /* pack the command */
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        /* pack the status */
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &status, 1, PMIX_STATUS);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        /* no need to pack the source as it is us */

        /* pack the range */
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &range, 1, PMIX_DATA_RANGE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        /* pack the info */
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &ninfo, 1, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
        if (0 < ninfo) {
            PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, info, ninfo, PMIX_INFO);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto cleanup;
            }
        }
    }

    if (dolocal) {
        /* setup for our own local callbacks */
        chain = PMIX_NEW(pmix_event_chain_t);
        chain->status = status;
        chain->range = range;
        if (NULL == source) {
            PMIX_LOAD_PROCID(&chain->source, pmix_globals.myid.nspace, pmix_globals.myid.rank);
        } else {
            PMIX_LOAD_PROCID(&chain->source, source->nspace, source->rank);
        }
        /* we always leave space for event hdlr name and a callback object */
        chain->nallocated = ninfo + 2;
        PMIX_INFO_CREATE(chain->info, chain->nallocated);
        /* prep the chain for processing */
        pmix_prep_event_chain(chain, info, ninfo, true);

        if (PMIX_RANGE_PROC_LOCAL == range && holdcd) {
            /* we need to cache this event so we can pass it into
             * ourselves should someone later register for it */
            cd = PMIX_NEW(pmix_notify_caddy_t);
            cd->status = status;
            PMIX_LOAD_PROCID(&cd->source, chain->source.nspace, chain->source.rank);
            cd->range = chain->range;
            if (0 < chain->ninfo) {
                cd->ninfo = chain->ninfo;
                PMIX_INFO_CREATE(cd->info, cd->ninfo);
                if (NULL == cd->info) {
                    cd->ninfo = 0;
                    rc = PMIX_ERR_NOMEM;
                    PMIX_RELEASE(cd);
                    goto cleanup;
                }
                cd->nondefault = chain->nondefault;
                /* need to copy the info */
                for (n = 0; n < cd->ninfo; n++) {
                    PMIX_INFO_XFER(&cd->info[n], &chain->info[n]);
                }
            }
            if (NULL != chain->targets) {
                cd->ntargets = chain->ntargets;
                PMIX_PROC_CREATE(cd->targets, cd->ntargets);
                if (NULL == cd->targets) {
                    cd->ntargets = 0;
                    rc = PMIX_ERR_NOMEM;
                    PMIX_RELEASE(cd);
                    goto cleanup;
                }
                memcpy(cd->targets, chain->targets, cd->ntargets * sizeof(pmix_proc_t));
            }
            if (NULL != chain->affected) {
                cd->naffected = chain->naffected;
                PMIX_PROC_CREATE(cd->affected, cd->naffected);
                if (NULL == cd->affected) {
                    cd->naffected = 0;
                    rc = PMIX_ERR_NOMEM;
                    PMIX_RELEASE(cd);
                    goto cleanup;
                }
                memcpy(cd->affected, chain->affected, cd->naffected * sizeof(pmix_proc_t));
            }
            rc = pmix_notify_event_cache(cd);
            if (PMIX_SUCCESS == rc) {
                chain->cached = true;
            } else {
                /* larger than the cache takes. It is delivered all the
                 * same, to the handlers there are now */
                PMIX_RELEASE(cd);
                rc = PMIX_SUCCESS;
            }
        }
    }

    if (PMIX_RANGE_PROC_LOCAL != range && NULL != msg) {
        /* if this is a "lost-connection" event, then there is no
         * server to pass it to! Likewise, we don't pass it to
         * ourselves */
        if (PMIX_ERR_LOST_CONNECTION == status ||
            pmix_globals.mypeer == pmix_client_globals.myserver) {
            PMIX_RELEASE(msg);
            /* nothing will be sent, so no server ack will arrive -
             * complete the caller's request ourselves */
            if (NULL != cbfunc) {
                cbfunc(PMIX_SUCCESS, cbdata);
            }
            goto local;
        }
        /* create a callback object as we need to pass it to the
         * recv routine so we know which callback to use when
         * the server acks/nacks the register events request. The
         * server will _not_ send this notification back to us,
         * so we handle it locally */
        cb = PMIX_NEW(pmix_cb_t);
        cb->cbfunc.opfn = cbfunc;
        cb->cbdata = cbdata;
        /* send to the server */
        pmix_output_verbose(2, pmix_client_globals.event_output,
                            "[%s:%d] client: notifying server %s:%d - sending",
                            pmix_globals.myid.nspace, pmix_globals.myid.rank,
                            pmix_client_globals.myserver->info->pname.nspace,
                            pmix_client_globals.myserver->info->pname.rank);
        PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, notify_event_cbfunc, cb);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(cb);
            goto cleanup;
        }
    } else if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, cbdata);
    }

local:
    if (dolocal) {
        /* now notify any matching registered callbacks we have */
        pmix_invoke_local_event_hdlr(chain);
    }

    return PMIX_SUCCESS;

cleanup:
    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "client: notifying server - unable to send");
    if (NULL != msg) {
        PMIX_RELEASE(msg);
    }
    if (NULL != chain) {
        PMIX_RELEASE(chain);
    }
    /* we were unable to send anything, so we just return the error */
    return rc;
}

/* Point the chain at the handler it is about to invoke. The chain holds a
 * reference on that handler and gives back the one it held on the
 * previous handler, so a handler deregistered while the chain is in it is
 * freed only once the chain has moved on or been released.
 *
 * A oneshot handler is deregistered here, when the chain takes it: that
 * way it runs exactly once whether or not further handlers follow it, and
 * no second event can reach it in the meantime. The chain's reference
 * keeps it valid until its callback completes. Its server is told, as
 * for any other deregistration: otherwise it holds a record for every
 * oneshot that was the last handler of its code, and those count against
 * the limit on our registrations. */
static void invoke_chain_hdlr(pmix_event_chain_t *chain);

static void chain_take_hdlr(pmix_event_chain_t *chain, pmix_event_hdlr_t *hdlr)
{
    PMIX_RETAIN(hdlr);
    if (NULL != chain->evhdlr) {
        PMIX_RELEASE(chain->evhdlr);
    }
    chain->evhdlr = hdlr;
    if (hdlr->oneshot && !hdlr->removed) {
        (void) pmix_deregister_event_hdlr_and_tell(hdlr->index);
    }
}

/* The item from which to continue walking a handler list after hdlr has
 * completed, such that pmix_list_get_next() of it is the next handler to
 * consider: hdlr itself if it is still listed; otherwise the item ahead of
 * the first handler recorded after it that still is; otherwise the last
 * item of the list, so that the walk of this list ends. */
static pmix_list_item_t *resume_point(pmix_event_hdlr_t *hdlr, pmix_list_t *list)
{
    pmix_event_hdlr_t *nxt;

    if (!hdlr->removed) {
        return &hdlr->super;
    }
    for (nxt = hdlr->successor; NULL != nxt; nxt = nxt->successor) {
        if (!nxt->removed) {
            return pmix_list_get_prev(&nxt->super);
        }
    }
    return pmix_list_get_last(list);
}

static void cycle_events(int sd, short args, void *cbdata)
{
    pmix_event_chain_t *chain = (pmix_event_chain_t *) cbdata;
    size_t n, nsave, cnt;
    pmix_list_item_t *item;
    pmix_event_hdlr_t *nxt;
    pmix_info_t *newinfo;

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "%s progressing local event with status %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIx_Error_string(chain->interim_status));

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* aggregate the results per RFC0018 - first search the
     * prior chained results to see if any keys have been NULL'd
     * as this indicates that info struct should be removed */
    nsave = 0;
    for (n = 0; n < chain->nresults; n++) {
        if (0 < strlen(chain->results[n].key)) {
            ++nsave;
        }
    }
    /* we have to at least record the status returned by each
     * stage of the event handler chain, so we have to reallocate
     * the array to make space */

    /* add in any new results plus space for the returned status */
    nsave += chain->ninterim + 1;
    /* create the new space */
    PMIX_INFO_CREATE(newinfo, nsave);
    /* transfer over the prior data */
    cnt = 0;
    for (n = 0; n < chain->nresults; n++) {
        if (0 < strlen(chain->results[n].key)) {
            PMIX_INFO_XFER(&newinfo[cnt], &chain->results[n]);
            ++cnt;
        }
    }

    /* save this handler's returned status */
    if (NULL != chain->evhdlr->name) {
        pmix_strncpy(newinfo[cnt].key, chain->evhdlr->name, PMIX_MAX_KEYLEN);
    } else {
        pmix_strncpy(newinfo[cnt].key, "UNKNOWN", PMIX_MAX_KEYLEN);
    }
    newinfo[cnt].value.type = PMIX_STATUS;
    newinfo[cnt].value.data.status = chain->status;
    ++cnt;
    /* transfer across the new results */
    for (n = 0; n < chain->ninterim; n++) {
        PMIX_INFO_XFER(&newinfo[cnt], &chain->interim[n]);
        ++cnt;
    }
    /* release the prior results */
    if (0 < chain->nresults) {
        PMIX_INFO_FREE(chain->results, chain->nresults);
    }
    /* pass along the new ones */
    chain->results = newinfo;
    chain->nresults = cnt;
    /* clear any loaded name and object - destructing a slot that
     * was never loaded is harmless as its value type is UNDEF */
    chain->ninfo = chain->nallocated - 2;
    PMIX_INFO_DESTRUCT(&chain->info[chain->nallocated - 2]);
    PMIX_INFO_DESTRUCT(&chain->info[chain->nallocated - 1]);
    // call their interim cbfunc
    if (NULL != chain->opcbfunc) {
        chain->opcbfunc(chain->interim_status, chain->cbdata);
    }

    /* if the caller indicates that the chain is completed,
     * or we completed the "last" event */
    if (PMIX_EVENT_ACTION_COMPLETE == chain->interim_status ||
        PMIX_EVENT_ORDER_LAST_OVERALL == chain->evhdlr->precedence || chain->endchain) {
        if (PMIX_EVENT_ACTION_COMPLETE == chain->interim_status) {
            chain->interim_status = PMIX_SUCCESS;
        }
        /* a oneshot handler was deregistered when the chain took it */
        goto complete;
    }
    item = NULL;

    /* see if we need to continue, starting with the single code events */
    if (PMIX_EVENT_ORDER_FIRST_OVERALL == chain->evhdlr->precedence) {
        /* the "first overall" handler just completed - resume from the
         * top of the single-code list regardless of how many codes that
         * handler was registered against */
        item = pmix_list_get_begin(&pmix_globals.events.single_events);
    } else if (1 == chain->evhdlr->ncodes) {
        /* the last handler was for a single code - see if there are
         * any others that match this event */
        item = resume_point(chain->evhdlr, &pmix_globals.events.single_events);
    }
    if (NULL != item) {
        while (pmix_list_get_end(&pmix_globals.events.single_events) != (item = pmix_list_get_next(item))) {
            nxt = (pmix_event_hdlr_t *) item;
            if (nxt->codes[0] == chain->status && pmix_notify_check_range(&nxt->rng, &chain->source)
                && pmix_notify_check_affected(nxt->affected, nxt->naffected, chain->affected,
                                              chain->naffected)) {
                chain_take_hdlr(chain, nxt);
                /* reset our count to the info provided by the caller */
                chain->ninfo = chain->nallocated - 2;
                /* if the handler has a name, then provide it */
                if (NULL != chain->evhdlr->name) {
                    PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_HDLR_NAME,
                                   chain->evhdlr->name, PMIX_STRING);
                    chain->ninfo++;
                }

                /* if there is an evhdlr cbobject, provide it */
                if (NULL != chain->evhdlr->cbobject) {
                    PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_RETURN_OBJECT,
                                   chain->evhdlr->cbobject, PMIX_POINTER);
                    chain->ninfo++;
                }
                nxt->evhdlr(nxt->index, chain->status, &chain->source, chain->info, chain->ninfo,
                            chain->results, chain->nresults, progress_local_event_hdlr,
                            (void *) chain);
                return;
            }
        }
        /* if we get here, then there are no more single code
         * events that match */
        item = pmix_list_get_begin(&pmix_globals.events.multi_events);
    }

    /* see if we need to continue with the multi code events */
    if (NULL != item || 1 < chain->evhdlr->ncodes) {
        /* we exhausted all the single code events, or the last
         * handler was for a multi-code event */
        if (NULL == item) {
            /* the last handler was multi-code, so start from that point */
            item = resume_point(chain->evhdlr, &pmix_globals.events.multi_events);
        }
        while (pmix_list_get_end(&pmix_globals.events.multi_events)
               != (item = pmix_list_get_next(item))) {
            nxt = (pmix_event_hdlr_t *) item;
            if (!pmix_notify_check_range(&nxt->rng, &chain->source)
                || !pmix_notify_check_affected(nxt->affected, nxt->naffected, chain->affected,
                                               chain->naffected)) {
                continue;
            }
            for (n = 0; n < nxt->ncodes; n++) {
                /* if this event handler provided a range, check to see if
                 * the source fits within it */
                if (nxt->codes[n] == chain->status) {
                    chain_take_hdlr(chain, nxt);
                    /* reset our count to the info provided by the caller */
                    chain->ninfo = chain->nallocated - 2;
                    /* if the handler has a name, then provide it */
                    if (NULL != chain->evhdlr->name) {
                        PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_HDLR_NAME,
                                       chain->evhdlr->name, PMIX_STRING);
                        chain->ninfo++;
                    }

                    /* if there is an evhdlr cbobject, provide it */
                    if (NULL != chain->evhdlr->cbobject) {
                        PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_RETURN_OBJECT,
                                       chain->evhdlr->cbobject, PMIX_POINTER);
                        chain->ninfo++;
                    }
                    nxt->evhdlr(nxt->index, chain->status, &chain->source, chain->info,
                                chain->ninfo, chain->results, chain->nresults,
                                progress_local_event_hdlr, (void *) chain);
                    return;
                }
            }
        }
        /* if we get here, then there are no more multi-mode
         * events that match */
        item = pmix_list_get_begin(&pmix_globals.events.default_events);
    }

    /* if they didn't want it to go to a default handler, then ignore them */
    if (!chain->nondefault) {
        if (NULL == item) {
            /* the last handler was a default handler, so continue from it */
            item = resume_point(chain->evhdlr, &pmix_globals.events.default_events);
        }
        while (pmix_list_get_end(&pmix_globals.events.default_events) != (item = pmix_list_get_next(item))) {
            nxt = (pmix_event_hdlr_t *) item;
            /* if this event handler provided a range, check to see if
             * the source fits within it */
            if (pmix_notify_check_range(&nxt->rng, &chain->source)
                && pmix_notify_check_affected(nxt->affected, nxt->naffected, chain->affected,
                                              chain->naffected)) {
                chain_take_hdlr(chain, nxt);
                /* reset our count to the info provided by the caller */
                chain->ninfo = chain->nallocated - 2;
                /* if the handler has a name, then provide it */
                if (NULL != chain->evhdlr->name) {
                    PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_HDLR_NAME,
                                   chain->evhdlr->name, PMIX_STRING);
                    chain->ninfo++;
                }

                /* if there is an evhdlr cbobject, provide it */
                if (NULL != chain->evhdlr->cbobject) {
                    PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_RETURN_OBJECT,
                                   chain->evhdlr->cbobject, PMIX_POINTER);
                    chain->ninfo++;
                }
                nxt->evhdlr(nxt->index, chain->status, &chain->source, chain->info, chain->ninfo,
                            chain->results, chain->nresults, progress_local_event_hdlr,
                            (void *) chain);
                return;
            }
        }
    }

    /* if we registered a "last" handler, and it fits the given range
     * and code, then invoke it now */
    if (NULL != pmix_globals.events.last
        && pmix_notify_check_range(&pmix_globals.events.last->rng, &chain->source)
        && pmix_notify_check_affected(pmix_globals.events.last->affected,
                                      pmix_globals.events.last->naffected, chain->affected,
                                      chain->naffected)) {
        chain->endchain = true; // ensure we don't do this again
        if (1 == pmix_globals.events.last->ncodes
            && pmix_globals.events.last->codes[0] == chain->status) {
            chain_take_hdlr(chain, pmix_globals.events.last);
            /* reset our count to the info provided by the caller */
            chain->ninfo = chain->nallocated - 2;
            /* if the handler has a name, then provide it */
            if (NULL != chain->evhdlr->name) {
                PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_HDLR_NAME,
                               chain->evhdlr->name, PMIX_STRING);
                chain->ninfo++;
            }

            /* if there is an evhdlr cbobject, provide it */
            if (NULL != chain->evhdlr->cbobject) {
                PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_RETURN_OBJECT,
                               chain->evhdlr->cbobject, PMIX_POINTER);
                chain->ninfo++;
            }
            chain->evhdlr->evhdlr(chain->evhdlr->index, chain->status, &chain->source, chain->info,
                                  chain->ninfo, chain->results, chain->nresults,
                                  progress_local_event_hdlr, (void *) chain);
            return;
        } else if (NULL != pmix_globals.events.last->codes) {
            /* need to check if this code is included in the array */
            for (n = 0; n < pmix_globals.events.last->ncodes; n++) {
                if (pmix_globals.events.last->codes[n] == chain->status) {
                    chain_take_hdlr(chain, pmix_globals.events.last);
                    /* reset our count to the info provided by the caller */
                    chain->ninfo = chain->nallocated - 2;
                    /* if the handler has a name, then provide it */
                    if (NULL != chain->evhdlr->name) {
                        PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_HDLR_NAME,
                                       chain->evhdlr->name, PMIX_STRING);
                        chain->ninfo++;
                    }

                    /* if there is an evhdlr cbobject, provide it */
                    if (NULL != chain->evhdlr->cbobject) {
                        PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_RETURN_OBJECT,
                                       chain->evhdlr->cbobject, PMIX_POINTER);
                        chain->ninfo++;
                    }
                    chain->evhdlr->evhdlr(chain->evhdlr->index, chain->status, &chain->source,
                                          chain->info, chain->ninfo, chain->results,
                                          chain->nresults, progress_local_event_hdlr,
                                          (void *) chain);
                    return;
                }
            }
        } else {
            /* gets run for all codes */
            chain_take_hdlr(chain, pmix_globals.events.last);
            /* reset our count to the info provided by the caller */
            chain->ninfo = chain->nallocated - 2;
            /* if the handler has a name, then provide it */
            if (NULL != chain->evhdlr->name) {
                PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_HDLR_NAME,
                               chain->evhdlr->name, PMIX_STRING);
                chain->ninfo++;
            }

            /* if there is an evhdlr cbobject, provide it */
            if (NULL != chain->evhdlr->cbobject) {
                PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_RETURN_OBJECT,
                               chain->evhdlr->cbobject, PMIX_POINTER);
                chain->ninfo++;
            }
            chain->evhdlr->evhdlr(chain->evhdlr->index, chain->status, &chain->source, chain->info,
                                  chain->ninfo, chain->results, chain->nresults,
                                  progress_local_event_hdlr, (void *) chain);
            return;
        }
    }

complete:
    /* the walk is over, so the chain is done with the last handler */
    if (NULL != chain->evhdlr) {
        PMIX_RELEASE(chain->evhdlr);
        chain->evhdlr = NULL;
    }
    /* if we get here, there was nothing more to do, but
     * we still have to call their final callback */
    if (NULL != chain->final_cbfunc) {
        chain->final_cbfunc(chain->interim_status, chain->final_cbdata);
        return;
    }
    /* maintain acctng */
    PMIX_RELEASE(chain);
}

static void progress_local_event_hdlr(pmix_status_t status, pmix_info_t *results, size_t nresults,
                                      pmix_op_cbfunc_t cbfunc, void *thiscbdata,
                                      void *notification_cbdata)
{
    /* this may be in the host's thread, so we need to threadshift it
     * before accessing our internal data */

    pmix_event_chain_t *chain = (pmix_event_chain_t *) notification_cbdata;

    chain->interim_status = status;
    chain->interim = results;
    chain->ninterim = nresults;
    chain->opcbfunc = cbfunc;
    chain->cbdata = thiscbdata;
    PMIX_THREADSHIFT(chain, cycle_events);
}

/* Run every library-internal observer that matches this event.
 *
 * This is deliberately not part of the chain walk. The chain is the
 * application's: it is ordered by directives the application supplies, and
 * any handler on it may end it with PMIX_EVENT_ACTION_COMPLETE - the normal
 * way to say "I handled this". An observer is the library watching an event
 * it needs for its own correctness, so it runs here, ahead of the chain,
 * where nothing the application does can reach it. See openpmix#4059.
 *
 * Observers are subject to the same three filters as a handler - code match,
 * source range, affected-proc overlap - but not to chain->nondefault, which
 * governs whether an event may fall through to a *default* handler and has
 * no bearing on a registration for specific codes. No registration path
 * populates an observer's range or affected list today, so those two
 * checks currently pass vacuously; they are applied so that an observer
 * which someday needs them gets a handler's semantics rather than none.
 *
 * Walked SAFE because an observer is allowed to tear itself down. In
 * practice deregistration threadshifts, so the removal lands after this
 * returns; the SAFE walk keeps that from being load-bearing.
 */
static void sweep_observers(pmix_event_chain_t *chain)
{
    pmix_event_hdlr_t *obs, *nxt;
    size_t n;

    PMIX_LIST_FOREACH_SAFE (obs, nxt, &pmix_globals.events.observers, pmix_event_hdlr_t) {
        for (n = 0; n < obs->ncodes; n++) {
            if (obs->codes[n] != chain->status) {
                continue;
            }
            if (!pmix_notify_check_range(&obs->rng, &chain->source) ||
                !pmix_notify_check_affected(obs->affected, obs->naffected,
                                            chain->affected, chain->naffected)) {
                break;
            }
            pmix_output_verbose(2, pmix_client_globals.event_output,
                                "%s INVOKING OBSERVER %s",
                                PMIX_NAME_PRINT(&pmix_globals.myid),
                                (NULL == obs->name) ? "NULL" : obs->name);
            obs->obsfn(chain->status, &chain->source, chain->info, chain->ninfo,
                       chain->affected, chain->naffected, obs->cbobject);
            break;
        }
    }
}

/* given notification of an event, cycle thru our list of
 * registered callbacks and invoke the matching ones. Note
 * that we will invoke the callbacks in order from single
 * to multi-event to default, keeping a log of any returned
 * info and passing it down to the next invoked event handler.
 * Thus, each handler is given the opportunity to see what
 * prior handlers did, and decide if anything further needs
 * to be done.
 */
void pmix_invoke_local_event_hdlr(pmix_event_chain_t *chain)
{
    /* We need to parse thru each registered handler and determine
     * which one(s) to call for the specific error */
    size_t i;
    pmix_event_hdlr_t *evhdlr;
    pmix_status_t rc = PMIX_SUCCESS;
    bool found;
    pmix_group_t *gp;
    pmix_proc_t *affected = NULL;
    size_t n, m, k;
    char *grpid = NULL;

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "%s invoke_local_event_hdlr for status %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIx_Error_string(chain->status));

    /* sanity check */
    if (NULL == chain->info) {
        /* should never happen as space must always be
         * reserved for handler name and callback object*/
        rc = PMIX_ERR_BAD_PARAM;
        pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                            PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
        goto complete;
    }

    /* if we are not a target, then we can simply ignore this event */
    if (NULL != chain->targets) {
        found = false;
        for (i = 0; i < chain->ntargets; i++) {
            pmix_output_verbose(8, pmix_client_globals.event_output, "%s CHECKING TARGET %s",
                                PMIX_NAME_PRINT(&pmix_globals.myid),
                                PMIX_NAME_PRINT(&chain->targets[i]));
            if (PMIX_CHECK_PROCID(&chain->targets[i], &pmix_globals.myid)) {
                found = true;
                break;
            }
        }
        if (!found) {
            /* Not addressed to us - so the application's chain must not see
             * it, and neither must the group bookkeeping below. The
             * library's own observers are a different matter: an observer
             * watches an event because the library needs it to stay
             * correct, and a server raising an event on behalf of one of
             * its clients addresses that event to the client, never to
             * itself. Filtering observers on targeting therefore hid from
             * the library exactly the events it originated - the group
             * invite/join accounting in pmix_server_group.c saw none of the
             * responses it was registered for. Observers apply their own
             * code/range/affected filters, so one that should not match
             * still will not. */
            sweep_observers(chain);
            pmix_output_verbose(8, pmix_client_globals.event_output,
                                "%s Ignoring event %s:%d",
                                PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
            goto complete;
        }
    }
    pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                        PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);

    /* A PMIX_GROUP_CONSTRUCT_COMPLETE event is not recorded here: the
     * group is added to pmix_client_globals.groups by the construct watch
     * of the PMIx_Group_invite or PMIx_Group_join that is waiting for it,
     * once the event is known to come from that group's leader or our
     * server - see leader_watch_observer in src/client/pmix_client_group.c */

    /* if this is the "group_left" event, then a member has voluntarily
     * departed the group - update our local membership to drop it */
    if (PMIX_GROUP_LEFT == chain->status) {
        /* wire-supplied, as above: PMIX_CHECK_PROCID dereferences what the
         * affected proc points at, and strcmp what the group id does */
        // find the group ID and the departing proc
        for (n = 0; n < chain->ninfo; n++) {
            if (PMIX_CHECK_KEY(&chain->info[n], PMIX_GROUP_ID)) {
                if (PMIX_STRING == chain->info[n].value.type &&
                    NULL != chain->info[n].value.data.string) {
                    grpid = chain->info[n].value.data.string;
                }

            } else if (PMIX_CHECK_KEY(&chain->info[n], PMIX_EVENT_AFFECTED_PROC)) {
                if (PMIX_PROC == chain->info[n].value.type &&
                    NULL != chain->info[n].value.data.proc) {
                    affected = chain->info[n].value.data.proc;
                }
            }
        }
        /* a process leaves a group only for itself, so the departing proc
         * is the event's source - named or not. An event naming some
         * other proc changes nothing here. The comparison is exact: a
         * wildcard nspace or rank names nobody in particular */
        if (NULL == affected) {
            affected = &chain->source;
        } else if (0 != strncmp(affected->nspace, chain->source.nspace, PMIX_MAX_NSLEN) ||
                   affected->rank != chain->source.rank) {
            affected = NULL;
        }
        if (NULL != grpid && NULL != affected) {
            /* this shifts a live membership array down underneath anything
             * reading it from the caller's thread (a collective expanding a
             * group reference, say), so it has to be held */
            pmix_mutex_lock(&pmix_client_globals.grouplock);
            PMIX_LIST_FOREACH(gp, &pmix_client_globals.groups, pmix_group_t) {
                if (0 != strcmp(grpid, gp->grpid)) {
                    continue;
                }
                // remove the departed proc from this group's membership
                for (m = 0; m < gp->nmbrs; m++) {
                    if (PMIX_CHECK_PROCID(&gp->members[m], affected)) {
                        for (k = m + 1; k < gp->nmbrs; k++) {
                            PMIX_XFER_PROCID(&gp->members[k - 1], &gp->members[k]);
                        }
                        --gp->nmbrs;
                        break;
                    }
                }
                break;
            }
            pmix_mutex_unlock(&pmix_client_globals.grouplock);
        }
    }

    /* Give the library's own observers the event before the application
     * chain gets a chance to end it. This runs after the group bookkeeping
     * above so an observer sees the same view of pmix_client_globals.groups
     * that a handler would. An event we are *not* a target of has already
     * been swept above and returned, so this is reached once or not at
     * all - never both. */
    sweep_observers(chain);

    /* if we registered a "first" handler, and it fits the given range,
     * then invoke it first */
    if (NULL != pmix_globals.events.first) {
        if (1 == pmix_globals.events.first->ncodes
            && pmix_globals.events.first->codes[0] == chain->status
            && pmix_notify_check_range(&pmix_globals.events.first->rng, &chain->source)
            && pmix_notify_check_affected(pmix_globals.events.first->affected,
                                          pmix_globals.events.first->naffected, chain->affected,
                                          chain->naffected)) {
            /* invoke the handler */
            chain_take_hdlr(chain, pmix_globals.events.first);
            pmix_output_verbose(8, pmix_client_globals.event_output, "%s INVOKING FIRST %s:%d",
                                PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
            goto invk;
        } else if (NULL != pmix_globals.events.first->codes) {
            /* need to check if this code is included in the array */
            found = false;
            for (i = 0; i < pmix_globals.events.first->ncodes; i++) {
                if (pmix_globals.events.first->codes[i] == chain->status) {
                    found = true;
                    break;
                }
            }
            /* if this event handler provided a range, check to see if
             * the source fits within it */
            if (found && pmix_notify_check_range(&pmix_globals.events.first->rng, &chain->source)
                && pmix_notify_check_affected(pmix_globals.events.first->affected,
                                              pmix_globals.events.first->naffected,
                                              chain->affected, chain->naffected)) {
                /* invoke the handler */
                chain_take_hdlr(chain, pmix_globals.events.first);
                pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                    PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
                goto invk;
            }
        } else {
            /* take all codes for a default handler */
            if (pmix_notify_check_range(&pmix_globals.events.first->rng, &chain->source)
                && pmix_notify_check_affected(pmix_globals.events.first->affected,
                                              pmix_globals.events.first->naffected,
                                              chain->affected, chain->naffected)) {
                /* invoke the handler */
                chain_take_hdlr(chain, pmix_globals.events.first);
                pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                    PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
                goto invk;
            }
        }
        /* get here if there is no match, so fall thru */
    }
    pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                        PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);

    /* cycle thru the single-event registrations first */
    PMIX_LIST_FOREACH (evhdlr, &pmix_globals.events.single_events, pmix_event_hdlr_t) {
        if (evhdlr->codes[0] == chain->status) {
            if (pmix_notify_check_range(&evhdlr->rng, &chain->source)
                && pmix_notify_check_affected(evhdlr->affected, evhdlr->naffected, chain->affected,
                                              chain->naffected)) {
                /* invoke the handler */
                chain_take_hdlr(chain, evhdlr);
                pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                    PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
                goto invk;
            }
        }
    }

    /* if we didn't find any match in the single-event registrations,
     * then cycle thru the multi-event registrations next */
    PMIX_LIST_FOREACH (evhdlr, &pmix_globals.events.multi_events, pmix_event_hdlr_t) {
        for (i = 0; i < evhdlr->ncodes; i++) {
            if (evhdlr->codes[i] == chain->status) {
                if (pmix_notify_check_range(&evhdlr->rng, &chain->source)
                    && pmix_notify_check_affected(evhdlr->affected, evhdlr->naffected,
                                                  chain->affected, chain->naffected)) {
                    /* invoke the handler */
                    chain_take_hdlr(chain, evhdlr);
                    pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                        PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
                    goto invk;
                }
            }
        }
    }
    pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                        PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);

    /* if they didn't want it to go to a default handler, then ignore them */
    if (!chain->nondefault) {
        /* pass it to any default handlers */
        PMIX_LIST_FOREACH (evhdlr, &pmix_globals.events.default_events, pmix_event_hdlr_t) {
            if (pmix_notify_check_range(&evhdlr->rng, &chain->source)
                && pmix_notify_check_affected(evhdlr->affected, evhdlr->naffected, chain->affected,
                                              chain->naffected)) {
                /* invoke the handler */
                chain_take_hdlr(chain, evhdlr);
                pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                    PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
                goto invk;
            }
        }
    }

    /* if we registered a "last" handler, and it fits the given range
     * and code, then invoke it now */
    if (NULL != pmix_globals.events.last
        && pmix_notify_check_range(&pmix_globals.events.last->rng, &chain->source)
        && pmix_notify_check_affected(pmix_globals.events.last->affected,
                                      pmix_globals.events.last->naffected, chain->affected,
                                      chain->naffected)) {
        chain->endchain = true; // ensure we don't do this again
        if (1 == pmix_globals.events.last->ncodes
            && pmix_globals.events.last->codes[0] == chain->status) {
            chain_take_hdlr(chain, pmix_globals.events.last);
            pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
            goto invk;
        } else if (NULL != pmix_globals.events.last->codes) {
            /* need to check if this code is included in the array */
            for (i = 0; i < pmix_globals.events.last->ncodes; i++) {
                if (pmix_globals.events.last->codes[i] == chain->status) {
                    chain_take_hdlr(chain, pmix_globals.events.last);
                    pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                        PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
                    goto invk;
                }
            }
        } else {
            /* gets run for all codes */
            chain_take_hdlr(chain, pmix_globals.events.last);
            pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                                PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
            goto invk;
        }
    }
    pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        __FILE__, __LINE__);

    /* if we got here, then nothing was found */
    rc = PMIX_ERR_NOT_FOUND;

complete:
    /* we still have to call their final callback */
    if (NULL != chain->final_cbfunc) {
        chain->final_cbfunc(rc, chain->final_cbdata);
    } else {
        PMIX_RELEASE(chain);
    }
    return;

invk:
    pmix_output_verbose(8, pmix_client_globals.event_output, "%s %s:%d",
                        PMIX_NAME_PRINT(&pmix_globals.myid), __FILE__, __LINE__);
    invoke_chain_hdlr(chain);
}

void pmix_invoke_one_event_hdlr(pmix_event_chain_t *chain, pmix_event_hdlr_t *hdlr)
{
    if (NULL == chain->info) {
        /* no reserved slots - see pmix_invoke_local_event_hdlr */
        if (NULL != chain->final_cbfunc) {
            chain->final_cbfunc(PMIX_ERR_BAD_PARAM, chain->final_cbdata);
        } else {
            PMIX_RELEASE(chain);
        }
        return;
    }
    if (NULL != hdlr->obsfn) {
        pmix_output_verbose(2, pmix_client_globals.event_output,
                            "%s INVOKING OBSERVER %s",
                            PMIX_NAME_PRINT(&pmix_globals.myid),
                            (NULL == hdlr->name) ? "NULL" : hdlr->name);
        hdlr->obsfn(chain->status, &chain->source, chain->info, chain->ninfo,
                    chain->affected, chain->naffected, hdlr->cbobject);
        if (NULL != chain->final_cbfunc) {
            chain->final_cbfunc(PMIX_SUCCESS, chain->final_cbdata);
        } else {
            PMIX_RELEASE(chain);
        }
        return;
    }
    chain->endchain = true;
    chain_take_hdlr(chain, hdlr);
    invoke_chain_hdlr(chain);
}

/* invoke chain->evhdlr with the chain's info and that handler's name and
 * return object in the two reserved slots */
static void invoke_chain_hdlr(pmix_event_chain_t *chain)
{
    /* start with the chain holding only the given info */
    chain->ninfo = chain->nallocated - 2;

    /* if the handler has a name, then provide it */
    if (NULL != chain->evhdlr->name) {
        PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_HDLR_NAME, chain->evhdlr->name,
                       PMIX_STRING);
        chain->ninfo++;
    }

    /* if there is an evhdlr cbobject, provide it */
    if (NULL != chain->evhdlr->cbobject) {
        PMIX_INFO_LOAD(&chain->info[chain->ninfo], PMIX_EVENT_RETURN_OBJECT,
                       chain->evhdlr->cbobject, PMIX_POINTER);
        chain->ninfo++;
    }

    /* invoke the handler */
    pmix_output_verbose(2, pmix_client_globals.event_output, "[%s:%d] INVOKING EVHDLR %s", __FILE__,
                        __LINE__, (NULL == chain->evhdlr->name) ? "NULL" : chain->evhdlr->name);
    chain->evhdlr->evhdlr(chain->evhdlr->index, chain->status, &chain->source, chain->info,
                          chain->ninfo, NULL, 0, progress_local_event_hdlr, (void *) chain);
    return;
}

static void local_cbfunc(pmix_status_t status, void *cbdata)
{
    pmix_notify_caddy_t *cd = (pmix_notify_caddy_t *) cbdata;

    if (NULL != cd->cbfunc) {
        cd->cbfunc(status, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

/* Send the event cd to one of our peers. A failure to build the message
 * is reported, and nothing is sent; a message that could not be queued
 * (the peer has gone) is not, as the live dispatch has always treated it */
static pmix_status_t send_event(pmix_notify_caddy_t *cd, pmix_peer_t *peer)
{
    pmix_buffer_t *bfr;
    pmix_cmd_t cmd = PMIX_NOTIFY_CMD;
    pmix_status_t rc;

    bfr = PMIX_NEW(pmix_buffer_t);
    if (NULL == bfr) {
        return PMIX_ERR_NOMEM;
    }
    /* the command, status, source and info - and the range last, in case
     * the recipient needs to relay */
    PMIX_BFROPS_PACK(rc, peer, bfr, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, bfr, &cd->status, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, bfr, &cd->source, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, bfr, &cd->ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < cd->ninfo) {
        PMIX_BFROPS_PACK(rc, peer, bfr, cd->info, cd->ninfo, PMIX_INFO);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, bfr, &cd->range, 1, PMIX_DATA_RANGE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(bfr);
        return rc;
    }
    PMIX_SERVER_QUEUE_REPLY(rc, peer, 0, bfr);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(bfr);
    }
    return PMIX_SUCCESS;
}

static void _notify_client_event(int sd, short args, void *cbdata)
{
    (void) sd;
    (void) args;
    pmix_notify_caddy_t *cd = (pmix_notify_caddy_t *) cbdata;
    pmix_regevents_info_t *reginfoptr;
    pmix_peer_events_info_t *pr;
    pmix_event_chain_t *chain;
    size_t n, nleft;
    bool matched, holdcd, cached, targeted;
    pmix_status_t rc;
    pmix_list_t trk;
    pmix_namelist_t *nm;
    pmix_namespace_t *nptr, *tmp;
    pmix_range_trkr_t rngtrk;
    pmix_proc_t proc;

    /* need to acquire the object from its originating thread */
    PMIX_ACQUIRE_OBJECT(cd);

    pmix_output_verbose(2, pmix_server_globals.event_output,
                        "pmix_server: _notify_client_event notifying clients of event %s range %s",
                        PMIx_Error_string(cd->status), PMIx_Data_range_string(cd->range));

    /* check for caching instructions */
    holdcd = true;
    if (0 < cd->ninfo) {
        /* check for caching instructions */
        for (n = 0; n < cd->ninfo; n++) {
            if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_DO_NOT_CACHE)) {
                holdcd = !PMIX_INFO_TRUE(&cd->info[n]);

            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_STAYS_LOCAL)) {
                cd->staylocal = PMIX_INFO_TRUE(&cd->info[n]);
            }
        }
    }
    /* the tool that generated it may have gone since: its events left the
     * cache with it, so this one is not put there */
    if (cd->from_tool && !pmix_server_tool_connected(&cd->source)) {
        holdcd = false;
    }
    /* remember the caching decision: "holdcd" is reused further down to
     * track whether the caddy is being held for an async upstream
     * callback, so we cannot rely on it to tell us later whether this
     * event was placed in the cache */
    cached = holdcd;
    if (holdcd) {
        /* we cannot know if everyone who wants this notice has had a chance
         * to register for it - the notice may be coming too early. So cache
         * the message until all local procs have received it, or it ages to
         * the point where it gets pushed out by more recent events */
        PMIX_RETAIN(cd);
        rc = pmix_notify_event_cache(cd);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            /* The hotel did not take it, so give back the reference we
             * took on its behalf and stop calling it cached: the "last
             * target notified" arm below would otherwise release a
             * reference the hotel never held, and the chain would decline
             * to re-cache an event that is not in the cache. This does not
             * free cd - the working reference this routine runs on is
             * still held, and PMIX_RELEASE clears the pointer only when it
             * drops the last one.
             *
             * This is an event larger than the cache takes from any one
             * user, or at all. The two sibling cache sites - in
             * pmix_notify_server_of_event and in the tool's
             * _notify_complete - both release on this arm, and this is the
             * one that had also taken a reference. */
            PMIX_RELEASE(cd);
            cached = false;
        }
    }

    /* we may also have registered for events, so setup to check this
     * against our registrations */
    chain = PMIX_NEW(pmix_event_chain_t);
    chain->status = cd->status;
    if (cached) {
        /* "cached", not "holdcd" - the two agree here only when the
         * checkin above succeeded, and this asks whether the event is in
         * the cache, not whether we are holding a reference for anyone */
        chain->cached = true;
    }
    PMIX_LOAD_PROCID(&chain->source, cd->source.nspace, cd->source.rank);
    /* we always leave space for a callback object and
     * the evhandler name. */
    chain->nallocated = cd->ninfo + 2;
    PMIX_INFO_CREATE(chain->info, chain->nallocated);
    /* prep the chain for processing */
    pmix_prep_event_chain(chain, cd->info, cd->ninfo, true);
    cd->nondefault = chain->nondefault;
    /* if the range is PMIX_RANGE_RM, then we only process this
     * event ourselves - the PMIx server may aggregate the
     * events from a namespace prior to passing it to the host */
    if (PMIX_RANGE_RM == cd->range) {
        /* "holdcd" is reused below to indicate that the caddy is
         * being held pending an async host upcall - that never
         * happens on this path, so reset it here or the caller's
         * callback is never invoked and the caddy leaks */
        holdcd = false;
        goto local;
    }
    /* copy setup to the cd object */
    cd->nondefault = chain->nondefault;
    if (NULL != chain->targets) {
        cd->ntargets = chain->ntargets;
        PMIX_PROC_CREATE(cd->targets, cd->ntargets);
        memcpy(cd->targets, chain->targets, cd->ntargets * sizeof(pmix_proc_t));
        /* compute the number of targets that need to be notified */
        nleft = 0;
        for (n = 0; n < cd->ntargets; n++) {
            /* if this is a single proc, then increment by one */
            if (PMIX_RANK_VALID >= cd->targets[n].rank) {
                ++nleft;
            } else {
                /* look up the nspace for this proc */
                nptr = NULL;
                PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
                    if (PMIX_CHECK_NSPACE(tmp->nspace, cd->targets[n].nspace)) {
                        nptr = tmp;
                        break;
                    }
                }
                /* if we don't yet know it, then nothing to do */
                if (NULL == nptr) {
                    nleft = SIZE_MAX;
                    break;
                }
                /* might notify all local members */
                nleft += nptr->nlocalprocs;
            }
        }
        cd->nleft = nleft;
    }
    /* A tool sends the event to every tool attached to it, whatever the
     * targets, and runs its own handlers on it, so its own chain carries
     * no targets. The targets stay on cd, where they select which of its
     * other peers are sent the event. */
    if (PMIX_PEER_IS_TOOL(pmix_globals.mypeer) && NULL != chain->targets) {
        free(chain->targets);
        chain->targets = NULL;
        chain->ntargets = 0;
    }
    if (NULL != chain->affected) {
        cd->naffected = chain->naffected;
        PMIX_PROC_CREATE(cd->affected, cd->naffected);
        if (NULL == cd->affected) {
            cd->naffected = 0;
            /* notify the caller */
            if (NULL != cd->cbfunc) {
                cd->cbfunc(PMIX_ERR_NOMEM, cd->cbdata);
            }
            PMIX_RELEASE(cd);
            PMIX_RELEASE(chain);
            return;
        }
        memcpy(cd->affected, chain->affected, cd->naffected * sizeof(pmix_proc_t));
    }

    /* if they provided a PMIX_EVENT_CUSTOM_RANGE info object but
     * specified a range other than PMIX_RANGE_CUSTOM, then this
     * is an error. A tool takes the targets of an event it is given
     * whatever range the event arrived with. */
    if (!PMIX_PEER_IS_TOOL(pmix_globals.mypeer) &&
        PMIX_RANGE_CUSTOM != cd->range && NULL != cd->targets) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        /* notify the caller */
        if (NULL != cd->cbfunc) {
            cd->cbfunc(PMIX_ERR_BAD_PARAM, cd->cbdata);
        }
        PMIX_RELEASE(cd);
        PMIX_RELEASE(chain);
        return;
    }

    holdcd = false;
    if (PMIX_RANGE_PROC_LOCAL != cd->range) {
        PMIX_CONSTRUCT(&trk, pmix_list_t);
        rngtrk.procs = NULL;
        rngtrk.nprocs = 0;
        /* cycle across our registered events and send the message to
         * any client who registered for it */
        PMIX_LIST_FOREACH (reginfoptr, &pmix_server_globals.events, pmix_regevents_info_t) {
            if ((PMIX_MAX_ERR_CONSTANT == reginfoptr->code && !cd->nondefault) ||
                cd->status == reginfoptr->code) {
                PMIX_LIST_FOREACH (pr, &reginfoptr->peers, pmix_peer_events_info_t) {
                    /* If this client was the source of the event, then
                     * don't send it back as they will have processed it
                     * when they generated it - unless we generated it *for*
                     * them. A proxied event carries the client as its source
                     * so its recipients see who it came from, but the client
                     * never saw it: its server made it, and the client may
                     * well be waiting on it. Skipping it there left the
                     * leader of a group invitation waiting out its own
                     * completion event. */
                    if (!cd->proxy &&
                        PMIX_CHECK_NAMES(&cd->source, &pr->peer->info->pname)) {
                        continue;
                    }
                    /* don't notify ourselves - we handle this internally */
                    if (PMIX_CHECK_NAMES(&pmix_globals.myid, &pr->peer->info->pname)) {
                        continue;
                    }
                    /* if we have already notified this client, then don't do it again */
                    matched = false;
                    PMIX_LIST_FOREACH (nm, &trk, pmix_namelist_t) {
                        if (nm->pname == &pr->peer->info->pname) {
                            matched = true;
                            break;
                        }
                    }
                    if (matched) {
                        continue;
                    }
                    /* Deliberately NOT filtered on affected procs here, and
                     * they are not kept with the registration. Such a
                     * restriction is carried by one registration *message*,
                     * and a peer's handlers do not
                     * agree on it: _add_hdlr sends a message only when a
                     * code is new to us or the handler carries directives,
                     * so a handler registered later for an already-active
                     * code with no restriction at all never tells us it
                     * exists. Filtering on the one record we hold therefore
                     * dropped events that an unrestricted local handler had
                     * asked for, and no deregistration can restore the
                     * distinction either (it clears every entry the peer
                     * holds for the code).
                     *
                     * So this filter matches on the code alone and is a fast
                     * path, not the authority: the receiving process applies
                     * the affected-proc and source-range restrictions per
                     * handler in pmix_invoke_local_event_hdlr, which is the
                     * only place that knows what each handler asked for.
                     * _check_cached_events does go by what the message
                     * said, for the one handler it replays to. */
                    /* An event with targets goes to the peers it names. A
                     * tool also sends it to the tools attached to it. */
                    targeted = false;
                    if (NULL != cd->targets) {
                        rngtrk.procs = cd->targets;
                        rngtrk.nprocs = cd->ntargets;
                        rngtrk.range = PMIX_RANGE_CUSTOM;
                        PMIX_LOAD_PROCID(&proc, pr->peer->info->pname.nspace,
                                         pr->peer->info->pname.rank);
                        targeted = pmix_notify_check_range(&rngtrk, &proc);
                        if (!targeted &&
                            !(PMIX_PEER_IS_TOOL(pmix_globals.mypeer) &&
                              PMIX_PEER_IS_TOOL(pr->peer))) {
                            continue;
                        }
                    } else if (NULL == cd->targets && PMIX_RANGE_NAMESPACE == cd->range &&
                               !PMIX_CHECK_NSPACE(cd->source.nspace,
                                                  pr->peer->info->pname.nspace)) {
                        /* a namespace range is the source's namespace,
                         * whoever raised the event, as in the replay of a
                         * cached event (pmix_server_events.c) */
                        continue;
                    }
                    /* record that we dealt with this client, whether or
                     * not it may be sent the event */
                    nm = PMIX_NEW(pmix_namelist_t);
                    nm->pname = &pr->peer->info->pname;
                    pmix_list_append(&trk, &nm->super);

                    /* An event a user raised reaches only the jobs that
                     * user may access. A recipient refused here is done
                     * with, exactly as one that was sent it: a replay of
                     * the cached event must not try it again, and it
                     * counts toward the targets left to notify, or the
                     * event would stay cached until it aged out */
                    if (pmix_server_event_may_reach(cd, pr->peer)) {
                        pmix_output_verbose(2, pmix_server_globals.event_output,
                                            "pmix_server: notifying client %s:%u on status %s",
                                            pr->peer->info->pname.nspace,
                                            pr->peer->info->pname.rank,
                                            PMIx_Error_string(cd->status));
                        if (PMIX_SUCCESS != send_event(cd, pr->peer)) {
                            continue;
                        }
                    } else {
                        pmix_output_verbose(2, pmix_server_globals.event_output,
                                            "pmix_server: event %s from %s:%u not sent to "
                                            "%s:%u - its raiser may not access that job",
                                            PMIx_Error_string(cd->status), cd->source.nspace,
                                            cd->source.rank, pr->peer->info->pname.nspace,
                                            pr->peer->info->pname.rank);
                    }
                    /* remember this delivery so a later replay of the
                     * same cached event - the one a new registration from
                     * this peer triggers, or the one its reconnection as a
                     * tool triggers - does not send it a second time and
                     * decrement "nleft" a second time. The trk list above
                     * only dedups within this one dispatch. */
                    PMIX_LOAD_PROCID(&proc, pr->peer->info->pname.nspace,
                                     pr->peer->info->pname.rank);
                    (void) pmix_notify_mark_notified(cd, &proc);
                    if (targeted && 0 < cd->nleft) {
                        /* track the number of targets we have left to notify */
                        --cd->nleft;
                        /* if the event was cached and this is the last one,
                         * then evict this event from the cache */
                        if (0 == cd->nleft) {
                            if (cached) {
                                /* remove it from the cache and release the
                                 * reference the cache was holding; our own
                                 * in-flight reference keeps cd alive through
                                 * the remainder of this routine */
                                pmix_hotel_checkout(&pmix_globals.notifications, cd->room);
                                PMIX_RELEASE(cd);
                                cached = false;
                            }
                            /* a tool goes on to the tools attached to it */
                            if (!PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {
                                break;
                            }
                        }
                    }
                }
            }
        }
        PMIX_LIST_DESTRUCT(&trk);
        if (PMIX_RANGE_LOCAL != cd->range &&
            !cd->staylocal &&
            (cd->proxy || PMIX_CHECK_PROCID(&cd->source, &pmix_globals.myid))) {
            /* If we are the source - or raised this on behalf of one of our
             * own clients - then we need to post this upwards as well so the
             * host RM can broadcast it as necessary. The source test alone
             * kept a server from re-broadcasting an event that merely
             * arrived here, which a proxied event is not: we made it, and
             * without the up-call it would reach only this node's clients. */
            if (NULL != pmix_host_server.notify_event) {
                /* mark that we sent it upstairs so we don't release
                 * the caddy until we return from the host RM */
                rc = pmix_host_server.notify_event(cd->status, &cd->source, cd->range, cd->info,
                                                   cd->ninfo, local_cbfunc, cd);
                if (PMIX_SUCCESS == rc) {
                    holdcd = true;
                }
            }
        }
    }

local:
    /* process it ourselves */
    pmix_invoke_local_event_hdlr(chain);

    if (!holdcd) {
        /* notify the caller */
        if (NULL != cd->cbfunc) {
            cd->cbfunc(PMIX_SUCCESS, cd->cbdata);
        }
        PMIX_RELEASE(cd);
    }
}

/* as a server, we must do two things:
 *
 * (a) notify all clients that have registered for this event
 *
 * (b) callback any of our own functions that have registered
 *     for this event
 */
pmix_status_t pmix_server_notify_client_of_event(pmix_status_t status, const pmix_proc_t *source,
                                                 pmix_data_range_t range, const pmix_info_t info[],
                                                 size_t ninfo, pmix_op_cbfunc_t cbfunc,
                                                 void *cbdata)
{
    return notify_event(status, source, range, info, ninfo, false, NULL, cbfunc, cbdata);
}

pmix_status_t pmix_server_notify_event_proxy(pmix_status_t status, const pmix_proc_t *source,
                                             pmix_data_range_t range, const pmix_info_t info[],
                                             size_t ninfo, bool proxy,
                                             pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    return notify_event(status, source, range, info, ninfo, proxy, NULL, cbfunc, cbdata);
}

pmix_status_t pmix_server_notify_event_from_peer(const pmix_peer_t *raiser,
                                                 pmix_status_t status, const pmix_proc_t *source,
                                                 pmix_data_range_t range,
                                                 const pmix_info_t info[], size_t ninfo,
                                                 pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    if (NULL == raiser) {
        return PMIX_ERR_BAD_PARAM;
    }
    return notify_event(status, source, range, info, ninfo, false, raiser, cbfunc, cbdata);
}

pmix_status_t pmix_server_notify_event_for_peer(const pmix_peer_t *raiser,
                                                pmix_status_t status, const pmix_proc_t *source,
                                                pmix_data_range_t range,
                                                const pmix_info_t info[], size_t ninfo,
                                                pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    if (NULL == raiser) {
        return PMIX_ERR_BAD_PARAM;
    }
    return notify_event(status, source, range, info, ninfo, true, raiser, cbfunc, cbdata);
}

static pmix_status_t notify_event(pmix_status_t status, const pmix_proc_t *source,
                                  pmix_data_range_t range, const pmix_info_t info[],
                                  size_t ninfo, bool proxy, const pmix_peer_t *raiser,
                                  pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_notify_caddy_t *cd;
    pmix_status_t rc;
    size_t n, nstamp = 0;
    bool found;
    uid_t uid, myuid;
    gid_t gid, mygid;

    pmix_output_verbose(2, pmix_server_globals.event_output,
                        "pmix_server: notify client of event %s range %s",
                        PMIx_Error_string(status), PMIx_Data_range_string(range));

    /* verify the datatype of the proc-valued directives */
    if (PMIX_SUCCESS != screen_proc_directives(info, ninfo)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    /* and of the user who raised it, which decides who it may reach. An
     * event that names nobody was raised by the host or by us: it is
     * stamped with our own user, and our group if it names none */
    if (PMIX_SUCCESS != pmix_server_event_raiser(info, ninfo, &found, &uid, &gid)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    if (!found) {
        nstamp = ((gid_t) -1 == gid) ? 2 : 1;
    }

    cd = PMIX_NEW(pmix_notify_caddy_t);
    if (NULL == cd) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return PMIX_ERR_NOMEM;
    }
    if (NULL != raiser) {
        rc = pmix_server_event_raiser_groups(raiser, &cd->raiser_gids, &cd->raiser_ngids);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(cd);
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        /* The outcome of an invitation is not its leader's event: the
         * members wait on it, and it is how they learn that the leader
         * has gone */
        cd->from_tool = (NULL != raiser->nptr && raiser->nptr->self_started &&
                         PMIX_GROUP_CONSTRUCT_COMPLETE != status &&
                         PMIX_GROUP_CONSTRUCT_ABORT != status);
    }
    cd->status = status;
    if (NULL == source) {
        PMIX_LOAD_PROCID(&cd->source, "UNDEF", PMIX_RANK_UNDEF);
    } else {
        PMIX_LOAD_PROCID(&cd->source, source->nspace, source->rank);
    }
    cd->range = range;
    cd->proxy = proxy;
    /* have to copy the info to preserve it for future when cached */
    if (NULL == info) {
        ninfo = 0;
    }
    if (0 < ninfo + nstamp) {
        cd->ninfo = ninfo + nstamp;
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            cd->ninfo = 0;
            PMIX_RELEASE(cd);
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return PMIX_ERR_NOMEM;
        }
        /* need to copy the info */
        for (n = 0; n < ninfo; n++) {
            PMIX_INFO_XFER(&cd->info[n], &info[n]);
        }
        if (0 < nstamp) {
            myuid = geteuid();
            PMIX_INFO_LOAD(&cd->info[ninfo], PMIX_USERID, &myuid, PMIX_UINT32);
        }
        if (1 < nstamp) {
            mygid = getegid();
            PMIX_INFO_LOAD(&cd->info[ninfo + 1], PMIX_GRPID, &mygid, PMIX_UINT32);
        }
    }

    /* track the eventual callback info */
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;

    pmix_output_verbose(2, pmix_server_globals.event_output,
                        "pmix_server_notify_event status =%d, source = %s:%d, ninfo =%lu", status,
                        cd->source.nspace, cd->source.rank, ninfo);

    /* we have to push this into our event library to avoid
     * potential threading issues */
    PMIX_THREADSHIFT(cd, _notify_client_event);
    return PMIX_SUCCESS;
}

bool pmix_notify_check_range(pmix_range_trkr_t *rng, const pmix_proc_t *proc)
{
    size_t n;

    if (PMIX_RANGE_UNDEF == rng->range ||
        PMIX_RANGE_GLOBAL == rng->range ||
        PMIX_RANGE_SESSION == rng->range ||
        PMIX_RANGE_LOCAL == rng->range) { // assume RM took care of session & local for now
        return true;
    }
    if (PMIX_RANGE_NAMESPACE == rng->range) {
        for (n = 0; n < rng->nprocs; n++) {
            if (PMIX_CHECK_NSPACE(rng->procs[n].nspace, proc->nspace)) {
                return true;
            }
        }
        return false;
    }
    if (PMIX_RANGE_PROC_LOCAL == rng->range) {
        /* only accept events that were generated by our own process */
        return PMIX_CHECK_PROCID(proc, &pmix_globals.myid);
    }

    if (PMIX_RANGE_CUSTOM == rng->range) {
        /* see if this proc was included */
        for (n = 0; n < rng->nprocs; n++) {
            if (0 != strncmp(rng->procs[n].nspace, proc->nspace, PMIX_MAX_NSLEN)) {
                continue;
            }
            if (PMIX_RANK_WILDCARD == rng->procs[n].rank ||
                rng->procs[n].rank == proc->rank) {
                return true;
            }
        }
        /* if we get here, then this proc isn't in range */
        return false;
    }

    /* if it is anything else, then reject it */
    return false;
}

bool pmix_notify_mark_notified(pmix_notify_caddy_t *cd, const pmix_proc_t *proc)
{
    pmix_proc_t *tmp;
    size_t n;

    for (n = 0; n < cd->nnotified; n++) {
        if (PMIX_CHECK_PROCID(&cd->notified[n], proc)) {
            return true;
        }
    }
    /* the list only ever grows to the number of local procs this event
     * targets, so a linear array is the right shape here */
    tmp = (pmix_proc_t *) realloc(cd->notified, (cd->nnotified + 1) * sizeof(pmix_proc_t));
    if (NULL == tmp) {
        /* we cannot remember this one - deliver it anyway rather than
         * dropping an event, which is the worse of the two failures */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return false;
    }
    cd->notified = tmp;
    PMIX_LOAD_PROCID(&cd->notified[cd->nnotified], proc->nspace, proc->rank);
    ++cd->nnotified;
    return false;
}

bool pmix_notify_check_affected(pmix_proc_t *interested, size_t ninterested, pmix_proc_t *affected,
                                size_t naffected)
{
    size_t m, n;
    pmix_proc_set_t set;
    bool found = false;

    /* if they didn't restrict their interests, then accept it */
    if (NULL == interested) {
        return true;
    }
    /* if we weren't given the affected procs, then accept it */
    if (NULL == affected) {
        return true;
    }
    /* do not compare each with each if there are many of both */
    if (16 < naffected && 256 < ninterested &&
        PMIX_SUCCESS == pmix_proc_set_init(&set, naffected, true)) {
        for (n = 0; n < naffected; n++) {
            if (PMIX_SUCCESS != pmix_proc_set_add(&set, affected[n].nspace, affected[n].rank, n)) {
                break;
            }
        }
        if (n == naffected) {
            for (m = 0; m < ninterested && !found; m++) {
                found = pmix_proc_set_match(&set, interested[m].nspace, interested[m].rank,
                                            NULL);
            }
            pmix_proc_set_fini(&set);
            return found;
        }
        pmix_proc_set_fini(&set);
    }
    /* check if the two overlap */
    for (n = 0; n < naffected; n++) {
        for (m = 0; m < ninterested; m++) {
            if (PMIX_CHECK_PROCID(&affected[n], &interested[m])) {
                return true;
            }
        }
    }
    /* if we get here, then this proc isn't in range */
    return false;
}

void pmix_event_hold_chain(pmix_event_chain_t *ch, const struct timeval *window)
{
    struct timeval now, left, tv = *window;
    struct timespec ts;
    int n;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    now.tv_sec = ts.tv_sec;
    now.tv_usec = ts.tv_nsec / 1000;
    if (ch->timer_active) {
        pmix_event_del(&ch->ev);
        /* how long until it has been held for as long as it may be */
        left = ch->opened;
        for (n = 0; n < PMIX_EVENT_MAX_WINDOWS; n++) {
            timeradd(&left, &pmix_globals.event_window, &left);
        }
        if (timercmp(&left, &now, >)) {
            timersub(&left, &now, &left);
        } else {
            timerclear(&left);
        }
        if (timercmp(&left, &tv, <)) {
            tv = left;
        }
    } else {
        ch->opened = now;
    }
    ch->timer_active = true;
    PMIX_POST_OBJECT(ch);
    pmix_event_add(&ch->ev, &tv);
}

void pmix_event_timeout_cb(int fd, short flags, void *arg)
{
    (void) fd;
    (void) flags;
    pmix_event_chain_t *ch = (pmix_event_chain_t *) arg;
    pmix_status_t rc;

    /* need to acquire the object from its originating thread */
    PMIX_ACQUIRE_OBJECT(ch);

    ch->timer_active = false;

    /* remove it from the list */
    pmix_list_remove_item(&pmix_globals.cached_events, &ch->super);

    /* process this event thru the regular channels */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        /* on success, ch is released when the forwarded final_cbfunc
         * (which carries ch as its cbdata) fires; on failure that
         * callback will not run, so release the chain here */
        rc = pmix_server_notify_client_of_event(ch->status, &ch->source, ch->range,
                                                ch->info, ch->ninfo,
                                                ch->final_cbfunc, ch->final_cbdata);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(ch);
        }
    } else {
        pmix_invoke_local_event_hdlr(ch);
    }
}

/* A handler is given its own name and return object as the last two
 * entries of the chain's info, and each handler takes the first match.
 * The event's info comes from whoever raised it - for a client or tool,
 * off the wire - so any such entries it carries are dropped here, before
 * they could stand ahead of the ones added for the handler. The kept
 * entries close up, and the two slots reserved for the handler items
 * stay at the end. */
void pmix_event_strip_handler_items(pmix_event_chain_t *chain)
{
    size_t n, k = 0, had = chain->ninfo;

    for (n = 0; n < chain->ninfo; n++) {
        if (PMIX_CHECK_KEY(&chain->info[n], PMIX_EVENT_RETURN_OBJECT) ||
            PMIX_CHECK_KEY(&chain->info[n], PMIX_EVENT_HDLR_NAME)) {
            PMIX_INFO_DESTRUCT(&chain->info[n]);
            continue;
        }
        if (k != n) {
            memcpy(&chain->info[k], &chain->info[n], sizeof(pmix_info_t));
            memset(&chain->info[n], 0, sizeof(pmix_info_t));
        }
        ++k;
    }
    if (k == had) {
        return;
    }
    chain->ninfo = k;
    if (had + 2 == chain->nallocated) {
        chain->nallocated = k + 2;
    }
}

pmix_status_t pmix_prep_event_chain(pmix_event_chain_t *chain, const pmix_info_t *info,
                                    size_t ninfo, bool xfer)
{
    size_t n;

    if (NULL != info && 0 < ninfo) {
        chain->ninfo = ninfo;
        if (NULL == chain->info) {
            /* the destructor frees the array by nallocated */
            PMIX_INFO_CREATE(chain->info, chain->ninfo);
            chain->nallocated = chain->ninfo;
        }
        /* need to copy the info */
        for (n = 0; n < ninfo; n++) {
            if (xfer) {
                /* chain doesn't already have a copy of the info */
                PMIX_INFO_XFER(&chain->info[n], &info[n]);
            }
            /* look for specific directives */
            if (0 == strncmp(info[n].key, PMIX_EVENT_NON_DEFAULT, PMIX_MAX_KEYLEN)) {
                chain->nondefault = PMIX_INFO_TRUE(&info[n]);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_CUSTOM_RANGE)) {
                /* provides an array of pmix_proc_t identifying the procs
                 * that are to receive this notification, or a single pmix_proc_t  */
                if (NULL != chain->targets) {
                    /* replace any earlier value */
                    PMIX_PROC_FREE(chain->targets, chain->ntargets);
                    chain->targets = NULL;
                    chain->ntargets = 0;
                }
                if (PMIX_EVENT_VALUE_IS_PROC_ARRAY(&info[n].value)) {
                    if (0 < info[n].value.data.darray->size) {
                        PMIX_PROC_CREATE(chain->targets, info[n].value.data.darray->size);
                        if (NULL == chain->targets) {
                            return PMIX_ERR_NOMEM;
                        }
                        chain->ntargets = info[n].value.data.darray->size;
                        memcpy(chain->targets, info[n].value.data.darray->array,
                               chain->ntargets * sizeof(pmix_proc_t));
                    }
                } else if (PMIX_EVENT_VALUE_IS_PROC(&info[n].value)) {
                    PMIX_PROC_CREATE(chain->targets, 1);
                    if (NULL == chain->targets) {
                        return PMIX_ERR_NOMEM;
                    }
                    chain->ntargets = 1;
                    memcpy(chain->targets, info[n].value.data.proc, sizeof(pmix_proc_t));
                } else {
                    /* this is an error */
                    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                    return PMIX_ERR_BAD_PARAM;
                }
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC) ||
                       PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROCS)) {
                if (NULL != chain->affected) {
                    PMIX_PROC_FREE(chain->affected, chain->naffected);
                    chain->affected = NULL;
                    chain->naffected = 0;
                }
                if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC) &&
                    PMIX_EVENT_VALUE_IS_PROC(&info[n].value)) {
                    PMIX_PROC_CREATE(chain->affected, 1);
                    if (NULL == chain->affected) {
                        return PMIX_ERR_NOMEM;
                    }
                    chain->naffected = 1;
                    memcpy(chain->affected, info[n].value.data.proc, sizeof(pmix_proc_t));
                } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROCS) &&
                           PMIX_EVENT_VALUE_IS_PROC_ARRAY(&info[n].value)) {
                    if (0 < info[n].value.data.darray->size) {
                        PMIX_PROC_CREATE(chain->affected, info[n].value.data.darray->size);
                        if (NULL == chain->affected) {
                            return PMIX_ERR_NOMEM;
                        }
                        chain->naffected = info[n].value.data.darray->size;
                        memcpy(chain->affected, info[n].value.data.darray->array,
                               chain->naffected * sizeof(pmix_proc_t));
                    }
                } else {
                    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                    return PMIX_ERR_BAD_PARAM;
                }
            }
        }
        pmix_event_strip_handler_items(chain);
    }
    return PMIX_SUCCESS;
}

/****    CLASS INSTANTIATIONS    ****/

static void sevcon(pmix_event_hdlr_t *p)
{
    p->name = NULL;
    p->index = SIZE_MAX;
    p->precedence = PMIX_EVENT_ORDER_NONE;
    p->oneshot = false;
    p->locator = NULL;
    PMIX_LOAD_PROCID(&p->source, NULL, PMIX_RANK_UNDEF);
    p->rng.range = PMIX_RANGE_UNDEF;
    p->rng.procs = NULL;
    p->rng.nprocs = 0;
    p->affected = NULL;
    p->naffected = 0;
    p->evhdlr = NULL;
    p->obsfn = NULL;
    p->relfn = NULL;
    p->cbobject = NULL;
    p->codes = NULL;
    p->ncodes = 0;
    p->removed = false;
    p->successor = NULL;
}
static void sevdes(pmix_event_hdlr_t *p)
{
    if (NULL != p->successor) {
        PMIX_RELEASE(p->successor);
    }
    /* an observer can ask the registry to own its object - this is the
     * one place that ownership is discharged, and it is reached from
     * both deregistration and the finalize-time list destruct */
    if (NULL != p->relfn && NULL != p->cbobject) {
        p->relfn(p->cbobject);
        p->cbobject = NULL;
    }
    if (NULL != p->name) {
        free(p->name);
    }
    if (NULL != p->locator) {
        free(p->locator);
    }
    if (NULL != p->rng.procs) {
        free(p->rng.procs);
    }
    if (NULL != p->affected) {
        PMIX_PROC_FREE(p->affected, p->naffected);
    }
    if (NULL != p->codes) {
        free(p->codes);
    }
}
PMIX_CLASS_INSTANCE(pmix_event_hdlr_t, pmix_list_item_t, sevcon, sevdes);

static void accon(pmix_active_code_t *p)
{
    p->code = PMIX_SUCCESS;
    p->nregs = 0;
    p->peer = NULL;
}
PMIX_CLASS_INSTANCE(pmix_active_code_t, pmix_list_item_t, accon, NULL);

static void evcon(pmix_events_t *p)
{
    p->nhdlrs = 0;
    p->first = NULL;
    p->last = NULL;
    PMIX_CONSTRUCT(&p->actives, pmix_list_t);
    PMIX_CONSTRUCT(&p->single_events, pmix_list_t);
    PMIX_CONSTRUCT(&p->multi_events, pmix_list_t);
    PMIX_CONSTRUCT(&p->default_events, pmix_list_t);
    PMIX_CONSTRUCT(&p->observers, pmix_list_t);
}
static void evdes(pmix_events_t *p)
{
    if (NULL != p->first) {
        PMIX_RELEASE(p->first);
    }
    if (NULL != p->last) {
        PMIX_RELEASE(p->last);
    }
    PMIX_LIST_DESTRUCT(&p->actives);
    PMIX_LIST_DESTRUCT(&p->single_events);
    PMIX_LIST_DESTRUCT(&p->multi_events);
    PMIX_LIST_DESTRUCT(&p->default_events);
    PMIX_LIST_DESTRUCT(&p->observers);
}
PMIX_CLASS_INSTANCE(pmix_events_t,
                    pmix_object_t,
                    evcon, evdes);

static void chcon(pmix_event_chain_t *p)
{
    p->status = PMIX_SUCCESS;
    p->timer_active = false;
    timerclear(&p->opened);
    memset(p->source.nspace, 0, PMIX_MAX_NSLEN + 1);
    p->source.rank = PMIX_RANK_UNDEF;
    p->nondefault = false;
    p->endchain = false;
    p->cached = false;
    p->targets = NULL;
    p->ntargets = 0;
    p->range = PMIX_RANGE_UNDEF;
    p->affected = NULL;
    p->naffected = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->nallocated = 0;
    p->interim_status = PMIX_ERROR;
    p->results = NULL;
    p->nresults = 0;
    p->interim = NULL;
    p->ninterim = 0;
    p->evhdlr = NULL;
    p->opcbfunc = NULL;
    p->cbdata = NULL;
    p->final_cbfunc = NULL;
    p->final_cbdata = NULL;
}
static void chdes(pmix_event_chain_t *p)
{
    if (p->timer_active) {
        pmix_event_del(&p->ev);
    }
    if (NULL != p->targets) {
        PMIX_PROC_FREE(p->targets, p->ntargets);
    }
    if (NULL != p->affected) {
        PMIX_PROC_FREE(p->affected, p->naffected);
    }
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->nallocated);
    }
    if (NULL != p->results) {
        PMIX_INFO_FREE(p->results, p->nresults);
    }
    if (NULL != p->evhdlr) {
        PMIX_RELEASE(p->evhdlr);
    }
}
PMIX_CLASS_INSTANCE(pmix_event_chain_t,
                    pmix_list_item_t,
                    chcon, chdes);
