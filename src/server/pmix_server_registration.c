/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Registration of namespaces and clients with the local PMIx server,
 * and the peer-departure bookkeeping that mirrors it. */

#include "src/include/pmix_config.h"

#include "src/include/pmix_stdint.h"

#include "pmix_common.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/pmdl/base/base.h"
#include "src/mca/pgpu/base/base.h"
#include "src/mca/pnet/base/base.h"
#include "src/mca/psensor/base/base.h"
#include "src/mca/pstat/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"

#include "pmix_server_ops.h"
#include "src/client/pmix_client_ops.h"
#include "src/common/pmix_iof.h"
#include "src/common/pmix_user_worker.h"

/* Collect one job-level entry an update carried, for the single
 * PMIX_GDS_ADD_JOB_DATA fan-out below.
 *
 * Borrowed views of the caller's array - the datastores copy whatever
 * they keep, and this array does not outlive the call. Later entries
 * replace earlier ones with the same key, so a host that names a key
 * twice in one call gets the last word rather than two stores.
 *
 * Returns false only on allocation failure.
 */
/* Does this entry belong somewhere other than the job's own job-level
 * table?
 *
 * The registration path does not store every entry of a job
 * description as a job-level value. The maps are parsed into node and
 * proc lists; the arrays are decoded into the node, app, session and
 * proc realms; the programming-model keys go to pmdl; and a lone key
 * that names a session, node or app realm is filed in that realm. None
 * of those is reachable from an update, and - just as important - none
 * of them can be FOUND by the "has this changed?" test the datastores
 * apply, because that test asks the job's wildcard table, which is not
 * where any of them lives.
 *
 * So collecting them is worse than leaving them alone. Each would count
 * as changed on every restatement, be stored under its own key as an
 * opaque job-level value where no reader of its realm will ever look,
 * and - in gds/shmem3, whose chain gives nothing back - publish a
 * segment the job never reclaims. A host restating its whole job
 * description, which PMIx_server_register_nspace(3) says costs
 * nothing, would pay for one on every call.
 *
 * An update therefore revises job-level VALUES, and leaves the rest of
 * a restated description exactly as it found it - which is what this
 * API did with all of it before it could update anything.
 */
bool pmix_server_job_update_is_elsewhere(const pmix_info_t *entry)
{
    if (PMIX_CHECK_KEY(entry, PMIX_NSPACE) ||
        PMIX_CHECK_KEY(entry, PMIX_SESSION_ID) ||
        PMIX_CHECK_KEY(entry, PMIX_NODE_MAP) ||
        PMIX_CHECK_KEY(entry, PMIX_PROC_MAP) ||
        PMIX_CHECK_KEY(entry, PMIX_JOB_INFO_ARRAY) ||
        PMIX_CHECK_KEY(entry, PMIX_APP_INFO_ARRAY) ||
        PMIX_CHECK_KEY(entry, PMIX_NODE_INFO_ARRAY) ||
        PMIX_CHECK_KEY(entry, PMIX_SESSION_INFO_ARRAY) ||
        PMIX_CHECK_KEY(entry, PMIX_PROC_INFO_ARRAY) ||
        PMIX_CHECK_KEY(entry, PMIX_QUALIFIED_VALUE) ||
        PMIX_CHECK_KEY(entry, PMIX_MODEL_LIBRARY_NAME) ||
        PMIX_CHECK_KEY(entry, PMIX_PROGRAMMING_MODEL) ||
        PMIX_CHECK_KEY(entry, PMIX_MODEL_LIBRARY_VERSION) ||
        PMIX_CHECK_KEY(entry, PMIX_PERSONALITY)) {
        return true;
    }
    /* the three realm tests the registration path applies to a lone
     * key, so that an update classifies a key exactly as the
     * registration that first stored it did */
    return pmix_check_session_info(entry->key) ||
           pmix_check_node_info(entry->key) ||
           pmix_check_app_info(entry->key);
}

static bool add_job_update(pmix_info_t **array, size_t *n,
                           pmix_info_t *entry)
{
    pmix_info_t *tmp;
    size_t i;

    if (0 == strlen(entry->key)) {
        return true;
    }
    if (pmix_server_job_update_is_elsewhere(entry)) {
        return true;
    }
    for (i = 0; i < *n; i++) {
        if (PMIX_CHECK_KEY(&(*array)[i], entry->key)) {
            memcpy(&(*array)[i], entry, sizeof(pmix_info_t));
            return true;
        }
    }
    tmp = (pmix_info_t *) realloc(*array, (*n + 1) * sizeof(pmix_info_t));
    if (NULL == tmp) {
        return false;
    }
    *array = tmp;
    memcpy(&(*array)[*n], entry, sizeof(pmix_info_t));
    *n += 1;
    return true;
}

/* The PMIX_USER_GRPIDS a job's registration gives for its owner - at the
 * top level, or in a PMIX_JOB_INFO_ARRAY - registered as that user's
 * groups */
static pmix_status_t owner_groups(uid_t owner, const pmix_info_t *info, size_t ninfo,
                                   gid_t **gids, size_t *ngids, bool *given)
{
    const pmix_info_t *iptr;
    pmix_data_array_t *da;
    size_t n, m;
    pmix_status_t rc;

    *gids = NULL;
    *ngids = 0;
    *given = false;
    for (n = 0; NULL != info && n < ninfo; n++) {
        iptr = NULL;
        if (PMIX_CHECK_KEY(&info[n], PMIX_USER_GRPIDS)) {
            iptr = &info[n];
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO_ARRAY) &&
                   PMIX_DATA_ARRAY == info[n].value.type &&
                   NULL != (da = info[n].value.data.darray) && PMIX_INFO == da->type &&
                   NULL != da->array) {
            for (m = 0; m < da->size; m++) {
                if (PMIX_CHECK_KEY(&((pmix_info_t *) da->array)[m], PMIX_USER_GRPIDS)) {
                    iptr = &((pmix_info_t *) da->array)[m];
                    break;
                }
            }
        }
        if (NULL == iptr) {
            continue;
        }
        rc = pmix_server_gids_from_value(&iptr->value, gids, ngids);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        /* the most pmix_server_user_register keeps - for a user whose
         * groups it keeps at all: root's and our own are never needed */
        if (0 != owner && geteuid() != owner && UINT16_MAX < *ngids) {
            free(*gids);
            *gids = NULL;
            *ngids = 0;
            return PMIX_ERR_BAD_PARAM;
        }
        *given = true;
        return PMIX_SUCCESS;
    }
    return PMIX_SUCCESS;
}

static pmix_status_t release_nspace(pmix_proc_t *proc, pmix_user_gate_t *gate);

/* Whether a namespace's job data includes PMIX_JOB_SIZE, given at the
 * top level of the array or inside a PMIX_JOB_INFO_ARRAY */
static bool carries_job_size(const pmix_info_t *info, size_t ninfo)
{
    const pmix_info_t *iptr;
    size_t n, m, nj;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_SIZE)) {
            return true;
        }
        if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO_ARRAY) &&
            pmix_server_valid_darray(&info[n], PMIX_INFO, 0)) {
            iptr = (const pmix_info_t *) info[n].value.data.darray->array;
            nj = info[n].value.data.darray->size;
            for (m = 0; m < nj; m++) {
                if (PMIX_CHECK_KEY(&iptr[m], PMIX_JOB_SIZE)) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* Whether an update carries a PMIX_JOB_INFO_ARRAY */
static bool carries_job_array(const pmix_info_t *info, size_t ninfo)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO_ARRAY)) {
            return true;
        }
    }
    return false;
}

/* The ranks of a namespace still expected here: registered, and not lost */
static size_t count_live(pmix_namespace_t *nptr)
{
    pmix_rank_info_t *rinfo;
    size_t live = 0;

    PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {
        if (!rinfo->lost) {
            ++live;
        }
    }
    return live;
}

/* Room is kept by the growth that made it, because a collective counted
 * between two growths waits for the first one's ranks and not the
 * second's - so a rank filling room, and room an update drops, each have
 * to say which growth they belong to. Slots of one growth are alike; the
 * ranks are not named, so a growth is a count.
 *
 * Room is filled oldest first and dropped newest first. Either order would
 * keep the books, since each slot carries its growth wherever it is taken
 * from; this one leaves the collectives counted earliest - the ones waiting
 * longest - with the most of their room filled.
 *
 * The procs a namespace's own registration counted are not room: every
 * collective that counted the namespace counted them, they arrive through
 * pmix_server_rank_added without a growth of their own, and an update
 * that drops them takes them from every such collective. */
static pmix_grow_room_t *room_add(pmix_namespace_t *nptr, size_t n)
{
    pmix_grow_room_t *gr;

    gr = PMIX_NEW(pmix_grow_room_t);
    if (NULL == gr) {
        return NULL;
    }
    /* a collective counted before this does not wait for the ranks the
     * growth adds - see pmix_server_rank_added */
    gr->epoch = ++pmix_server_globals.grow_epoch;
    gr->n = n;
    pmix_list_append(&nptr->room, &gr->super);
    nptr->grow_room += n;
    return gr;
}

/* Fill one slot of room, oldest first. Returns false when there is none */
static bool room_take(pmix_namespace_t *nptr, uint32_t *epoch)
{
    pmix_grow_room_t *gr;

    gr = (pmix_grow_room_t *) pmix_list_get_first(&nptr->room);
    if (gr == (pmix_grow_room_t *) pmix_list_get_end(&nptr->room)) {
        return false;
    }
    *epoch = gr->epoch;
    --gr->n;
    --nptr->grow_room;
    if (0 == gr->n) {
        pmix_list_remove_item(&nptr->room, &gr->super);
        PMIX_RELEASE(gr);
    }
    return true;
}

/* Drop n procs that have not arrived from the count, newest growth first,
 * then those of the namespace's own registration. Each is taken out of
 * every collective that counted it - see pmix_server_trk_room_dropped */
static void room_drop(pmix_namespace_t *nptr, size_t n)
{
    pmix_grow_room_t *gr;
    size_t k;

    while (0 < n) {
        gr = (pmix_grow_room_t *) pmix_list_get_last(&nptr->room);
        if (gr == (pmix_grow_room_t *) pmix_list_get_end(&nptr->room)) {
            /* the registration's own: every collective counted these */
            pmix_server_trk_room_dropped(nptr->nspace, 0, n);
            pmix_server_grp_room_dropped(nptr->nspace, 0, n);
            return;
        }
        k = (gr->n < n) ? gr->n : n;
        pmix_server_trk_room_dropped(nptr->nspace, gr->epoch, k);
        pmix_server_grp_room_dropped(nptr->nspace, gr->epoch, k);
        gr->n -= k;
        nptr->grow_room -= k;
        n -= k;
        if (0 == gr->n) {
            pmix_list_remove_item(&nptr->room, &gr->super);
            PMIX_RELEASE(gr);
        }
    }
}

/* After a rank has filled room: is everyone the count names here? */
static void room_filled(pmix_namespace_t *nptr)
{
    if (0 < nptr->grow_room) {
        nptr->all_registered = false;
        return;
    }
    nptr->all_registered = (count_live(nptr) >= nptr->nlocalprocs);
}

/* The local count an update states (a non-negative nlocalprocs with
 * PMIX_NSPACE_UPDATE): how many of the job's processes this node has once
 * the update is carried out - a restart that maps processes onto this node,
 * or off it, changes it.
 *
 * The ranks that are not yet here - restarting, or new - are room, filled
 * as each is registered or reconnects (pmix_server_rank_added, and
 * count_back_in for a rank coming back), so a rank the count already names
 * is not counted a second time when it arrives, whichever comes first.
 * Ranks that are still here count whatever the update says: each leaves
 * when the host deregisters it (pmix_server_rank_lost), and lowering the
 * count for it here as well would take it out twice. So a count below the
 * ranks still here only drops the room.
 *
 * Room the count drops is taken out of the collectives that counted it,
 * which would otherwise wait for a rank that is not coming. One left with
 * every participant it still counts may now complete; the caller's sweep
 * hands it on. */
static void set_local_count(pmix_namespace_t *nptr, size_t count)
{
    size_t live, unfilled, want;

    live = count_live(nptr);
    if (count < live) {
        count = live;
    }
    unfilled = (nptr->nlocalprocs > live) ? nptr->nlocalprocs - live : 0;
    want = count - live;
    if (want > unfilled && NULL == room_add(nptr, want - unfilled)) {
        /* the count cannot be raised, so leave it as it was rather than
         * name ranks no collective can account for */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    /* settled before any room is dropped: a collective the drop
     * completes is handed on with the count as it now stands */
    nptr->nlocalprocs = count;
    nptr->all_registered = (0 == want);
    if (want < unfilled) {
        room_drop(nptr, unfilled - want);
    }
}

/* A rank counted out is expected again: it fills room an update or a
 * registration of the namespace made for it, or else adds one.
 *
 * Either way a collective counted while the rank was out has no place for
 * it - the rank was neither in its count nor, once the host deregistered
 * it, on its excluded list - so it is treated exactly as a rank added to
 * the job: such a collective lists it as excluded, and counts it in only
 * if it does call. Without that, its call took the place of a participant
 * that had not called, and the collective completed short. Room made by a
 * growth (set_local_count, or a registration of the namespace) numbers the
 * growth, and a collective counted since then has the rank in it. */
static void count_back_in(pmix_namespace_t *nptr, pmix_rank_info_t *info)
{
    pmix_proc_t proc;

    if (SIZE_MAX == nptr->nlocalprocs) {
        return;
    }
    if (room_take(nptr, &info->grow_epoch)) {
        room_filled(nptr);
    } else {
        ++nptr->nlocalprocs;
        info->grow_epoch = ++pmix_server_globals.grow_epoch;
    }
    PMIX_LOAD_PROCID(&proc, nptr->nspace, info->pname.rank);
    pmix_server_trk_rank_added(&proc, info->grow_epoch);
    pmix_server_grp_rank_added(&proc, info->grow_epoch);
}

static void no_job_size(const char *nspace)
{
    pmix_show_help("help-pmix-server.txt", "register-nspace-no-job-size", true, nspace);
}

/* The session a job description names: a PMIX_SESSION_ID at the top level
 * of the array, or as an element of a PMIX_SESSION_INFO_ARRAY. Returns
 * PMIX_ERR_NOT_FOUND when it names none, and PMIX_ERR_BAD_PARAM for an
 * identifier that is not a number */
static pmix_status_t named_session(const pmix_info_t *info, size_t ninfo, uint32_t *sid)
{
    const pmix_info_t *iptr;
    size_t n, m, ns;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_ID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, sid, PMIX_UINT32)) {
                return PMIX_ERR_BAD_PARAM;
            }
            return PMIX_SUCCESS;
        }
        if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_INFO_ARRAY) &&
            pmix_server_valid_darray(&info[n], PMIX_INFO, 0)) {
            iptr = (const pmix_info_t *) info[n].value.data.darray->array;
            ns = info[n].value.data.darray->size;
            for (m = 0; m < ns; m++) {
                if (PMIX_CHECK_KEY(&iptr[m], PMIX_SESSION_ID)) {
                    if (PMIX_SUCCESS != PMIx_Value_get_number(&iptr[m].value, sid,
                                                              PMIX_UINT32)) {
                        return PMIX_ERR_BAD_PARAM;
                    }
                    return PMIX_SUCCESS;
                }
            }
        }
    }
    return PMIX_ERR_NOT_FOUND;
}

