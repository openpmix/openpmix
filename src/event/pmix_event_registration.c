/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2017-2018 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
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
#include "src/event/pmix_event.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/server/pmix_server_ops.h"

static void rscon(pmix_rshift_caddy_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->active = false;
    p->status = PMIX_SUCCESS;
    p->index = SIZE_MAX;
    p->firstoverall = false;
    p->enviro = false;
    p->list = NULL;
    p->hdlr = NULL;
    p->cd = NULL;
    p->codes = NULL;
    p->ncodes = 0;
    p->info = NULL;
    p->ninfo = 0;
    p->affected = NULL;
    p->naffected = 0;
    p->evhdlr = NULL;
    p->obsfn = NULL;
    p->relfn = NULL;
    p->cbobject = NULL;
    p->name = NULL;
    p->evregcbfn = NULL;
    p->cbdata = NULL;
}
static void rsdes(pmix_rshift_caddy_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
    if (0 < p->ncodes) {
        free(p->codes);
    }
    if (NULL != p->name) {
        free(p->name);
    }
    /* an observer registration that never got as far as building its
     * handler object still owns the object it was given */
    if (NULL != p->relfn && NULL != p->cbobject) {
        p->relfn(p->cbobject);
    }
    if (NULL != p->cd) {
        PMIX_RELEASE(p->cd);
    }
}
PMIX_CLASS_INSTANCE(pmix_rshift_caddy_t,
                    pmix_object_t,
                    rscon, rsdes);

static void check_cached_events(pmix_rshift_caddy_t *cd);
static void _remove_hdlr_actives(pmix_rshift_caddy_t *cd);

/* A registration waiting on our server or our host - what _add_hdlr made -
 * is done with. Its reference on the handler goes here, on the progress
 * thread, rather than in the caddy's destructor: the caddy it was made from
 * is released by the thread that registered. */
static void release_request(pmix_rshift_caddy_t *rb)
{
    if (NULL != rb->hdlr) {
        PMIX_RELEASE(rb->hdlr);
        rb->hdlr = NULL;
    }
    /* any info we brought along was internally generated and not
     * provided by the caller */
    if (NULL != rb->info) {
        PMIX_INFO_FREE(rb->info, rb->ninfo);
    }
    // the caddy it was made from is released by the destructor
    PMIX_RELEASE(rb);
}

/* The registration was not accepted: take the handler off its list or slot,
 * and give back the active-code counts _add_hdlr recorded for it, so a
 * later registration for these codes is sent to the server again. The
 * handler could be given an event while it waited, and so could have been
 * deregistered - by itself, or because it was a oneshot - which has done
 * this already. Returns whether it was still registered. */
static bool registration_failed(pmix_rshift_caddy_t *rb)
{
    pmix_rshift_caddy_t *cd = (pmix_rshift_caddy_t *) rb->cd;
    pmix_event_hdlr_t *hdlr = rb->hdlr;

    if (hdlr->removed) {
        return false;
    }
    pmix_event_hdlr_unlink(rb->list, hdlr);
    if (NULL == rb->list) {
        if (rb->firstoverall) {
            pmix_globals.events.first = NULL;
        } else {
            pmix_globals.events.last = NULL;
        }
    }
    /* the list's reference, or the slot's */
    PMIX_RELEASE(hdlr);
    if (NULL != cd) {
        _remove_hdlr_actives(cd);
    }
    return true;
}

/* catch the event registration response message from the
 * server and process it */
static void regevents_cbfunc(struct pmix_peer_t *peer,
                             pmix_ptl_hdr_t *hdr,
                             pmix_buffer_t *buf,
                             void *cbdata)
{
    pmix_rshift_caddy_t *rb = (pmix_rshift_caddy_t *) cbdata;
    pmix_rshift_caddy_t *cd = (pmix_rshift_caddy_t *) rb->cd;
    pmix_status_t rc, ret;
    int cnt;
    size_t index = rb->index;

    pmix_output_verbose(2, pmix_client_globals.event_output, "pmix: regevents callback recvd");

    PMIX_HIDE_UNUSED_PARAMS(hdr);

    /* unpack the status code */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ret, &cnt, PMIX_STATUS);
    if ((PMIX_SUCCESS != rc) || (PMIX_SUCCESS != ret)) {
        /* remove the handler and call the reg completion callback fn so
         * the requestor doesn't hang */
        (void) registration_failed(rb);
        ret = PMIX_ERR_SERVER_FAILED_REQUEST;
        index = SIZE_MAX;
    }

    /* call the callback */
    if (NULL != cd) {
        if (PMIX_SUCCESS == ret) {
            /* check this event against anything in our cache - only for
             * a registration the server accepted, as on the other ack
             * paths */
            check_cached_events(cd);
        }
        if (NULL != cd->evregcbfn) {
            cd->evregcbfn(ret, index, cd->cbdata);
        }
    }

    release_request(rb);
}

static void _regcbfunc(int sd, short args, void *cbdata)
{
    pmix_shift_caddy_t *scd = (pmix_shift_caddy_t*)cbdata;
    pmix_rshift_caddy_t *rb = (pmix_rshift_caddy_t *) scd->cbdata;
    pmix_rshift_caddy_t *cd = (pmix_rshift_caddy_t *) rb->cd;
    pmix_status_t rc = scd->status;
    size_t index = rb->index;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    if (PMIX_SUCCESS != scd->status) {
        /* if we failed to register, then remove this event. Our host
         * rejected the request, so give back the interest we recorded on
         * its behalf when we made it - unless the handler has been
         * deregistered since, which did that */
        if (registration_failed(rb) && NULL != cd) {
            pmix_server_deactivate_events(cd->codes, cd->ncodes);
        }
        rc = PMIX_ERR_SERVER_FAILED_REQUEST;
        index = SIZE_MAX;
    }

    if (NULL != cd) {
        if (PMIX_SUCCESS == scd->status) {
            /* check this event against anything in our cache */
            check_cached_events(cd);
        }
        if (NULL != cd->evregcbfn) {
            /* pass back our local index */
            cd->evregcbfn(rc, index, cd->cbdata);
        }
    }

    release_request(rb);
    PMIX_RELEASE(scd);
}

static void reg_cbfunc(pmix_status_t status, void *cbdata)
{
    pmix_shift_caddy_t *scd;

    scd = PMIX_NEW(pmix_shift_caddy_t);
    scd->status = status;
    scd->cbdata = cbdata;
    PMIX_THREADSHIFT(scd, _regcbfunc);
}

static pmix_status_t _send_to_server(pmix_rshift_caddy_t *rcd)
{
    pmix_rshift_caddy_t *cd = (pmix_rshift_caddy_t *) rcd->cd;
    pmix_status_t rc;
    pmix_buffer_t *msg;
    pmix_cmd_t cmd = PMIX_REGEVENTS_CMD;

    msg = PMIX_NEW(pmix_buffer_t);
    /* pack the cmd */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    /* pack the number of codes */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cd->ncodes, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    /* pack any provided codes */
    if (0 < cd->ncodes) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, cd->codes, cd->ncodes, PMIX_STATUS);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            return rc;
        }
    }

    /* pack the number of info */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &rcd->ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    /* pack any provided info */
    if (0 < rcd->ninfo) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, rcd->info, rcd->ninfo, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            return rc;
        }
    }
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, regevents_cbfunc, rcd);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
    }

    return rc;
}

