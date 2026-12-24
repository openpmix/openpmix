/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2024      Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS). All Rights Reserved.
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
#include "src/mca/gds/base/base.h"
#include "src/mca/gds/gds.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_fnv.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"

#include "pmix_server_ops.h"

extern pmix_server_module_t pmix_host_server;

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_status_t status;
    const char *data;
    size_t ndata;
    pmix_dmdx_local_t *lcd;
    pmix_release_cbfunc_t relcbfunc;
    void *cbdata;
} pmix_dmdx_reply_caddy_t;
static void dcd_con(pmix_dmdx_reply_caddy_t *p)
{
    /* PMIX_THREADSHIFT does assign the event before it is used, and
     * dmdx_cbfunc does fill in data on every path - but every sibling
     * caddy constructor in this tree initializes both, and a second
     * producer added later would not know it had to. Note the status:
     * PMIX_NEW zeroes the object, and zero is PMIX_SUCCESS, so the one
     * field here that must not inherit its value is this one. */
    memset(&p->ev, 0, sizeof(pmix_event_t));
    p->status = PMIX_ERROR;
    p->data = NULL;
    p->ndata = 0;
    p->lcd = NULL;
    p->relcbfunc = NULL;
    p->cbdata = NULL;
}
PMIX_CLASS_INSTANCE(pmix_dmdx_reply_caddy_t, pmix_object_t, dcd_con, NULL);

static void dmdx_cbfunc(pmix_status_t status, const char *data, size_t ndata, void *cbdata,
                        pmix_release_cbfunc_t relfn, void *relcbdata);
static pmix_status_t _satisfy_request(pmix_namespace_t *nptr, pmix_rank_t rank, char *key,
                                      pmix_server_caddy_t *cd, bool diffnspace, pmix_scope_t scope,
                                      pmix_modex_cbfunc_t cbfunc, void *cbdata);
static pmix_status_t create_local_tracker(char nspace[], pmix_rank_t rank, char *key,
                                          pmix_peer_t *peer,
                                          pmix_info_t info[], size_t ninfo,
                                          pmix_modex_cbfunc_t cbfunc, void *cbdata,
                                          pmix_dmdx_local_t **lcd, pmix_dmdx_request_t **rq);
static pmix_status_t get_job_data(pmix_namespace_t *nptr, pmix_server_caddy_t *cd,
                                  char *key, bool may_skip, pmix_buffer_t *pbkt);
static void get_timeout(int sd, short args, void *cbdata);
static bool list_has_key(pmix_list_t *kvs, const char *key);
static bool have_posted(pmix_namespace_t *nptr, pmix_rank_t rank, pmix_list_t *kvs);

/* The release function we hand to the reply path along with a payload we
 * unloaded from a buffer: the reply copies the bytes, then calls this to
 * give the unload allocation back. */
static void relfn(void *cbdata)
{
    char *data = (char *) cbdata;
    if (NULL != data) {
        free(data);
    }
}

/* The first tracker for a target, or NULL. The others follow from "next" */
static pmix_dmdx_local_t *first_tracker(const char *nspace, pmix_rank_t rank)
{
    pmix_proc_t key;
    void *first = NULL;

    if (0 == pmix_list_get_size(&pmix_server_globals.local_reqs)) {
        return NULL;
    }
    /* every byte of the key counts */
    memset(&key, 0, sizeof(key));
    PMIX_LOAD_PROCID(&key, nspace, rank);
    if (PMIX_SUCCESS != pmix_hash_table_get_value_ptr(&pmix_server_globals.local_index, &key,
                                                      sizeof(key), &first)) {
        return NULL;
    }
    return (pmix_dmdx_local_t *) first;
}

static pmix_status_t set_first_tracker(const pmix_proc_t *target, pmix_dmdx_local_t *lcd)
{
    pmix_hash_table_t *index = &pmix_server_globals.local_index;
    pmix_proc_t key;

    memset(&key, 0, sizeof(key));
    PMIX_LOAD_PROCID(&key, target->nspace, target->rank);
    if (NULL == lcd) {
        return pmix_hash_table_remove_value_ptr(index, &key, sizeof(key));
    }
    if (0 == index->ht_capacity && PMIX_SUCCESS != pmix_hash_table_init(index, 64)) {
        return PMIX_ERR_NOMEM;
    }
    return pmix_hash_table_set_value_ptr(index, &key, sizeof(key), lcd);
}

/* Put a new tracker on the pending list, and in its index */
static pmix_status_t track_get(pmix_dmdx_local_t *lcd)
{
    lcd->next = first_tracker(lcd->proc.nspace, lcd->proc.rank);
    if (PMIX_SUCCESS != set_first_tracker(&lcd->proc, lcd)) {
        /* it may be in there even so, if what failed was making room for more */
        (void) set_first_tracker(&lcd->proc, lcd->next);
        lcd->next = NULL;
        return PMIX_ERR_NOMEM;
    }
    pmix_list_append(&pmix_server_globals.local_reqs, &lcd->super);
    lcd->tracked = true;
    return PMIX_SUCCESS;
}

/* Take a tracker off the pending list, and drop the list's reference. A
 * tracker handed to the host for a direct modex carries a reference of its
 * own, so it outlives this - but one that is not "tracked" must not be
 * resolved or removed again. */
static void untrack_get(pmix_dmdx_local_t *lcd)
{
    pmix_dmdx_local_t *cd = first_tracker(lcd->proc.nspace, lcd->proc.rank);

    if (cd == lcd) {
        /* the key is there, so this makes no room and cannot fail */
        (void) set_first_tracker(&lcd->proc, lcd->next);
    } else {
        while (NULL != cd && lcd != cd->next) {
            cd = cd->next;
        }
        if (NULL != cd) {
            cd->next = lcd->next;
        }
    }
    lcd->next = NULL;
    lcd->tracked = false;
    pmix_list_remove_item(&pmix_server_globals.local_reqs, &lcd->super);
    PMIX_RELEASE(lcd);
}

/* Discard a local dmodex tracker that we created for a request we then
 * failed to launch. Each parked requester on loc_reqs holds its own
 * reference on the tracker, so simply releasing the tracker's creation
 * reference leaves it (and every request on it) alive but unreachable -
 * off the local_reqs list, so no later resolve can ever drain or free it,
 * and with each request still holding the server caddy pointer that the
 * switchyard is about to free. Drain the requests first. We do not invoke
 * their callbacks: the only requester on a freshly created tracker is the
 * caller whose error return makes the switchyard answer it. */
static void discard_local_tracker(pmix_dmdx_local_t *lcd)
{
    pmix_dmdx_request_t *req;

    while (NULL != (req = (pmix_dmdx_request_t *) pmix_list_remove_first(&lcd->loc_reqs))) {
        PMIX_RELEASE(req);
    }
    untrack_get(lcd);
}

/* The last requester on this tracker is gone: its time ran out, or it
 * disconnected. If the host has yet to answer, keep the tracker on the list,
 * so that asking again does not ask the host again, and keep it counted for
 * that process */
static void keep_for_host(pmix_dmdx_local_t *lcd, pmix_rank_info_t *info)
{
    if (lcd->requested && NULL == lcd->holder && 0 == pmix_list_get_size(&lcd->loc_reqs)) {
        PMIX_RETAIN(info);
        lcd->holder = info;
        ++info->ngets;
        info->nbytes += lcd->nbytes;
    }
}

/* take a tracker that was kept for the host off the count of that process */
static void clear_holder(pmix_dmdx_local_t *lcd)
{
    if (NULL != lcd->holder) {
        --lcd->holder->ngets;
        lcd->holder->nbytes -= lcd->nbytes;
        PMIX_RELEASE(lcd->holder);
        lcd->holder = NULL;
    }
}

/* Retire a local dmodex tracker whose target is never going to answer -
 * the proc it names has departed - telling every parked requester so, and
 * then discarding the tracker. This is the variant callers outside this
 * file need: unlike discard_local_tracker above, the parked requesters
 * here are OTHER local procs that nobody else is going to answer, so
 * dropping the tracker without invoking their callbacks hangs each of
 * them and strands the server caddy each one holds. */
void pmix_server_fail_local_reqs(pmix_dmdx_local_t *lcd, pmix_status_t status)
{
    pmix_dmdx_request_t *req;

    while (NULL != (req = (pmix_dmdx_request_t *) pmix_list_remove_first(&lcd->loc_reqs))) {
        if (NULL != req->cbfunc) {
            req->cbfunc(status, NULL, 0, req->cbdata, NULL, NULL);
        }
        PMIX_RELEASE(req);
    }
    /* the host may hold on to it a while longer */
    clear_holder(lcd);
    untrack_get(lcd);
}

/* Take a tracker off the list if nobody waits on it and it is not kept for
 * the host */
static void drop_if_idle(pmix_dmdx_local_t *lcd)
{
    if (0 == pmix_list_get_size(&lcd->loc_reqs) && NULL == lcd->holder) {
        untrack_get(lcd);
    }
}

void pmix_server_drop_gets(pmix_peer_t *peer, const pmix_proc_t *proc, pmix_status_t status)
{
    pmix_dmdx_local_t *lcd, *lnext;
    pmix_dmdx_request_t *req, *rnext;
    bool left;

    PMIX_LIST_FOREACH_SAFE (lcd, lnext, &pmix_server_globals.local_reqs, pmix_dmdx_local_t) {
        left = false;
        PMIX_LIST_FOREACH_SAFE (req, rnext, &lcd->loc_reqs, pmix_dmdx_request_t) {
            if ((NULL == peer || req->peer != peer) &&
                (NULL == proc || !PMIX_CHECK_NAMES(proc, &req->peer->info->pname))) {
                continue;
            }
            /* the answer goes nowhere if the connection is closed, but the
             * callback is also what releases the caddy it is for */
            if (NULL != req->cbfunc) {
                req->cbfunc(status, NULL, 0, req->cbdata, NULL, NULL);
            }
            pmix_list_remove_item(&lcd->loc_reqs, &req->super);
            PMIX_RELEASE(req);
            left = true;
        }
        if (NULL == proc) {
            /* it disconnected, and may be back: as if its time ran out */
            if (left) {
                keep_for_host(lcd, peer->info);
            }
        } else if (NULL != lcd->holder && PMIX_CHECK_NAMES(proc, &lcd->holder->pname)) {
            /* the host deregistered it */
            clear_holder(lcd);
        }
        drop_if_idle(lcd);
    }
}