/* Record the session a job's first description names, so that an update
 * can find it - the datastores bind the job to it, but nothing here could
 * ask them which one it is */
static void record_session(pmix_namespace_t *nptr, const pmix_info_t *info, size_t ninfo)
{
    uint32_t sid;

    if (PMIX_SUCCESS == named_session(info, ninfo, &sid)) {
        nptr->sessionid = sid;
    }
}

/* Whether the session value "entry" differs from what the server holds for
 * the namespace's session - read through the namespace, which answers a
 * session key from the session the job is bound to */
static bool session_value_changed(const char *nspace, const pmix_info_t *entry)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t opt;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool changed = true;

    PMIX_INFO_LOAD(&opt, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_LOAD_PROCID(&proc, nspace, PMIX_RANK_WILDCARD);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &proc;
    cb.key = (char *) entry->key;
    cb.scope = PMIX_INTERNAL;
    cb.info = &opt;
    cb.ninfo = 1;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    cb.info = NULL;
    cb.ninfo = 0;
    cb.key = NULL;
    if (PMIX_SUCCESS == rc) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (kv != (pmix_kval_t *) pmix_list_get_end(&cb.kvs) && NULL != kv->value &&
            PMIX_EQUAL == PMIx_Value_compare(kv->value, (pmix_value_t *) &entry->value)) {
            changed = false;
        }
    }
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&opt);
    return changed;
}

/* Gather the session values an update carries - session-realm keys given
 * alone, in a PMIX_SESSION_INFO_ARRAY, or among the job's values in a
 * PMIX_JOB_INFO_ARRAY - that differ from what the job's session holds, as
 * a shallow array for PMIX_GDS_ADD_SESSION. A session identifier, if given
 * at the top level or in a session array, must be the job's own session: a
 * job does not move from one session to another. One in a job array names
 * nothing, as at registration, and is passed over. Other contents of a
 * session array, such as its node arrays, are not revised here, as before.
 * Nothing is changed by this; it is checked before the update applies
 * anything. */
static pmix_status_t collect_session_update(pmix_namespace_t *nptr, const pmix_info_t *info,
                                            size_t ninfo, pmix_info_t **out, size_t *nout)
{
    const pmix_info_t *iptr, *entries;
    pmix_info_t *array = NULL;
    size_t n, m, nentries, ncand = 0, nkeep = 0;
    uint32_t sid;
    bool injob;

    *out = NULL;
    *nout = 0;

    /* two passes over the same entries: count, then fill */
    for (int pass = 0; pass < 2; pass++) {
        for (n = 0; n < ninfo; n++) {
            injob = false;
            if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_INFO_ARRAY)) {
                if (!pmix_server_valid_darray(&info[n], PMIX_INFO, 0)) {
                    return PMIX_ERR_BAD_PARAM;
                }
                entries = (const pmix_info_t *) info[n].value.data.darray->array;
                nentries = info[n].value.data.darray->size;
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO_ARRAY)) {
                /* a session value placed among the job's belongs to the
                 * session, as gds/hash files it at registration. A
                 * malformed job array is passed over here, as the
                 * update's job-level walk passes over it */
                if (!pmix_server_valid_darray(&info[n], PMIX_INFO, 0)) {
                    continue;
                }
                entries = (const pmix_info_t *) info[n].value.data.darray->array;
                nentries = info[n].value.data.darray->size;
                injob = true;
            } else {
                entries = &info[n];
                nentries = 1;
            }
            for (m = 0; m < nentries; m++) {
                iptr = &entries[m];
                if (PMIX_CHECK_KEY(iptr, PMIX_SESSION_ID)) {
                    if (0 == pass && !injob) {
                        if (PMIX_SUCCESS != PMIx_Value_get_number(&iptr->value, &sid, PMIX_UINT32)) {
                            return PMIX_ERR_BAD_PARAM;
                        }
                        if (sid != nptr->sessionid) {
                            char its[32];

                            if (UINT32_MAX == nptr->sessionid) {
                                snprintf(its, sizeof(its), "none named");
                            } else {
                                snprintf(its, sizeof(its), "%u",
                                         (unsigned) nptr->sessionid);
                            }
                            pmix_show_help("help-pmix-server.txt",
                                           "register-nspace-update-session", true,
                                           nptr->nspace, (unsigned) sid, its);
                            return PMIX_ERR_BAD_PARAM;
                        }
                    }
                    continue;
                }
                if (!pmix_check_session_info(iptr->key)) {
                    continue;
                }
                if (0 == pass) {
                    ++ncand;
                } else if (session_value_changed(nptr->nspace, iptr)) {
                    memcpy(&array[nkeep], iptr, sizeof(pmix_info_t));
                    ++nkeep;
                }
            }
        }
        if (0 == pass) {
            if (0 == ncand) {
                return PMIX_SUCCESS;
            }
            array = (pmix_info_t *) calloc(ncand, sizeof(pmix_info_t));
            if (NULL == array) {
                return PMIX_ERR_NOMEM;
            }
        }
    }
    if (0 == nkeep) {
        free(array);
        return PMIX_SUCCESS;
    }
    /* A job whose registration named no session (PMIX_SESSION_ID is
     * required, but a host may omit it) holds its session values alone:
     * UINT32_MAX is not a session, so there is no session to apply a
     * revision to. A changed value is refused rather than dropped, so the
     * host learns the change was not made */
    if (UINT32_MAX == nptr->sessionid) {
        pmix_show_help("help-pmix-server.txt", "register-nspace-update-no-session", true,
                       nptr->nspace, array[0].key);
        free(array);
        return PMIX_ERR_BAD_PARAM;
    }
    *out = array;
    *nout = nkeep;
    return PMIX_SUCCESS;
}

/* Revise what we hold for a namespace that is already registered - the
 * body of an update (PMIX_NSPACE_UPDATE), and of a registration of a
 * namespace this server already holds the job data of. Changed values are
 * stored and pushed to the clients already running; restated ones change
 * nothing. */
static pmix_status_t update_job_data(pmix_setup_caddy_t *cd, pmix_namespace_t *nptr)
{
    pmix_gds_base_module_t *gds;
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_info_t *iptr, *jupdates = NULL, *all = NULL, *session = NULL;
    size_t i, m, ninfo, njupdates = 0, nall, nsession = 0;
    pmix_kval_t *kv;
    pmix_proc_t proc;
    pmix_list_t layout;
    bool first;

    /* constructed up front: every exit runs through "done" */
    PMIX_CONSTRUCT(&layout, pmix_list_t);

    /* A namespace that has its job data revises it here, and an update's
     * session values go to the job's session - gathered, and checked,
     * before anything is changed. One registered without its data
     * (PMIX_REGISTER_NODATA) is not yet bound to a session: the first
     * job data it is given is cached as a registration's is */
    first = !nptr->job_info_recvd;
    if (!first) {
        rc = collect_session_update(nptr, cd->info, cd->ninfo, &session, &nsession);
        if (PMIX_SUCCESS != rc) {
            goto done;
        }
    }

    /* this is just an update, so we store it
     * in our hash datastore until someone
     * requests it */
    gds = pmix_globals.mypeer->nptr->compat.gds;
    /* Deliberately NOT gated on gds->store.
     *
     * Only two of the arms below call it; the rest collect job-level
     * values for the fan-out afterwards, which does not use gds at
     * all. Gating the whole walk on that slot meant a module that
     * leaves it NULL - and gds/shmem3 does - collected nothing,
     * fanned out nothing and returned PMIX_SUCCESS, so the host's
     * update silently did nothing. That we are assigned "hash"
     * today, and hash has a store, is a coincidence the neighbouring
     * file already warns about relying on. */
    {
        /* default the target to the job level. A PMIX_PROC_INFO_ARRAY
         * narrows it to the rank that array describes, but the other
         * arms below are job-level updates that carry no rank of their
         * own - and they used to store against whatever this variable
         * happened to hold, which was stack garbage unless a proc-info
         * array had come earlier in the same call */
        PMIX_LOAD_PROCID(&proc, cd->proc.nspace, PMIX_RANK_WILDCARD);
        for (i=0; i < cd->ninfo; i++) {
            if (PMIX_CHECK_KEY(&cd->info[i], PMIX_PROC_INFO_ARRAY)) {
                /* part of the job's layout - see below */
                continue;
            } else if (PMIX_CHECK_KEY(&cd->info[i], PMIX_GROUP_CONTEXT_ID)) {
                if (NULL == gds || NULL == gds->store) {
                    rc = PMIX_ERR_NOT_SUPPORTED;
                    PMIX_ERROR_LOG(rc);
                    goto done;
                }
                PMIX_KVAL_NEW(kv, cd->info[i].key);
                if (PMIX_UNLIKELY(NULL == kv)) {
                    rc = PMIX_ERR_NOMEM;
                    goto done;
                }
                PMIX_VALUE_XFER(rc, kv->value, &cd->info[i].value);
                if (PMIX_SUCCESS == rc) {
                    /* capture the store's own status - it was being
                     * discarded, leaving the check below to re-read the
                     * transfer's result and report success for a store
                     * that had failed */
                    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_GLOBAL, kv);
                }
                PMIX_RELEASE(kv); // maintain refcount
                if (PMIX_SUCCESS != rc) {
                    goto done;
                }
            } else if (PMIX_CHECK_KEY(&cd->info[i], PMIX_JOB_INFO_ARRAY)) {
                if (nptr->job_info_recvd) {
                    /* We already hold this namespace's job-level
                     * info, so this is a RESTATEMENT of it rather
                     * than the first word - which is one of the two
                     * shapes an update is allowed to take (see
                     * PMIx_server_register_nspace(3)). Treat its
                     * contents as job-level updates: the datastores
                     * drop every entry that matches what they already
                     * answer, so restating an unchanged description
                     * reaches the end of this and does nothing.
                     *
                     * Dropping it here instead is what made this API
                     * unable to update job data at all - the very
                     * thing an update exists for. */
                    if (pmix_server_valid_darray(&cd->info[i], PMIX_INFO, 0)) {
                        iptr = (pmix_info_t *) cd->info[i].value.data.darray->array;
                        ninfo = cd->info[i].value.data.darray->size;
                        for (m = 0; m < ninfo; m++) {
                            /* add_job_update() drops the leading
                             * nspace entry, and everything else this
                             * array may carry that is not a job-level
                             * value - see job_update_is_elsewhere() */
                            if (!add_job_update(&jupdates, &njupdates,
                                                &iptr[m])) {
                                rc = PMIX_ERR_NOMEM;
                                goto done;
                            }
                        }
                    }
                    continue;
                }
                // first entry is the nspace, followed by the job info
                PMIX_GDS_CACHE_JOB_INFO(rc, pmix_globals.mypeer, nptr, cd->info, cd->ninfo);
                if (PMIX_SUCCESS != rc) {
                    goto done;
                }
                /* record it, or the guard above never fires on this
                 * path - only a prior full registration set the flag,
                 * so a second update carrying job info cached the whole
                 * array all over again */
                nptr->job_info_recvd = true;
                record_session(nptr, cd->info, cd->ninfo);
            } else {
                /* A plain job-level key. This arm did not exist, so
                 * every such entry was silently dropped - which is
                 * why an update sent this way appeared to do nothing
                 * whatever the host passed. */
                if (!add_job_update(&jupdates, &njupdates, &cd->info[i])) {
                    rc = PMIX_ERR_NOMEM;
                    goto done;
                }
            }
        }
    }
    /* Push whatever job-level values this update carried into EVERY
     * module that holds this namespace, and let them tell the
     * clients already reading it.
     *
     * A fan-out rather than a store through one module, for the
     * reason PMIX_GDS_ADD_JOB_DATA exists: a server assigns itself
     * hash, so its own copy of a namespace's job data lives there,
     * while the segments its local clients read are shmem3's. The
     * arms above reach only the first of those, so an update sent
     * this way could never reach a client's own datastore. */
    /* The job's layout - where its processes are, and what is known
     * about each node, app and process - from the maps and arrays this
     * carries. Those are not job-level values, and no datastore can tell
     * on its own what a revised map changes; the server works it out,
     * against what it holds, as the entries that differ. See
     * pmix_server_job_layout.c. */
    rc = pmix_server_job_layout_update(nptr, cd->info, cd->ninfo, &layout);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    nall = njupdates + pmix_list_get_size(&layout);
    if (0 < nall) {
        pmix_status_t urc;
        pmix_infolist_t *il;

        /* shallow, like jupdates: the entries stay owned where they are */
        all = (pmix_info_t *) calloc(nall, sizeof(pmix_info_t));
        if (NULL == all) {
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        if (0 < njupdates) {
            memcpy(all, jupdates, njupdates * sizeof(pmix_info_t));
        }
        m = njupdates;
        PMIX_LIST_FOREACH (il, &layout, pmix_infolist_t) {
            memcpy(&all[m], &il->info, sizeof(pmix_info_t));
            m++;
        }
        PMIX_GDS_ADD_JOB_DATA(urc, cd->proc.nspace, all, nall);
        if (PMIX_SUCCESS != urc) {
            PMIX_ERROR_LOG(urc);
            rc = urc;
            goto done;
        }
    }
    /* The session values that changed, applied to the job's session as
     * PMIx_server_register_session applies them - which also tells the
     * clients already running, of this job and of any other in the
     * session */
    if (0 < nsession) {
        PMIX_GDS_ADD_SESSION(rc, nptr->sessionid, session, nsession);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }
    rc = PMIX_SUCCESS;

done:
    /* borrowed views of cd->info and of the layout list, so the arrays
     * go and their entries do not */
    if (NULL != jupdates) {
        free(jupdates);
    }
    if (NULL != session) {
        free(session);
    }
    if (NULL != all) {
        free(all);
    }
    PMIX_LIST_DESTRUCT(&layout);
    return rc;
}

/* A job is one user's and one group's - see _register_client - and a
 * registration said otherwise. Tell the host which process, and whose */