/* Undo what _add_hdlr recorded in the actives list for this handler: one
 * count on the entry for each of its codes (or on the default entry if it
 * has none) held against our server, removing an entry whose count
 * reaches zero. Used when the registration does not complete. */
static void _remove_hdlr_actives(pmix_rshift_caddy_t *cd)
{
    pmix_active_code_t *active;
    pmix_status_t code;
    size_t n, ncodes;

    ncodes = (NULL == cd->codes) ? 1 : cd->ncodes;
    for (n = 0; n < ncodes; n++) {
        code = (NULL == cd->codes) ? PMIX_MAX_ERR_CONSTANT : cd->codes[n];
        PMIX_LIST_FOREACH (active, &pmix_globals.events.actives, pmix_active_code_t) {
            if (active->code == code &&
                (NULL != active->peer && active->peer == pmix_client_globals.myserver)) {
                --active->nregs;
                if (0 == active->nregs) {
                    pmix_list_remove_item(&pmix_globals.events.actives, &active->super);
                    PMIX_RELEASE(active);
                }
                break;
            }
        }
    }
}

static pmix_status_t _add_hdlr(pmix_rshift_caddy_t *cd, pmix_list_t *xfer)
{
    pmix_rshift_caddy_t *cd2;
    pmix_info_caddy_t *ixfer;
    size_t n, nactive = 0;
    bool registered, need_register = false;
    pmix_active_code_t *active;
    pmix_status_t rc;

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "pmix: _add_hdlr");

    /* check to see if we have an active registration on these codes */
    if (NULL == cd->codes) {
        registered = false;
        PMIX_LIST_FOREACH (active, &pmix_globals.events.actives, pmix_active_code_t) {
            if (PMIX_MAX_ERR_CONSTANT == active->code &&
                (NULL != active->peer && active->peer == pmix_client_globals.myserver)) {
                /* we have registered a default */
                registered = true;
                ++active->nregs;
                break;
            }
        }
        if (!registered) {
            active = PMIX_NEW(pmix_active_code_t);
            active->code = PMIX_MAX_ERR_CONSTANT;
            active->nregs = 1;
            active->peer = pmix_client_globals.myserver;
            pmix_list_append(&pmix_globals.events.actives, &active->super);
            /* ensure we register it */
            need_register = true;
        }
    } else {
        for (n = 0; n < cd->ncodes; n++) {
            registered = false;
            PMIX_LIST_FOREACH (active, &pmix_globals.events.actives, pmix_active_code_t) {
                if (active->code == cd->codes[n] &&
                    (NULL != active->peer && active->peer == pmix_client_globals.myserver)) {
                    registered = true;
                    ++active->nregs;
                    break;
                }
            }
            if (!registered) {
                active = PMIX_NEW(pmix_active_code_t);
                active->code = cd->codes[n];
                active->nregs = 1;
                active->peer = pmix_client_globals.myserver;
                pmix_list_append(&pmix_globals.events.actives, &active->super);
                /* ensure we register it */
                need_register = true;
            }
        }
    }

    /* prep next step */
    cd2 = PMIX_NEW(pmix_rshift_caddy_t);
    cd2->index = cd->index;
    cd2->firstoverall = cd->firstoverall;
    cd2->list = cd->list;
    /* it can be deregistered before the answer comes */
    PMIX_RETAIN(cd->hdlr);
    cd2->hdlr = cd->hdlr;
    PMIX_RETAIN(cd);
    cd2->cd = cd;
    cd2->ninfo = pmix_list_get_size(xfer);
    if (0 < cd2->ninfo) {
        PMIX_INFO_CREATE(cd2->info, cd2->ninfo);
        n = 0;
        PMIX_LIST_FOREACH (ixfer, xfer, pmix_info_caddy_t) {
            PMIX_INFO_XFER(&cd2->info[n], ixfer->info);
            ++n;
        }
    }

    /* if we are a client, and we haven't already registered a handler of this
     * type with our server, or if we have directives, then we need to notify
     * the server */
    if ((!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) ||
          PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer) ||
          PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) &&
        pmix_atomic_check_bool(&pmix_globals.connected) &&
        (need_register || 0 < pmix_list_get_size(xfer))) {
        pmix_output_verbose(2, pmix_client_globals.event_output,
                            "pmix: _add_hdlr sending to server");
        /* send the directives to the server - we will ack this
         * registration upon return from there */
        if (PMIX_SUCCESS != (rc = _send_to_server(cd2))) {
            pmix_output_verbose(2, pmix_client_globals.event_output,
                                "pmix: add_hdlr - pack send_to_server failed status=%d", rc);
            release_request(cd2);
            _remove_hdlr_actives(cd);
            return rc;
        }
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* if we are a server and are registering for events, then we only contact
     * our host if we want environmental events - and then only for the codes
     * it isn't already forwarding on behalf of a prior registrant, be that
     * one of our local clients or ourselves. Those codes are sorted to the
     * front of the array so we can hand the host just that subset */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) && !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)
        && cd->enviro && NULL != pmix_host_server.register_events) {
        nactive = pmix_server_activate_events(cd->codes, cd->ncodes);
    }
    if (0 < nactive) {
        pmix_output_verbose(2, pmix_client_globals.event_output,
                            "pmix: _add_hdlr registering with server");
        rc = pmix_host_server.register_events(cd->codes, nactive, cd2->info, cd2->ninfo,
                                              reg_cbfunc, cd2);
        if (PMIX_SUCCESS == rc) {
            /* the host will call us back when the registration
             * completes - we will ack the requestor at that time */
            return PMIX_ERR_WOULD_BLOCK;
        }
        /* no callback will be coming - clean up ourselves */
        release_request(cd2);
        if (PMIX_OPERATION_SUCCEEDED != rc) {
            /* our host rejected the request, so give back the
             * interest we just recorded on its behalf */
            pmix_server_deactivate_events(cd->codes, cd->ncodes);
            _remove_hdlr_actives(cd);
            return rc;
        }
        return PMIX_SUCCESS;
    }

    release_request(cd2);

    return PMIX_SUCCESS;
}

/* Replay each matching cached event to the handler or observer this
 * registration made, and to it alone. Outside a server the event is
 * checked out of the cache once it is replayed. A server's cache also
 * holds the events it keeps for its local clients, so there the event
 * stays where it is. */