static pmix_status_t defer_response(char *nspace, pmix_rank_t rank, char *key,
                                    pmix_server_caddy_t *cd, bool localonly,
                                    pmix_modex_cbfunc_t cbfunc, void *cbdata,
                                    struct timeval *tv, pmix_dmdx_local_t **locald)
{
    pmix_status_t rc;
    pmix_dmdx_request_t *req;
    pmix_dmdx_local_t *lcd;

    *locald = NULL;

    if (localonly) {
        /* the client asked that we not wait, so return now */
        pmix_output_verbose(2, pmix_server_globals.get_output,
                            "%s:%d CLIENT REQUESTED IMMEDIATE",
                            pmix_globals.myid.nspace, pmix_globals.myid.rank);
        return PMIX_ERR_NOT_AVAILABLE;
    }
    /* we cannot do anything further, so just track this request
     * for now */
    rc = create_local_tracker(nspace, rank, key, cd->peer, cd->info, cd->ninfo, cbfunc, cbdata,
                              &lcd, &req);
    if (PMIX_ERR_NOMEM == rc || NULL == lcd) {
        return rc;
    }
    pmix_output_verbose(2, pmix_server_globals.get_output,
                        "%s:%d TRACKER CREATED - WAITING TIMEOUT %d",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank,
                       (NULL == tv) ? -1 : (int)tv->tv_sec);
     /* if they specified a timeout, set it up now */
    if (NULL != tv && 0 < tv->tv_sec) {
        pmix_event_evtimer_set(pmix_globals.evbase, &req->ev, get_timeout, req);
        pmix_event_evtimer_add(&req->ev, tv);
        req->event_active = true;
    }
    /* hand the tracker back, along with the status that says whether we
     * created it (PMIX_ERR_NOT_FOUND) or joined one already waiting on
     * this same target (PMIX_SUCCESS) */
    *locald = lcd;
    return rc;
}