/* ogid is (gid_t) -1 when the job's group has not been given yet */
static void owner_mismatch(const char *api, const char *nspace, pmix_rank_t rank, uid_t puid,
                           gid_t pgid, uid_t ouid, gid_t ogid)
{
    char group[64];

    if ((gid_t) -1 == ogid) {
        pmix_snprintf(group, sizeof(group), "not yet given");
    } else {
        pmix_snprintf(group, sizeof(group), "%lu", (unsigned long) ogid);
    }
    pmix_show_help("help-pmix-server.txt", "job-owner-mismatch", true, api,
                   pmix_globals.hostname, nspace, (unsigned) rank, (unsigned long) puid,
                   (unsigned long) pgid, (unsigned long) ouid, group);
}

static void _register_nspace(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_namespace_t *nptr, *tmp;
    pmix_status_t rc;
    size_t i;
    bool all_def;
    pmix_server_trkr_t *trk;
    pmix_namespace_t *ns;
    pmix_trkr_caddy_t *tcd;
    pmix_proc_t proc;
    size_t prev_nlocal;
    pmix_grow_room_t *grown = NULL;
    pmix_rank_info_t *misfit;
    pmix_access_t named;
    pmix_access_change_t change;
    gid_t *ogids = NULL;
    size_t nogids = 0;
    bool change_held = false, ogids_given = false, takeback;
    bool nodata, reregistered;
    bool prev_all_reg;
    pmix_info_t *hostinfo, *resolved = NULL, *filtered = NULL;
    size_t nhostinfo, nresolved = 0, nfiltered, nupdate;
    bool created = false, update, update_given, counted = false;

    PMIX_ACQUIRE_OBJECT(cd);

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server _register_nspace %s",
                        cd->proc.nspace);

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* a user or group the host gave by name is resolved here, and only the
     * number is used from here on. The host's array is not ours to change,
     * so work from a resolved copy and give the host its own back below */
    hostinfo = cd->info;
    nhostinfo = cd->ninfo;
    rc = pmix_server_normalize_ids(cd->info, cd->ninfo, &resolved, &nresolved);
    if (PMIX_SUCCESS != rc) {
        goto release;
    }
    if (NULL != resolved) {
        cd->info = resolved;
        cd->ninfo = nresolved;
    }

    nodata = false;
    nupdate = 0;
    update_given = false;
    update = false;
    for (i = 0; i < cd->ninfo; i++) {
        if (PMIX_CHECK_KEY(&cd->info[i], PMIX_REGISTER_NODATA)) {
            nodata = true;
        } else if (PMIX_CHECK_KEY(&cd->info[i], PMIX_NSPACE_UPDATE)) {
            if (PMIX_BOOL != cd->info[i].value.type &&
                PMIX_UNDEF != cd->info[i].value.type) {
                rc = PMIX_ERR_BAD_PARAM;
                goto release;
            }
            update_given = true;
            update = PMIX_INFO_TRUE(&cd->info[i]);
            ++nupdate;
        }
    }

    /* PMIX_NSPACE_UPDATE says whether this call is an update. A negative
     * nlocalprocs also makes it one - the deprecated form, still
     * accepted. The attribute given false with a negative count is a
     * conflict and is refused */
    if (0 > cd->nlocalprocs) {
        if (update_given && !update) {
            pmix_show_help("help-pmix-server.txt", "register-nspace-update-conflict", true,
                           cd->proc.nspace, cd->nlocalprocs);
            rc = PMIX_ERR_BAD_PARAM;
            goto release;
        }
        update = true;
    }

    /* The attribute is a directive to this call, not job data: work from
     * a view of the array without it, so it is not stored for the job.
     * The entries are shared with the array they came from */
    if (0 < nupdate) {
        if (nupdate < cd->ninfo) {
            filtered = (pmix_info_t *) malloc((cd->ninfo - nupdate) * sizeof(pmix_info_t));
            if (NULL == filtered) {
                rc = PMIX_ERR_NOMEM;
                goto release;
            }
        }
        nfiltered = 0;
        for (i = 0; i < cd->ninfo; i++) {
            if (!PMIX_CHECK_KEY(&cd->info[i], PMIX_NSPACE_UPDATE)) {
                memcpy(&filtered[nfiltered], &cd->info[i], sizeof(pmix_info_t));
                ++nfiltered;
            }
        }
        cd->info = filtered;
        cd->ninfo = nfiltered;
    }

    /* A registration that carries the job's data must include the job's
     * size. Checked before anything is changed, so a refused registration
     * leaves whatever the server held for the name as it was */
    if (!update && !nodata && !carries_job_size(cd->info, cd->ninfo)) {
        no_job_size(cd->proc.nspace);
        rc = PMIX_ERR_BAD_PARAM;
        goto release;
    }

    /* see if we already have this nspace */
    nptr = NULL;
    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, cd->proc.nspace)) {
            nptr = tmp;
            break;
        }
    }
    /* A self-started tool chose this name for itself - or the host gave
     * it the name while deciding on the tool, which is then the tool's.
     * The host registering the name in full is registering a job of its
     * own, and the name is the host's to give: take it back. Everything
     * the tool's namespace holds goes - its ranks, its data, and the
     * connections of any tool process still in it, which are closed - and
     * the host's job is built fresh, as though the name had been free. A
     * tool that took a job's name first therefore never becomes one of
     * the job's processes, and a stale namespace left by a tool that has
     * gone is simply replaced. An update revises what the tool's
     * namespace holds, as for any other */
    takeback = (NULL != nptr && nptr->self_started && !update);
    if (update) {
        /* An update revises what we already hold. If we hold nothing
         * for this namespace, there is nothing to revise - and a
         * namespace made for it would be one this server was never told
         * about, left on pmix_globals.nspaces for the life of the
         * process, describing nothing, while the host is told its update
         * succeeded. A typo'd namespace is then indistinguishable from a
         * namespace that was actually updated. Say what is true: not
         * registered is exactly what PMIX_ERR_NOT_FOUND says. A
         * placeholder that only clients made is taken off the list, as
         * it always was.
         *
         * Not so a self-started tool's namespace, which the host never
         * registered but which is there all the same - its tools are in
         * it, and an update for them (the endpoints of a connect they are
         * part of, say) is one it holds */
        if (NULL == nptr ||
            (!nptr->job_info_recvd && SIZE_MAX == nptr->nlocalprocs && !nptr->self_started)) {
            if (NULL != nptr) {
                pmix_list_remove_item(&pmix_globals.nspaces, &nptr->super);
                PMIX_RELEASE(nptr);
            }
            rc = PMIX_ERR_NOT_FOUND;
            goto release;
        }
        /* An update that brings the job data of a namespace registered
         * without it (PMIX_REGISTER_NODATA) must include the job's size,
         * as a full registration must */
        if (!nptr->job_info_recvd && carries_job_array(cd->info, cd->ninfo) &&
            !carries_job_size(cd->info, cd->ninfo)) {
            no_job_size(cd->proc.nspace);
            rc = PMIX_ERR_BAD_PARAM;
            goto release;
        }
    }
    /* Everything the registration says about who owns the job, who else
     * may access it, and the owner's groups is read and checked before
     * anything is changed - the tool's namespace taken back included - so
     * a refused registration leaves what the server held as it was. An
     * owner that is not the user and group of the processes already
     * registered for the job is refused too: a job is one user's - see
     * docs/hosts/access-control.rst. Checked against a job being taken
     * back as against a new one, since none of its processes stay */
    misfit = NULL;
    rc = pmix_server_access_prepare(takeback ? NULL : nptr, cd->info, cd->ninfo, &change,
                                    &misfit, &named);
    if (PMIX_SUCCESS != rc) {
        if (NULL != misfit) {
            owner_mismatch("PMIx_server_register_nspace", cd->proc.nspace, misfit->pname.rank,
                           misfit->uid, misfit->gid, named.uid, named.gid);
        } else {
            PMIX_ERROR_LOG(rc);
        }
        goto release;
    }
    change_held = true;
    /* the groups the job's owner belongs to, if the host says - the
     * library never looks them up. Without them, the owner's access to
     * other jobs is judged by the one group its requests are made under.
     * Read only for a job that will have an owner, as they always were.
     * (A registration that gives nothing has no groups to read.) */
    if (!change.empty && PMIX_OWNER_UNKNOWN != change.acc.source) {
        rc = owner_groups(change.acc.uid, cd->info, cd->ninfo, &ogids, &nogids, &ogids_given);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto release;
        }
    }
    if (takeback) {
        PMIX_LOAD_PROCID(&proc, cd->proc.nspace, PMIX_RANK_WILDCARD);
        pmix_output_verbose(2, pmix_server_globals.base_output,
                            "pmix:server _register_nspace %s - taking the name back from "
                            "a self-started tool", cd->proc.nspace);
        (void) release_nspace(&proc, NULL);
        nptr = NULL;
    }
    if (NULL == nptr) {
        nptr = PMIX_NEW(pmix_namespace_t);
        if (NULL == nptr) {
            rc = PMIX_ERR_NOMEM;
            goto release;
        }
        nptr->nspace = strdup(cd->proc.nspace);
        if (NULL == nptr->nspace) {
            /* do not put a nameless namespace on the global list - every
             * lookup in this directory strcmp's that member, so it would
             * turn a transient allocation failure into a permanent
             * segfault of the progress thread */
            PMIX_RELEASE(nptr);
            rc = PMIX_ERR_NOMEM;
            goto release;
        }
        pmix_list_append(&pmix_globals.nspaces, &nptr->super);
        created = true;
    }
    pmix_server_access_apply(nptr, &change);
    change_held = false;
    if (ogids_given) {
        rc = pmix_server_user_register(nptr->access.uid, ogids, nogids);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            if (created) {
                pmix_list_remove_item(&pmix_globals.nspaces, &nptr->super);
                PMIX_RELEASE(nptr);
            }
            goto release;
        }
    }
    if (update) {
        /* A count with the update is the job's number of processes on
         * this node from now on; a negative one leaves it as it is. A
         * self-started tool's namespace has no count to set */
        counted = (0 <= cd->nlocalprocs && SIZE_MAX != nptr->nlocalprocs &&
                   !nptr->self_started);
        rc = update_job_data(cd, nptr);
        /* the counts stand for the job as it is now described */
        nptr->was_all_here = false;
        if (PMIX_SUCCESS != rc || !counted) {
            goto release;
        }
        /* only once the update has been applied: dropping room can hand
         * a collective on, which cannot be taken back if the update then
         * failed */
        set_local_count(nptr, (size_t) cd->nlocalprocs);
        /* a collective may have been waiting on room the count dropped,
         * or have a wildcard to count again */
        goto sweep;
    }
    /* remember whether this namespace's local-process count was already
     * known, because that is exactly the question "has any live tracker
     * already counted it?" - pmix_server_new_tracker counts a namespace
     * only when the count is known, and every tracker in the list was
     * created before this call */
    prev_nlocal = nptr->nlocalprocs;
    prev_all_reg = nptr->all_registered;

    /* A namespace whose count and job data we already hold, registered
     * again: the host is restating the job, usually because it has
     * changed - grown onto this node, say. Its data is applied as an
     * update would apply it, so that what changed reaches the clients
     * already running - building it afresh reaches neither them nor, for
     * a datastore that publishes a job's data once, the clients still to
     * come. Its count may raise ours; it never lowers it - a rank leaves
     * when the host deregisters it, which is what takes it out of the
     * count, and lowering it here as well would take it out twice. The
     * ranks registered next fill the room it made (see
     * pmix_server_rank_added). */
    reregistered = (SIZE_MAX != prev_nlocal && nptr->job_info_recvd);
    if (reregistered) {
        if ((size_t) cd->nlocalprocs > nptr->nlocalprocs) {
            grown = room_add(nptr, (size_t) cd->nlocalprocs - nptr->nlocalprocs);
            if (NULL == grown) {
                rc = PMIX_ERR_NOMEM;
                goto release;
            }
            nptr->nlocalprocs = cd->nlocalprocs;
            /* a collective naming the new ranks one by one cannot be
             * counted until they are registered */
            nptr->all_registered = false;
        }
    } else {
        nptr->nlocalprocs = cd->nlocalprocs;
        /* see if we already have everyone */
        if (nptr->nlocalprocs == pmix_list_get_size(&nptr->ranks)) {
            nptr->all_registered = true;
        }
    }

    /* PMIX_REGISTER_NODATA suppresses the *data* half of this call and
     * nothing else. It pre-registers a namespace whose job data will
     * follow later - but it still carries nlocalprocs, and that count is
     * precisely what a pending collective, a parked direct-modex request,
     * or a blocked group definition is waiting on. Returning here skipped
     * the sweep below, so a host that registered its clients first and
     * then pre-registered the namespace set all_registered and told
     * nobody: every tracker naming this namespace stayed incomplete, and
     * the two sweeps live nowhere else (only these two handlers call
     * them), so nothing later would re-drive them. */
    if (reregistered) {
        if (!nodata) {
            rc = update_job_data(cd, nptr);
            if (PMIX_SUCCESS != rc) {
                goto restore;
            }
        }
    } else if (!nodata) {
        /* register nspace for each activate components */
        PMIX_GDS_ADD_NSPACE(rc, nptr->nspace, cd->nlocalprocs, cd->info, cd->ninfo);
        if (PMIX_SUCCESS != rc) {
            goto restore;
        }

        /* store this data in our own GDS module - we will retrieve
         * it later so it can be passed down to the launched procs
         * once they connect to us and we know what GDS module they
         * are using */
        PMIX_GDS_CACHE_JOB_INFO(rc, pmix_globals.mypeer, nptr, cd->info, cd->ninfo);
        if (PMIX_SUCCESS != rc) {
            goto restore;
        }
        // record that we recvd the job-level info for this namespace
        nptr->job_info_recvd = true;
        record_session(nptr, cd->info, cd->ninfo);

        pmix_server_iof_inherit(nptr);

        /* output files this server cannot write for the job are reported
         * now, before any of its processes run */
        pmix_iof_check_job_files(nptr);

        /* give the programming models a chance to add anything they need */
        rc = pmix_pmdl.register_nspace(nptr);
        if (PMIX_SUCCESS != rc) {
            goto restore;
        }
    }
    nptr->was_all_here = false;