static void check_cached_events(pmix_rshift_caddy_t *cd)
{
    size_t n;
    pmix_notify_caddy_t *ncd;
    bool found, matched;
    pmix_event_chain_t *chain;
    pmix_event_hdlr_t *hdlr = cd->hdlr;
    int j;

    if (NULL == hdlr) {
        return;
    }
    /* a oneshot handler is deregistered when it is given an event */
    PMIX_RETAIN(hdlr);
    for (j = 0; j < pmix_globals.max_events && !hdlr->removed; j++) {
        pmix_hotel_knock(&pmix_globals.notifications, j, (void **) &ncd);
        if (NULL == ncd) {
            continue;
        }
        found = false;
        if (NULL == cd->codes) {
            if (!ncd->nondefault) {
                /* they registered a default event handler - always matches */
                found = true;
            }
        } else {
            for (n = 0; n < cd->ncodes; n++) {
                if (cd->codes[n] == ncd->status) {
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            continue;
        }
        /* if we were given specific targets, check if we are one */
        if (NULL != ncd->targets) {
            matched = false;
            for (n = 0; n < ncd->ntargets; n++) {
                if (PMIX_CHECK_PROCID(&pmix_globals.myid, &ncd->targets[n])) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                /* do not notify this one */
                continue;
            }
        }
        /* the handler's range must admit the event's source, and the
         * affected proc(s) it asked about must overlap the event's */
        if (!pmix_notify_check_range(&hdlr->rng, &ncd->source) ||
            !pmix_notify_check_affected(hdlr->affected, hdlr->naffected, ncd->affected,
                                        ncd->naffected)) {
            continue;
        }
        /* create the chain, preserving the original source and
         * range of the cached event */
        chain = PMIX_NEW(pmix_event_chain_t);
        chain->status = ncd->status;
        chain->range = ncd->range;
        PMIX_LOAD_PROCID(&chain->source, ncd->source.nspace, ncd->source.rank);
        /* we always leave space for event hdlr name and a callback object */
        chain->nallocated = ncd->ninfo + 2;
        PMIX_INFO_CREATE(chain->info, chain->nallocated);
        if (0 < ncd->ninfo) {
            chain->ninfo = ncd->ninfo;
            /* need to copy the info */
            for (n = 0; n < ncd->ninfo; n++) {
                PMIX_INFO_XFER(&chain->info[n], &ncd->info[n]);
                if (PMIX_CHECK_KEY(&ncd->info[n], PMIX_EVENT_NON_DEFAULT)) {
                    chain->nondefault = true;
                } else if (PMIX_CHECK_KEY(&ncd->info[n], PMIX_EVENT_AFFECTED_PROC) ||
                           PMIX_CHECK_KEY(&ncd->info[n], PMIX_EVENT_AFFECTED_PROCS)) {
                    /* verify the datatype (see pmix_event.h) */
                    if (NULL != chain->affected) {
                        PMIX_PROC_FREE(chain->affected, chain->naffected);
                        chain->affected = NULL;
                        chain->naffected = 0;
                    }
                    if (PMIX_CHECK_KEY(&ncd->info[n], PMIX_EVENT_AFFECTED_PROC) &&
                        PMIX_EVENT_VALUE_IS_PROC(&ncd->info[n].value)) {
                        PMIX_PROC_CREATE(chain->affected, 1);
                        if (NULL == chain->affected) {
                            PMIX_RELEASE(chain);
                            chain = NULL;
                            break;
                        }
                        chain->naffected = 1;
                        memcpy(chain->affected, ncd->info[n].value.data.proc,
                               sizeof(pmix_proc_t));
                    } else if (PMIX_CHECK_KEY(&ncd->info[n], PMIX_EVENT_AFFECTED_PROCS) &&
                               PMIX_EVENT_VALUE_IS_PROC_ARRAY(&ncd->info[n].value)) {
                        if (0 < ncd->info[n].value.data.darray->size) {
                            PMIX_PROC_CREATE(chain->affected,
                                             ncd->info[n].value.data.darray->size);
                            if (NULL == chain->affected) {
                                PMIX_RELEASE(chain);
                                chain = NULL;
                                break;
                            }
                            chain->naffected = ncd->info[n].value.data.darray->size;
                            memcpy(chain->affected, ncd->info[n].value.data.darray->array,
                                   chain->naffected * sizeof(pmix_proc_t));
                        }
                    } else {
                        /* unexpected datatype - skip this event */
                        PMIX_RELEASE(chain);
                        chain = NULL;
                        break;
                    }
                }
            }
            if (NULL == chain) {
                /* we ran out of memory processing this event, or a
                 * directive had an unexpected datatype - skip it and
                 * continue checking the remaining cache */
                continue;
            }
            /* drop any handler name or return object the event itself
             * carries, exactly as live delivery does in
             * pmix_prep_event_chain - the handler is given its own */
            pmix_event_strip_handler_items(chain);
        }
        if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
            /* check this event out of the cache since we
             * are processing it */
            pmix_hotel_checkout(&pmix_globals.notifications, ncd->room);
            /* release the storage */
            PMIX_RELEASE(ncd);
        }

        pmix_invoke_one_event_hdlr(chain, hdlr);
    }
    PMIX_RELEASE(hdlr);
}

void pmix_internal_reg_event_hdlr(int sd, short args, void *cbdata)
{
    pmix_rshift_caddy_t *cd = (pmix_rshift_caddy_t *) cbdata;
    size_t index = 0, n;
    pmix_status_t rc;
    pmix_event_hdlr_t *evhdlr, *ev;
    uint8_t location = PMIX_EVENT_ORDER_NONE;
    char *name = NULL, *locator = NULL;
    bool firstoverall = false, lastoverall = false;
    bool found;
    bool oneshot = false;
    pmix_list_t xfer;
    pmix_info_caddy_t *ixfer;
    void *cbobject = NULL;
    pmix_data_range_t range = PMIX_RANGE_UNDEF;
    pmix_proc_t *parray = NULL;
    size_t nprocs = 0;

    /* need to acquire the object from its originating thread */
    PMIX_ACQUIRE_OBJECT(cd);

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "[%s]: register event_hdlr with %d infos",
                        PMIX_NAME_PRINT(&pmix_globals.myid), (int) cd->ninfo);

    PMIX_CONSTRUCT(&xfer, pmix_list_t);

    /* if directives were included */
    if (NULL != cd->info) {
        for (n = 0; n < cd->ninfo; n++) {
            if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_FIRST)) {
                /* flag if they asked to put this one first overall */
                firstoverall = PMIX_INFO_TRUE(&cd->info[n]);
                location = PMIX_EVENT_ORDER_FIRST_OVERALL;
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_LAST)) {
                /* flag if they asked to put this one last overall */
                lastoverall = PMIX_INFO_TRUE(&cd->info[n]);
                location = PMIX_EVENT_ORDER_LAST_OVERALL;
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_PREPEND)) {
                /* flag if they asked to prepend this handler */
                if (PMIX_INFO_TRUE(&cd->info[n])) {
                    location = PMIX_EVENT_ORDER_PREPEND;
                }
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_APPEND)) {
                /* flag if they asked to append this handler */
                if (PMIX_INFO_TRUE(&cd->info[n])) {
                    location = PMIX_EVENT_ORDER_APPEND;
                }
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_NAME)) {
                name = cd->info[n].value.data.string;
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_RETURN_OBJECT)) {
                cbobject = cd->info[n].value.data.ptr;
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_FIRST_IN_CATEGORY)) {
                if (PMIX_INFO_TRUE(&cd->info[n])) {
                    location = PMIX_EVENT_ORDER_FIRST;
                }
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_LAST_IN_CATEGORY)) {
                if (PMIX_INFO_TRUE(&cd->info[n])) {
                    location = PMIX_EVENT_ORDER_LAST;
                }
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_BEFORE)) {
                location = PMIX_EVENT_ORDER_BEFORE;
                locator = cd->info[n].value.data.string;
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_HDLR_AFTER)) {
                location = PMIX_EVENT_ORDER_AFTER;
                locator = cd->info[n].value.data.string;
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_RANGE)) {
                range = cd->info[n].value.data.range;
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_CUSTOM_RANGE)) {
                /* provides an array of pmix_proc_t identifying the procs
                 * that are to receive this notification, or a single pmix_proc_t  */
                if (PMIX_EVENT_VALUE_IS_PROC_ARRAY(&cd->info[n].value)) {
                    parray = (pmix_proc_t *) cd->info[n].value.data.darray->array;
                    nprocs = cd->info[n].value.data.darray->size;
                } else if (PMIX_EVENT_VALUE_IS_PROC(&cd->info[n].value)) {
                    parray = cd->info[n].value.data.proc;
                    nprocs = 1;
                } else {
                    /* this is an error */
                    rc = PMIX_ERR_BAD_PARAM;
                    goto ack;
                }
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_AFFECTED_PROC)) {
                if (!PMIX_EVENT_VALUE_IS_PROC(&cd->info[n].value)) {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto ack;
                }
                cd->affected = cd->info[n].value.data.proc;
                cd->naffected = 1;
                ixfer = PMIX_NEW(pmix_info_caddy_t);
                ixfer->info = &cd->info[n];
                ixfer->ninfo = 1;
                pmix_list_append(&xfer, &ixfer->super);
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_AFFECTED_PROCS)) {
                if (!PMIX_EVENT_VALUE_IS_PROC_ARRAY(&cd->info[n].value)) {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto ack;
                }
                cd->affected = (pmix_proc_t *) cd->info[n].value.data.darray->array;
                cd->naffected = cd->info[n].value.data.darray->size;
                ixfer = PMIX_NEW(pmix_info_caddy_t);
                ixfer->info = &cd->info[n];
                ixfer->ninfo = 1;
                pmix_list_append(&xfer, &ixfer->super);
            } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_EVENT_ONESHOT)) {
                oneshot = PMIX_INFO_TRUE(&cd->info[n]);
            } else {
                ixfer = PMIX_NEW(pmix_info_caddy_t);
                ixfer->info = &cd->info[n];
                ixfer->ninfo = 1;
                pmix_list_append(&xfer, &ixfer->super);
            }
        }
    }

    /* An internal observer carries no info array - it has no caller to
     * hold one alive across the threadshift - so pick up the two things
     * it would otherwise have expressed as directives. It takes no
     * ordering directives at all, which is why nothing below can route it
     * into the "first"/"last" slots or the placement logic. */
    if (NULL != cd->obsfn) {
        name = cd->name;
        cbobject = cd->cbobject;
    }

    /* check the codes for system events */
    for (n = 0; n < cd->ncodes; n++) {
        if (PMIX_SYSTEM_EVENT(cd->codes[n])) {
            cd->enviro = true;
            break;
        }
    }

    /* if they indicated this is to be the "first" or "last" event, then
     * first check to ensure they didn't already direct some
     * other event into the same cherished position */
    if (firstoverall || lastoverall) {
        if ((firstoverall && NULL != pmix_globals.events.first) ||
            (lastoverall && NULL != pmix_globals.events.last)) {
            /* oops - someone already took that position */
            index = SIZE_MAX;
            rc = PMIX_ERR_EVENT_REGISTRATION;
            goto ack;
        }
        evhdlr = PMIX_NEW(pmix_event_hdlr_t);
        if (NULL == evhdlr) {
            index = SIZE_MAX;
            rc = PMIX_ERR_EVENT_REGISTRATION;
            goto ack;
        }
        if (NULL != name) {
            evhdlr->name = strdup(name);
        }
        evhdlr->oneshot = oneshot;
        evhdlr->precedence = location;
        index = pmix_globals.events.nhdlrs;
        evhdlr->index = index;
        ++pmix_globals.events.nhdlrs;
        evhdlr->rng.range = range;
        if (NULL != parray && 0 < nprocs) {
            evhdlr->rng.nprocs = nprocs;
            PMIX_PROC_CREATE(evhdlr->rng.procs, nprocs);
            if (NULL == evhdlr->rng.procs) {
                index = SIZE_MAX;
                rc = PMIX_ERR_EVENT_REGISTRATION;
                PMIX_RELEASE(evhdlr);
                goto ack;
            }
            memcpy(evhdlr->rng.procs, parray, nprocs * sizeof(pmix_proc_t));
        }
        if (NULL != cd->affected && 0 < cd->naffected) {
            evhdlr->naffected = cd->naffected;
            PMIX_PROC_CREATE(evhdlr->affected, cd->naffected);
            if (NULL == evhdlr->affected) {
                index = SIZE_MAX;
                rc = PMIX_ERR_EVENT_REGISTRATION;
                PMIX_RELEASE(evhdlr);
                goto ack;
            }
            memcpy(evhdlr->affected, cd->affected, cd->naffected * sizeof(pmix_proc_t));
        }
        evhdlr->evhdlr = cd->evhdlr;
        evhdlr->cbobject = cbobject;
        if (NULL != cd->codes) {
            evhdlr->codes = (pmix_status_t *) malloc(cd->ncodes * sizeof(pmix_status_t));
            if (NULL == evhdlr->codes) {
                PMIX_RELEASE(evhdlr);
                index = SIZE_MAX;
                rc = PMIX_ERR_EVENT_REGISTRATION;
                goto ack;
            }
            memcpy(evhdlr->codes, cd->codes, cd->ncodes * sizeof(pmix_status_t));
            evhdlr->ncodes = cd->ncodes;
        }
        if (firstoverall) {
            pmix_globals.events.first = evhdlr;
        } else {
            pmix_globals.events.last = evhdlr;
        }
        cd->index = index;
        cd->list = NULL;
        cd->hdlr = evhdlr;
        cd->firstoverall = firstoverall;
        goto tellserver;
    }

    /* get here if this isn't an overall first or last event - start
     * by creating an event */
    evhdlr = PMIX_NEW(pmix_event_hdlr_t);
    if (NULL == evhdlr) {
        index = SIZE_MAX;
        rc = PMIX_ERR_EVENT_REGISTRATION;
        goto ack;
    }
    if (NULL != name) {
        evhdlr->name = strdup(name);
    }
    index = pmix_globals.events.nhdlrs;
    evhdlr->index = index;
    ++pmix_globals.events.nhdlrs;
    evhdlr->oneshot = oneshot;
    evhdlr->precedence = location;
    if (NULL != locator) {
        evhdlr->locator = strdup(locator);
    }
    evhdlr->rng.range = range;
    if (NULL != parray && 0 < nprocs) {
        evhdlr->rng.nprocs = nprocs;
        PMIX_PROC_CREATE(evhdlr->rng.procs, nprocs);
        if (NULL == evhdlr->rng.procs) {
            index = SIZE_MAX;
            rc = PMIX_ERR_EVENT_REGISTRATION;
            PMIX_RELEASE(evhdlr);
            goto ack;
        }
        memcpy(evhdlr->rng.procs, parray, nprocs * sizeof(pmix_proc_t));
    }
    if (NULL != cd->affected && 0 < cd->naffected) {
        evhdlr->naffected = cd->naffected;
        PMIX_PROC_CREATE(evhdlr->affected, cd->naffected);
        if (NULL == evhdlr->affected) {
            index = SIZE_MAX;
            rc = PMIX_ERR_EVENT_REGISTRATION;
            PMIX_RELEASE(evhdlr);
            goto ack;
        }
        memcpy(evhdlr->affected, cd->affected, cd->naffected * sizeof(pmix_proc_t));
    }
    evhdlr->evhdlr = cd->evhdlr;
    evhdlr->obsfn = cd->obsfn;
    evhdlr->relfn = cd->relfn;
    evhdlr->cbobject = cbobject;
    /* ownership of an observer's object passes to the handler object here,
     * and is discharged by its destructor - on a failed registration just
     * as on deregistration. Clear it from the caddy so the caddy destructor,
     * which covers the paths that die before we reach this point, does not
     * release it a second time. */
    cd->relfn = NULL;
    cd->cbobject = NULL;
    if (NULL != cd->obsfn) {
        /* a library-internal observer - it is not part of the event chain,
         * so it goes on its own list and takes no placement directives.
         * It still needs its codes recorded below, and still has to tell
         * the server it wants them forwarded, exactly like a handler. */
        evhdlr->codes = (pmix_status_t *) malloc(cd->ncodes * sizeof(pmix_status_t));
        if (NULL == evhdlr->codes) {
            PMIX_RELEASE(evhdlr);
            index = SIZE_MAX;
            rc = PMIX_ERR_EVENT_REGISTRATION;
            goto ack;
        }
        memcpy(evhdlr->codes, cd->codes, cd->ncodes * sizeof(pmix_status_t));
        evhdlr->ncodes = cd->ncodes;
        cd->index = index;
        cd->hdlr = evhdlr;
        cd->firstoverall = false;
        cd->list = &pmix_globals.events.observers;
        /* observers run in registration order */
        pmix_list_append(cd->list, &evhdlr->super);
        goto tellserver;
    }
    if (NULL == cd->codes) {
        /* this is a default handler */
        cd->list = &pmix_globals.events.default_events;
    } else {
        evhdlr->codes = (pmix_status_t *) malloc(cd->ncodes * sizeof(pmix_status_t));
        if (NULL == evhdlr->codes) {
            PMIX_RELEASE(evhdlr);
            index = SIZE_MAX;
            rc = PMIX_ERR_EVENT_REGISTRATION;
            goto ack;
        }
        memcpy(evhdlr->codes, cd->codes, cd->ncodes * sizeof(pmix_status_t));
        evhdlr->ncodes = cd->ncodes;
        if (1 == cd->ncodes) {
            cd->list = &pmix_globals.events.single_events;
        } else {
            cd->list = &pmix_globals.events.multi_events;
        }
    }
    /* setup to add the handler */
    cd->index = index;
    cd->hdlr = evhdlr;
    cd->firstoverall = false;

    if (NULL != cd->list) {
        /* now add this event to the appropriate list - if the registration
         * subsequently fails, it will be removed */
        /* if the list is empty, or no location was specified, just put this on it */
        if (0 == pmix_list_get_size(cd->list) || PMIX_EVENT_ORDER_NONE == location) {
            pmix_list_prepend(cd->list, &evhdlr->super);
        } else if (PMIX_EVENT_ORDER_FIRST == location) {
            /* see if the first handler on the list was also declared as "first" */
            ev = (pmix_event_hdlr_t *) pmix_list_get_first(cd->list);
            if (PMIX_EVENT_ORDER_FIRST == ev->precedence) {
                /* this is an error */
                --pmix_globals.events.nhdlrs;
                rc = PMIX_ERR_EVENT_REGISTRATION;
                index = SIZE_MAX;
                PMIX_RELEASE(evhdlr);
                goto ack;
            }
            /* prepend it to the list */
            pmix_list_prepend(cd->list, &evhdlr->super);
        } else if (PMIX_EVENT_ORDER_LAST == location) {
            /* see if the last handler on the list was also declared as "last" */
            ev = (pmix_event_hdlr_t *) pmix_list_get_last(cd->list);
            if (PMIX_EVENT_ORDER_LAST == ev->precedence) {
                /* this is an error */
                --pmix_globals.events.nhdlrs;
                rc = PMIX_ERR_EVENT_REGISTRATION;
                index = SIZE_MAX;
                PMIX_RELEASE(evhdlr);
                goto ack;
            }
            /* append it to the list */
            pmix_list_append(cd->list, &evhdlr->super);
        } else if (PMIX_EVENT_ORDER_PREPEND == location) {
            /* we know the list isn't empty - check the first element to see if
             * it is designated to be "first". If so, then we need to put this
             * right after it */
            ev = (pmix_event_hdlr_t *) pmix_list_get_first(cd->list);
            if (PMIX_EVENT_ORDER_FIRST == ev->precedence) {
                ev = (pmix_event_hdlr_t *) pmix_list_get_next(&ev->super);
                if (NULL != ev) {
                    pmix_list_insert_pos(cd->list, &ev->super, &evhdlr->super);
                } else {
                    /* we are at the end of the list */
                    pmix_list_append(cd->list, &evhdlr->super);
                }
            } else {
                pmix_list_prepend(cd->list, &evhdlr->super);
            }
        } else if (PMIX_EVENT_ORDER_APPEND == location) {
            /* we know the list isn't empty - check the last element to see if
             * it is designated to be "last". If so, then we need to put this
             * right before it */
            ev = (pmix_event_hdlr_t *) pmix_list_get_last(cd->list);
            if (PMIX_EVENT_ORDER_LAST == ev->precedence) {
                pmix_list_insert_pos(cd->list, &ev->super, &evhdlr->super);
            } else {
                pmix_list_append(cd->list, &evhdlr->super);
            }
        } else if (NULL != locator) {
            /* find the named event */
            found = false;
            PMIX_LIST_FOREACH (ev, cd->list, pmix_event_hdlr_t) {
                if (NULL == ev->name) {
                    continue;
                }
                if (0 == strcmp(ev->name, locator)) {
                    if (PMIX_EVENT_ORDER_BEFORE == location) {
                        /* put it before this handler */
                        pmix_list_insert_pos(cd->list, &ev->super, &evhdlr->super);
                    } else {
                        /* put it after this handler */
                        ev = (pmix_event_hdlr_t *) pmix_list_get_next(&ev->super);
                        if (NULL != ev) {
                            pmix_list_insert_pos(cd->list, &ev->super, &evhdlr->super);
                        } else {
                            /* we are at the end of the list */
                            pmix_list_append(cd->list, &evhdlr->super);
                        }
                    }
                    found = true;
                    break;
                }
            }
            /* if the handler wasn't found, then it is still possible that the
             * named handler is either FIRST_OVERALL or LAST_OVERALL. Check
             * those two possibilities */
            if (!found) {
                if (NULL != pmix_globals.events.first
                    && NULL != pmix_globals.events.first->name
                    && 0 == strcmp(pmix_globals.events.first->name, locator)) {
                    /* if they asked to go AFTER this event, then we can oblige */
                    if (PMIX_EVENT_ORDER_AFTER == location) {
                        /* put this first on the list */
                        pmix_list_prepend(cd->list, &evhdlr->super);
                        found = true;
                    }
                    /* only other options would be BEFORE, and that isn't allowed */
                } else if (NULL != pmix_globals.events.last
                           && NULL != pmix_globals.events.last->name
                           && 0 == strcmp(pmix_globals.events.last->name, locator)) {
                    /* if they asked to go BEFORE this event, then we can oblige */
                    if (PMIX_EVENT_ORDER_BEFORE == location) {
                        /* put this at the end of the list */
                        pmix_list_append(cd->list, &evhdlr->super);
                        found = true;
                    }
                    /* only other options would be AFTER, and that isn't allowed */
                }
            }
            /* if the handler wasn't found, then we return an error. At some
             * future time, we may change this behavior and cache this handler
             * until the reference one has been registered. However, this could
             * turn out to be a laborious search procedure as the reference
             * event handler may in turn be dependent on another handler, etc. */
            if (!found) {
                /* this is an error */
                --pmix_globals.events.nhdlrs;
                rc = PMIX_ERR_EVENT_REGISTRATION;
                index = SIZE_MAX;
                PMIX_RELEASE(evhdlr);
                goto ack;
            }
        }
    }