pmix_status_t pmix_server_get(pmix_buffer_t *buf, pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    pmix_server_caddy_t *cd = (pmix_server_caddy_t *) cbdata;
    int32_t cnt;
    pmix_status_t rc;
    pmix_rank_t rank;
    char *cptr, *key = NULL;
    char nspace[PMIX_MAX_NSLEN + 1];
    pmix_namespace_t *ns, *nptr;
    pmix_dmdx_local_t *lcd;
    bool local = false;
    bool localonly = false;
    bool diffnspace = false;
    bool refresh_cache = false;
    bool scope_given = false;
    bool found = false;
    bool jobhash_seen = false;
    uint32_t tmo, sid;
    struct timeval tv = {0, 0};
    pmix_buffer_t pbkt;
    pmix_cb_t cb;
    pmix_kval_t *kval;
    pmix_byte_object_t bo;
    pmix_proc_t proc;
    char *data;
    size_t sz, n, m;
    pmix_info_t *info;
    pmix_scope_t scope = PMIX_SCOPE_UNDEF;
    pmix_rank_info_t *iptr;
    pmix_group_t *grp;

    pmix_output_verbose(2, pmix_server_globals.get_output,
                        "%s recvd GET",
                        PMIX_NAME_PRINT(&pmix_globals.myid));

    /* setup */
    PMIX_LOAD_NSPACE(nspace, NULL);

    /* retrieve the nspace and rank of the requested proc */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &cptr, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    PMIX_LOAD_NSPACE(nspace, cptr);
    free(cptr);
    /* An empty namespace is not a harmless nuisance here. PMIX_CHECK_NSPACE
     * short-circuits to "true" for an invalid name, and both the tracker
     * lookup in create_local_tracker and the sweep in pmix_pending_resolve
     * compare with it - so a request naming one joins whatever direct-modex
     * tracker happens to carry the same rank, and, worse, every later
     * request for that rank in a real namespace then joins the bogus
     * tracker in turn and is answered from the wrong proc. Reject it here
     * rather than letting it into the pending lists. */
    if (PMIX_UNLIKELY(PMIx_Nspace_invalid(nspace))) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &rank, &cnt, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* A proc named by its group ID and group rank - see
     * pmix_server_grpmbr.c. Only a member may name one that way: the
     * requester is checked before the rank is looked at, so the answer
     * says nothing about the group to anyone else. A get is for one proc,
     * so the whole group cannot be asked for */
    grp = pmix_server_grp_find(nspace);
    if (NULL != grp) {
        pmix_proc_t gproc, *mbr = NULL;
        size_t nmbr = 0;

        if (!pmix_server_grp_is_participant(cd->peer, grp->members, grp->nmbrs)) {
            pmix_output_verbose(2, pmix_server_globals.get_output,
                                "%s GET by rank of group %s refused: requester %s is not "
                                "a member", PMIX_NAME_PRINT(&pmix_globals.myid), nspace,
                                PMIX_PNAME_PRINT(&cd->peer->info->pname));
            return PMIX_ERR_NOT_A_MEMBER;
        }
        if (PMIX_RANK_WILDCARD == rank) {
            return PMIX_ERR_BAD_PARAM;
        }
        PMIX_LOAD_PROCID(&gproc, nspace, rank);
        rc = pmix_server_grp_expand(&gproc, 1, &mbr, &nmbr);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        PMIX_LOAD_NSPACE(nspace, mbr[0].nspace);
        rank = mbr[0].rank;
        PMIX_PROC_FREE(mbr, nmbr);
    }
    PMIX_LOAD_PROCID(&proc, nspace, rank);

    /* the requester must be allowed the target job's data - see
     * docs/hosts/access-control.rst. A job the host has not registered with us
     * is checked where its data is held */
    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nspace, ns->nspace)) {
            nptr = ns;
            break;
        }
    }
    if (!pmix_server_peer_may_access(cd->peer, nptr)) {
        pmix_output_verbose(2, pmix_server_globals.get_output,
                            "%s GET for %s refused: requester %s may not access it",
                            PMIX_NAME_PRINT(&pmix_globals.myid), nspace,
                            PMIX_PNAME_PRINT(&cd->peer->info->pname));
        return PMIX_ERR_NO_PERMISSIONS;
    }

    /* retrieve any provided info structs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* check the count before it sizes an allocation - the directive
     * scan below walks this size_t. See pmix_bfrop_count_fits() */
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        cd->ninfo = 0;
        return rc;
    }
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            cd->ninfo = 0;
            return PMIX_ERR_NOMEM;
        }
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }
    /* the hash the requester holds for the target's job data is not a
     * directive: keep it on the caddy and take every copy of it off the
     * array, so no fetch, directive scan or up-call sees one. Copies
     * that do not all carry the same readable hash leave none held */
    m = 0;
    for (n = 0; n < cd->ninfo; n++) {
        if (PMIX_CHECK_KEY(&cd->info[n], PMIX_GET_JOB_DATA_HASH)) {
            uint64_t hash = 0;
            bool readable = (PMIX_SUCCESS == PMIx_Value_get_number(&cd->info[n].value,
                                                                   &hash, PMIX_UINT64));
            if (!jobhash_seen) {
                cd->jobhash_held = readable;
                cd->jobhash = hash;
                jobhash_seen = true;
            } else if (!readable || !cd->jobhash_held || hash != cd->jobhash) {
                cd->jobhash_held = false;
            }
            PMIX_INFO_DESTRUCT(&cd->info[n]);
            continue;
        }
        if (m != n) {
            memcpy(&cd->info[m], &cd->info[n], sizeof(pmix_info_t));
        }
        ++m;
    }
    if (0 == m && NULL != cd->info) {
        /* every element has been destructed - only the block is left */
        free(cd->info);
        cd->info = NULL;
    }
    cd->ninfo = m;
    /* if they provided a specific key, get it */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &key, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc && PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* a key that is absent and one packed as NULL mean the same thing -
     * "all data for this proc" - so from here on either is a NULL key */
    /* the caddy takes ownership of the key string so that it is
     * released no matter which of the many exit paths below is
     * taken - cddes will free it when the caddy is released */
    cd->key = key;

    /* search for directives we can deal with here */
    for (n = 0; n < cd->ninfo; n++) {
        if (PMIX_CHECK_KEY(&cd->info[n], PMIX_IMMEDIATE)) {
            /* just check our own data - don't wait
             * or request it from someone else */
            localonly = PMIX_INFO_TRUE(&cd->info[n]);
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_TIMEOUT)) {
            /* use the type-tolerant accessor rather than a raw union read
             * so any integer type for the timeout is accepted, matching
             * the fence/connect/group families. Convert through a uint32_t
             * of its own: the accessor writes exactly the width of the
             * requested type, so handing it the address of a wider time_t
             * would fill only half the field - the wrong half on a
             * big-endian host. */
            if (PMIX_SUCCESS == PMIx_Value_get_number(&cd->info[n].value, &tmo, PMIX_UINT32)) {
                tv.tv_sec = tmo;
            }
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_GET_REFRESH_CACHE)) {
            refresh_cache = PMIX_INFO_TRUE(&cd->info[n]);
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_DATA_SCOPE)) {
            /* this array was unpacked off the wire, so the type tag is the
             * peer's word rather than ours. A mistyped scope cannot crash -
             * a scope is only ever compared, never used as an index - but
             * it selects which table is searched, so taking it on trust
             * answers the request confidently and wrongly */
            if (PMIX_UNLIKELY(PMIX_SCOPE != cd->info[n].value.type)) {
                rc = PMIX_ERR_BAD_PARAM;
                PMIX_ERROR_LOG(rc);
                return rc;
            }
            scope = cd->info[n].value.data.scope;
            scope_given = true;
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_SESSION_ID)) {
            /* The datastore answers from the session named here, whatever
             * session the target job is in, so being allowed the job is
             * not enough. UINT32_MAX names none - the job's own session
             * answers. One that is not a number the datastore refuses */
            if (PMIX_SUCCESS == PMIx_Value_get_number(&cd->info[n].value, &sid, PMIX_UINT32) &&
                UINT32_MAX != sid && !pmix_server_peer_may_read_session(cd->peer, sid)) {
                pmix_output_verbose(2, pmix_server_globals.get_output,
                                    "%s GET of session %u refused: requester %s may not read it",
                                    PMIX_NAME_PRINT(&pmix_globals.myid), (unsigned) sid,
                                    PMIX_PNAME_PRINT(&cd->peer->info->pname));
                return PMIX_ERR_NO_PERMISSIONS;
            }
        }
    }

    /* check for a request for pset names - these are not associated
     * with a given nspace. Instead, we are searching for any psets
     * that contain the calling process */
    if (NULL != key && PMIx_Check_key(key, PMIX_PSET_NAMES)) {
        /* loop over all known psets and collect names
         * in which this proc is a member */
        pmix_pset_t *pset;
        char **psets = NULL;
        PMIX_LIST_FOREACH(pset, &pmix_server_globals.psets, pmix_pset_t) {
            for (n=0; n < pset->nmembers; n++) {
                if (PMIx_Check_procid(&pset->members[n], &proc)) {
                    PMIx_Argv_append_nosize(&psets, pset->name);
                    break;
                }
            }
        }
        if (NULL != psets) {
            data = PMIx_Argv_join(psets, ',');
            PMIx_Argv_free(psets);
            if (NULL == data) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return PMIX_ERR_NOMEM;
            }
            // pass it back
            // we have to assemble this data into a form that
            // the client_get function can properly unpack
            PMIX_KVAL_NEW(kval, PMIX_PSET_NAMES);
            if (NULL == kval) {
                /* nothing screens this one - we reach through it on the
                 * very next line */
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                free(data);
                return PMIX_ERR_NOMEM;
            }
            PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
            PMIX_CONSTRUCT(&cb, pmix_cb_t);
            kval->value->data.string = data;
            kval->value->type = PMIX_STRING;
            pmix_list_append(&cb.kvs, &kval->super);
            /* assemble the provided data into a byte object */
            PMIX_GDS_ASSEMB_KVS_REQ(rc, pmix_globals.mypeer, &proc, &cb.kvs, &pbkt, cd);
            if (rc != PMIX_SUCCESS) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&pbkt);
                PMIX_DESTRUCT(&cb);
                return rc;
            }
            PMIX_DESTRUCT(&cb);
            PMIX_UNLOAD_BUFFER(&pbkt, bo.bytes, bo.size);
            PMIX_DESTRUCT(&pbkt);
            /* pack it for transmission */
            PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
            PMIX_BFROPS_PACK(rc, cd->peer, &pbkt, &bo, 1, PMIX_BYTE_OBJECT);
            PMIX_BYTE_OBJECT_DESTRUCT(&bo); // data has been copied
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&pbkt);
                return rc;
            }
            /* unload the resulting payload */
            PMIX_UNLOAD_BUFFER(&pbkt, data, sz);
            PMIX_DESTRUCT(&pbkt);
            /* call the internal callback function - it will
             * release the cbdata */
            cbfunc(PMIX_SUCCESS, data, sz, cbdata, relfn, data);
            /* return success so the server doesn't duplicate
             * the release of cbdata */
            return PMIX_SUCCESS;
        } else {
            // return not found as this proc doesn't belong to any psets
            return PMIX_ERR_NOT_FOUND;
        }
    }

    /* find the nspace object for the target proc */
    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nspace, ns->nspace)) {
            nptr = ns;
            break;
        }
    }

    pmix_output_verbose(2, pmix_server_globals.get_output,
                        "%s EXECUTE GET FOR %s:%d WITH KEY %s ON BEHALF OF %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid), nspace, rank,
                        (NULL == key) ? "NULL" : PMIx_Get_attribute_name(key),
                        PMIX_PNAME_PRINT(&cd->peer->info->pname));

    /* This call flows upward from a local client. If we don't
     * know about this nspace, then it cannot refer to the
     * nspace of the requestor - i.e., they aren't asking
     * about one of their peers. There are two reasons why we
     * might not know about this nspace at this time:
     *
     * (a) we don't host any local procs from this nspace, and
     *     so the local RM didn't tell us about it. We will have
     *     to request the information from it.
     *
     * (b) a race condition where the other job hasn't registered
     *     its nspace yet. This begs the question as to how the
     *     requestor got the nspace name in the first place!
     *     However, there _may_ be some path whereby that could
     *     happen, so we try to deal with it here.
     *
     * Either way, we are going to have to request the info from
     * the host RM. Since we are hopeful of getting an answer,
     * we add the nspace to our list of known nspaces so the
     * info has a "landing zone" upon return */

    /* A job not registered here whose data we hold only because another
     * requester fetched it: its holder decides who may have it, and has
     * said so only for the identities it approved. Anyone else is asked
     * about as though we held nothing - see docs/hosts/access-control.rst */
    if (NULL != nptr && !nptr->access.registered &&
        !pmix_server_peer_may_use_copy(cd->peer, nptr)) {
        pmix_output_verbose(5, pmix_server_globals.get_output,
                            "%s GET FOR %s: REQUESTER NOT APPROVED - ASKING ITS HOLDER",
                            PMIX_NAME_PRINT(&pmix_globals.myid), nspace);
        if (localonly) {
            return PMIX_ERR_NOT_FOUND;
        }
        goto request;
    }

    if (NULL == nptr) {
        if (localonly) {
            /* the user doesn't want us to look for the info,
             * so we simply return at this point */
            pmix_output_verbose(5, pmix_server_globals.get_output,
                                "%s UNKNOWN NSPACE: LOCAL ONLY - NOT FOUND",
                                PMIX_NAME_PRINT(&pmix_globals.myid));
            return PMIX_ERR_NOT_FOUND;
        }
        /* this is for an nspace we don't know about yet, so
         * give the host server a chance to tell us about it.
         * The cbdata passed here is the pmix_server_caddy_t
         * we were passed - it contains the pmix_peer_t of
         * the original requestor so they will get the data
         * back when we receive it */
        goto request;
    }

    /* the target nspace is known, so we can process the request */
    if (PMIX_RANK_WILDCARD == rank) {
        PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
        /* they are asking for the job-level info for (or at least a
         * reserved key from) this nspace */
        rc = get_job_data(nptr, cd, key, false, &pbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&pbkt);
            return rc;
        }
        /* A host need not supply PMIX_ANL_MAP, and few do - but it follows
         * entirely from the node list and local peers we hold, so work it
         * out here, store it for the job's other procs, and answer from
         * the store. When it cannot be worked out nothing was stored, and
         * the request carries on below exactly as for any absent key */
        if (NULL != key && PMIx_Check_key(key, PMIX_ANL_MAP) &&
            PMIX_BUFFER_IS_EMPTY(&pbkt) &&
            PMIX_SUCCESS == pmix_server_compute_anl_map(nptr)) {
            PMIX_DESTRUCT(&pbkt);
            PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
            rc = get_job_data(nptr, cd, key, false, &pbkt);
            if (PMIX_SUCCESS != rc) {
                PMIX_DESTRUCT(&pbkt);
                return rc;
            }
        }
        /* get_job_data reports success whether or not it found what was
         * asked for, so an empty buffer here means we do not hold this
         * reserved key. Do not answer with it: an empty payload is
         * indistinguishable from "not found" to the client, and our host
         * may well have the value - a host is free to withhold job-level
         * data it could supply, handing each of its daemons only what
         * that daemon's own clients need. Ask it. If it offers no
         * direct_modex support the request below fails right back to
         * PMIX_ERR_NOT_FOUND, which is what we would have produced here
         * anyway. */
        if (NULL != key && PMIX_CHECK_RESERVED_KEY(key) &&
            PMIX_BUFFER_IS_EMPTY(&pbkt)) {
            PMIX_DESTRUCT(&pbkt);
            goto request;
        }
        /* unload the resulting payload */
        PMIX_UNLOAD_BUFFER(&pbkt, data, sz);
        PMIX_DESTRUCT(&pbkt);
        /* call the internal callback function - it will
         * release the cbdata */
        cbfunc(PMIX_SUCCESS, data, sz, cbdata, relfn, data);
        /* return success so the server doesn't duplicate
         * the release of cbdata */
        return PMIX_SUCCESS;
    }

    /* We have to wait for all local clients to be registered before
     * we can know whether this request is for data from a local or a
     * remote client because one client might ask for data about another
     * client that the host RM hasn't told us about yet. Fortunately,
     * we do know how many clients to expect, so first check to see if
     * all clients have been registered with us */
    /* A namespace the host never registered here - one created to hold
     * data fetched for a requester - will never have local clients to
     * wait for, so its data is looked for below like any remote proc's.
     * Waiting parked every later request for it for good */
    if (!nptr->all_registered && nptr->access.registered) {
        pmix_output_verbose(2, pmix_server_globals.get_output,
                           "%s:%d NSPACE %s not all registered - delay %d",
                            pmix_globals.myid.nspace, pmix_globals.myid.rank,
                            nspace, (int)tv.tv_sec);
        rc = defer_response(nspace, rank, key, cd, localonly, cbfunc, cbdata, &tv, &lcd);
        if (PMIX_ERR_NOT_FOUND == rc) {
            /* just means we created a tracker */
            rc = PMIX_SUCCESS;
        } else if (PMIX_ERR_NOT_AVAILABLE == rc) {
            /* means they requested "immediate" */
            rc = PMIX_ERR_NOT_FOUND;
        }
        return rc;
    }

    /* everyone has been registered, so we know who our local procs
     * are - see if this target is one of them. Note that we cannot reach
     * this point if rank = WILDCARD */
    if (0 < nptr->nlocalprocs) {
        /* if all the procs are local, then this must be a local proc */
        if (nptr->nprocs == nptr->nlocalprocs) {
            local = true;
        } else {
            /* see if this proc is one of our local ones */
            found = false;
            PMIX_LIST_FOREACH (iptr, &nptr->ranks, pmix_rank_info_t) {
                if (rank == iptr->pname.rank) {
                    if (0 > iptr->peerid) {
                        /* this rank has not connected yet, so this request needs to be held */
                        rc = defer_response(nspace, rank, key, cd, localonly, cbfunc, cbdata, &tv, &lcd);
                        if (PMIX_ERR_NOT_FOUND == rc) {
                            /* just means we created a tracker */
                            rc = PMIX_SUCCESS;
                        } else if (PMIX_ERR_NOT_AVAILABLE == rc) {
                            /* means they requested "immediate" */
                            rc = PMIX_ERR_NOT_FOUND;
                        }
                        return rc;
                    }
                    local = true;
                    found = true;
                    break;
                }
            }
            /* only consult iptr when the loop actually matched a rank - a
             * loop that ran to completion leaves iptr pointing at the list
             * sentinel, and reading peerid out of that is an out-of-bounds
             * read whose garbage value could index a live client slot and
             * wrongly mark a remote rank as local */
            if (found &&
                NULL == pmix_pointer_array_get_item(&pmix_server_globals.clients, iptr->peerid)) {
                /* this must be a remote rank */
                local = false;
            }
        }
    } else {
        local = false;
    }

    /* if the proc is local, then we assume that the host/server maintains
     * updated info - there is no need to ask the host to refresh a cache */
    if (local && refresh_cache) {
        return PMIX_OPERATION_SUCCEEDED;
    } else if (refresh_cache) {
        if (NULL != key) {
            free(key);
            key = NULL;
            cd->key = NULL;
        }
        goto request;
    }

    /* the target nspace is known - see if what they asked for is already
     * here. A NULL key fetches everything we hold for the proc */
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &proc;
    /* Only the scope the reader gave. Which of a target's copies it may
     * see follows from where the target is, and the datastore works that
     * out itself (see the "visibility" argument of its fetch) - a scope
     * picked here from what this server knows would be judged as though
     * the reader had asked for it. A scope that contradicts where the
     * target is comes back PMIX_ERR_EXISTS_OUTSIDE_SCOPE, answered below
     * without parking the request or asking the host. */
    cb.scope = scope_given ? scope : PMIX_SCOPE_UNDEF;
    cb.copy = false;
    cb.info = cd->info;
    cb.ninfo = cd->ninfo;
    cb.key = key;
    /* answering a PMIx_Get: see the note on pmix_cb_t.get_visibility */
    cb.get_visibility = true;
    /* Our own store, then the module of the target's namespace - see
     * pmix_gds_base_fetch_committed(). For a job whose clients negotiated
     * gds/shmem3, the fence data and its own clients' published values
     * are kept in that module's segments only. Left unasked, every remote
     * get for such a job missed here and was pushed up to the host as a
     * direct modex - for data this server already held. Slow when it
     * works, and it does not always work: the up-call chases the proc
     * that owns the key, so a straggler asking for a peer that has
     * already called PMIx_Finalize waits on an answer nobody is left to
     * give. The remote request below deliberately carries no timeout - we
     * cannot know how long a host may legitimately take - so that wait
     * never ends. */
    rc = pmix_gds_base_fetch_committed((struct pmix_namespace_t *) nptr, &cb);
    /* if the requested key was found, but in a different scope,
     * then we report this back as there is no point in waiting */
    if (PMIX_ERR_EXISTS_OUTSIDE_SCOPE == rc) {
        PMIX_DESTRUCT(&cb);
        return PMIX_ERR_NOT_FOUND;
    }
    /* A local client may send a get request concurrently with
     * a commit request from another client, but the server may
     * have processed the commit request earlier than the get
     * request. In this case, we create a local tracker for
     * possibly existing keys that are added with the completed
     * commit request. Thus, the get request will be pended in
     * tracker and will be deferred. This scenario is possible
     * when the non-fence commit-get scheme is used and when
     * the peer GDS component is `dstore`.
     * Checking the peer storage for local keys to avoid creating
     * a local tracker for existing keys. */
    if ((PMIX_SUCCESS != rc) && local) {
        PMIX_GDS_FETCH_KV(rc, cd->peer, &cb);
        if (PMIX_SUCCESS == rc) {
            cbfunc(rc, NULL, 0, cbdata, NULL, NULL);
            PMIX_DESTRUCT(&cb);
            return rc;
        }
    }
    /* A NULL key asks for everything about the proc, and we always hold
     * what our host said about it. That does not answer the request until
     * we hold what the proc posted too: get that first, unless we were
     * told not to wait for it */
    if (PMIX_SUCCESS == rc && NULL == key && !localonly && PMIX_RANK_IS_VALID(rank) &&
        !have_posted(nptr, rank, &cb.kvs)) {
        rc = PMIX_ERR_NOT_FOUND;
    }
    PMIX_DESTRUCT(&cb); // does not release info or key
    /* if the requested key was found, but in a different scope,
     * then we report this back as there is no point in waiting */
    if (PMIX_ERR_EXISTS_OUTSIDE_SCOPE == rc) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (PMIX_SUCCESS != rc) {
        /* if the target proc is local, then we just need to wait */
        if (local) {
            /* ...unless this is a reserved key, in which case there is
             * nothing to wait for. A reserved key for a local client is
             * ours at the moment its namespace is registered - it does
             * not arrive later in that client's commit, which carries
             * only what the client itself put. So if we do not have it
             * now we are never going to, and the caller is better told
             * so at once than made to sit out a timeout. Nor can we
             * push the question up to our host: the local arm below
             * the "request" label answers a local rank from the
             * client's own commit rather than up-calling. Only a
             * remote target reaches the host. */
            if (NULL != key && PMIX_CHECK_RESERVED_KEY(key)) {
                return PMIX_ERR_NOT_FOUND;
            }
            /* if they provided a timeout, we need to execute it here
             * as we are not going to pass it upwards for the host
             * to perform - we default it to 2 sec */
            if (0 == tv.tv_sec) {
                tv.tv_sec = 2;
            }
            rc = defer_response(nspace, rank, key, cd, localonly, cbfunc, cbdata, &tv, &lcd);
            if (PMIX_ERR_NOT_FOUND == rc) {
                /* just means we created a tracker */
                rc = PMIX_SUCCESS;
            } else if (PMIX_ERR_NOT_AVAILABLE == rc) {
                /* means they requested "immediate" */
                rc = PMIX_ERR_NOT_FOUND;
            }
            return rc;
        }
        /* otherwise, we need to request the info */
        goto request;
    }
    /* we did find it, so go ahead and collect the payload */

    /* check if the nspace of the requestor is different from
     * the nspace of the target process */
    diffnspace = !PMIX_CHECK_NSPACE(nptr->nspace, cd->peer->info->pname.nspace);

    /* only the reader's own scope - see the note on the probe fetch above */
    if (!scope_given) {
        scope = PMIX_SCOPE_UNDEF;
    }

    /* since everyone has registered, see if we already have this data */
    rc = _satisfy_request(nptr, rank, key, cd, diffnspace, scope, cbfunc, cbdata);
    if (PMIX_SUCCESS == rc) {
        /* return success as the satisfy_request function
         * calls the cbfunc for us, and it will have
         * released the cbdata object */
        return PMIX_SUCCESS;
    }

    pmix_output_verbose(2, pmix_server_globals.get_output,
                        "%s:%d DATA NOT FOUND",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank);