sweep:
    /* check any pending trackers to see if they are
     * waiting for us. There is a slight race condition whereby
     * the host server could have spawned the local client and
     * it called back into the collective -before- our local event
     * would fire the register_client callback. Deal with that here. */
    PMIX_LIST_FOREACH (trk, &pmix_server_globals.collectives, pmix_server_trkr_t) {
        /* A tracker already handed to the host, or whose completion has
         * been driven, is spoken for - its participant set is what the
         * host was told and nothing here may change it. */
        if (trk->host_called || trk->completion_fired) {
            continue;
        }
        /* The namespace we have just been told about may add local
         * participants to this tracker, and that is true whatever
         * def_complete says. pmix_server_new_tracker cannot tell a
         * namespace with no local procs from one that has not registered
         * yet: it assumes the former, counts nothing, and still marks the
         * tracker definition-complete - so the "already complete, nothing
         * to update" test below used to skip exactly the trackers that
         * most needed repairing. The collective then went to the host
         * without those participants, and their data never reached the
         * exchange. Counting is idempotent (the tracker's nspace list is
         * the mark), so doing it here costs a walk. */
        pmix_server_trk_count_nspace(trk, nptr);
        /* if this tracker is already complete, then we
         * don't need to update it further */
        if (trk->def_complete) {
            continue;
        }
        /* "are all this tracker's namespaces registered" is a question
         * about THIS tracker, so reset it here. Hoisted above the loop it
         * carried over: one tracker naming a namespace we have not been
         * told about left the flag false for every tracker after it in
         * the list, so those were marked incomplete - and stayed that way
         * until some later registration happened to re-walk them with a
         * clean flag. Whether a collective completed therefore depended
         * on its position in the collectives list. */
        all_def = true;
        /* the fact that the tracker is here means that the tracker was
         * created in response to at least one collective call being received
         * from a participant. However, not all local participants may have
         * already called the collective. While the collective created the
         * tracker, it would not have updated the number of local participants
         * from this nspace if they specified PMIX_RANK_WILDCARD in the list of
         * participants since the host hadn't yet called "register_nspace".
         * Take care of that here */
        for (i = 0; i < trk->npcs; i++) {
            /* since we have to do this search, let's see
             * if the nspaces are all completely registered */
            if (all_def) {
                /* so far, they have all been defined - check this one */
                PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                    if (0 == strcmp(trk->pcs[i].nspace, ns->nspace)) {
                        if (SIZE_MAX == ns->nlocalprocs || !ns->all_registered) {
                            all_def = false;
                        }
                        break;
                    }
                }
            }
            /* now see if this nspace is the one we just registered */
            if (0 != strncmp(trk->pcs[i].nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
                /* if not, then we really can't say anything more about it as
                 * we have no new information about this nspace */
                continue;
            }
            /* if this request was for all participants from this nspace, then
             * we handle this case here */
            if (PMIX_RANK_WILDCARD == trk->pcs[i].rank) {
                /* Accumulate - do NOT assign. A hybrid collective names
                 * several namespaces, and pmix_server_new_tracker already
                 * added the local count of every one that was registered
                 * when the tracker was created. Assigning here discarded
                 * those, so a fence over two wildcard namespaces went up to
                 * the host as soon as the last-registered one's local procs
                 * had contributed - the rest then contributed to a tracker
                 * that no longer existed and hung on a fresh one nobody
                 * would ever complete.
                 *
                 * Guard against counting this namespace twice: only a
                 * namespace whose count was previously unknown can have
                 * been skipped by new_tracker. Record it on the tracker's
                 * nspace list as new_tracker does for the ones it counts. */
                /* pmix_server_trk_count_nspace above has already done
                 * this, idempotently - the tracker's nspace list is the
                 * ledger, and it also settles trk->local */
                continue;
            }
        }
        /* update this tracker's status */
        trk->def_complete = all_def;
        /* is this now locally completed? */
        if (pmix_server_trk_complete(trk)) {
            /* it did, so now we need to process it
             * we don't want to block someone
             * here, so kick any completed trackers into a
             * new event for processing */
            PMIX_EXECUTE_COLLECTIVE(tcd, trk, pmix_server_execute_collective);
        }
    }
    /* also check any pending local modex requests to see if
     * someone has been waiting for a request on a remote proc
     * in one of our nspaces, but we didn't know all the local procs
     * and so couldn't determine the proc was remote */
    pmix_pending_nspace_requests(nptr);
    /* and any group block whose definition was blocked on a participant
     * namespace we had not been told about */
    pmix_server_grp_check_pending();
    rc = PMIX_SUCCESS;
    goto release;

restore:
    /* The host is being told this registration failed, so the library
     * must not go on behaving as though it had. nlocalprocs is the one
     * thing this call publishes before any of the work above can fail,
     * and it is exactly what the rest of the directory reads to decide
     * that a namespace is fully known: leaving it set meant the next
     * register_client saw the count satisfied, set all_registered, swept
     * the pending collectives and handed them to the host - for a
     * namespace whose job data was never stored. Put the count, and the
     * flag derived from it above, back where they were. */
    nptr->nlocalprocs = prev_nlocal;
    nptr->all_registered = prev_all_reg;
    if (NULL != grown) {
        /* nothing has filled it: no rank is registered during this call */
        nptr->grow_room -= grown->n;
        pmix_list_remove_item(&nptr->room, &grown->super);
        PMIX_RELEASE(grown);
    }

release:
    if (change_held) {
        pmix_server_access_change_free(&change);
    }
    free(ogids);
    if (NULL != filtered) {
        /* shallow: the entries belong to the array it was made from */
        free(filtered);
    }
    if (NULL != resolved) {
        PMIx_Info_free(resolved, nresolved);
    }
    cd->info = hostinfo;
    cd->ninfo = nhostinfo;
    cd->opcbfunc(rc, cd->cbdata);
    PMIX_RELEASE(cd);
}

/* setup the data for a job */
PMIX_EXPORT pmix_status_t PMIx_server_register_nspace(const pmix_nspace_t nspace, int nlocalprocs,
                                                      pmix_info_t info[], size_t ninfo,
                                                      pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_status_t rc;
    pmix_lock_t mylock;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* A namespace name is what every lookup in this directory keys on, so
     * screen it here rather than letting an empty one through: the
     * library would build a namespace object named "" that no later
     * registration or query could name, and that a deregistration
     * carrying the same empty name would find ahead of any real one. */
    if (0 == pmix_nslen(nspace)) {
        return PMIX_ERR_BAD_PARAM;
    }

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    pmix_strncpy(cd->proc.nspace, nspace, PMIX_MAX_NSLEN);
    cd->nlocalprocs = nlocalprocs;
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;
    /* copy across the info array, if given */
    if (0 < ninfo) {
        cd->ninfo = ninfo;
        cd->info = info;
    }

    /* if the provided callback is NULL, then substitute
     * our own internal cbfunc and block here */
    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_register_nspace")) {
            /* we are ON the progress thread, so waiting for the event we
             * would post is waiting for ourselves - answer rather than
             * hang. The caller wanted the blocking form; the non-blocking
             * one works fine from here */
            PMIX_RELEASE(cd);
            return PMIX_ERR_WOULD_BLOCK;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _register_nspace);
        PMIX_WAIT_THREAD(&mylock);
        rc = mylock.status;
        PMIX_DESTRUCT_LOCK(&mylock);
        if (PMIX_SUCCESS == rc) {
            rc = PMIX_OPERATION_SUCCEEDED;
        }
        return rc;
    }

    /* we have to push this into our event library to avoid
     * potential threading issues */
    PMIX_THREADSHIFT(cd, _register_nspace);
    return PMIX_SUCCESS;
}

/* Was the departed proc, or namespace, the one this request is waiting on?
 * A request for job, node or application data names the WILDCARD rank, and
 * no one proc's departure ends that: only the whole namespace going does,
 * which is a departed rank of WILDCARD. So the ranks are not compared with
 * PMIX_CHECK_NAMES or PMIX_CHECK_PROCID, which take a WILDCARD on either
 * side for a match. */
static bool target_departed(const char *nspace, pmix_rank_t rank,
                            const pmix_proc_t *target)
{
    return PMIX_CHECK_NSPACE(nspace, target->nspace) &&
           (PMIX_RANK_WILDCARD == rank || rank == target->rank);
}

void pmix_server_purge_events(pmix_peer_t *peer, pmix_proc_t *proc,
                              pmix_status_t status)
{
    pmix_regevents_info_t *reginfo, *regnext;
    pmix_peer_events_info_t *prev, *pnext;
    pmix_iof_req_t *req;
    int i;
    pmix_notify_caddy_t *ncd;
    size_t n, m, p, ntgs;
    pmix_proc_t *tgs, *tgt;
    pmix_dmdx_local_t *dlcd, *dnxt;

    /* since the client is finalizing, remove them from any event
     * registrations they may still have on our list */
    PMIX_LIST_FOREACH_SAFE (reginfo, regnext, &pmix_server_globals.events, pmix_regevents_info_t) {
        PMIX_LIST_FOREACH_SAFE (prev, pnext, &reginfo->peers, pmix_peer_events_info_t) {
            if ((NULL != peer && prev->peer == peer)
                || (NULL != proc && NULL != prev->peer->info
                    && PMIX_CHECK_NAMES(proc, &prev->peer->info->pname))) {
                pmix_list_remove_item(&reginfo->peers, &prev->super);
                PMIX_RELEASE(prev);
                /* if nobody is left registered for this code, then drop
                 * it and tell our host to stop forwarding it */
                if (pmix_server_prune_reginfo(reginfo)) {
                    break;
                }
            }
        }
    }

    /* since the client is finalizing, remove them from any IOF
     * registrations they may still have on our list */
    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        if (NULL
            == (req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests,
                                                                     i))) {
            continue;
        }
        /* A request with no requestor peer is one THIS process registered
         * through PMIx_IOF_pull and forwarded to its own upstream server -
         * the second kind of entry this array holds (see the IOF section of
         * ../common/AGENTS.md). It belongs to us, not to the departing peer,
         * and its refid is a handle we have already handed back to our own
         * caller. Deleting it here retired a live registration of our own
         * every time any local client or tool finalized, silently stopping
         * the output it had asked for. Skip it, exactly as
         * pmix_iof_process_iof does. A requestor whose info is not yet set
         * cannot be name-matched either, so it is skipped for the same
         * reason rather than destroyed. */
        if (NULL == req->requestor || NULL == req->requestor->info) {
            continue;
        }
        if (NULL != peer && NULL == peer->info) {
            continue;
        }
        if ((NULL != peer && NULL != peer->info
             && PMIX_CHECK_NAMES(&req->requestor->info->pname, &peer->info->pname))
            || (NULL != proc && PMIX_CHECK_NAMES(&req->requestor->info->pname, proc))) {
            pmix_pointer_array_set_item(&pmix_globals.iof_requests, i, NULL);
            PMIX_RELEASE(req);
        }
    }

    /* and abort any group invitation it leads */
    pmix_server_grp_leader_departed(peer, proc);

    /* the gets it was waiting on */
    pmix_server_drop_gets(peer, proc, status);

    /* see if this proc is involved in any direct modex requests */
    PMIX_LIST_FOREACH_SAFE (dlcd, dnxt, &pmix_server_globals.local_reqs, pmix_dmdx_local_t) {
        if ((NULL != peer && NULL != peer->info &&
             target_departed(peer->info->pname.nspace, peer->info->pname.rank, &dlcd->proc)) ||
            (NULL != proc && target_departed(proc->nspace, proc->rank, &dlcd->proc))) {
            /* The proc this request is waiting on has departed, so the
             * data is never coming. Tell everyone parked on it rather than
             * dropping the tracker on the floor: each parked request holds
             * its own reference on the tracker and owns the server caddy of
             * the client behind it, so releasing the tracker alone left it
             * alive but unreachable and left those clients waiting on a
             * reply nobody would ever send.
             *
             * What they are told is our caller's to decide - see the header.
             * These are OTHER local procs, still running, and the status
             * lands as the return of their PMIx_Get. */
            pmix_server_fail_local_reqs(dlcd, status);
        }
    }

    /* and in any the host asked us for on a remote server's behalf */
    pmix_server_fail_remote_pnd(peer, proc, status);

    /* purge this client from any cached notifications */
    for (i = 0; i < pmix_globals.max_events; i++) {
        pmix_hotel_knock(&pmix_globals.notifications, i, (void **) &ncd);
        if (NULL != ncd && NULL != ncd->targets && 0 < ncd->ntargets) {
            tgt = NULL;
            for (n = 0; n < ncd->ntargets; n++) {
                if ((NULL != peer && NULL != peer->info
                     && PMIX_CHECK_NAMES(&peer->info->pname, &ncd->targets[n]))
                    || (NULL != proc && PMIX_CHECK_PROCID(proc, &ncd->targets[n]))) {
                    tgt = &ncd->targets[n];
                    break;
                }
            }
            if (NULL != tgt) {
                /* if this client was the only target, then just
                 * evict the notification */
                if (1 == ncd->ntargets) {
                    pmix_hotel_checkout(&pmix_globals.notifications, i);
                    PMIX_RELEASE(ncd);
                } else if (PMIX_RANK_WILDCARD == tgt->rank && NULL != proc
                           && PMIX_RANK_WILDCARD == proc->rank) {
                    /* we have to remove this target, but leave the rest */
                    ntgs = ncd->ntargets - 1;
                    PMIX_PROC_CREATE(tgs, ntgs);
                    if (NULL == tgs) {
                        /* leave the notification's target list alone - it
                         * names one departed proc, which is harmless,
                         * where memcpy'ing into NULL is not */
                        continue;
                    }
                    p = 0;
                    for (m = 0; m < ncd->ntargets; m++) {
                        if (tgt != &ncd->targets[m]) {
                            /* copy the target this iteration is looking at -
                             * indexing by n copied the ONE target being
                             * removed into every surviving slot, so the
                             * notification came out addressed to N-1 copies
                             * of the proc that had just gone away */
                            memcpy(&tgs[p], &ncd->targets[m], sizeof(pmix_proc_t));
                            ++p;
                        }
                    }
                    PMIX_PROC_FREE(ncd->targets, ncd->ntargets);
                    ncd->targets = tgs;
                    ncd->ntargets = ntgs;
                }
            }
        }
    }
}

/* A local rank will never contribute to a collective again: its process
 * died, or the host has deregistered it, which it does once the process
 * has terminated - finalized or not. Two things learn of that:
 * lost_connection(), when the socket of a rank that had not finalized
 * drops, and remove_client(), when the host deregisters the rank - which
 * can come before this server has read the close. Whichever comes first
 * does the accounting, and info->lost is how the second knows it has been
 * done.
 *
 * Both halves matter for a collective that names the rank:
 *
 *  - one already in flight that the rank had not contributed to must
 *    record it as departed, or it waits for a contribution that is never
 *    coming;
 *  - one started afterwards over the whole namespace (PMIX_RANK_WILDCARD,
 *    which is what PMIx_Fence(NULL, 0) sends) waits for nlocalprocs
 *    contributions, so the rank must no longer be counted there.
 *
 * remove_client() once did neither - it marked the peer finalized, which
 * is the one thing that makes a later loss look like an orderly exit - so
 * a process the host reaped first stayed an expected participant for the
 * life of its job, and every survivor's next whole-job fence (the one in
 * MPI_Finalize, for a ULFM application) hung.
 *
 * A rank that merely finalized is NOT lost: it may initialize again and
 * contribute (issue #4113), which is why lost_connection() does not call
 * this for one. Only the host's deregistration ends it.
 *
 * A count of SIZE_MAX means the host has not told us how many local procs
 * the namespace has, and must stay that way. */