tellserver:
    /* tell the server about it, if necessary - any actions
     * will be deferred until after this event completes */
    if (PMIX_RANGE_PROC_LOCAL == range) {
        rc = PMIX_SUCCESS;
    } else {
        rc = _add_hdlr(cd, &xfer);
    }
    if (PMIX_SUCCESS != rc && PMIX_ERR_WOULD_BLOCK != rc) {
        /* unable to register */
        --pmix_globals.events.nhdlrs;
        rc = PMIX_ERR_EVENT_REGISTRATION;
        index = SIZE_MAX;
        if (firstoverall) {
            pmix_event_hdlr_unlink(NULL, evhdlr);
            pmix_globals.events.first = NULL;
        } else if (lastoverall) {
            pmix_event_hdlr_unlink(NULL, evhdlr);
            pmix_globals.events.last = NULL;
        } else if (NULL != cd->list) {
            pmix_event_hdlr_unlink(cd->list, evhdlr);
        }
        PMIX_RELEASE(evhdlr);
    }
    if (PMIX_ERR_WOULD_BLOCK == rc) {
        /* the callback will provide our response */
        PMIX_LIST_DESTRUCT(&xfer);
        PMIX_RELEASE(cd);
        return;
    }

ack:
    PMIX_LIST_DESTRUCT(&xfer);
    if (PMIX_SUCCESS == rc) {
        /* check if any matching notifications have been locally cached */
        check_cached_events(cd);
    } else {
        /* the handler, if one was made, has been released */
        index = SIZE_MAX;
        cd->hdlr = NULL;
    }
    if (NULL != cd->codes) {
        free(cd->codes);
        cd->codes = NULL;
    }

    /* acknowledge the registration so the caller can release
     * their data AND record the event handler index */
    if (NULL != cd->evregcbfn) {
        cd->evregcbfn(rc, index, cd->cbdata);
        PMIX_RELEASE(cd);
    }
}