request:
    /* A key that names no rank cannot be fetched from elsewhere: nothing
     * says which process posted it, so the host cannot know which server
     * to ask. What we do not hold is not found. When every process of the
     * namespace is ours, "local" is set, and the request is parked below
     * until one of them commits the key. */
    if (PMIX_RANK_UNDEF == rank && !local) {
        return PMIX_ERR_NOT_FOUND;
    }
    /* setup to handle this remote request, but don't set any timeout as
     * this might create a race condition with our host if they also
     * support the timeout */
    rc = defer_response(nspace, rank, key, cd, localonly, cbfunc, cbdata, NULL, &lcd);
    if (PMIX_SUCCESS == rc) {
        /* we are already waiting for the data - nothing more
         * for us to do as the function added the new request
         * to the tracker for us */
        return PMIX_SUCCESS;
    } else if (PMIX_ERR_NOT_AVAILABLE == rc) {
        /* means they requested "immediate" */
        return PMIX_ERR_NOT_FOUND;
    } else if (NULL == lcd) {
        /* we failed to create a tracker at all (out of memory), so there
         * is nothing parked and nothing that will ever answer this
         * requester - hand the error back so the switchyard replies. Note
         * that every arm below dereferences lcd */
        return rc;
    }

    /* Getting here means that we didn't already have a request for
     * for data pending, and so we created a new tracker for this
     * request. We know the identity of all our local clients, so
     * if this is one, then we have nothing further to do - we will
     * fulfill the request once the process commits its data */
    if (local) {
        return PMIX_SUCCESS;
    }

    /* this isn't a local client of ours, so we need to ask the host
     * resource manager server to please get the info for us from
     * whomever is hosting the target process */
    if (NULL != pmix_host_server.direct_modex) {
        /* augment the tracker's own copy of the directives, not the
         * caddy's. The host keeps every input valid until it calls us
         * back, and the server caddy does not live that long - failing
         * this tracker (its target departed) answers the requester and
         * frees the caddy while the host still holds its info array.
         * The tracker does live that long: we retain it below.
         * pmix_pending_nspace_requests hands up the same array */
        if (NULL != key) {
            sz = lcd->ninfo;
            PMIX_INFO_CREATE(info, sz + 1);
            if (NULL == info) {
                /* nothing screens this one - we index the array ourselves
                 * instead of handing it to an unpack that would reject a
                 * NULL destination. The tracker we just created carries
                 * only this requester, so discarding it without callbacks
                 * leaves the switchyard to answer them */
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                discard_local_tracker(lcd);
                return PMIX_ERR_NOMEM;
            }
            for (n = 0; n < sz; n++) {
                PMIX_INFO_XFER(&info[n], &lcd->info[n]);
            }
            PMIX_INFO_LOAD(&info[sz], PMIX_REQUIRED_KEY, key, PMIX_STRING);
            if (NULL != lcd->info) {
                PMIX_INFO_FREE(lcd->info, lcd->ninfo);
            }
            lcd->info = info;
            lcd->ninfo = sz + 1;
        }
        /* the host holds this pointer until it calls dmdx_cbfunc, and the
         * tracker can be retired out from under it in the meantime - a
         * namespace deregistration for the target retires every tracker
         * naming it - so take a reference for the host to hold */
        PMIX_RETAIN(lcd);
        /* record that this target is now with the host, so the registration
         * flow does not ask a second time for the same tracker - see
         * pmix_pending_nspace_requests */
        lcd->requested = true;
        PMIX_HOST_UPCALL(rc, modex, direct_modex, dmdx_cbfunc, lcd, &lcd->proc, lcd->info,
                         lcd->ninfo);
        /* this up-call's entire product is a data blob delivered through
         * dmdx_cbfunc, so an atomic "success" carrying nothing cannot be
         * acted on - say so rather than treating it as a bare refusal */
        if (PMIX_UNLIKELY(PMIX_OPERATION_SUCCEEDED == rc)) {
            pmix_show_help("help-pmix-server.txt", "atomic-completion-unsupported",
                           true, "direct_modex");
            rc = PMIX_ERR_NOT_SUPPORTED;
        }
        if (PMIX_SUCCESS != rc) {
            /* may have a function entry but not support the request - it
             * will not call us back, so give the reference back */
            lcd->requested = false;
            PMIX_RELEASE(lcd);
            discard_local_tracker(lcd);
        }
    } else {
        pmix_output_verbose(2, pmix_server_globals.get_output, "%s:%d NO SERVER SUPPORT",
                            pmix_globals.myid.nspace, pmix_globals.myid.rank);
        /* if we don't have direct modex feature, just respond with "not found" */
        discard_local_tracker(lcd);
        rc = PMIX_ERR_NOT_FOUND;
    }

    return rc;
}