void pmix_server_rank_lost(pmix_namespace_t *nptr, pmix_rank_info_t *info)
{
    pmix_proc_t proc;

    if (NULL == info || info->lost) {
        return;
    }
    info->lost = true;
    PMIX_LOAD_PROCID(&proc, info->pname.nspace, info->pname.rank);
    pmix_server_trk_proc_lost(&proc);
    pmix_server_grp_proc_lost(&proc);
    if (NULL != nptr && 0 < nptr->nlocalprocs && SIZE_MAX != nptr->nlocalprocs) {
        if (nptr->nprocs == nptr->nlocalprocs) {
            nptr->was_all_here = true;
        }
        --nptr->nlocalprocs;
    }
}

/* The inverse: a rank counted out by pmix_server_rank_lost is back,
 * because the host started its process again. The host may register the
 * rank again first - after deregistering it (see _register_client, which
 * recognizes the rank by the namespace's departed list) or without (an
 * update of the entry it still has) - or may simply hand the new process
 * the rank through PMIx_server_setup_fork, and then the process connecting
 * on the old entry is the first we hear of it. Either way it is an expected
 * participant again, so it rejoins nlocalprocs, and every collective
 * counted from here on waits for it.
 *
 * (A process that execs is not one of these: it loses its connection, but
 * the program it becomes finds no identity in its environment - the client
 * takes it out as it initializes - and comes up as a singleton.)
 *
 * Collectives already in flight are not touched here: one that recorded the
 * rank as departed, or left it out when it was counted, cannot assume the
 * new process will join it - it may never make that call. If it does,
 * pmix_server_trk_join counts it in at that point. info->returned is what
 * tells that function the rank may also have an old contribution standing
 * from the connection it lost. */
void pmix_server_rank_returned(pmix_namespace_t *nptr, pmix_rank_info_t *info)
{
    if (NULL == info || !info->lost) {
        return;
    }
    info->lost = false;
    info->returned = true;
    /* the new process has published nothing yet: a direct-modex request
     * for it waits for its data, not the lost process's */
    info->modex_recvd = false;
    if (NULL != nptr) {
        count_back_in(nptr, info);
    }
}

/* A rank the host has just registered, new to this namespace. Before the
 * namespace is registered, or while it still has room for the ranks its
 * registration counted, there is nothing to do - the count already names
 * it. A rank beyond that is one the host has added to a running job, and
 * the namespace has grown on this node: every collective counted from here
 * on has to wait for it, so it joins nlocalprocs.
 *
 * "Room" is counted over the ranks that are still expected - a lost rank
 * keeps its entry until the host deregisters it, but has already left
 * nlocalprocs, so counting entries would take a rank the registration
 * named for an addition.
 *
 * A host may instead raise the count first, by registering the namespace
 * again with a larger nlocalprocs; the ranks it then registers fill that
 * room (grow_room), and belong to that growth.
 *
 * A collective already counted is not changed to wait for a rank added
 * after it was counted - the new process may never make that call. The
 * growth is numbered (grow_epoch), each collective records the number it
 * was counted at, and one counted earlier lists the rank as excluded,
 * which counts it in only if it does call. */
void pmix_server_rank_added(pmix_namespace_t *nptr, pmix_rank_info_t *info)
{
    pmix_proc_t proc;
    size_t live;

    if (NULL == nptr || NULL == info || SIZE_MAX == nptr->nlocalprocs) {
        return;
    }
    /* counting this rank - it is on the namespace's list already */
    live = count_live(nptr);
    if (live + nptr->grow_room <= nptr->nlocalprocs) {
        /* a proc the registration itself counted: every collective that
         * counted the namespace counted it. Filled before any growth's
         * room - a rank the registration named, taking a growth's place,
         * would be left out by the collectives counted before that
         * growth, and those would then wait for the growth's rank */
        info->grow_epoch = 0;
        nptr->all_registered = (0 == nptr->grow_room && live >= nptr->nlocalprocs);
        return;
    }
    if (room_take(nptr, &info->grow_epoch)) {
        room_filled(nptr);
    } else {
        nptr->nlocalprocs = live;
        info->grow_epoch = ++pmix_server_globals.grow_epoch;
    }
    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server rank %s:%u added - %s now has %lu local procs",
                        nptr->nspace, info->pname.rank, nptr->nspace,
                        (unsigned long) nptr->nlocalprocs);
    PMIX_LOAD_PROCID(&proc, nptr->nspace, info->pname.rank);
    pmix_server_trk_rank_added(&proc, info->grow_epoch);
    pmix_server_grp_rank_added(&proc, info->grow_epoch);
}

void pmix_server_peer_finalized(pmix_peer_t *peer)
{
    pmix_rank_info_t *info = peer->info;
    pmix_namespace_t *nptr = peer->nptr;
    pmix_peer_t *sib;
    int i;

    /* This is a cleanly-finalized local peer whose socket has now dropped.
     * lost_connection has already stopped the peer's events and closed its
     * socket, and peer->finalized is true, so the object is inert to every
     * finalized-guarded send path.
     *
     * First, reduce the rank's live-process count. */
    if (NULL != info && 0 < info->proc_cnt) {
        --info->proc_cnt;
    }

    /* Is this object still the occupant of its own clients slot?
     *
     * If it is not, it has already been retired - the tombstone reclaim in
     * process_tool_request/the connection handler nulls the slot, drops the
     * finalized count and releases a finalized peer whose socket-close has
     * not been processed yet - and the reference the array held is already
     * gone.  Everything below would then be done a second time, on state
     * that now belongs to somebody else: pmix_pointer_array_add hands a
     * freed slot straight to the next connection, so peer->index can name
     * the very peer that replaced this one.  Repeating the work would null
     * that live peer out of the array, set the rank's peerid to -1 while it
     * is still connected, decrement nfinalized twice, and release a
     * reference this object no longer owns - which destroys it while its
     * in-flight recv_msg still holds one, and the message's destructor then
     * releases freed memory.
     *
     * Comparing the slot's OCCUPANT is what tells the two cases apart.  The
     * index cannot: peers are constructed with index 0, a freed slot is
     * reused, and info->peerid is compared against that same index just
     * below - so an index test aliases a different object exactly when it
     * matters most. */
    if (peer != (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients,
                                                            peer->index)) {
        return;
    }

    if (NULL != info && info->peerid == peer->index) {
        /* This peer is still the rank's referenced peer. How we retire it
         * depends on whether it is an application client or a tool. */
        if (PMIX_PEER_IS_CLIENT(peer)) {
            /* A client can be resolved through info->peerid by a *different*
             * local process's spawn/connect/disconnect collective or
             * direct-modex get that is still walking the clients array and
             * the rank list while this peer departs. Freeing it, nulling the
             * slot, or repointing info->peerid here would mutate that shared
             * state underneath such an in-flight operation - an architecture-
             * and timing-sensitive hang of multi-local-process
             * MPI_Comm_spawn. So we deliberately leave the client in place as
             * a harmless finalized "tombstone" at its existing clients slot,
             * counted as finalized (nfinalized untouched), and reclaim it at
             * a safe point instead: when the rank reconnects on the next
             * PMIx_Init (the connection handler frees the stale tombstone
             * before allocating a fresh peer) or when the namespace is
             * deregistered. See docs/how-things-work/init-finalize.rst. */
            return;
        }
        /* A tool is not an application-job member: it has its own namespace
         * and is never resolved through info->peerid by a concurrent job
         * collective or direct-modex get, so it needs no tombstone. Free it
         * now and repoint the rank's referenced peerid - to a surviving tool
         * sibling sharing this info if one is still live, else to -1. This
         * both restores the post-finalize info->peerid == -1 state that
         * process_tool_request relies on to recognize a reconnecting tool,
         * and keeps tool peers from accumulating in the clients array across
         * tool init/finalize cycles that reuse the same namespace and rank.
         * Fall through to the shared free below. */
        info->peerid = -1;
        if (0 < info->proc_cnt) {
            for (i = 0; i < pmix_server_globals.clients.size; i++) {
                sib = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, i);
                if (NULL != sib && sib != peer && sib->info == info) {
                    info->peerid = i;
                    break;
                }
            }
        }
    }

    /* We reach here either for a just-retired tool referenced peer (handled
     * above) or for a stranded peer that a newer connection already took
     * over - a fast re-init that reconnected before this socket-close was
     * processed. In the stranded
     * case info->peerid no longer names this object, so nothing references
     * it as the rank's peer. Either way this object still occupies its own
     * slot (the check above established that) and so still holds the
     * reference the array took, which is the one dropped here: we null that
     * slot, drop the finalized count it was still holding, and release it. */
    if (NULL != nptr && 0 < nptr->nfinalized) {
        --nptr->nfinalized;
    }
    pmix_pointer_array_set_item(&pmix_server_globals.clients, peer->index, NULL);
    PMIX_RELEASE(peer);
}

static void remove_client(pmix_namespace_t *nptr, pmix_proc_t *p, pmix_user_gate_t *gate)
{
    pmix_rank_info_t *info, *inext;
    pmix_peer_t *peer;
    pmix_proc_t proc;
    bool purge;

    PMIX_LIST_FOREACH_SAFE(info, inext, &nptr->ranks, pmix_rank_info_t) {
        if (NULL == p || info->pname.rank == p->rank) {
            if (NULL == p) {
                PMIX_LOAD_PROCID(&proc, info->pname.nspace, info->pname.rank);
            } else {
                memcpy(&proc, p, sizeof(pmix_proc_t));
            }
            /* if this client failed to call finalize, we still need
             * to restore any allocations that were given to it */
            peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, info->peerid);
            /* Only a peer that is this rank's is ours to retire. A slot
             * the rank no longer occupies may have been reused by another
             * job's client or another user's tool - its info points at a
             * different rank - so a stale peerid must not reach through to
             * it. Treat that as the rank having no peer, which is what a
             * rank whose peerid names an empty slot already is. */
            if (NULL != peer && peer->info != info) {
                peer = NULL;
            }
            /* The whole namespace is going: a collective in flight that
             * names a rank of it, and that the rank has not contributed
             * to, will not see it now - finalized or not. Recorded as a
             * departure, as a lost rank is, so it completes on the
             * participants that remain. A named rank is accounted below */
            if (NULL == p && !info->lost) {
                pmix_server_trk_proc_lost(&proc);
                pmix_server_grp_proc_lost(&proc);
            }
            if (NULL == peer) {
                /* This peer never connected, and hence it won't finalize.
                 * A rank the host deregisters on its own is a process that
                 * is gone - it died, or never started - so no collective
                 * may wait for it. When the whole namespace is going,
                 * nothing will start another collective over it, and it is
                 * counted finalized as before. */
                if (NULL != p) {
                    pmix_server_rank_lost(nptr, info);
                    /* and a request parked on its data is answered now */
                    pmix_server_purge_events(NULL, &proc, PMIX_ERR_LOST_CONNECTION);
                } else if (!info->lost) {
                    nptr->nfinalized++;
                }
                /* even if they never connected, resources were allocated
                 * to them, so we need to ensure they are properly released */
                pmix_pnet.child_finalized(&proc);
                pmix_pgpu.child_finalized(&proc);
            } else {
                /* The connection is closed below, so lost_connection will
                 * not see it go: what it does for a departing peer is done
                 * here. A peer whose FINALIZE arrived had its events and
                 * parked requests dealt with then, and one whose socket
                 * already dropped had them dealt with by lost_connection */
                purge = (0 <= peer->sd && !peer->finalize_counted);
                if (NULL != p) {
                    /* The host says this rank is gone for good, finalized
                     * or not - it calls this once the process has
                     * terminated - so no collective may wait for it. If it
                     * had not finalized, either we already saw its
                     * connection drop (info->lost is set, and the loss is
                     * accounted for) or the host reaped it before we did,
                     * and it is accounted for here: the socket is closed
                     * below, so lost_connection will never see it. A
                     * departed rank has left nlocalprocs, so it must leave
                     * nfinalized too, or the two would never agree on when
                     * every remaining process has finalized. */
                    pmix_server_rank_lost(nptr, info);
                    if (peer->finalize_counted && 0 < nptr->nfinalized) {
                        --nptr->nfinalized;
                    }
                    peer->finalize_counted = false;
                    /* mark it finalized so nothing else accounts for it */
                    peer->finalized = true;
                } else if (!peer->finalized) {
                    /* the whole namespace is going, so nothing will start
                     * another collective over it. A peer that connected
                     * and did not finalize is counted finalized here -
                     * unless its loss already took it out of nlocalprocs -
                     * and one whose finalize request is still with the host
                     * was counted when the request arrived */
                    if (!peer->finalize_counted && !info->lost) {
                        nptr->nfinalized++;
                        peer->finalize_counted = true;
                    }
                    peer->finalized = true;
                }
                /* resources may have been allocated to them, so
                 * ensure they get cleaned up - this isn't true
                 * for tools, so don't clean them up */
                if (!PMIX_PEER_IS_TOOL(peer)) {
                    pmix_pnet.child_finalized(&proc);
                    pmix_pgpu.child_finalized(&proc);
                }
                /* a tool can have asked for monitors, though */
                pmix_psensor.stop(peer, NULL);
                if (purge) {
                    /* its event and IOF registrations, the requests parked
                     * on its data, and the notifications cached for it */
                    pmix_server_purge_events(peer, NULL, PMIX_ERR_LOST_CONNECTION);
                }
                /* honor any registered epilogs */
                pmix_execute_epilog(&peer->epilog, gate);
                if (NULL != p) {
                    /* it may have been started when the peer finalized or
                     * lost its connection. For a whole job, see
                     * release_nspace() */
                    pmix_user_worker_flush(info->uid, PMIX_USER_WORKER_FILES, gate);
                }
                /* and see finalize_client() in pmix_server_switchyard.c */
                peer->deregistered = true;
                if (0 <= peer->sd) {
                    /* end the resource monitors it asked for, and stop
                     * sampling it in anyone else's */
                    pmix_pstat_base_peer_lost((struct pmix_peer_t *) peer);
                }
                /* Push out anything still queued for this peer before its
                 * socket goes away.  We are retiring a peer the host has
                 * told us about, not reacting to one that vanished, so a
                 * message sitting on its send queue is one we accepted the
                 * obligation to deliver - typically the reply to the very
                 * finalize that brought the host here, which reaches the
                 * peer only when its send event next fires and so is still
                 * unwritten at this point.  Dropping it leaves the peer
                 * waiting on an answer that was packed and discarded, and
                 * on the finalize path that wait is the full guard timer in
                 * PMIx_Finalize/PMIx_tool_finalize. */
                pmix_ptl_base_flush_sends(peer);
                /* Take the peer's events off the base before its socket
                 * goes, never after.
                 *
                 * libevent issues epoll_ctl() only when the interest it
                 * holds in a descriptor NUMBER changes, and the kernel drops
                 * a registration by itself when the descriptor is closed.
                 * Closing first therefore leaves libevent believing this fd
                 * number is still watched. The deletes do follow - in the
                 * destructor, whenever the last reference to the peer goes -
                 * but by then accept() may have handed the same number to a
                 * new client. Adding that client's read event raises an
                 * interest libevent thinks is already registered, so no
                 * EPOLL_CTL_ADD is ever made for it; and the late delete,
                 * aimed at a number now held by a different socket, can
                 * remove that socket's registration instead. Either way the
                 * new client's connect-ack is never read, the listener drops
                 * the connection when ptl_base_connect_ack_timeout expires,
                 * and the client - handed an EOF where a status should be -
                 * comes up as a singleton with none of its job data.
                 *
                 * Under a spawn-heavy workload, where clients connect and
                 * finalize continuously and descriptor numbers are reused
                 * within milliseconds, that happened often enough to fail
                 * the mpi4py spawn tests in CI: the orphaned rank computed
                 * no locality for its peers, so Open MPI's TCP BTL
                 * discarded their same-node addresses and MPI_Init died with
                 * "Unable to find reachable pairing". */
                if (peer->recv_ev_active) {
                    pmix_event_del(&peer->recv_event);
                    peer->recv_ev_active = false;
                }
                if (peer->send_ev_active) {
                    pmix_event_del(&peer->send_event);
                    peer->send_ev_active = false;
                }
                /* ensure we close the socket to this peer so we don't
                 * generate "connection lost" events should it be
                 * subsequently "killed" by the host */
                CLOSE_THE_SOCKET(peer->sd);
                peer->closed = true;
                pmix_server_grp_peer_closed(peer);
                // remove it from our client array
                pmix_pointer_array_set_item(&pmix_server_globals.clients, info->peerid, NULL);
                PMIX_RELEASE(peer);
            }
            /* Fire the "all local processes finalized" callback exactly
             * once. In the tombstone model a finalized peer stays counted in
             * nfinalized until it is reclaimed, so nfinalized is already
             * saturated at nlocalprocs here and this equality holds on every
             * rank we iterate; without the guard the callback would fire once
             * per rank as the nspace is torn down. */
            if (!nptr->local_app_fini_fired &&
                nptr->nlocalprocs == nptr->nfinalized) {
                nptr->local_app_fini_fired = true;
                pmix_pnet.local_app_finalized(nptr);
                pmix_pgpu.local_app_finalized(nptr);
            }
            /* Remember that this rank existed and is gone.
             *
             * The entry below is about to be destroyed, and once it is,
             * a direct-modex request naming this rank looks exactly like
             * one that arrived before the rank was ever registered -
             * which _dmodex_req() answers by waiting. Nothing would ever
             * end that wait. Record the departure so it can answer "not
             * found" instead, which is the same thing a request already
             * parked when the proc finalized is told.
             *
             * Only for a named rank: p == NULL is the namespace being
             * torn down, and this list dies with it. */
            if (NULL != p) {
                pmix_proclist_t *dp = PMIX_NEW(pmix_proclist_t);
                if (NULL == dp) {
                    /* say so - without the record, a direct-modex request
                     * naming this rank parks forever instead of being told
                     * "not found", and nothing else would report why */
                    PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                } else {
                    PMIX_LOAD_PROCID(&dp->proc, info->pname.nspace,
                                     info->pname.rank);
                    pmix_list_append(&nptr->departed, &dp->super);
                }
            }
            pmix_list_remove_item(&nptr->ranks, &info->super);
            PMIX_RELEASE(info);
            if (NULL != p) {
                break;
            }
        }
    }
    return;
}