static void mycbfn(pmix_status_t status, size_t refid, void *cbdata)
{
    pmix_rshift_caddy_t *cd = (pmix_rshift_caddy_t *) cbdata;

    PMIX_ACQUIRE_OBJECT(cd);
    if (PMIX_SUCCESS == status) {
        cd->status = refid;
    } else {
        cd->status = status;
    }
    PMIX_WAKEUP_THREAD(&cd->lock);
}

PMIX_EXPORT pmix_status_t PMIx_Register_event_handler(pmix_status_t codes[], size_t ncodes,
                                                      pmix_info_t info[], size_t ninfo,
                                                      pmix_notification_fn_t event_hdlr,
                                                      pmix_hdlr_reg_cbfunc_t cbfunc, void *cbdata)
{
    pmix_rshift_caddy_t *cd;
    pmix_status_t rc = PMIX_SUCCESS;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* a NULL cbfunc asks for the blocking form, and what would release
     * it runs on the progress thread. With a callback this entry point
     * is meant to be driven from a handler and is unaffected */
    if (NULL == cbfunc && pmix_progress_thread_check_blocking("PMIx_Register_event_handler")) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* need to thread shift this request so we can access
     * our global data to register this *local* event handler */
    cd = PMIX_NEW(pmix_rshift_caddy_t);
    /* we have to save the codes as we will check them against existing
     * registrations AFTER we have executed the callback which allows
     * the caller to release their storage */
    if (0 < ncodes) {
        cd->codes = (pmix_status_t *) malloc(ncodes * sizeof(pmix_status_t));
        if (NULL == cd->codes) {
            /* immediately return error */
            PMIX_RELEASE(cd);
            return PMIX_ERR_NOMEM;
        }
        memcpy(cd->codes, codes, ncodes * sizeof(pmix_status_t));
    }
    cd->ncodes = ncodes;
    cd->info = info;
    cd->ninfo = ninfo;
    cd->evhdlr = event_hdlr;

    if (NULL != cbfunc) {
        pmix_output_verbose(2, pmix_client_globals.event_output,
                            "pmix_register_event_hdlr shifting to progress thread");

        cd->evregcbfn = cbfunc;
        cd->cbdata = cbdata;
        PMIX_THREADSHIFT(cd, pmix_internal_reg_event_hdlr);
    } else {
        cd->evregcbfn = mycbfn;
        cd->cbdata = cd;
        PMIX_RETAIN(cd); // so reg_event_hdlr doesn't wind up releasing it
        PMIX_THREADSHIFT(cd, pmix_internal_reg_event_hdlr);
        PMIX_WAIT_THREAD(&cd->lock);
        rc = cd->status;
        PMIX_RELEASE(cd);
    }
    return rc;
}