static pmix_status_t create_local_tracker(char nspace[], pmix_rank_t rank, char *key,
                                          pmix_peer_t *peer,
                                          pmix_info_t info[], size_t ninfo,
                                          pmix_modex_cbfunc_t cbfunc, void *cbdata,
                                          pmix_dmdx_local_t **ld, pmix_dmdx_request_t **rq)
{
    pmix_dmdx_local_t *lcd, *cd;
    pmix_dmdx_request_t *req;
    pmix_status_t rc;
    size_t n, nkeep, nbytes;

    /* define default */
    *ld = NULL;
    *rq = NULL;

    if (pmix_server_globals.get_limit <= peer->info->ngets) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    nbytes = pmix_server_info_bytes(info, ninfo) + ((NULL == key) ? 0 : strlen(key) + 1);
    if (pmix_server_at_byte_limit(peer->info->nbytes, nbytes)) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }

    /* see if we already have an existing request for data
     * from this namespace/rank */
    lcd = NULL;
    for (cd = first_tracker(nspace, rank); NULL != cd; cd = cd->next) {
        /* shared only by the same requester identity - the server holding
         * the data decides for that identity */
        if (cd->uid != peer->info->uid || cd->gid != peer->info->gid ||
            0 != strncmp(cd->reqns, peer->info->pname.nspace, PMIX_MAX_NSLEN)) {
            continue;
        }
        lcd = cd;
        break;
    }
    if (NULL != lcd) {
        /* we already have a request, so just track that someone
         * else wants data from the same target - the new request
         * created below takes its own reference on the tracker */
        rc = PMIX_SUCCESS; // indicates we found an existing request
        goto complete;
    }
    /* we do not have an existing request, so let's create
     * one and add it to our list */
    lcd = PMIX_NEW(pmix_dmdx_local_t);
    if (NULL == lcd) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_LOAD_PROCID(&lcd->proc, nspace, rank);
    /* Every directive but the scope. The tracker is shared by every
     * requester of this target, and they need not have asked with the same
     * scope - each request keeps its own (pmix_dmdx_request_t.scope). Nor
     * does a scope mean anything to the host or to the target's server: a
     * reader that needs a direct modex is on another node by definition,
     * and pmix_server_dmodex_answer() owes it the target's PMIX_REMOTE and
     * PMIX_GLOBAL data whatever it asked with. Forwarding it did harm, too:
     * PRRTE checks for the key with its own PMIx_Get using these
     * directives, and a PMIX_REMOTE scope there can never find a key the
     * target posted only at PMIX_LOCAL - so the check polled until the
     * reader timed out, where the target's server would have answered
     * "outside scope" at once. */
    nkeep = 0;
    for (n = 0; n < ninfo; n++) {
        if (!PMIX_CHECK_KEY(&info[n], PMIX_DATA_SCOPE)) {
            nkeep++;
        }
    }
    if (0 < nkeep) {
        PMIX_INFO_CREATE(lcd->info, nkeep);
        if (NULL == lcd->info) {
            /* nothing screens this one - we index the array ourselves.
             * The tracker is not on the list yet, so a plain release is
             * enough to take it back */
            PMIX_RELEASE(lcd);
            return PMIX_ERR_NOMEM;
        }
        lcd->ninfo = nkeep;
        nkeep = 0;
        for (n = 0; n < ninfo; n++) {
            if (!PMIX_CHECK_KEY(&info[n], PMIX_DATA_SCOPE)) {
                PMIX_INFO_XFER(&lcd->info[nkeep], &info[n]);
                nkeep++;
            }
        }
    }
    /* whose request this is - and the host is told, by the connection's
     * identity rather than anything the requester put in its directives */
    lcd->uid = peer->info->uid;
    lcd->gid = peer->info->gid;
    PMIX_LOAD_NSPACE(lcd->reqns, peer->info->pname.nspace);
    rc = pmix_server_access_identify(peer, &lcd->info, &lcd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(lcd);
        return rc;
    }
    lcd->nbytes = pmix_server_info_bytes(lcd->info, lcd->ninfo);
    if (pmix_server_at_byte_limit(peer->info->nbytes, nbytes + lcd->nbytes)) {
        PMIX_RELEASE(lcd);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    nbytes += lcd->nbytes;
    rc = track_get(lcd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(lcd);
        return rc;
    }
    rc = PMIX_ERR_NOT_FOUND; // indicates that we created a new request tracker

complete:
    /* track this specific requester so we return the
     * data to them */
    req = PMIX_NEW(pmix_dmdx_request_t);
    if (NULL == req) {
        if (PMIX_ERR_NOT_FOUND == rc) {
            /* we created this tracker a few lines above for a requester we
             * can no longer park on it - take it back off the list rather
             * than leaving an empty tracker there for the life of the
             * server. Leave *ld NULL: nothing is parked, so no caller may
             * hand this tracker to the host */
            untrack_get(lcd);
        }
        return PMIX_ERR_NOMEM;
    }
    /* the scope this requester asked with - pmix_server_get() has
     * already refused one of the wrong type */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_DATA_SCOPE) && PMIX_SCOPE == info[n].value.type) {
            req->scope = info[n].value.data.scope;
            break;
        }
    }
    if (NULL != key) {
        req->key = strdup(key);
        if (NULL == req->key) {
            /* the key is not decoration: check_req hands it back to
             * _satisfy_request for a PMIX_RANK_UNDEF target, and a NULL
             * there quietly widens the answer to every non-reserved key
             * this proc holds - which is not what the caller asked for,
             * and does not contain a reserved key at all */
            PMIX_RELEASE(req);
            if (PMIX_ERR_NOT_FOUND == rc) {
                untrack_get(lcd);
            }
            return PMIX_ERR_NOMEM;
        }
    }
    PMIX_RETAIN(lcd);
    req->lcd = lcd;
    clear_holder(lcd);
    PMIX_RETAIN(peer);
    req->peer = peer;
    ++peer->info->ngets;
    req->nbytes = nbytes;
    peer->info->nbytes += nbytes;
    req->cbfunc = cbfunc;
    pmix_list_append(&lcd->loc_reqs, &req->super);
    /* the cbdata is a pmix_server_caddy_t that is unique to this
     * request (each GET creates its own), so this request owns the
     * single reference on it and no additional retain is required */
    req->cbdata = cbdata;
    *ld = lcd;
    *rq = req;
    return rc;
}

void pmix_pending_nspace_requests(pmix_namespace_t *nptr)
{
    pmix_dmdx_local_t *cd, *cd_next;
    pmix_status_t rc;

    /* Now that we know all local ranks, go along request list and ask for remote data
     * for the non-local ranks, and resolve all pending requests for local procs
     * that were waiting for registration to complete
     */
    PMIX_LIST_FOREACH_SAFE (cd, cd_next, &pmix_server_globals.local_reqs, pmix_dmdx_local_t) {
        pmix_rank_info_t *info;
        bool found = false;

        if (!PMIX_CHECK_NSPACE(nptr->nspace, cd->proc.nspace)) {
            continue;
        }

        /*  If they asked for job level data, then the data was just registered */
        if (PMIX_RANK_WILDCARD == cd->proc.rank) {
            found = true;
        } else {
            PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
                if (info->pname.rank == cd->proc.rank) {
                    found = true; // we will satisy this request upon commit from new proc
                    break;
                }
            }
        }

        /* if not found - this is remote process and we need to send
         * corresponding direct modex request */
        if (!found) {
            if (cd->requested) {
                /* pmix_server_get already handed this target to the host -
                 * it does so for any request naming a namespace we did not
                 * yet know, which is precisely the kind of request still
                 * sitting here when that namespace finally registers. The
                 * host is working on it and will call dmdx_cbfunc; asking
                 * again buys a second answer we throw away, and the second
                 * up-call is indistinguishable from a first to a host that
                 * de-duplicates by target. */
                continue;
            }
            rc = PMIX_ERR_NOT_SUPPORTED;
            if (NULL != pmix_host_server.direct_modex) {
                /* hand the host a reference of its own - see the matching
                 * comment in pmix_server_get */
                PMIX_RETAIN(cd);
                cd->requested = true;
                PMIX_HOST_UPCALL(rc, modex, direct_modex, dmdx_cbfunc, cd, &cd->proc, cd->info,
                                 cd->ninfo);
                if (PMIX_UNLIKELY(PMIX_OPERATION_SUCCEEDED == rc)) {
                    /* see the matching note in pmix_server_get */
                    pmix_show_help("help-pmix-server.txt", "atomic-completion-unsupported",
                                   true, "direct_modex");
                    rc = PMIX_ERR_NOT_SUPPORTED;
                }
                if (PMIX_SUCCESS != rc) {
                    cd->requested = false;
                    PMIX_RELEASE(cd);
                }
            }
            if (PMIX_SUCCESS != rc) {
                pmix_dmdx_request_t *req, *req_next;
                PMIX_LIST_FOREACH_SAFE (req, req_next, &cd->loc_reqs, pmix_dmdx_request_t) {
                    if (NULL != req->cbfunc) {
                        req->cbfunc(PMIX_ERR_NOT_FOUND, NULL, 0, req->cbdata, NULL, NULL);
                    }
                    pmix_list_remove_item(&cd->loc_reqs, &req->super);
                    PMIX_RELEASE(req);
                }
                untrack_get(cd);
            }
        }
    }
}

/* Hash job-level values in our own encoding, so the hash does not depend
 * on the requester the data is packed for */
static pmix_status_t hash_job_data(pmix_list_t *kvs, uint64_t *hash)
{
    pmix_buffer_t buf;
    pmix_kval_t *kv;
    pmix_status_t rc = PMIX_SUCCESS;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_LIST_FOREACH (kv, kvs, pmix_kval_t) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, kv, 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    if (PMIX_SUCCESS == rc) {
        *hash = pmix_fnv1a64(PMIX_FNV1A64_INIT, buf.base_ptr, buf.bytes_used);
    }
    PMIX_DESTRUCT(&buf);
    return rc;
}

/* All of a namespace's job-level data (key NULL, no other directive) is
 * stamped with its hash, for a requester that knows the stamp. When the
 * requester already holds data with that hash and may_skip is set, the
 * stamp alone is sent: it tells the requester its copy is current. Part
 * of the job data is stamped only while the cached hash is current. */