/* Release everything this server holds for a namespace - its job-level
 * resources, its data, the events and requests naming it, its connection
 * tokens, its rank entries and any peers still on them, whose connections
 * are closed - and the namespace object itself. Three things end a
 * namespace: the host deregistering it; the last process of a self-started
 * tool's namespace leaving, which the host need never hear of; and the
 * host registering the name in full while a self-started tool holds it.
 *
 * What is left for the threads of the job's users to do - finish its output
 * files, and the cleanup registered for it - is started here, not waited
 * for. "gate", which may be NULL, is held until it is over */
static pmix_status_t release_nspace(pmix_proc_t *proc, pmix_user_gate_t *gate)
{
    pmix_namespace_t *tmp, *nptr;
    pmix_status_t rc;

    /* its procs are in no process set any more */
    pmix_server_pset_purge(proc->nspace);

    /* flush anything that is still trying to be written out */
    pmix_iof_static_dump_output(&pmix_client_globals.iof_stdout);
    pmix_iof_static_dump_output(&pmix_client_globals.iof_stderr);

    /* Say what show_help was holding back for this job, and let go of it.
     * Duplicate suppression is keyed on the job, so its entries are dead
     * the moment the job is - and on a persistent server that runs jobs
     * for weeks, nothing else would ever reclaim them.  Before the GDS
     * and event teardown below, so a notice raised here still has
     * somewhere to go. */
    pmix_show_help_purge_nspace(proc->nspace);

    /* the job's connection tokens go with it */
    pmix_ptl_base_drop_tokens(proc->nspace, PMIX_RANK_WILDCARD);

    /* release any job-level network resources */
    pmix_pnet.deregister_nspace(proc->nspace);

    /* and any job-level GPU resources.  pgpu caches one envar list per
     * namespace, holding a reference on the namespace object while it
     * does, and this is the only thing that releases it - without this
     * call a persistent server accumulates one of each per job it ever
     * ran */
    pmix_pgpu.deregister_nspace(proc->nspace);

    /* release any programming model info */
    pmix_pmdl.deregister_nspace(proc->nspace);

    /* let our local storage clean up */
    PMIX_GDS_DEL_NSPACE(rc, proc->nspace);

    /* remove any event registrations, IOF registrations, and
     * cached notifications targeting procs from this nspace */
    pmix_server_purge_events(NULL, proc, PMIX_ERR_NOT_FOUND);

    /* output nobody has asked for goes too, but not at once: a tool may
     * ask just after a short job ends. The events the job raised leave the
     * cache by age as it is */
    pmix_server_iof_job_ended(proc->nspace);

    /* find the nspace object. Compare exactly, as every other lookup in
     * this file does: PMIX_CHECK_NSPACE answers true whenever *either*
     * name is NULL or empty, so an empty namespace reaching here matched
     * whichever namespace happened to sit first on the list and tore that
     * one down instead - releasing its clients and closing their sockets.
     * The registration paths have always used strcmp, so a name this
     * would match is not a name registration could have created. */
    nptr = NULL;
    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, proc->nspace)) {
            nptr = tmp;
            break;
        }
    }
    if (NULL == nptr) {
        /* nothing to do */
        return rc;
    }

    // ensure all local clients have been deregistered
    remove_client(nptr, NULL, gate);
    /* and forget the groups no local process is part of any more. Done
     * here, once per job, rather than as each client goes: a host
     * deregisters every client as it exits, and each sweep walks every
     * group's membership */
    pmix_server_grp_sweep();

    /* Close its output files. Not left to the namespace's destructor: the
     * object may have other holders, and the files are to have all of the
     * job's output before the cleanup runs, and before the host is told
     * that the job is gone */
    pmix_iof_close_nspace_sinks(nptr);

    /* perform any epilog */
    pmix_execute_epilog(&nptr->epilog, gate);

    /* and wait for the files, and for the cleanup of a process that
     * finalized or was lost earlier */
    pmix_user_worker_flush((PMIX_OWNER_UNKNOWN != nptr->access.source) ? nptr->access.uid
                                                                       : geteuid(),
                           PMIX_USER_WORKER_FILES, gate);

    /* remove and release it */
    pmix_list_remove_item(&pmix_globals.nspaces, &nptr->super);
    PMIX_RELEASE(nptr);
    return rc;
}

/* How many ended namespaces to remember. A persistent server runs jobs
 * without end, so the oldest is forgotten for each one past this. A group
 * call naming a forgotten one waits, as for a job not registered yet */
#define PMIX_SERVER_MAX_ENDED 256

bool pmix_server_nspace_has_ended(const char *nspace)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, nspace)) {
            return false;
        }
    }
    return pmix_server_proclist_has(&pmix_server_globals.ended_nspaces, nspace,
                                    PMIX_RANK_WILDCARD);
}

/* A namespace has ended, and release_nspace() has let go of it. Not called
 * when the host takes a name back from a self-started tool: that name is
 * about to be registered. */
static void nspace_ended(const char *nspace)
{
    pmix_list_t *ended = &pmix_server_globals.ended_nspaces;
    pmix_list_item_t *oldest;

    /* one that ended before under this name is now the newest */
    pmix_server_proclist_remove(ended, nspace, PMIX_RANK_WILDCARD);
    while (PMIX_SERVER_MAX_ENDED <= pmix_list_get_size(ended)) {
        oldest = pmix_list_remove_first(ended);
        if (NULL == oldest) {
            break;
        }
        PMIX_RELEASE(oldest);
    }
    if (pmix_server_proclist_add(ended, nspace, PMIX_RANK_WILDCARD)) {
        /* a group block may have been waiting to be told of it */
        pmix_server_grp_check_pending();
    }
}

/* Everything a deregistration started is over, or has taken longer than
 * runas_timeout: release the caller, if there is one waiting - a request
 * that had to be completed asynchronously because it came from the
 * progress thread carries no callback */
static void deregistered(void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;

    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(cd->status, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

static void _deregister_nspace(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_user_gate_t *gate;

    PMIX_ACQUIRE_OBJECT(cd);

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server _deregister_nspace %s",
                        cd->proc.nspace);

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    gate = pmix_user_gate_open(deregistered, cd);
    cd->status = release_nspace(&cd->proc, gate);
    nspace_ended(cd->proc.nspace);
    if (NULL == gate) {
        deregistered(cd);
    } else {
        pmix_user_gate_close(gate);
    }
}

bool pmix_server_tool_connected(const pmix_proc_t *proc)
{
    pmix_peer_t *pr;
    int i;

    for (i = 0; i < pmix_server_globals.clients.size; i++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, i);
        if (NULL != pr && NULL != pr->info && proc->rank == pr->info->pname.rank &&
            0 == strncmp(proc->nspace, pr->info->pname.nspace, PMIX_MAX_NSLEN)) {
            return true;
        }
    }
    return false;
}

/* Take the events a self-started tool generated out of the cache: a
 * process that registers after the tool has gone is not given them. The
 * events the host or this server raised about the tool are not its own,
 * and stay */
static void drop_tool_events(const pmix_proc_t *tool)
{
    pmix_notify_caddy_t *ncd;
    int i;

    for (i = 0; i < pmix_globals.max_events; i++) {
        pmix_hotel_knock(&pmix_globals.notifications, i, (void **) &ncd);
        if (NULL != ncd && ncd->from_tool && tool->rank == ncd->source.rank &&
            0 == strncmp(tool->nspace, ncd->source.nspace, PMIX_MAX_NSLEN)) {
            pmix_hotel_checkout(&pmix_globals.notifications, i);
            PMIX_RELEASE(ncd);
        }
    }
}

void pmix_server_tool_departed(pmix_peer_t *peer)
{
    pmix_namespace_t *nptr = peer->nptr, *ns;
    pmix_rank_info_t *info = peer->info;
    pmix_peer_t *pr;
    pmix_proc_t proc;
    bool rank_live = false, nspace_live = false;
    int i;

    if (NULL == nptr || NULL == info) {
        pmix_server_peer_finalized(peer);
        return;
    }
    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server self-started tool %s:%u departed",
                        nptr->nspace, info->pname.rank);

    /* the peer may be freed below, and the rank entry and namespace with
     * it - hold them until we are done looking at them */
    PMIX_RETAIN(nptr);
    PMIX_RETAIN(info);

    /* retire the peer. One that left without finalizing is counted as
     * finalized here, as remove_client would count it */
    if (!peer->finalized) {
        peer->finalized = true;
        ++nptr->nfinalized;
    }
    pmix_server_peer_finalized(peer);

    /* Every peer of this namespace still in the clients array is a
     * connected process: one that leaves comes through here and is taken
     * out */
    for (i = 0; i < pmix_server_globals.clients.size; i++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, i);
        if (NULL == pr || pr->nptr != nptr) {
            continue;
        }
        nspace_live = true;
        if (pr->info == info) {
            rank_live = true;
            break;
        }
    }
    if (!rank_live) {
        /* the tool has gone, whether or not another is about to take its
         * name */
        PMIX_LOAD_PROCID(&proc, nptr->nspace, info->pname.rank);
        drop_tool_events(&proc);
    }
    /* a connection still waiting on the host for the namespace keeps it,
     * and for the rank keeps the rank */
    if (0 < info->connecting) {
        rank_live = true;
        nspace_live = true;
    }

    if (!nspace_live) {
        /* the namespace's last process has gone. Release it by name only
         * if it is still the one listed under that name - it is released
         * already if not, and the name may belong to a newer one */
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (ns == nptr) {
                PMIX_LOAD_PROCID(&proc, nptr->nspace, PMIX_RANK_WILDCARD);
                (void) release_nspace(&proc, NULL);
                nspace_ended(proc.nspace);
                break;
            }
        }
    } else if (!rank_live) {
        /* others remain, but none as this rank */
        pmix_list_remove_item(&nptr->ranks, &info->super);
        PMIX_RELEASE(info);
    }
    PMIX_RELEASE(info);
    PMIX_RELEASE(nptr);
}

static void _register_session(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_access_change_t chg;
    pmix_info_t *resolved = NULL, *info = cd->info;
    size_t nresolved = 0, ninfo = cd->ninfo;
    pmix_status_t rc;

    PMIX_ACQUIRE_OBJECT(cd);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server _register_session %u",
                        (unsigned) cd->sessionid);

    /* a user or group may be given by name: only its number is kept. The
     * array is the host's, so any change is made in a copy */
    rc = pmix_server_normalize_ids(info, ninfo, &resolved, &nresolved);
    if (PMIX_SUCCESS != rc) {
        goto done;
    }
    if (NULL != resolved) {
        info = resolved;
        ninfo = nresolved;
    }

    /* who may read the session - checked before anything is stored, so a
     * malformed access list leaves the session as it was */
    rc = pmix_server_session_prepare(cd->sessionid, info, ninfo, &chg);
    if (PMIX_SUCCESS != rc) {
        goto done;
    }

    /* Every active module is told, not the one some peer resolves to:
     * which module will serve the jobs in this session is not known
     * yet, and need not be the same for all of them. Same reasoning as
     * PMIX_GDS_ADD_NSPACE. */
    PMIX_GDS_ADD_SESSION(rc, cd->sessionid, info, ninfo);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_server_session_apply(cd->sessionid, &chg);
    } else {
        pmix_server_access_change_free(&chg);
    }