/* Used when an observer registration is made without a completion
 * callback - pmix_internal_reg_event_hdlr only releases the caddy from
 * inside the callback branch, so there always has to be one. */
static void obs_regcb(pmix_status_t status, size_t refid, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, refid, cbdata);
}

pmix_status_t pmix_event_register_observer(const char *name,
                                           const pmix_status_t codes[], size_t ncodes,
                                           pmix_event_observer_fn_t obsfn,
                                           void *cbobject,
                                           pmix_release_cbfunc_t relfn,
                                           pmix_hdlr_reg_cbfunc_t cbfunc, void *cbdata)
{
    pmix_rshift_caddy_t *cd;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* an observer must name the codes it wants - there is no default
     * observer, and a NULL codes array is how a default handler is spelled */
    if (NULL == obsfn || NULL == codes || 0 == ncodes) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* thread shift so we can touch the registration lists */
    cd = PMIX_NEW(pmix_rshift_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->codes = (pmix_status_t *) malloc(ncodes * sizeof(pmix_status_t));
    if (NULL == cd->codes) {
        PMIX_RELEASE(cd);
        return PMIX_ERR_NOMEM;
    }
    memcpy(cd->codes, codes, ncodes * sizeof(pmix_status_t));
    cd->ncodes = ncodes;
    cd->obsfn = obsfn;
    cd->cbobject = cbobject;
    /* from here on the registration owns cbobject: every path out of
     * pmix_internal_reg_event_hdlr discharges relfn exactly once, so the
     * caller must not release it after a successful return */
    cd->relfn = relfn;
    if (NULL != name) {
        cd->name = strdup(name);
    }
    cd->evregcbfn = (NULL == cbfunc) ? obs_regcb : cbfunc;
    cd->cbdata = cbdata;

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "pmix_event_register_observer shifting to progress thread");
    PMIX_THREADSHIFT(cd, pmix_internal_reg_event_hdlr);

    return PMIX_SUCCESS;
}