static pmix_status_t get_job_data(pmix_namespace_t *nptr,
                                  pmix_server_caddy_t *cd,
                                  char *key,
                                  bool may_skip,
                                  pmix_buffer_t *pbkt)
{
    pmix_status_t rc;
    pmix_buffer_t pkt;
    pmix_proc_t proc;
    pmix_cb_t cb;
    pmix_byte_object_t bo;
    pmix_kval_t kv;
    pmix_value_t val;
    uint64_t hash = 0;
    /* a client that predates the hash would keep it as a job-level key. A
     * deferred reply (check_req) carries our own peer, which says nothing
     * of the requester's version, so it goes unstamped. A client never
     * sends a hash for its own namespace, so it is not stamped there */
    bool stampable = (pmix_globals.mypeer != cd->peer && !PMIX_PEER_IS_EARLIER(cd->peer, 7, 0, 0) &&
                      NULL != cd->peer->info &&
                      !PMIX_CHECK_NSPACE_STRICT(cd->peer->info->pname.nspace, nptr->nspace));
    /* a directive can narrow the job data a fetch returns, and one hash
     * per namespace describes all of it */
    bool whole = (NULL == key && stampable && 0 == cd->ninfo);
    bool claimed = (whole && may_skip && cd->jobhash_held);
    bool trusted, fetch, skip;

    /* take in any marks made from other threads before trusting a hash */
    pmix_gds_base_job_data_sync();
    /* the release path takes the cached hash on trust and skips the fetch */
    trusted = (claimed && nptr->jobdata_hash_valid && nptr->jobdata_hash == cd->jobhash);
    fetch = !trusted;

#if PMIX_ENABLE_DEBUG
    /* check the cached hash against the data: a write that did not mark
     * it stale shows up here, and is answered with the job data */
    fetch = true;
#endif
    PMIX_LOAD_PROCID(&proc, nptr->nspace, PMIX_RANK_WILDCARD);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    if (fetch) {
        /* this data is requested by a local client, so give the gds the option
         * of returning a copy of the data, or a pointer to
         * local storage */
        cb.proc = &proc;
        cb.key = key;
        cb.scope = PMIX_INTERNAL;
        cb.copy = false;
        cb.info = cd->info;
        cb.ninfo = cd->ninfo;
        PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
        cb.info = NULL;
        cb.ninfo = 0;
        if (PMIX_SUCCESS != rc && !claimed) {
            PMIX_DESTRUCT(&cb);
            return PMIX_SUCCESS;
        }
        if (PMIX_SUCCESS != rc) {
            /* the requester holds a copy of data we no longer have: an
             * empty object without a stamp makes it drop its hash */
            PMIX_LIST_DESTRUCT(&cb.kvs);
            PMIX_CONSTRUCT(&cb.kvs, pmix_list_t);
            nptr->jobdata_hash_valid = false;
        } else if (whole && (!nptr->jobdata_hash_valid || trusted)) {
            nptr->jobdata_hash_valid = (PMIX_SUCCESS == hash_job_data(&cb.kvs, &hash));
            if (trusted && nptr->jobdata_hash_valid && hash != nptr->jobdata_hash) {
                pmix_output(0, "%s JOB DATA HASH FOR %s WAS STALE: a write did not mark it",
                            PMIX_NAME_PRINT(&pmix_globals.myid), nptr->nspace);
            }
            nptr->jobdata_hash = hash;
            pmix_gds_base_job_data_hashed();
            pmix_output_verbose(2, pmix_server_globals.get_output,
                                "%s JOB DATA FOR %s HASHED %016llx",
                                PMIX_NAME_PRINT(&pmix_globals.myid), nptr->nspace,
                                (unsigned long long) nptr->jobdata_hash);
        }
    }
    skip = (claimed && nptr->jobdata_hash_valid && nptr->jobdata_hash == cd->jobhash);
    if (skip) {
        if (fetch) {
            PMIX_LIST_DESTRUCT(&cb.kvs);
            PMIX_CONSTRUCT(&cb.kvs, pmix_list_t);
        }
        pmix_output_verbose(2, pmix_server_globals.get_output,
                            "%s JOB DATA FOR %s HELD", PMIX_NAME_PRINT(&pmix_globals.myid),
                            nptr->nspace);
    }
    PMIX_CONSTRUCT(&pkt, pmix_buffer_t);
    /* assemble the provided data into a byte object */
    PMIX_GDS_ASSEMB_KVS_REQ(rc, pmix_globals.mypeer, &proc, &cb.kvs, &pkt, cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&pkt);
        PMIX_DESTRUCT(&cb);
        return rc;
    }
    /* part of the job data (a key, or a narrowing directive) is stamped
     * too while the cached hash is current: the requester keeps its own
     * hash only if the two agree */
    if (stampable && nptr->jobdata_hash_valid) {
        kv.key = PMIX_JOB_DATA_HASH;
        kv.value = &val;
        val.type = PMIX_UINT64;
        val.data.uint64 = nptr->jobdata_hash;
        PMIX_BFROPS_PACK(rc, cd->peer, &pkt, &kv, 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&pkt);
            PMIX_DESTRUCT(&cb);
            return rc;
        }
    }
    PMIX_UNLOAD_BUFFER(&pkt, bo.bytes, bo.size);
    PMIX_DESTRUCT(&pkt);
    /* pack it for transmission */
    PMIX_BFROPS_PACK(rc, cd->peer, pbkt, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo); // data has been copied
    PMIX_DESTRUCT(&cb);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    return PMIX_SUCCESS;
}

/* Does this fetch result already carry the given key? A fetch made with
 * a NULL key answers "everything this proc has", so its status cannot
 * say whether the key the caller actually wants is among what came
 * back - only a walk of the result can. */
/* Given all that we hold for a proc, does it include what the proc itself
 * posted - or is there nothing more to come from it? A key that is not
 * reserved was posted, by a fence's or an earlier request's account. One
 * of our own clients is also done once it has committed, whatever it
 * posted, and once it is gone */
static bool have_posted(pmix_namespace_t *nptr, pmix_rank_t rank, pmix_list_t *kvs)
{
    pmix_kval_t *kv;
    pmix_rank_info_t *info;
    pmix_proclist_t *dp;

    PMIX_LIST_FOREACH (kv, kvs, pmix_kval_t) {
        if (!PMIX_CHECK_RESERVED_KEY(kv->key) || PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
            return true;
        }
    }
    PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
        if (rank == info->pname.rank) {
            return info->modex_recvd || pmix_server_rank_is_done(info);
        }
    }
    PMIX_LIST_FOREACH (dp, &nptr->departed, pmix_proclist_t) {
        if (rank == dp->proc.rank) {
            return true;
        }
    }
    return false;
}

static bool list_has_key(pmix_list_t *kvs, const char *key)
{
    pmix_kval_t *kv;

    if (NULL == key) {
        return false;
    }
    PMIX_LIST_FOREACH (kv, kvs, pmix_kval_t) {
        if (NULL != kv->key && PMIX_CHECK_KEY(kv, key)) {
            return true;
        }
    }
    return false;
}

static pmix_status_t _satisfy_request(pmix_namespace_t *nptr, pmix_rank_t rank, char *key,
                                      pmix_server_caddy_t *cd, bool diffnspace, pmix_scope_t scope,
                                      pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    pmix_status_t rc;
    bool found = false;
    pmix_buffer_t pbkt, pkt;
    pmix_proc_t proc;
    pmix_cb_t cb;
    pmix_byte_object_t bo;
    char *data = NULL;
    size_t sz = 0;

    pmix_output_verbose(2, pmix_server_globals.get_output,
                        "%s:%d SATISFY REQUEST CALLED FOR %s:%d ON SCOPE %s KEY %s",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank,
                        nptr->nspace, rank, PMIx_Scope_string(scope),
                        (NULL == key) ? "NULL" : key);

    PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
    PMIX_LOAD_NSPACE(proc.nspace, nptr->nspace);

    /* if the rank is WILDCARD, the job-level data is the answer */
    if (PMIX_RANK_WILDCARD == rank) {
        rc = get_job_data(nptr, cd, NULL, false, &pbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&pbkt);
            return rc;
        }
        found = true;
        goto complete;
    }

    proc.rank = rank;
    PMIX_CONSTRUCT(&cb, pmix_cb_t);

    /* if they are asking for a reserved key, we only look for
     * that one specific key. If they are looking for a
     * non-reserved key - return all non-reserved keys for the
     * specified proc. We do this as an optimization as we
     * suspect that a request for one value for a proc will be
     * followed by requests for additional values
     */

    if (NULL != key && PMIX_CHECK_RESERVED_KEY(key)) {
        cb.key = key;
    }

    cb.proc = &proc;
    cb.scope = scope;
    cb.info = cd->info;
    cb.ninfo = cd->ninfo;
    /* answering a PMIx_Get: see the note on pmix_cb_t.get_visibility */
    cb.get_visibility = true;
    /* Our own store, then the module of the target's namespace, merged -
     * see pmix_gds_base_fetch_committed(). Neither contains the other.
     * The target nspace's clients may be on a different gds module than
     * we are: gds/shmem3 keeps their modex, and what they committed once
     * a fence has published it, in shared-memory segments our module
     * knows nothing about, and a requester that cannot read those itself
     * - a tool, which only ever has "hash" - still has to be able to ask
     * us. Ours holds what a cross-namespace direct modex put there -
     * dmdx_cbfunc() stores a reply against mypeer whenever the
     * requester's namespace differs from the target's. Where the two name
     * the same key - each keeps its own copy of the job-level data - the
     * copy we already have wins, because a key that appears twice reaches
     * the client's process_values() as an aggregate and hands the
     * application a PMIX_DATA_ARRAY where it asked for a scalar. */
    rc = pmix_gds_base_fetch_committed((struct pmix_namespace_t *) nptr, &cb);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&cb);
        goto complete;
    }
    cb.info = NULL;
    cb.ninfo = 0;
    /* a target in an nspace different from the requester's comes with a
     * copy of the job-level data. The requester's own copy stands in for
     * it only when this answer has the key: a client that does not keep
     * job data (gds/shmem3) is answered a key it lacks from that copy */
    if (diffnspace) {
        rc = get_job_data(nptr, cd, NULL, NULL != key && list_has_key(&cb.kvs, key), &pbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&cb);
            PMIX_DESTRUCT(&pbkt);
            return rc;
        }
    }
    found = true;
    PMIX_CONSTRUCT(&pkt, pmix_buffer_t);
    /* assemble the provided data into a byte object */
    if (PMIX_RANK_UNDEF == rank || diffnspace) {
        PMIX_GDS_ASSEMB_KVS_REQ(rc, pmix_globals.mypeer, &proc, &cb.kvs, &pkt, cd);
    } else {
        PMIX_GDS_ASSEMB_KVS_REQ(rc, cd->peer, &proc, &cb.kvs, &pkt, cd);
    }
    if (rc != PMIX_SUCCESS) {
        PMIX_ERROR_LOG(rc);
        PMIX_DESTRUCT(&pkt);
        PMIX_DESTRUCT(&cb);
        goto complete;
    }
    PMIX_UNLOAD_BUFFER(&pkt, bo.bytes, bo.size);
    PMIX_DESTRUCT(&pkt);

    /* pack it for transmission */
    PMIX_BFROPS_PACK(rc, cd->peer, &pbkt, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo); // data has been copied
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        /* do NOT destruct pbkt here - the complete label unloads it,
         * and unloading an already-destructed buffer hands the caller
         * a freed pointer to pass on and free again. The error path
         * above correctly destructs only the inner pkt. */
        PMIX_DESTRUCT(&cb);
        goto complete;
    }
    PMIX_DESTRUCT(&cb);