done:
    if (NULL != resolved) {
        PMIx_Info_free(resolved, nresolved);
    }
    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(rc, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

PMIX_EXPORT pmix_status_t PMIx_server_register_session(uint32_t sessionID,
                                                       pmix_info_t info[], size_t ninfo,
                                                       pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_lock_t mylock;
    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* UINT32_MAX is how the library spells "no session named" internally,
     * so it cannot also be a session. Refuse it here rather than let it
     * establish something no job can ever be matched against. */
    if (UINT32_MAX == sessionID) {
        return PMIX_ERR_BAD_PARAM;
    }

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server register session %u", (unsigned) sessionID);

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->sessionid = sessionID;
    /* pointers, not copies: the caller keeps these alive until the
     * callback fires, which is the contract every PMIx API states */
    cd->info = info;
    cd->ninfo = ninfo;
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* if the provided callback is NULL, then substitute
     * our own internal cbfunc and block here */
    if (NULL == cbfunc) {
        /* asked silently: this case is not an error, and the generic
         * "blocking call from the progress thread" notice describes a
         * call that was refused or lost its status - this one is neither */
        if (pmix_progress_thread_is_current()) {
            /* We are ON the progress thread - the host called us from
             * inside one of its own upcalls, so the loop that would run
             * the event we are about to post is the one we are standing
             * in. Complete asynchronously and report success: the
             * session will be established exactly as it would have been,
             * and every other PMIx operation is serialized through the
             * same loop, so nothing can observe the difference.
             *
             * Except the info array. The caller made a blocking call, and
             * a blocking call's inputs are the caller's again the moment
             * it returns - so the request cannot borrow them the way a
             * non-blocking one does. It takes a copy, which the caddy's
             * destructor releases. */
            if (0 < ninfo && NULL != info) {
                PMIX_INFO_CREATE(cd->info, ninfo);
                if (NULL == cd->info) {
                    PMIX_RELEASE(cd);
                    return PMIX_ERR_NOMEM;
                }
                cd->ninfo = ninfo;
                cd->copied = true;
                /* A deep copy of every entry. PMIx_Info_xfer would keep a
                 * pointer into the caller's value for an entry flagged
                 * PMIX_INFO_PERSISTENT, which is exactly what must not
                 * outlive this call - and the copy is ours to release, so
                 * it is not persistent */
                for (size_t n = 0; n < ninfo; n++) {
                    PMIX_LOAD_KEY(cd->info[n].key, info[n].key);
                    cd->info[n].flags = info[n].flags & ~PMIX_INFO_PERSISTENT;
                    rc = PMIx_Value_xfer(&cd->info[n].value, &info[n].value);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_RELEASE(cd);
                        return rc;
                    }
                }
            }
            cd->opcbfunc = NULL;
            PMIX_THREADSHIFT(cd, _register_session);
            return PMIX_SUCCESS;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _register_session);
        PMIX_WAIT_THREAD(&mylock);
        rc = mylock.status;
        PMIX_DESTRUCT_LOCK(&mylock);
        return rc;
    }

    /* we have to push this into our event library to avoid
     * potential threading issues */
    PMIX_THREADSHIFT(cd, _register_session);
    return PMIX_SUCCESS;
}

static void _deregister_session(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_status_t rc;

    PMIX_ACQUIRE_OBJECT(cd);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server _deregister_session %u",
                        (unsigned) cd->sessionid);

    /* Only the session's own data. The jobs in it are deregistered by
     * their own nspaces - a module that dropped them here would tear
     * down namespaces the host still believes it has registered. */
    PMIX_GDS_DEL_SESSION(rc, cd->sessionid);
    pmix_server_session_remove(cd->sessionid);

    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(rc, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

PMIX_EXPORT void PMIx_server_deregister_session(uint32_t sessionID,
                                                pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_lock_t mylock;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_INIT, cbdata);
        }
        return;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        /* this API reports no status, so the callback is the only way to
         * say so - see the matching comment in PMIx_server_deregister_nspace */
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_NOT_AVAILABLE, cbdata);
        }
        return;
    }

    if (UINT32_MAX == sessionID) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_BAD_PARAM, cbdata);
        }
        return;
    }

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server deregister session %u", (unsigned) sessionID);

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_NOMEM, cbdata);
        }
        return;
    }
    cd->sessionid = sessionID;
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_deregister_session")) {
            /* see the matching comment in PMIx_server_deregister_nspace */
            cd->opcbfunc = NULL;
            PMIX_THREADSHIFT(cd, _deregister_session);
            return;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _deregister_session);
        PMIX_WAIT_THREAD(&mylock);
        PMIX_DESTRUCT_LOCK(&mylock);
        return;
    }

    PMIX_THREADSHIFT(cd, _deregister_session);
}

PMIX_EXPORT void PMIx_server_deregister_nspace(const pmix_nspace_t nspace, pmix_op_cbfunc_t cbfunc,
                                               void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_lock_t mylock;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_INIT, cbdata);
        }
        return;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        /* the request cannot be serviced, and this API reports no status,
         * so the callback is the only way to say so - a host that was
         * given one and never hears back waits forever. The initialized
         * check above has always done this; this one did not */
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_NOT_AVAILABLE, cbdata);
        }
        return;
    }

    /* an empty name is not a namespace this library could have
     * registered - see the matching comment in the handler below */
    if (0 == pmix_nslen(nspace)) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_BAD_PARAM, cbdata);
        }
        return;
    }

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server deregister nspace %s",
                        nspace);

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_NOMEM, cbdata);
        }
        return;
    }
    PMIX_LOAD_PROCID(&cd->proc, nspace, PMIX_RANK_WILDCARD);
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* if the provided callback is NULL, then substitute
     * our own internal cbfunc and block here */
    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_deregister_nspace")) {
            /* We are ON the progress thread - the host called us from
             * inside one of its own upcalls. We cannot wait for the event
             * we are about to post, because the loop that would run it is
             * the one we are standing in.
             *
             * Complete asynchronously instead. Nothing observable is lost:
             * this API reports no status, and every other PMIx operation
             * is serialized through the same loop, so it will see the
             * namespace gone exactly as it would have. Running the handler
             * inline is NOT an option - it releases peers and the
             * namespace object itself, which the callback we are nested
             * inside may still be holding.
             */
            cd->opcbfunc = NULL;
            PMIX_THREADSHIFT(cd, _deregister_nspace);
            return;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _deregister_nspace);
        PMIX_WAIT_THREAD(&mylock);
        PMIX_DESTRUCT_LOCK(&mylock);
        return;
    }

    /* we have to push this into our event library to avoid
     * potential threading issues */
    PMIX_THREADSHIFT(cd, _deregister_nspace);
}

/* Cancel a tracker's local-phase timeout.
 *
 * This must happen before the tracker is handed to the host, and before
 * the tracker is released on any path that tears it down here. The
 * tracker destructor does NOT delete the event, so a release with the
 * timer still armed leaves libevent holding a pointer into freed memory;
 * and once the host has the tracker, our timeout and the host's
 * completion race - a timeout that wins releases a tracker the host is
 * about to hand back. pmix_server_fence and pmix_server_connect both do
 * this at their own up-call sites and say why. */
static void cancel_collective_timer(pmix_server_trkr_t *trk)
{
    if (trk->event_active) {
        pmix_event_del(&trk->ev);
        trk->event_active = false;
    }
}

/* Is this tracker still awaiting execution? The caddy that carried it
 * onto the progress thread holds a reference, so the object outlives
 * being retired - but the reference does not put it back on the
 * collectives list. Anything that completes a collective (a departing
 * participant, a timeout) unlinks it, and a tracker that has already been
 * completed must not be handed to the host: its participants have been
 * answered and its caddies freed. Mirrors tracker_is_pending in
 * pmix_server_get.c, which guards the same window for direct modex. */
static bool collective_is_pending(pmix_server_trkr_t *trk)
{
    pmix_server_trkr_t *t;

    PMIX_LIST_FOREACH (t, &pmix_server_globals.collectives, pmix_server_trkr_t) {
        if (t == trk) {
            return true;
        }
    }
    return false;
}

/* Fail a collective we cannot hand to the host.
 *
 * Every caddy on local_cbs belongs to a client blocked in the collective,
 * and by the time we are called the tracker has been declared locally
 * complete - so no further contribution is coming and nothing else in the
 * tree will ever answer them. Returning without completing the tracker
 * therefore hangs every participant and strands the tracker on the
 * collectives list for the life of the server. Drive the completion
 * function instead: it replies to each participant and then unlinks and
 * releases the tracker. If no completion function was ever attached, tear
 * it down here - unlinking first, since being on the collectives list is
 * not a reference. */
void pmix_server_fail_collective(pmix_server_trkr_t *trk, pmix_status_t status)
{
    cancel_collective_timer(trk);
    trk->host_called = false; // the host will not be calling us back
    if (PMIX_FENCENB_CMD == trk->type && NULL != trk->modexcbfunc) {
        trk->modexcbfunc(status, NULL, 0, trk, NULL, NULL);
        return;
    }
    if (NULL != trk->op_cbfunc) {
        trk->op_cbfunc(status, trk);
        return;
    }
    pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
    PMIX_RELEASE(trk);
}

void pmix_server_execute_collective(int sd, short args, void *cbdata)
{
    pmix_trkr_caddy_t *tcd = (pmix_trkr_caddy_t *) cbdata;
    pmix_server_trkr_t *trk = tcd->trk;
    char *data = NULL;
    size_t sz = 0;
    pmix_buffer_t bucket;
    pmix_status_t rc;

    PMIX_ACQUIRE_OBJECT(tcd);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    if (!collective_is_pending(trk)) {
        pmix_output_verbose(2, pmix_server_globals.base_output,
                            "pmix:server execute_collective on a retired tracker - discarding");
        PMIX_RELEASE(tcd);
        return;
    }
    /* Queued as locally complete, and a contribution arriving before this
     * ran found it complete too and handed it on itself - the handlers
     * act on a complete tracker at once. Handing it to the host again
     * would give the host two operations on one tracker */
    if (trk->host_called || trk->completion_fired) {
        PMIX_RELEASE(tcd);
        return;
    }

    /* Screen the host entry point we are about to call. The comment that
     * used to sit here claimed this had already been done when the
     * tracker was created, but pmix_server_new_tracker makes no such
     * check - each handler checks its own entry point only on the arm
     * where the collective completed while it was still holding it, which
     * is by definition not the arm that lands us here. */
    if (PMIX_FENCENB_CMD == trk->type) {
        if (NULL == pmix_host_server.fence_nb) {
            pmix_server_fail_collective(trk, PMIX_ERR_NOT_SUPPORTED);
            PMIX_RELEASE(tcd);
            return;
        }
        /* Assemble the modex bucket with the shared builder, exactly as
         * pmix_server_fence does. This was hand-rolled here, and the copy
         * had drifted from the original in two ways that matter on the
         * wire: it shipped the raw collect-type-plus-rank-blobs bucket
         * with neither the compression flag nor the enclosing byte object
         * that pmix_gds_base_store_modex unpacks, and it packed with the
         * first participant's bfrops module instead of our own. So a fence
         * that completed through this path - one that had to wait on a
         * late register_nspace or register_client - handed the host a blob
         * no receiving server could parse. Nothing here may build that
         * payload a second way. */
        PMIX_CONSTRUCT(&bucket, pmix_buffer_t);
        rc = pmix_server_collect_data(trk, &bucket);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&bucket);
            /* every participant is parked on this tracker and nothing
             * else will ever answer them */
            pmix_server_fail_collective(trk, rc);
            PMIX_RELEASE(tcd);
            return;
        }
        PMIX_UNLOAD_BUFFER(&bucket, data, sz);
        PMIX_DESTRUCT(&bucket);
        /* the blob transfers to the host on the call - the request
         * direction carries no release function, and the reference host
         * reads the pointer later from another thread */
        cancel_collective_timer(trk);
        trk->host_called = true;
        if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
            /* the host is told less, not nothing - see
             * pmix_server_set_participants() */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        }
        PMIX_HOST_UPCALL(rc, modex, fence_nb, trk->modexcbfunc, trk, trk->pcs, trk->npcs,
                         trk->info, trk->ninfo, data, sz);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            pmix_server_fail_collective(trk, rc);
        } else if (PMIX_OPERATION_SUCCEEDED == rc) {
            /* the host completed atomically and will not call us back, so
             * we owe every participant the reply ourselves */
            trk->host_called = false;
            rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
            trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
        }
    } else if (PMIX_CONNECTNB_CMD == trk->type) {
        if (NULL == pmix_host_server.connect) {
            pmix_server_fail_collective(trk, PMIX_ERR_NOT_SUPPORTED);
            PMIX_RELEASE(tcd);
            return;
        }
        cancel_collective_timer(trk);
        trk->host_called = true;
        if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
            /* the host is told less, not nothing - see
             * pmix_server_set_participants() */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        }
        PMIX_HOST_UPCALL(rc, op, connect, trk->op_cbfunc, trk, trk->pcs, trk->npcs, trk->info,
                         trk->ninfo);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            pmix_server_fail_collective(trk, rc);
        } else if (PMIX_OPERATION_SUCCEEDED == rc) {
            trk->host_called = false;
            rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
            trk->op_cbfunc(rc, trk);
        }
    } else if (PMIX_DISCONNECTNB_CMD == trk->type) {
        if (NULL == pmix_host_server.disconnect) {
            pmix_server_fail_collective(trk, PMIX_ERR_NOT_SUPPORTED);
            PMIX_RELEASE(tcd);
            return;
        }
        cancel_collective_timer(trk);
        trk->host_called = true;
        if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
            /* the host is told less, not nothing - see
             * pmix_server_set_participants() */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        }
        PMIX_HOST_UPCALL(rc, op, disconnect, trk->op_cbfunc, trk, trk->pcs, trk->npcs,
                         trk->info, trk->ninfo);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            pmix_server_fail_collective(trk, rc);
        } else if (PMIX_OPERATION_SUCCEEDED == rc) {
            trk->host_called = false;
            rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
            trk->op_cbfunc(rc, trk);
        }
    } else {
        /* unknown type - nobody is going to complete this one, so tear it
         * down here: cancel the timer first, since the tracker destructor
         * does not, then unlink before releasing */
        PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
        cancel_collective_timer(trk);
        pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
        PMIX_RELEASE(trk);
    }
    PMIX_RELEASE(tcd);
}