/* If we are a server that asked its host to forward the environmental
 * codes this handler wanted, then release that interest - the host will
 * be told to stop forwarding any code that no longer has a registrant,
 * be that one of our local clients or ourselves. */
static void release_enviro_codes(pmix_event_hdlr_t *ev)
{
    if (NULL == ev->codes) {
        /* a default handler - nothing was ever registered with the host */
        return;
    }
    if (PMIX_RANGE_PROC_LOCAL == ev->rng.range) {
        /* this registration never left the process, so it never
         * recorded an interest for us to give back */
        return;
    }
    if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) ||
        PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        return;
    }
    if (NULL == pmix_host_server.register_events) {
        /* we could not have registered these with the host */
        return;
    }
    pmix_server_deactivate_events(ev->codes, ev->ncodes);
}

void pmix_event_hdlr_unlink(pmix_list_t *list, pmix_event_hdlr_t *hdlr)
{
    pmix_list_item_t *nxt;

    if (NULL != list) {
        nxt = pmix_list_get_next(&hdlr->super);
        if (pmix_list_get_end(list) != nxt) {
            PMIX_RETAIN(nxt);
            hdlr->successor = (pmix_event_hdlr_t *) nxt;
        }
        pmix_list_remove_item(list, &hdlr->super);
    }
    hdlr->removed = true;
}

/* Give back this handler's share of each of its codes in the actives
 * list. A code whose last local registration this was is removed from the
 * list and, if msg is given, packed into it for the server. Every code is
 * accounted for even if a pack fails; the first failure is returned. */
static pmix_status_t release_active_codes(pmix_event_hdlr_t *ev, pmix_buffer_t *msg)
{
    pmix_status_t rc, ret = PMIX_SUCCESS;
    size_t n;
    pmix_active_code_t *active;

    for (n = 0; n < ev->ncodes; n++) {
        /* see if this is the last registration we have for this code */
        PMIX_LIST_FOREACH (active, &pmix_globals.events.actives, pmix_active_code_t) {
            if (active->code == ev->codes[n]) {
                --active->nregs;
                if (0 == active->nregs) {
                    pmix_list_remove_item(&pmix_globals.events.actives, &active->super);
                    if (NULL != msg && PMIX_SUCCESS == ret) {
                        /* tell the server to dereg this code */
                        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg,
                                         &active->code, 1, PMIX_STATUS);
                        if (PMIX_SUCCESS != rc) {
                            ret = rc;
                        }
                    }
                    PMIX_RELEASE(active);
                }
                break;
            }
        }
    }
    return ret;
}

/* Is any default handler left other than ev, which is going? One is in
 * the list, or was registered to run first or last of all */
static bool default_remains(const pmix_event_hdlr_t *ev)
{
    const pmix_event_hdlr_t *first = pmix_globals.events.first;
    const pmix_event_hdlr_t *last = pmix_globals.events.last;

    return (0 < pmix_list_get_size(&pmix_globals.events.default_events) ||
            (NULL != first && ev != first && NULL == first->codes) ||
            (NULL != last && ev != last && NULL == last->codes));
}

/* Give back a default handler's share of the default entry in the actives
 * list. While another default handler remains, so does the entry. With
 * the last one the entry goes - so that the next default handler is
 * registered with the server - and, if msg is given, the default-handler
 * wildcard is packed into it so the server drops our registration. The
 * list no longer holds ev; it may still be the first or last overall */
static pmix_status_t release_default(const pmix_event_hdlr_t *ev, pmix_buffer_t *msg)
{
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_status_t wildcard = PMIX_MAX_ERR_CONSTANT;
    pmix_active_code_t *active, *next;
    bool remains = default_remains(ev);

    PMIX_LIST_FOREACH_SAFE (active, next, &pmix_globals.events.actives, pmix_active_code_t) {
        if (PMIX_MAX_ERR_CONSTANT != active->code) {
            continue;
        }
        if (!remains) {
            pmix_list_remove_item(&pmix_globals.events.actives, &active->super);
            PMIX_RELEASE(active);
        } else if (1 < active->nregs) {
            --active->nregs;
            break;
        }
    }
    if (NULL != msg && !remains) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &wildcard, 1, PMIX_STATUS);
    }
    return rc;
}

/* Remove the handler with the given reference. The removal is always
 * completed - the handler is taken off its list or slot, its codes are
 * given back, and the list's reference on it is released - and the
 * returned status says only whether everything that should have been
 * packed into msg was. */