complete:
    PMIX_UNLOAD_BUFFER(&pbkt, data, sz);
    PMIX_DESTRUCT(&pbkt);

    if (found) {
        /* pass it back. Report SUCCESS to our caller even when rc carries
         * an error: invoking cbfunc hands the server caddy to the reply
         * path, which queues the client's answer and releases it. Both
         * callers treat a non-SUCCESS return as "nobody has answered this
         * requester yet" - pmix_server_get parks the caddy on a new dmodex
         * tracker, and check_req calls the requester's cbfunc a second
         * time - so returning rc here turned a failed assemble or pack
         * into a double reply on a caddy that was already freed. */
        cbfunc(rc, data, sz, cbdata, relfn, data);
        return PMIX_SUCCESS;
    }

    /* nothing is being passed back, so nothing will call relfn for us -
     * whatever the buffer holds is ours to free */
    if (NULL != data) {
        free(data);
    }
    return PMIX_ERR_NOT_FOUND;
}

static void check_req(pmix_namespace_t *nptr,
                      pmix_rank_t rank,
                      pmix_status_t status,
                      pmix_dmdx_local_t *ptr)
{
    pmix_dmdx_request_t *req, *rnext;
    pmix_server_caddy_t scd, *rcd;
    pmix_peer_t *rpeer;
    bool diffnspace;
    pmix_status_t rc;
    char *key;

    /* if there are no local reqs on this request (e.g., only
     * one proc requested it and that proc has died), then
     * just remove the request */
    if (0 == pmix_list_get_size(&ptr->loc_reqs)) {
        return;
    }

    /* somebody was interested in this rank */
    if (PMIX_ERR_EXISTS_OUTSIDE_SCOPE == status) {
        /* the target's server says the key exists only where these
         * requesters may not see it (pmix_server_dmodex_answer) - to a
         * PMIx_Get that is simply not found. See "DATA SCOPE" in
         * PMIx_Get(3) */
        status = PMIX_ERR_NOT_FOUND;
    }
    if (PMIX_SUCCESS != status) {
        /* if we've got an error for this request - just forward it*/
        PMIX_LIST_FOREACH_SAFE(req, rnext, &ptr->loc_reqs, pmix_dmdx_request_t) {
            if (NULL != req->cbfunc) {
                req->cbfunc(status, NULL, 0, req->cbdata, NULL, NULL);
            }
            pmix_list_remove_item(&ptr->loc_reqs, &req->super);
            PMIX_RELEASE(req);
        }
    } else {
        /* if we've got the blob - try to satisfy requests */
        /* run through all the requests for this rank */
        PMIX_LIST_FOREACH_SAFE(req, rnext, &ptr->loc_reqs, pmix_dmdx_request_t) {
            /* the namespace may have been registered since this request
             * was accepted, so each requester is checked now. Every
             * request here came from pmix_server_get, whose cbdata is the
             * requester's server caddy */
            if (NULL != req->cbdata &&
                !pmix_server_peer_may_access(((pmix_server_caddy_t *) req->cbdata)->peer, nptr)) {
                if (NULL != req->cbfunc) {
                    req->cbfunc(PMIX_ERR_NO_PERMISSIONS, NULL, 0, req->cbdata, NULL, NULL);
                }
                pmix_list_remove_item(&ptr->loc_reqs, &req->super);
                PMIX_RELEASE(req);
                continue;
            }
            diffnspace = !PMIX_CHECK_NSPACE(nptr->nspace, req->lcd->proc.nspace);
            // if the rank is undef, then only ask for the one key - otherwise,
            // return all keys for that rank. This is an optimization as we
            // assume if someone asked for one key for a specific rank, they
            // are likely to ask for more of them
            if (PMIX_RANK_UNDEF == rank) {
                key = req->key;
            } else {
                key = NULL;
            }
            /* The answer is copied byte for byte into the reply to the
             * requester (pmix_server_get_cbfunc), so it has to be packed
             * in the requester's encoding - a client of an earlier
             * release does not read ours. The caddy carries only that
             * peer: the requester's directives stay out of this second
             * fetch. Every request here came from pmix_server_get, whose
             * cbdata is the requester's server caddy */
            rcd = (pmix_server_caddy_t *) req->cbdata;
            rpeer = (NULL != rcd && NULL != rcd->peer) ? rcd->peer : pmix_globals.mypeer;
            PMIX_CONSTRUCT(&scd, pmix_server_caddy_t);
            PMIX_RETAIN(rpeer);
            scd.peer = rpeer;
            /* the requester's scope, not the one this data arrived at */
            rc = _satisfy_request(nptr, rank, key, &scd, diffnspace, req->scope,
                                  req->cbfunc, req->cbdata);
            PMIX_DESTRUCT(&scd);
            if (PMIX_SUCCESS != rc && NULL != req->cbfunc) {
                /* if we can't satisfy this particular request (missing key?).
                 * Screen the callback the way the error arm above and
                 * pmix_server_fail_local_reqs do - dmrqcon nulls it
                 * precisely so that the test means something */
                req->cbfunc(rc, NULL, 0, req->cbdata, NULL, NULL);
            }
            pmix_list_remove_item(&ptr->loc_reqs, &req->super);
            PMIX_RELEASE(req);
        }
    }
}

/* Resolve every pending request for one target */
static void resolve_target(pmix_namespace_t *nptr, pmix_rank_t rank, pmix_status_t status)
{
    pmix_dmdx_local_t *cd, *next;

    for (cd = first_tracker(nptr->nspace, rank); NULL != cd; cd = next) {
        next = cd->next;
        check_req(nptr, rank, status, cd);
        if (0 == pmix_list_get_size(&cd->loc_reqs)) {
            untrack_get(cd);
        }
    }
}

/* Resolve pending requests to this namespace/rank */
pmix_status_t pmix_pending_resolve(pmix_namespace_t *nptr,
                                   pmix_rank_t rank,
                                   pmix_status_t status,
                                   pmix_dmdx_local_t *lcd)
{
    /* find corresponding request (if exists) */
    if (NULL == lcd) {
        resolve_target(nptr, rank, status);
        if (PMIX_RANK_UNDEF != rank) {
            /* those that did not say which rank */
            resolve_target(nptr, PMIX_RANK_UNDEF, status);
        }
    } else {
        check_req(nptr, rank, status, lcd);
        if (0 == pmix_list_get_size(&lcd->loc_reqs)) {
            untrack_get(lcd);
        }
    }

    return PMIX_SUCCESS;
}