static void _register_client(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_rank_info_t *info;
    pmix_namespace_t *nptr, *ns;
    pmix_server_trkr_t *trk;
    pmix_trkr_caddy_t *tcd;
    bool all_def, updated = false;
    size_t i;
    pmix_status_t rc;
    pmix_rank_info_t *adopted;

    PMIX_ACQUIRE_OBJECT(cd);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server _register_client for nspace %s rank %d %s object",
                        cd->proc.nspace, cd->proc.rank,
                        (NULL == cd->server_object) ? "NULL" : "NON-NULL");

    /* see if we already have this nspace */
    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, cd->proc.nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr) {
        /* there is no requirement in the Standard that hosts register
         * an nspace prior to registering clients for that nspace. So
         * if we didn't find it, just add it to our collection now in
         * anticipation of eventually getting a "register_nspace" call */
        nptr = PMIX_NEW(pmix_namespace_t);
        if (NULL == nptr) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        nptr->nspace = strdup(cd->proc.nspace);
        if (NULL == nptr->nspace) {
            /* see the matching comment in _register_nspace */
            PMIX_RELEASE(nptr);
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        pmix_list_append(&pmix_globals.nspaces, &nptr->super);
    }
    /* A self-started tool's namespace holds self-started tools and
     * nothing else - see pmix_namespace_t. The host takes the name back
     * by registering the namespace in full first */
    if (nptr->self_started) {
        pmix_output_verbose(2, pmix_server_globals.base_output,
                            "pmix:server _register_client: %s belongs to a self-started tool",
                            cd->proc.nspace);
        rc = PMIX_ERR_NOT_SUPPORTED;
        goto cleanup;
    }
    /* Every process of a job is one user and one group: the owner the host
     * named, or else the first client registered. A namespace of processes
     * of several users is not supported - the job's data is shared among
     * them, and its datastore and access rule are each one user's */
    if (!pmix_server_access_owner_fits(nptr, cd->uid, cd->gid)) {
        owner_mismatch("PMIx_server_register_client", nptr->nspace, cd->proc.rank,
                       cd->uid, cd->gid, nptr->access.uid,
                       nptr->owner_gid_known ? nptr->access.gid : (gid_t) -1);
        rc = PMIX_ERR_BAD_PARAM;
        goto cleanup;
    }
    /* Set up a rank entry for this client.
     *
     * At most one entry per rank may exist: the "have we got everyone"
     * test below is an exact equality against the length of the ranks
     * list, so a second entry for a rank pushes that list permanently
     * past nlocalprocs, all_registered is never set, and every
     * collective involving this namespace hangs with nothing anywhere
     * reporting why.
     *
     * So a rank we already hold is updated rather than added. Every entry
     * a client's namespace holds was registered before its process
     * started - by the host, by pfexec, or as the singleton this server
     * was started for. The host registering one it registered before is
     * updating it - a host that restarts a process re-registers it - and
     * its uid, gid and server_object are what the rank is from here on.
     * That is reported as PMIX_UPDATED, not as a failure. */
    adopted = NULL;
    PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
        if (info->pname.rank == cd->proc.rank) {
            adopted = info;
            break;
        }
    }
    /* only the host's own second registration is an update - an entry this
     * server made (the singleton it was started for, a pfexec child) is
     * being registered by the host for the first time */
    updated = (NULL != adopted && adopted->registered_by_host);
    /* The entry is the identity of the connection that holds it, or is
     * being accepted on it - the entry is shared with that connection, so
     * a new uid would re-label a running process. One whose uid or gid is
     * not the host's for the rank keeps it: nothing is changed, and the
     * host is told. A guard: every job that holds a rank has an owner,
     * and the owner check above refuses a uid or gid that is not its */
    if (NULL != adopted && (0 < adopted->proc_cnt || 0 < adopted->connecting) &&
        (adopted->uid != cd->uid || adopted->gid != cd->gid)) {
        pmix_output_verbose(2, pmix_server_globals.base_output,
                            "pmix:server register client %s:%u - the rank is held by a "
                            "connection of uid %lu gid %lu",
                            cd->proc.nspace, cd->proc.rank, (unsigned long) adopted->uid,
                            (unsigned long) adopted->gid);
        rc = PMIX_ERR_EXISTS;
        goto cleanup;
    }
    /* From its registration on, a rank is taken only with the token
     * PMIx_server_setup_fork hands out for it. A rank already here keeps
     * the token it has - the singleton the server was started for was not
     * prepared, and has none */
    if (NULL == adopted && PMIX_SUCCESS != (rc = pmix_ptl_base_reserve_token(&cd->proc))) {
        goto cleanup;
    }
    if (NULL != adopted) {
        /* the rank registered again is the host's new process for it: the
         * token it keeps is taken from whichever pid connects with it
         * first from here */
        pmix_ptl_base_unbind_token(cd->proc.nspace, cd->proc.rank);
        info = adopted;
        info->uid = cd->uid;
        info->gid = cd->gid;
        info->server_object = cd->server_object;
        info->host_registered = true;
        info->registered_by_host = true;
        /* a host registering a rank whose process it lost is restarting
         * it - the rank is expected again */
        pmix_server_rank_returned(nptr, info);
    } else {
        info = PMIX_NEW(pmix_rank_info_t);
        if (NULL == info) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        info->pname.nspace = strdup(nptr->nspace);
        if (NULL == info->pname.nspace) {
            PMIX_RELEASE(info);
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        info->pname.rank = cd->proc.rank;
        info->uid = cd->uid;
        info->gid = cd->gid;
        info->server_object = cd->server_object;
        info->host_registered = true;
        info->registered_by_host = true;
        pmix_list_append(&nptr->ranks, &info->super);
        /* A rank the host deregistered and now registers again - a process
         * it restarted. Deregistering it took it out of nlocalprocs and put
         * it on the namespace's departed list, which answers a request for
         * its data "not found" at once; neither is true of the process the
         * host is about to start. Its old entry is gone, so the departed
         * list is the record that it was counted out. */
        if (pmix_server_proclist_remove(&nptr->departed, nptr->nspace, cd->proc.rank)) {
            info->returned = true;
            count_back_in(nptr, info);
        } else {
            /* a rank this namespace has not held - one the registration
             * counted, or one the host is adding to a running job */
            pmix_server_rank_added(nptr, info);
        }
    }
    /* with no owner named by the host, the job belongs to the user its
     * clients run as - see pmix_access_t */
    pmix_server_access_set_owner(nptr, cd->uid, cd->gid, PMIX_OWNER_FROM_CLIENT);
    /* see if we have everyone - note that nlocalprocs is set to
     * a default value to ensure we don't execute this
     * test until the host calls "register_nspace" */
    if (SIZE_MAX != nptr->nlocalprocs &&
        (nptr->nlocalprocs == pmix_list_get_size(&nptr->ranks) ||
         (nptr->all_registered && 0 == nptr->grow_room))) {
        nptr->all_registered = true;
        /* check any pending trackers to see if they are
         * waiting for us. There is a slight race condition whereby
         * the host server could have spawned the local client and
         * it called back into the collective -before- our local event
         * would fire the register_client callback. Deal with that here. */
        PMIX_LIST_FOREACH (trk, &pmix_server_globals.collectives, pmix_server_trkr_t) {
            /* a tracker the host owns, or whose completion has been
             * driven, is spoken for - see the matching guard in
             * _register_nspace */
            if (trk->host_called || trk->completion_fired) {
                continue;
            }
            /* every client of this namespace is now registered, so it can
             * be counted in full - idempotent, and a no-op for a tracker
             * that already has it */
            pmix_server_trk_count_nspace(trk, nptr);
            if (trk->def_complete) {
                continue;
            }
            /* per-tracker - see the matching comment in _register_nspace */
            all_def = true;
            /* the fact that the tracker is here means that the tracker was
             * created in response to at least one collective call being received
             * from a participant. However, not all local participants may have
             * already called the collective. While the collective created the
             * tracker, it would not have updated the number of local participants
             * from this nspace UNLESS the collective involves all procs in the
             * nspace (i.e., they specified PMIX_RANK_WILDCARD in the list of
             * participants) AND the host already provided the number of local
             * procs for this nspace by calling "register_nspace". So avoid that
             * scenario here to avoid double-counting */
            for (i = 0; i < trk->npcs; i++) {
                /* since we have to do this search, let's see
                 * if the nspaces are all completely registered */
                if (all_def) {
                    /* so far, they have all been defined - check this one */
                    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                        if (0 == strcmp(trk->pcs[i].nspace, ns->nspace)) {
                            if (SIZE_MAX == ns->nlocalprocs || !ns->all_registered) {
                                all_def = false;
                            }
                            break;
                        }
                    }
                }
                /* now see if this nspace is the one to which the client we just
                 * registered belongs */
                if (0 != strncmp(trk->pcs[i].nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
                    /* if not, then we really can't say anything more about it as
                     * we have no new information about this nspace */
                    continue;
                }
                /* if this request was for all participants from this nspace, then
                 * we handle this case elsewhere */
                if (PMIX_RANK_WILDCARD == trk->pcs[i].rank) {
                    continue;
                }
                /* The count is not incremented per rank here. This path
                 * only ever saw the ONE rank it was registering, so a rank
                 * already registered when the tracker was built was
                 * counted by nobody - and a rank this path did count
                 * could then be counted a second time by
                 * pmix_server_trk_count_nspace, leaving nlocal naming
                 * more participants than exist and the collective waiting
                 * forever. The helper below counts the namespace once, in
                 * full, now that every one of its clients is registered. */
            }
            /* update this tracker's status */
            trk->def_complete = all_def;
            /* is this now locally completed? */
            if (pmix_server_trk_complete(trk)) {
                /* it did, so now we need to process it
                 * we don't want to block someone
                 * here, so kick any completed trackers into a
                 * new event for processing */
                PMIX_EXECUTE_COLLECTIVE(tcd, trk, pmix_server_execute_collective);
            }
        }
        /* also check any pending local modex requests to see if
         * someone has been waiting for a request on a remote proc
         * in one of our nspaces, but we didn't know all the local procs
         * and so couldn't determine the proc was remote */
        pmix_pending_nspace_requests(nptr);
        /* and any group block whose definition was blocked on a
         * participant namespace we had not been told about */
        pmix_server_grp_check_pending();
    }
    rc = updated ? PMIX_UPDATED : PMIX_SUCCESS;

cleanup:
    /* let the caller know we are done */
    cd->opcbfunc(rc, cd->cbdata);
    PMIX_RELEASE(cd);
}

PMIX_EXPORT pmix_status_t PMIx_server_register_client(const pmix_proc_t *proc, uid_t uid, gid_t gid,
                                                      void *server_object, pmix_op_cbfunc_t cbfunc,
                                                      void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_status_t rc;
    pmix_lock_t mylock;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* see the matching comment in PMIx_server_register_nspace - and the
     * pointer itself is dereferenced on the next line */
    if (NULL == proc || 0 == pmix_nslen(proc->nspace)) {
        return PMIX_ERR_BAD_PARAM;
    }

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server register client %s:%d",
                        proc->nspace, proc->rank);

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    pmix_strncpy(cd->proc.nspace, proc->nspace, PMIX_MAX_NSLEN);
    cd->proc.rank = proc->rank;
    cd->uid = uid;
    cd->gid = gid;
    cd->server_object = server_object;
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* if the provided callback is NULL, then substitute
     * our own internal cbfunc and block here */
    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_register_client")) {
            /* we are ON the progress thread, so waiting for the event we
             * would post is waiting for ourselves - answer rather than
             * hang. The caller wanted the blocking form; the non-blocking
             * one works fine from here */
            PMIX_RELEASE(cd);
            return PMIX_ERR_WOULD_BLOCK;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _register_client);
        PMIX_WAIT_THREAD(&mylock);
        rc = mylock.status;
        PMIX_DESTRUCT_LOCK(&mylock);
        if (PMIX_SUCCESS == rc) {
            rc = PMIX_OPERATION_SUCCEEDED;
        }
        return rc;
    }

    /* we have to push this into our event library to avoid
     * potential threading issues */
    PMIX_THREADSHIFT(cd, _register_client);
    return PMIX_SUCCESS;
}

static void _deregister_client(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_namespace_t *nptr, *tmp;
    pmix_user_gate_t *gate;

    PMIX_ACQUIRE_OBJECT(cd);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server _deregister_client for nspace %s rank %d", cd->proc.nspace,
                        cd->proc.rank);

    /* the rank's connection token goes with it */
    pmix_ptl_base_drop_tokens(cd->proc.nspace, cd->proc.rank);

    /* see if we already have this nspace */
    nptr = NULL;
    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, cd->proc.nspace)) {
            nptr = tmp;
            break;
        }
    }
    cd->status = PMIX_SUCCESS;
    gate = (NULL == nptr) ? NULL : pmix_user_gate_open(deregistered, cd);
    if (NULL != nptr) {
        /* find and remove this client */
        remove_client(nptr, &cd->proc, gate);
    }
    if (NULL == gate) {
        deregistered(cd);
    } else {
        pmix_user_gate_close(gate);
    }
}

PMIX_EXPORT void PMIx_server_deregister_client(const pmix_proc_t *proc, pmix_op_cbfunc_t cbfunc,
                                               void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_lock_t mylock;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_INIT, cbdata);
        }
        return;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        /* see the matching comment in PMIx_server_deregister_nspace */
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_NOT_AVAILABLE, cbdata);
        }
        return;
    }

    /* see the matching comment in PMIx_server_deregister_nspace - and the
     * pointer itself is dereferenced on the next line */
    if (NULL == proc || 0 == pmix_nslen(proc->nspace)) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_BAD_PARAM, cbdata);
        }
        return;
    }

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "pmix:server deregister client %s:%d",
                        proc->nspace, proc->rank);

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        if (NULL != cbfunc) {
            cbfunc(PMIX_ERR_NOMEM, cbdata);
        }
        return;
    }
    pmix_strncpy(cd->proc.nspace, proc->nspace, PMIX_MAX_NSLEN);
    cd->proc.rank = proc->rank;
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* if the provided callback is NULL, then substitute
     * our own internal cbfunc and block here */
    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_deregister_client")) {
            /* on the progress thread - complete asynchronously rather
             * than wait on the loop we are standing in. See the matching
             * comment in PMIx_server_deregister_nspace */
            cd->opcbfunc = NULL;
            PMIX_THREADSHIFT(cd, _deregister_client);
            return;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _deregister_client);
        PMIX_WAIT_THREAD(&mylock);
        PMIX_DESTRUCT_LOCK(&mylock);
        return;
    }

    /* we have to push this into our event library to avoid
     * potential threading issues */
    PMIX_THREADSHIFT(cd, _deregister_client);
}