pmix_status_t pmix_deregister_event_hdlr(size_t event_hdlr_ref,
                                         pmix_buffer_t *msg)
{
    pmix_status_t rc;
    pmix_event_hdlr_t *evhdlr, *ev;

    /* check the first and last locations */
    if ((NULL != pmix_globals.events.first && pmix_globals.events.first->index == event_hdlr_ref) ||
        (NULL != pmix_globals.events.last && pmix_globals.events.last->index == event_hdlr_ref)) {
        /* found it */
        if (NULL != pmix_globals.events.first &&
            pmix_globals.events.first->index == event_hdlr_ref) {
            ev = pmix_globals.events.first;
        } else {
            ev = pmix_globals.events.last;
        }
        if (NULL == ev->codes) {
            /* a default handler - see if any other default handlers remain */
            rc = release_default(ev, msg);
        } else {
            rc = release_active_codes(ev, msg);
        }
        pmix_event_hdlr_unlink(NULL, ev);
        if (ev == pmix_globals.events.first) {
            pmix_globals.events.first = NULL;
        } else {
            pmix_globals.events.last = NULL;
        }
        release_enviro_codes(ev);
        PMIX_RELEASE(ev);
        return rc;
    }

    /* the registration can be in any of three places, so check each of them */
    PMIX_LIST_FOREACH (evhdlr, &pmix_globals.events.default_events, pmix_event_hdlr_t) {
        if (evhdlr->index == event_hdlr_ref) {
            /* found it */
            pmix_event_hdlr_unlink(&pmix_globals.events.default_events, evhdlr);
            rc = release_default(evhdlr, msg);
            PMIX_RELEASE(evhdlr);
            return rc;
        }
    }
    PMIX_LIST_FOREACH (evhdlr, &pmix_globals.events.single_events, pmix_event_hdlr_t) {
        if (evhdlr->index == event_hdlr_ref) {
            /* found it */
            pmix_event_hdlr_unlink(&pmix_globals.events.single_events, evhdlr);
            rc = release_active_codes(evhdlr, msg);
            release_enviro_codes(evhdlr);
            PMIX_RELEASE(evhdlr);
            return rc;
        }
    }
    PMIX_LIST_FOREACH (evhdlr, &pmix_globals.events.multi_events, pmix_event_hdlr_t) {
        if (evhdlr->index == event_hdlr_ref) {
            /* found it */
            pmix_event_hdlr_unlink(&pmix_globals.events.multi_events, evhdlr);
            rc = release_active_codes(evhdlr, msg);
            release_enviro_codes(evhdlr);
            PMIX_RELEASE(evhdlr);
            return rc;
        }
    }
    /* finally, the library's own observers - they are not on the chain, but
     * they hold the same per-code interest with the server that a handler
     * does, so they have to give it back the same way */
    PMIX_LIST_FOREACH (evhdlr, &pmix_globals.events.observers, pmix_event_hdlr_t) {
        if (evhdlr->index == event_hdlr_ref) {
            /* found it */
            pmix_list_remove_item(&pmix_globals.events.observers, &evhdlr->super);
            evhdlr->removed = true;
            rc = release_active_codes(evhdlr, msg);
            release_enviro_codes(evhdlr);
            PMIX_RELEASE(evhdlr);
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_deregister_event_hdlr_and_tell(size_t event_hdlr_ref)
{
    pmix_buffer_t *msg = NULL;
    pmix_cmd_t cmd = PMIX_DEREGEVENTS_CMD;
    pmix_status_t rc = PMIX_SUCCESS, rc2;
    size_t bare = 0;

    /* if I am not the server, and I am connected, then I need
     * to notify the server to remove my registration */
    if ((!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) || PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer))
        && pmix_atomic_check_bool(&pmix_globals.connected)) {
        msg = PMIX_NEW(pmix_buffer_t);
        if (NULL == msg) {
            rc = PMIX_ERR_NOMEM;
        } else {
            PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
            if (PMIX_SUCCESS != rc) {
                PMIX_RELEASE(msg);
            } else {
                bare = msg->bytes_used;
            }
        }
    }
    /* the handler is removed whatever this returns; a failure means only
     * that msg does not carry every code the server should drop */
    rc2 = pmix_deregister_event_hdlr(event_hdlr_ref, msg);
    if (PMIX_SUCCESS != rc2) {
        PMIX_ERROR_LOG(rc2);
    }

    if (NULL != msg) {
        if (msg->bytes_used == bare) {
            /* no code was dropped - the server has nothing to remove */
            PMIX_RELEASE(msg);
        } else {
            /* threadshift to send to the server */
            PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, NULL, NULL);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(msg);
            }
        }
    }
    return rc;
}

void pmix_internal_dereg_event_hdlr(int sd, short args, void *cbdata)
{
    pmix_shift_caddy_t *cd = (pmix_shift_caddy_t *) cbdata;
    pmix_status_t rc;

    /* need to acquire the object from its originating thread */
    PMIX_ACQUIRE_OBJECT(cd);

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    rc = pmix_deregister_event_hdlr_and_tell(cd->ref);

    /* must release the caller */
    if (NULL != cd->cbfunc.opcbfn) {
        cd->cbfunc.opcbfn(rc, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_event_deregister_observer(size_t obsid,
                                             pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_shift_caddy_t *cd;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* always non-blocking: the usual caller is an observer removing itself,
     * which is already running on the progress thread */
    cd = PMIX_NEW(pmix_shift_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbfunc.opcbfn = cbfunc;
    cd->cbdata = cbdata;
    cd->ref = obsid;

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "pmix_event_deregister_observer shifting to progress thread");
    PMIX_THREADSHIFT(cd, pmix_internal_dereg_event_hdlr);

    return PMIX_SUCCESS;
}

static void myopcb(pmix_status_t status, void *cbdata)
{
    pmix_shift_caddy_t *cd = (pmix_shift_caddy_t *) cbdata;

    PMIX_ACQUIRE_OBJECT(cd);
    cd->status = status;
    PMIX_WAKEUP_THREAD(&cd->lock);
}

PMIX_EXPORT pmix_status_t PMIx_Deregister_event_handler(size_t event_hdlr_ref,
                                                        pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_shift_caddy_t *cd;
    pmix_status_t rc = PMIX_SUCCESS;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* a NULL cbfunc asks for the blocking form, and what would release
     * it runs on the progress thread. With a callback this entry point
     * is meant to be driven from a handler and is unaffected */
    if (NULL == cbfunc && pmix_progress_thread_check_blocking("PMIx_Deregister_event_handler")) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* need to thread shift this request */
    cd = PMIX_NEW(pmix_shift_caddy_t);
    if (NULL == cbfunc) {
        cd->cbfunc.opcbfn = myopcb;
        PMIX_RETAIN(cd);
        cd->cbdata = cd;
    } else {
        cd->cbfunc.opcbfn = cbfunc;
        cd->cbdata = cbdata;
    }
    cd->ref = event_hdlr_ref;

    pmix_output_verbose(2, pmix_client_globals.event_output,
                        "pmix_deregister_event_hdlr shifting to progress thread");
    PMIX_THREADSHIFT(cd, pmix_internal_dereg_event_hdlr);

    if (NULL == cbfunc) {
        PMIX_WAIT_THREAD(&cd->lock);
        rc = cd->status;
        PMIX_RELEASE(cd);
    }
    return rc;
}