/* process the returned data from the host RM server */
static void _process_dmdx_reply(int sd, short args, void *cbdata)
{
    pmix_dmdx_reply_caddy_t *caddy = (pmix_dmdx_reply_caddy_t *) cbdata;
    pmix_server_caddy_t *cd;
    pmix_peer_t *peer;
    pmix_rank_info_t *rinfo, *rptr;
    int32_t cnt;
    pmix_kval_t *kv;
    pmix_namespace_t *ns, *nptr;
    pmix_status_t rc;
    pmix_list_t nspaces;
    pmix_nspace_caddy_t *nm;
    pmix_dmdx_request_t *dm;
    bool found;
    pmix_buffer_t pbkt;
    pmix_cb_t cb;
    pmix_proc_t wildcard;

    PMIX_ACQUIRE_OBJECT(caddy);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.get_output,
                        "[%s:%d] process dmdx reply from %s:%u",
                        __FILE__, __LINE__,
                        caddy->lcd->proc.nspace, caddy->lcd->proc.rank);

    /* the tracker is alive because we retained it for the host, but it may
     * have been retired while the host was working - a departing target or
     * a deregistered namespace fails and discards every tracker naming it,
     * and those waiters have already been told. There is then nothing to
     * resolve, and nothing to store the data for */
    if (!caddy->lcd->tracked) {
        pmix_output_verbose(2, pmix_server_globals.get_output,
                            "[%s:%d] dmdx reply for a retired tracker - discarding",
                            __FILE__, __LINE__);
        goto release;
    }

    /* find the nspace object for the proc whose data is being received */
    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(caddy->lcd->proc.nspace, ns->nspace)) {
            nptr = ns;
            break;
        }
    }

    if (NULL == nptr) {
        /* We may not have this namespace because there are no local
         * processes from it running on this host - so just record it
         * so we know we have the data for any future requests */
        nptr = PMIX_NEW(pmix_namespace_t);
        if (NULL == nptr) {
            /* everything below dereferences this, and pmix_pending_resolve
             * takes it as its first argument - so we cannot go through the
             * ordinary completion. We still have to answer the clients
             * parked on this tracker: they are blocked in PMIx_Get, this
             * reply was the only thing that was ever going to free them,
             * and simply releasing our reference leaves the tracker on
             * local_reqs with every one of them still waiting. */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            pmix_server_fail_local_reqs(caddy->lcd, PMIX_ERR_NOMEM);
            goto release;
        }
        nptr->nspace = strdup(caddy->lcd->proc.nspace);
        if (NULL == nptr->nspace) {
            /* a nameless namespace on the global list is worse than no
             * namespace at all: pmix_server_get looks its target up with
             * a bare strcmp against this field, and PMIX_CHECK_NSPACE
             * treats a NULL name as a wildcard that matches everything */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            PMIX_RELEASE(nptr);
            pmix_server_fail_local_reqs(caddy->lcd, PMIX_ERR_NOMEM);
            goto release;
        }
        /* add to the list */
        pmix_list_append(&pmix_globals.nspaces, &nptr->super);
    }

    /* if the request was successfully satisfied, then store the data.
     * Although we could immediately
     * resolve any outstanding requests on our tracking list, we instead
     * store the data first so we can immediately satisfy any future
     * requests. Then, rather than duplicate the resolve code here, we
     * will let the pmix_pending_resolve function go ahead and retrieve
     * it from the GDS
     *
     * NOTE: if the data returned is NULL, then it has already been
     * stored (e.g., via a register_nspace call in response to a request
     * for job-level data). For now, we will retrieve it so it can
     * be stored for each peer */
    /* construct this unconditionally so that every error path jumping to
     * the 'complete' label releases it (and its retained namespace
     * references) in one place */
    /* The server holding this job's data answered for this tracker's
     * requester identity. If the job is not registered here, remember
     * that it approved them: they - and only they, besides the job's own
     * processes, root and our own user - may be answered from the copy
     * we are about to keep. See docs/hosts/access-control.rst */
    if (PMIX_SUCCESS == caddy->status && !nptr->access.registered &&
        0 != strncmp(caddy->lcd->reqns, nptr->nspace, PMIX_MAX_NSLEN)) {
        rc = pmix_server_access_approve(nptr, caddy->lcd->uid, caddy->lcd->gid);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
    }

    PMIX_CONSTRUCT(&nspaces, pmix_list_t);
    if (PMIX_SUCCESS == caddy->status) {
        /* cycle across all outstanding local requests and collect their
         * unique nspaces so we can store this for each one */
        PMIX_LIST_FOREACH (dm, &caddy->lcd->loc_reqs, pmix_dmdx_request_t) {
            /* this is a local proc that has requested this data - search
             * the list of nspace's and see if we already have it */
            cd = (pmix_server_caddy_t *) dm->cbdata;
            found = false;
            PMIX_LIST_FOREACH (nm, &nspaces, pmix_nspace_caddy_t) {
                if (PMIX_CHECK_NSPACE(nm->ns->nspace, cd->peer->nptr->nspace)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                /* add it */
                nm = PMIX_NEW(pmix_nspace_caddy_t);
                if (NULL == nm) {
                    PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                    caddy->status = PMIX_ERR_NOMEM;
                    goto complete;
                }
                PMIX_RETAIN(cd->peer->nptr);
                nm->ns = cd->peer->nptr;
                pmix_list_append(&nspaces, &nm->super);
            }
        }
        /* now go thru each unique nspace and store the data using its
         * assigned GDS component - note that if the nspace of the requesting
         * proc is different from the nspace of the proc whose data is being
         * returned, then we have to store it into our hash tables */
        PMIX_LIST_FOREACH (nm, &nspaces, pmix_nspace_caddy_t) {
            if (NULL == nm->ns->compat.gds || 0 == nm->ns->nlocalprocs ||
                !PMIX_CHECK_NSPACE(nptr->nspace, nm->ns->nspace)) {
                peer = pmix_globals.mypeer;
            } else {
                /* there must be at least one local proc */
                rinfo = NULL;
                PMIX_LIST_FOREACH(rptr, &nm->ns->ranks, pmix_rank_info_t) {
                    if (0 <= rptr->peerid) {
                        rinfo = rptr;
                        break;
                    }
                }
                if (NULL == rinfo) {
                    PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
                    goto complete;
                }
                peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, rinfo->peerid);
                if (NULL == peer) {
                    PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
                    goto complete;
                }
            }
            if (NULL == caddy->data) {
                if (peer != pmix_globals.mypeer) {
                    /* we assume that the data was provided via a call to
                     * register_nspace, so what we need to do now is simply
                     * transfer it across to the individual nspace storage
                     * components */
                    PMIX_CONSTRUCT(&cb, pmix_cb_t);
                    /* point at a stack proc - cbdes deliberately never
                     * frees this member, so a PMIX_PROC_CREATE here
                     * leaked one proc on every reply that took this arm */
                    PMIX_LOAD_PROCID(&wildcard, nm->ns->nspace, PMIX_RANK_WILDCARD);
                    cb.proc = &wildcard;
                    cb.scope = PMIX_INTERNAL;
                    cb.copy = false;
                    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DESTRUCT(&cb);
                        goto complete;
                    }
                    PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
                        PMIX_GDS_STORE_KV(rc, peer, &caddy->lcd->proc, PMIX_INTERNAL, kv);
                        if (PMIX_SUCCESS != rc) {
                            /* report it the same way the sibling arm below
                             * does - a requester told SUCCESS here goes on
                             * to fetch data that was never stored */
                            PMIX_ERROR_LOG(rc);
                            caddy->status = rc;
                            PMIX_DESTRUCT(&cb);
                            goto complete;
                        }
                    }
                    PMIX_DESTRUCT(&cb);
                }
            } else {
                PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
                /* NON_DESTRUCT: the ordinary PMIX_LOAD_BUFFER NULLs the
                 * source pointer and zeroes its length, and this loop
                 * visits the blob once per unique requester namespace.
                 * So the first pass consumed caddy->data and every later
                 * one saw NULL and silently took the arm above - the one
                 * that assumes the data arrived through register_nspace -
                 * storing a job-level transfer nobody asked for instead of
                 * the modex the host just handed us. Leave the caddy's
                 * pointer alone; pbkt is disowned before it is destructed
                 * on every path below. */
                PMIX_LOAD_BUFFER_NON_DESTRUCT(pmix_globals.mypeer, &pbkt,
                                              caddy->data, caddy->ndata);
                /* unpack and store it*/
                kv = PMIX_NEW(pmix_kval_t);
                if (NULL == kv) {
                    /* PMIX_RELEASE dereferences unconditionally, so a NULL
                     * here would fault at the bottom of the loop rather
                     * than being screened by the unpack */
                    PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                    caddy->status = PMIX_ERR_NOMEM;
                    pbkt.base_ptr = NULL; // do not free the caller's data
                    PMIX_DESTRUCT(&pbkt);
                    goto complete;
                }
                cnt = 1;
                PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &pbkt, kv, &cnt, PMIX_KVAL);
                while (PMIX_SUCCESS == rc) {
                    if (caddy->lcd->proc.rank == PMIX_RANK_WILDCARD) {
                        PMIX_GDS_STORE_KV(rc, peer, &caddy->lcd->proc, PMIX_INTERNAL, kv);
                    } else {
                        PMIX_GDS_STORE_KV(rc, peer, &caddy->lcd->proc, PMIX_REMOTE, kv);
                    }
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        caddy->status = rc;
                        PMIX_RELEASE(kv);
                        pbkt.base_ptr = NULL; // do not free the caller's data
                        PMIX_DESTRUCT(&pbkt);
                        goto complete;
                    }
                    PMIX_RELEASE(kv);
                    kv = PMIX_NEW(pmix_kval_t);
                    if (NULL == kv) {
                        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                        caddy->status = PMIX_ERR_NOMEM;
                        pbkt.base_ptr = NULL; // do not free the caller's data
                        PMIX_DESTRUCT(&pbkt);
                        goto complete;
                    }
                    cnt = 1;
                    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &pbkt, kv, &cnt, PMIX_KVAL);
                }
                PMIX_RELEASE(kv);
                pbkt.base_ptr = NULL; // protect the data
                PMIX_DESTRUCT(&pbkt);
                if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
                    PMIX_ERROR_LOG(rc);
                    caddy->status = rc;
                    goto complete;
                }
            }
        }
    }

complete:
    PMIX_LIST_DESTRUCT(&nspaces);
    /* always execute the callback to avoid having the client hang */
    pmix_pending_resolve(nptr, caddy->lcd->proc.rank,
                         caddy->status, caddy->lcd);

release:
    /* now call the release function so the host server
     * knows it can release the data */
    if (NULL != caddy->relcbfunc) {
        caddy->relcbfunc(caddy->cbdata);
    }
    /* give back the reference we took on the tracker for the host */
    PMIX_RELEASE(caddy->lcd);
    PMIX_RELEASE(caddy);
}

/* this is the callback function that the host RM server will call
 * when it gets requested info back from a remote server */
static void dmdx_cbfunc(pmix_status_t status, const char *data, size_t ndata, void *cbdata,
                        pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    pmix_dmdx_reply_caddy_t *caddy;
    pmix_dmdx_local_t *lcd = (pmix_dmdx_local_t *) cbdata;

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        if (NULL != release_fn) {
            release_fn(release_cbdata);
        }
        /* give back the reference the up-call took on our behalf -
         * _process_dmdx_reply is the only other place that drops it */
        PMIX_RELEASE(lcd);
        return;
    }

    /* because the host RM is calling us from their own thread, we
     * need to thread-shift into our local progress thread before
     * accessing any global info */
    caddy = PMIX_NEW(pmix_dmdx_reply_caddy_t);
    if (NULL == caddy) {
        /* nothing we can do beyond honoring the release contract with the
         * host's own data and giving back the tracker reference the
         * up-call took for it */
        if (NULL != release_fn) {
            release_fn(release_cbdata);
        }
        PMIX_RELEASE(lcd);
        return;
    }
    caddy->status = status;
    /* point to the callers cbfunc */
    caddy->relcbfunc = release_fn;
    caddy->cbdata = release_cbdata;

    /* point to the returned data and our own internal
     * tracker */
    caddy->data = data;
    caddy->ndata = ndata;
    caddy->lcd = (pmix_dmdx_local_t *) cbdata;
    pmix_output_verbose(2, pmix_server_globals.get_output, "[%s:%d] queue dmdx reply for %s:%u",
                        __FILE__, __LINE__, caddy->lcd->proc.nspace, caddy->lcd->proc.rank);
    PMIX_THREADSHIFT(caddy, _process_dmdx_reply);
}

static void get_timeout(int sd, short args, void *cbdata)
{
    pmix_dmdx_request_t *req = (pmix_dmdx_request_t *) cbdata;
    pmix_dmdx_local_t *lcd = req->lcd;
    pmix_rank_info_t *info = req->peer->info;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.get_output, "ALERT: get timeout fired");
    /* execute the provided callback function with the error */
    if (NULL != req->cbfunc) {
        req->cbfunc(PMIX_ERR_TIMEOUT, NULL, 0, req->cbdata, NULL, NULL);
    }
    req->event_active = false;
    pmix_list_remove_item(&lcd->loc_reqs, &req->super);
    keep_for_host(lcd, info);
    PMIX_RELEASE(req);
    drop_if_idle(lcd);
}
