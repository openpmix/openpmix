/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS). All Rights Reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#include <time.h>

#include "pmix_common.h"

#include "src/class/pmix_list.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/pcompress/base/base.h"
#include "src/mca/pmdl/pmdl.h"
#include "src/mca/preg/preg.h"
#include "src/mca/ptl/base/base.h"
#include "src/runtime/pmix_rte.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_hash.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"

#include "gds_hash.h"
#include "src/mca/gds/base/base.h"

static pmix_status_t hash_init(pmix_info_t info[], size_t ninfo);
static void hash_finalize(void);

static pmix_status_t hash_assign_module(pmix_info_t *info, size_t ninfo, int *priority);

static pmix_status_t hash_cache_job_info(struct pmix_namespace_t *ns, pmix_info_t info[],
                                         size_t ninfo);

static pmix_status_t hash_register_job_info(struct pmix_peer_t *pr, pmix_buffer_t *reply);

static pmix_status_t hash_store_job_info(const char *nspace, pmix_buffer_t *buf);

static pmix_status_t hash_store_modex(pmix_buffer_t *buff,
                                      const char *nspace,
                                      void *cbdata);

static pmix_status_t _hash_store_modex(pmix_proc_t *proc,
                                       pmix_buffer_t *pbkt,
                                       uint8_t kind,
                                       uint8_t flags);

static pmix_status_t setup_fork(const pmix_proc_t *peer, char ***env);

static pmix_status_t nspace_add(const char *nspace, uint32_t nlocalprocs, pmix_info_t info[],
                                size_t ninfo);

static pmix_status_t session_add(uint32_t sessionID, pmix_info_t info[], size_t ninfo)
{
    pmix_value_t val;
    pmix_status_t rc;

    /* Establish the tracker even when the host described nothing. A
     * session that exists and carries no attributes is still a session,
     * and a job naming it later has to find this one rather than create
     * a second - which is the whole difference between a session the
     * host declared and one inferred from a job.
     *
     * A registration for a session we already hold is an UPDATE, not a
     * duplicate: a session's resources change under it - see the note in
     * pmix_gds_hash_process_session_array() - so the keys it restates
     * replace the ones we hold. */
    /* UINT32_MAX names no session - see pmix_gds_hash_check_session() */
    if (UINT32_MAX == sessionID) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (NULL == pmix_gds_hash_check_session(NULL, sessionID, true)) {
        return PMIX_ERR_NOMEM;
    }
    if (0 == ninfo || NULL == info) {
        return PMIX_SUCCESS;
    }

    rc = pmix_gds_base_wrap_session_info(sessionID, info, ninfo, &val);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* NULL tracker: this session is being described in its own right,
     * not on behalf of some job that mentioned it */
    rc = pmix_gds_hash_process_session_array(&val, NULL);
    pmix_gds_base_release_session_info(&val);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* Clients already attached hold what the session said when they
     * attached, so tell them - otherwise a job launched afterwards sees
     * the change and one already running does not. */
    pmix_server_notify_gds_update(NULL);
    return PMIX_SUCCESS;
}

static pmix_status_t session_del(uint32_t sessionID)
{
    pmix_session_t *sptr;

    PMIX_LIST_FOREACH (sptr, &pmix_mca_gds_hash_component.mysessions, pmix_session_t) {
        if (sptr->session == sessionID) {
            /* Drop the list's reference only. Jobs still registered in
             * this session hold their own, so the object survives until
             * they are deregistered - which is what lets a host end a
             * session and tear its jobs down in either order. */
            pmix_list_remove_item(&pmix_mca_gds_hash_component.mysessions, &sptr->super);
            PMIX_RELEASE(sptr);
            return PMIX_SUCCESS;
        }
    }
    /* Not an error. A host deregisters a session across every daemon,
     * and this one may have had no job in it. */
    return PMIX_SUCCESS;
}

/* Pack what this peer needs to see a session whose description has
 * changed.
 *
 * The session's whole description, as the PMIX_SESSION_INFO_ARRAY the
 * client already knows how to store - the same shape register_job_info()
 * hands a client that attaches now. Whole rather than "just what
 * changed", because storing it replaces by key: applying it twice, or
 * to a client that is already current, lands on the same state.
 *
 * Nothing is packed for a job with no session, which is the ordinary
 * case for a host that never described one.
 */
/* Store what a PMIX_PROC_INFO_ARRAY says about its rank on the job's
 * internal table, which is where registration puts a rank's job data -
 * hash_cache_job_info() on the server, the proc blobs in
 * hash_store_job_info() on a client. Shared by the server applying an
 * update and the client taking delivery of one, so the two file it in
 * the same place. */
static pmix_status_t store_proc_array(pmix_job_t *trk, pmix_value_t *val,
                                      pmix_rank_t *rankout, uint32_t *appnum)
{
    pmix_info_t *iptr;
    size_t size, j, idpos;
    pmix_rank_t rank;
    pmix_kval_t kv;
    pmix_status_t rc;

    if (!pmix_gds_base_info_array(val, &iptr, &size)) {
        return PMIX_ERR_TYPE_MISMATCH;
    }
    rc = pmix_gds_base_proc_array_id(iptr, size, &rank, &idpos);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    for (j = 0; j < size; j++) {
        if (j == idpos || 0 == strlen(iptr[j].key)) {
            continue;
        }
        if (PMIX_CHECK_KEY(&iptr[j], PMIX_QUALIFIED_VALUE)) {
            rc = pmix_gds_hash_store_qualified(&trk->internal, rank, &iptr[j].value);
        } else {
            kv.key = iptr[j].key;
            kv.value = &iptr[j].value;
            rc = pmix_hash_store(&trk->internal, rank, &kv, NULL, 0, NULL);
        }
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        if (NULL != appnum && PMIX_CHECK_KEY(&iptr[j], PMIX_APPNUM)) {
            (void) PMIx_Value_get_number(&iptr[j].value, appnum, PMIX_UINT32);
        }
    }
    if (NULL != rankout) {
        *rankout = rank;
    }
    return PMIX_SUCCESS;
}

/* Do two layout arrays of the same kind describe the same node, app or
 * process? A node by its id where both give one, else by name; an app by
 * its number (an array without one is app 0, as at registration); a
 * process by the rank pmix_gds_base_proc_array_id() finds. */
static bool same_layout_object(const char *key, pmix_info_t *a, size_t na,
                               pmix_info_t *b, size_t nb)
{
    uint32_t ida = UINT32_MAX, idb = UINT32_MAX;
    const char *ha = NULL, *hb = NULL;
    pmix_rank_t ra, rb;
    size_t pos, j;

    if (0 == strcmp(key, PMIX_PROC_INFO_ARRAY)) {
        return (PMIX_SUCCESS == pmix_gds_base_proc_array_id(a, na, &ra, &pos) &&
                PMIX_SUCCESS == pmix_gds_base_proc_array_id(b, nb, &rb, &pos) &&
                ra == rb);
    }
    if (0 == strcmp(key, PMIX_APP_INFO_ARRAY)) {
        ida = idb = 0;
        for (j = 0; j < na; j++) {
            if (PMIX_CHECK_KEY(&a[j], PMIX_APPNUM)) {
                (void) PMIx_Value_get_number(&a[j].value, &ida, PMIX_UINT32);
            }
        }
        for (j = 0; j < nb; j++) {
            if (PMIX_CHECK_KEY(&b[j], PMIX_APPNUM)) {
                (void) PMIx_Value_get_number(&b[j].value, &idb, PMIX_UINT32);
            }
        }
        return ida == idb;
    }
    for (j = 0; j < na; j++) {
        if (PMIX_CHECK_KEY(&a[j], PMIX_NODEID)) {
            (void) PMIx_Value_get_number(&a[j].value, &ida, PMIX_UINT32);
        } else if (PMIX_CHECK_KEY(&a[j], PMIX_HOSTNAME) && PMIX_STRING == a[j].value.type) {
            ha = a[j].value.data.string;
        }
    }
    for (j = 0; j < nb; j++) {
        if (PMIX_CHECK_KEY(&b[j], PMIX_NODEID)) {
            (void) PMIx_Value_get_number(&b[j].value, &idb, PMIX_UINT32);
        } else if (PMIX_CHECK_KEY(&b[j], PMIX_HOSTNAME) && PMIX_STRING == b[j].value.type) {
            hb = b[j].value.data.string;
        }
    }
    if (UINT32_MAX != ida && UINT32_MAX != idb) {
        return ida == idb;
    }
    return (NULL != ha && NULL != hb && 0 == strcmp(ha, hb));
}

/* Record a changed layout entry for the clients already running.
 *
 * One entry per node, app or process: a later array for the same one is
 * laid over the earlier - its entries, then whichever of the earlier
 * entries it does not restate - so the list is bounded by what the
 * updates have touched, and each entry says what that object is NOW. */
static pmix_status_t note_layout_update(pmix_job_t *trk, pmix_info_t *info)
{
    pmix_kval_t *old, *kv;
    pmix_info_t *na, *oa, *merged;
    pmix_data_array_t *darray;
    size_t nn, no, j, k, n;
    bool restated;
    pmix_status_t rc;

    if (!pmix_gds_base_info_array(&info->value, &na, &nn)) {
        return PMIX_ERR_TYPE_MISMATCH;
    }
    PMIX_LIST_FOREACH (old, &trk->layout_updates, pmix_kval_t) {
        if (!PMIX_CHECK_KEY(old, info->key) ||
            !pmix_gds_base_info_array(old->value, &oa, &no) ||
            !same_layout_object(info->key, na, nn, oa, no)) {
            continue;
        }
        PMIX_INFO_CREATE(merged, nn + no);
        if (NULL == merged) {
            return PMIX_ERR_NOMEM;
        }
        n = 0;
        for (j = 0; j < nn; j++) {
            PMIX_LOAD_KEY(merged[n].key, na[j].key);
            rc = PMIx_Value_xfer(&merged[n].value, &na[j].value);
            if (PMIX_SUCCESS != rc) {
                PMIX_INFO_FREE(merged, nn + no);
                return rc;
            }
            n++;
        }
        for (k = 0; k < no; k++) {
            restated = false;
            for (j = 0; j < nn; j++) {
                if (PMIX_CHECK_KEY(&oa[k], na[j].key)) {
                    restated = true;
                    break;
                }
            }
            if (restated) {
                continue;
            }
            PMIX_LOAD_KEY(merged[n].key, oa[k].key);
            rc = PMIx_Value_xfer(&merged[n].value, &oa[k].value);
            if (PMIX_SUCCESS != rc) {
                PMIX_INFO_FREE(merged, nn + no);
                return rc;
            }
            n++;
        }
        /* the array says how many it holds; the unused tail goes */
        for (j = n; j < nn + no; j++) {
            PMIX_INFO_DESTRUCT(&merged[j]);
        }
        darray = (pmix_data_array_t *) calloc(1, sizeof(pmix_data_array_t));
        if (NULL == darray) {
            PMIX_INFO_FREE(merged, nn + no);
            return PMIX_ERR_NOMEM;
        }
        darray->type = PMIX_INFO;
        darray->array = merged;
        darray->size = n;
        PMIX_VALUE_DESTRUCT(old->value);
        old->value->type = PMIX_DATA_ARRAY;
        old->value->data.darray = darray;
        return PMIX_SUCCESS;
    }
    PMIX_KVAL_NEW(kv, info->key);
    if (NULL == kv) {
        return PMIX_ERR_NOMEM;
    }
    if (PMIX_SUCCESS != PMIx_Value_xfer(kv->value, &info->value)) {
        PMIX_RELEASE(kv);
        return PMIX_ERR_NOMEM;
    }
    pmix_list_append(&trk->layout_updates, &kv->super);
    return PMIX_SUCCESS;
}

static pmix_status_t hash_pack_update(struct pmix_peer_t *pr,
                                      pmix_buffer_t *buff)
{
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    pmix_list_t results;
    pmix_kval_t *kvptr;
    pmix_job_t *trk;
    pmix_status_t rc;

    if (NULL == peer || NULL == peer->nptr) {
        return PMIX_SUCCESS;
    }
    trk = pmix_gds_hash_get_tracker(peer->nptr->nspace, false);
    if (NULL == trk) {
        return PMIX_SUCCESS;
    }

    /* Job-level values added since this namespace was registered,
     * wrapped in a PMIX_JOB_INFO_ARRAY.
     *
     * The wrapper is what makes this stream SELF-DESCRIBING, and that is
     * the point of it rather than tidiness. Sent bare, a job-level value
     * is indistinguishable from any other kval, so the receiver had to
     * treat "not a session array" as "a job-level value" - and would
     * therefore misfile, as job data, the first new kind of entry any
     * future release adds here. Named, each kind can be recognized and
     * an unrecognized one skipped, which is what the project's wire
     * rules ask of a reader.
     *
     * These go first and unconditionally - a job need not be in a
     * session at all, and the session walk below returns early when it
     * is not, which would have dropped these with it. */
    if (0 < pmix_list_get_size(&trk->updates)) {
        pmix_data_array_t *darray = NULL;
        pmix_info_t *iptr;
        pmix_kval_t wrap;
        size_t n = 0;

        PMIX_DATA_ARRAY_CREATE(darray, pmix_list_get_size(&trk->updates),
                               PMIX_INFO);
        if (NULL == darray) {
            return PMIX_ERR_NOMEM;
        }
        iptr = (pmix_info_t *) darray->array;
        PMIX_LIST_FOREACH (kvptr, &trk->updates, pmix_kval_t) {
            PMIX_LOAD_KEY(iptr[n].key, kvptr->key);
            rc = PMIx_Value_xfer(&iptr[n].value, kvptr->value);
            if (PMIX_SUCCESS != rc) {
                PMIX_DATA_ARRAY_FREE(darray);
                PMIX_ERROR_LOG(rc);
                return rc;
            }
            n++;
        }
        PMIX_CONSTRUCT(&wrap, pmix_kval_t);
        wrap.key = strdup(PMIX_JOB_INFO_ARRAY);
        wrap.value = (pmix_value_t *) pmix_calloc(1, sizeof(pmix_value_t));
        if (NULL == wrap.key || NULL == wrap.value) {
            PMIX_DATA_ARRAY_FREE(darray);
            PMIX_DESTRUCT(&wrap);
            return PMIX_ERR_NOMEM;
        }
        wrap.value->type = PMIX_DATA_ARRAY;
        wrap.value->data.darray = darray;
        PMIX_BFROPS_PACK(rc, peer, buff, &wrap, 1, PMIX_KVAL);
        PMIX_DESTRUCT(&wrap);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }

    /* The layout entries the updates changed, each under its own key -
     * a kind a client that predates them skips, as it skips anything
     * it does not recognize. Before the session for the same reason the
     * job wrapper is: the session walk returns early. */
    PMIX_LIST_FOREACH (kvptr, &trk->layout_updates, pmix_kval_t) {
        PMIX_BFROPS_PACK(rc, peer, buff, kvptr, 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }

    if (NULL == trk->session) {
        return PMIX_SUCCESS;
    }
    PMIX_CONSTRUCT(&results, pmix_list_t);
    rc = pmix_gds_hash_xfer_sessioninfo(peer, trk->session, NULL, &results);
    if (PMIX_SUCCESS != rc) {
        /* nothing to say is not a failure */
        PMIX_LIST_DESTRUCT(&results);
        return PMIX_SUCCESS;
    }
    PMIX_LIST_FOREACH (kvptr, &results, pmix_kval_t) {
        PMIX_BFROPS_PACK(rc, peer, buff, kvptr, 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            break;
        }
    }
    PMIX_LIST_DESTRUCT(&results);
    return rc;
}

/* Take delivery of the above.
 *
 * Straight into the same processing a session array takes when it
 * arrives with job data, which replaces by key - so this brings the
 * client's copy up to date rather than appending a second one beside
 * it. The session belongs to this client's own job, which is the only
 * one it holds. */
static pmix_status_t hash_accept_update(pmix_buffer_t *buff)
{
    pmix_kval_t kv;
    pmix_job_t *trk;
    pmix_status_t rc;
    int32_t cnt;

    trk = pmix_gds_hash_get_tracker(pmix_globals.myid.nspace, false);
    if (NULL == trk) {
        return PMIX_SUCCESS;
    }
    cnt = 1;
    PMIX_CONSTRUCT(&kv, pmix_kval_t);
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buff, &kv, &cnt,
                       PMIX_KVAL);
    while (PMIX_SUCCESS == rc) {
        if (PMIX_CHECK_KEY(&kv, PMIX_SESSION_INFO_ARRAY)) {
            rc = pmix_gds_hash_process_session_array(kv.value, trk);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kv);
                return rc;
            }
        }
        else if (PMIX_CHECK_KEY(&kv, PMIX_JOB_INFO_ARRAY)) {
            /* Job-level values the host added after we attached. Each
             * goes where hash_cache_job_info() would have put it had it
             * been there at the time - which for a key naming a realm is
             * that realm, not the job's own table - and the stores
             * replace by key, so a notice that arrives twice, or one
             * that restates what we already hold, lands on the same
             * state. */
            pmix_info_t *uptr;
            size_t nu, u;

            if (!pmix_gds_base_info_array(kv.value, &uptr, &nu)) {
                PMIX_DESTRUCT(&kv);
                return PMIX_ERR_TYPE_MISMATCH;
            }
            for (u = 0; u < nu; u++) {
                pmix_kval_t ukv;

                rc = pmix_gds_hash_store_lone_realm_key(trk, UINT32_MAX, uptr[u].key,
                                                         &uptr[u].value);
                if (PMIX_ERR_TAKE_NEXT_OPTION == rc) {
                    /* no realm of its own - the job's own table */
                    ukv.key = uptr[u].key;
                    ukv.value = &uptr[u].value;
                    rc = pmix_hash_store(&trk->internal, PMIX_RANK_WILDCARD,
                                         &ukv, NULL, 0, NULL);
                }
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&kv);
                    return rc;
                }
            }
        }
        else if (PMIX_CHECK_KEY(&kv, PMIX_NODE_INFO_ARRAY) ||
                 PMIX_CHECK_KEY(&kv, PMIX_APP_INFO_ARRAY) ||
                 PMIX_CHECK_KEY(&kv, PMIX_PROC_INFO_ARRAY)) {
            /* The job's layout, changed by the host - each lands where
             * this client's job info put it, and replaces by key there,
             * so a repeated notice lands on the same state. */
            if (PMIX_CHECK_KEY(&kv, PMIX_NODE_INFO_ARRAY)) {
                rc = pmix_gds_hash_process_node_array(kv.value, &trk->nodeinfo);
            } else if (PMIX_CHECK_KEY(&kv, PMIX_APP_INFO_ARRAY)) {
                rc = pmix_gds_hash_process_app_array(kv.value, trk);
            } else {
                rc = store_proc_array(trk, kv.value, NULL, NULL);
            }
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kv);
                return rc;
            }
        }
        else {
            /* A kind of entry this build has not been taught to read.
             * Skip it: a reader tolerates what it does not recognize, so
             * that a server which has learned to send one more thing can
             * still talk to a client that has not learned to read it.
             * Storing it as job data instead - which is what "not a
             * session array" used to mean here - would misfile it under
             * its own key, where nothing looks for it. */
            ;
        }
        PMIX_DESTRUCT(&kv);
        cnt = 1;
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buff, &kv, &cnt,
                           PMIX_KVAL);
    }
    PMIX_DESTRUCT(&kv);
    return PMIX_SUCCESS;
}

/* What a job-level value does BESIDES being stored.
 *
 * A few job-level keys are read back out of the namespace object rather
 * than out of the datastore, and storing one without applying it leaves
 * the library answering the new value from the store while every
 * decision derived from it still uses the old one.
 *
 * PMIX_JOB_SIZE is the one that matters: nptr->nprocs is what bounds
 * the per-rank walks in this module, and what pmix_server_fence.c
 * compares against nlocalprocs to decide whether a job is entirely
 * local. The two repair sites elsewhere in this file only fire when
 * nprocs is still zero, so they cannot correct a value that is merely
 * out of date.
 *
 * Shared so the registration that first stores a job description and
 * the update that revises one cannot disagree about what a value means.
 */
static void apply_job_value_effects(pmix_namespace_t *nptr,
                                    const pmix_info_t *info)
{
    if (PMIX_CHECK_KEY(info, PMIX_JOB_SIZE)) {
        uint32_t sz = 0;
        /* asked for rather than read out of the union: the value comes
         * from a host, and one that sends the size as some other integer
         * width would otherwise set nprocs from the wrong bytes */
        if (PMIX_SUCCESS == PMIx_Value_get_number((pmix_value_t *)&info->value,
                                                  &sz, PMIX_UINT32)) {
            nptr->nprocs = sz;
        }
    } else if (PMIX_CHECK_KEY(info, PMIX_NUM_NODES) ||
               PMIX_CHECK_KEY(info, PMIX_MAX_PROCS)) {
        /* recorded by the caller that tracks which keys it was given */
    } else {
        pmix_iof_check_flags((pmix_info_t *)info, &nptr->iof_flags);
    }
}

/* Does this job's internal table already answer "key" with this value? */
static bool job_value_unchanged(pmix_job_t *trk, pmix_info_t *info)
{
    pmix_list_t kvs;
    pmix_kval_t *cur;
    bool same = false;

    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    if (PMIX_SUCCESS == pmix_hash_fetch(&trk->internal, PMIX_RANK_WILDCARD,
                                        info->key, NULL, 0, &kvs, NULL)) {
        cur = (pmix_kval_t *) pmix_list_get_first(&kvs);
        if (NULL != cur && NULL != cur->value) {
            same = (PMIX_EQUAL == PMIx_Value_compare(cur->value,
                                                     &info->value));
        }
    }
    PMIX_LIST_DESTRUCT(&kvs);
    return same;
}

/* Record a changed job-level value for the clients already running.
 *
 * Replaces by key rather than appending, so a host that keeps restating
 * a value it keeps changing does not grow this list without bound - it
 * is bounded by the number of distinct keys added, and each entry says
 * what that key is NOW, which is all a client catching up needs.
 */
static pmix_status_t note_job_update(pmix_job_t *trk, pmix_info_t *info)
{
    pmix_kval_t *kv, *old, *nxt;

    /* Build the replacement BEFORE dropping what it replaces. The other
     * order loses the record entirely if either step below fails - and
     * the caller has already stored the new value by then, so the server
     * would answer with it while the clients were never told. Same rule,
     * and the same reason, as the copy-before-release in
     * pmix_hash_store(). */
    PMIX_KVAL_NEW(kv, info->key);
    if (NULL == kv) {
        return PMIX_ERR_NOMEM;
    }
    if (PMIX_SUCCESS != PMIx_Value_xfer(kv->value, &info->value)) {
        PMIX_RELEASE(kv);
        return PMIX_ERR_NOMEM;
    }
    PMIX_LIST_FOREACH_SAFE (old, nxt, &trk->updates, pmix_kval_t) {
        if (PMIX_CHECK_KEY(old, info->key)) {
            pmix_list_remove_item(&trk->updates, &old->super);
            PMIX_RELEASE(old);
            break;
        }
    }
    pmix_list_append(&trk->updates, &kv->super);
    return PMIX_SUCCESS;
}

/* Add job-level data to a namespace that is already registered.
 *
 * The global cache is copied into a namespace's tables once, at
 * registration; this is how an addition afterwards reaches one that is
 * already running. Job-level values live under PMIX_RANK_WILDCARD on
 * the internal table, which is where hash_cache_job_info() would have
 * put them had they been there at the time.
 *
 * A host may send only what changed or restate the whole description
 * with a few values different in it - see PMIx_server_register_nspace(3)
 * - so unchanged entries are dropped here. That costs a lookup per entry
 * and buys two things: a restatement notifies nobody, and what IS
 * notified is only what a client does not already have. gds/shmem3
 * applies the same rule, and has a harder reason to: a segment it
 * publishes is never reclaimed.
 */
static pmix_status_t hash_add_job_data(const char *nspace,
                                       pmix_info_t info[],
                                       size_t ninfo)
{
    pmix_job_t *trk;
    pmix_kval_t kv;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n, nchanged = 0;

    if (NULL == nspace || 0 == ninfo || NULL == info) {
        return PMIX_SUCCESS;
    }
    trk = pmix_gds_hash_get_tracker(nspace, false);
    if (NULL == trk) {
        return PMIX_SUCCESS;
    }
    for (n = 0; n < ninfo; n++) {
        if (0 == strlen(info[n].key)) {
            continue;
        }
        /* The job's layout. The server hands these on only when they
         * differ from what it holds (pmix_server_job_layout.c), so each
         * is a change: apply it where registration put the same data,
         * and record it for the clients already running. */
        if (PMIX_CHECK_KEY(&info[n], PMIX_NODE_INFO_ARRAY) ||
            PMIX_CHECK_KEY(&info[n], PMIX_APP_INFO_ARRAY) ||
            PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY)) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_NODE_INFO_ARRAY)) {
                rc = pmix_gds_hash_process_node_array(&info[n].value, &trk->nodeinfo);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_APP_INFO_ARRAY)) {
                rc = pmix_gds_hash_process_app_array(&info[n].value, trk);
            } else {
                pmix_rank_t rank;
                uint32_t appnum = UINT32_MAX;

                rc = store_proc_array(trk, &info[n].value, &rank, &appnum);
                if (PMIX_SUCCESS == rc && UINT32_MAX != appnum) {
                    /* as registration does for a rank given its app */
                    pmix_pmdl.setup_client(trk->nptr, rank, appnum);
                }
            }
            if (PMIX_SUCCESS == rc) {
                rc = note_layout_update(trk, &info[n]);
            }
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }
            nchanged++;
            continue;
        }
        if (job_value_unchanged(trk, &info[n])) {
            continue;
        }
        /* a borrowed view, as the other job-level stores here use:
         * pmix_hash_store() copies what it keeps */
        kv.key = info[n].key;
        kv.value = &info[n].value;
        rc = pmix_hash_store(&trk->internal, PMIX_RANK_WILDCARD, &kv,
                             NULL, 0, NULL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        rc = note_job_update(trk, &info[n]);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        /* and whatever this value means beyond being stored - a revised
         * PMIX_JOB_SIZE has to reach nptr->nprocs, or the store answers
         * the new size while every walk bounded by it uses the old one */
        apply_job_value_effects(trk->nptr, &info[n]);
        nchanged++;
    }
    if (0 == nchanged) {
        /* a restatement that changed nothing - nobody needs telling */
        return PMIX_SUCCESS;
    }
    /* A local client that has not connected yet is handed the job-info
     * reply register_job_info() packed for an earlier one, and that
     * reply predates this change. Drop it, so the next client gets one
     * packed from what the tables now hold - a process the host starts
     * into a job it has just grown would otherwise come up with the old
     * size. */
    if (NULL != trk->nptr && NULL != trk->nptr->jobbkt) {
        PMIX_RELEASE(trk->nptr->jobbkt);
        trk->nptr->jobbkt = NULL;
    }
    /* and tell the clients already reading it */
    pmix_server_notify_gds_update(nspace);
    return PMIX_SUCCESS;
}

static pmix_status_t nspace_del(const char *nspace);

static pmix_status_t assemb_kvs_req(const pmix_proc_t *proc, pmix_list_t *kvs, pmix_buffer_t *bo,
                                    void *cbdata);

static pmix_status_t accept_kvs_resp(pmix_buffer_t *buf, pmix_list_t *jobvals);


static pmix_status_t mark_modex_complete(struct pmix_peer_t *peer,
                                         pmix_list_t *nslist,
                                         pmix_buffer_t *buff);

static pmix_status_t recv_modex_complete(pmix_buffer_t *buff);

static pmix_status_t drop_published(const pmix_proc_t *proc, pmix_scope_t scope,
                                    const pmix_kval_t *kv);

pmix_gds_base_module_t pmix_hash_module = {
    .name = "hash",
    .is_tsafe = false,
    .local_only = false,
    .init = hash_init,
    .finalize = hash_finalize,
    .assign_module = hash_assign_module,
    .cache_job_info = hash_cache_job_info,
    .register_job_info = hash_register_job_info,
    .store_job_info = hash_store_job_info,
    .store = pmix_gds_hash_store,
    .store_modex = hash_store_modex,
    .fetch = pmix_gds_hash_fetch,
    .setup_fork = setup_fork,
    .add_nspace = nspace_add,
    .del_nspace = nspace_del,
    .add_session = session_add,
    .del_session = session_del,
    .pack_update = hash_pack_update,
    .accept_update = hash_accept_update,
    .add_job_data = hash_add_job_data,
    .assemb_kvs_req = assemb_kvs_req,
    .accept_kvs_resp = accept_kvs_resp,
    .fetch_arrays = pmix_gds_hash_fetch_arrays,
    .mark_modex_complete = mark_modex_complete,
    .recv_modex_complete = recv_modex_complete,
    .drop_published = drop_published
};

static pmix_status_t hash_init(pmix_info_t info[], size_t ninfo)
{

    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    PMIX_CONSTRUCT(&pmix_mca_gds_hash_component.mysessions, pmix_list_t);
    PMIX_CONSTRUCT(&pmix_mca_gds_hash_component.myjobs, pmix_list_t);

    return PMIX_SUCCESS;
}

static void hash_finalize(void)
{
    PMIX_LIST_DESTRUCT(&pmix_mca_gds_hash_component.mysessions);
    PMIX_LIST_DESTRUCT(&pmix_mca_gds_hash_component.myjobs);
    return;
}

static pmix_status_t hash_assign_module(pmix_info_t *info, size_t ninfo, int *priority)
{
    size_t n;
    char **options;

    *priority = 10;
    if (NULL != info) {
        for (n = 0; n < ninfo; n++) {
            if (0 == strncmp(info[n].key, PMIX_GDS_MODULE, PMIX_MAX_KEYLEN)) {
                /* the directive comes from the application or the
                 * environment, so it may be malformed - a non-string
                 * value, or a string that splits to nothing. Either way
                 * we simply keep our default bid. */
                if (PMIX_STRING != info[n].value.type ||
                    NULL == info[n].value.data.string) {
                    break;
                }
                options = PMIx_Argv_split(info[n].value.data.string, ',');
                if (NULL == options) {
                    break;
                }
                if (0 <= PMIx_Argv_idx(options, "hash")) {
                    /* they specifically asked for us */
                    *priority = 100;
                }
                PMIx_Argv_free(options);
                break;
            }
        }
    }
    return PMIX_SUCCESS;
}

static pmix_status_t hash_cache_job_info(struct pmix_namespace_t *ns,
                                         pmix_info_t info[],
                                         size_t ninfo)
{
    pmix_namespace_t *nptr = (pmix_namespace_t *) ns;
    pmix_job_t *trk;
    pmix_hash_table_t *ht;
    pmix_kval_t *kvptr, kv;
    pmix_value_t val;
    pmix_info_t *iptr;
    char **nodes = NULL, **procs = NULL;
    uint32_t sid = UINT32_MAX;
    pmix_rank_t rank;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n, j, size, idpos;
    uint32_t flags = 0;
    bool found;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "[%s:%d] gds:hash:cache_job_info for nspace %s with %lu info",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank, nptr->nspace, ninfo);

    trk = pmix_gds_hash_get_tracker(nptr->nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }

    /* if there isn't any data, then be content with just
     * creating the tracker */
    if (NULL == info || 0 == ninfo) {
        return PMIX_SUCCESS;
    }

    /* cache the job info on the internal hash table for this nspace */
    ht = &trk->internal;
    for (n = 0; n < ninfo; n++) {
        pmix_output_verbose(12, pmix_gds_base_framework.framework_output,
                            "%s gds:hash:cache_job_info for key %s",
                            PMIX_NAME_PRINT(&pmix_globals.myid), info[n].key);
        if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_ID)) {
            rc = PMIx_Value_get_number(&info[n].value, &sid, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
            /* called for the binding it performs - this job now belongs
             * to that session. The tracker it returns is not needed
             * here; a lone session key below finds it by the same id. */
            (void) pmix_gds_hash_check_session(trk, sid, true);
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_INFO_ARRAY)) {
            if (PMIX_SUCCESS != (rc = pmix_gds_hash_process_session_array(&info[n].value, trk))) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO_ARRAY)) {
            rc = pmix_gds_hash_process_job_array(&info[n], trk, &flags, &procs, &nodes);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_APP_INFO_ARRAY)) {
            if (PMIX_SUCCESS != (rc = pmix_gds_hash_process_app_array(&info[n].value, trk))) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_NODE_INFO_ARRAY)) {
            rc = pmix_gds_hash_process_node_array(&info[n].value, &trk->nodeinfo);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_NODE_MAP)) {
            /* not allowed to get this more than once */
            if (flags & PMIX_HASH_NODE_MAP) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                rc = PMIX_ERR_BAD_PARAM;
                goto release;
            }
            /* parse the regex to get the argv array of node names */
            rc = pmix_gds_hash_parse_nodemap(&info[n].value, &nodes);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
            /* mark that we got the map */
            flags |= PMIX_HASH_NODE_MAP;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_PROC_MAP)) {
            /* not allowed to get this more than once */
            if (flags & PMIX_HASH_PROC_MAP) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                rc = PMIX_ERR_BAD_PARAM;
                goto release;
            }
            /* parse the regex to get the argv array containing proc ranks on each node */
            rc = pmix_gds_hash_parse_procmap(&info[n].value, &procs);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
            /* mark that we got the map */
            flags |= PMIX_HASH_PROC_MAP;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY)) {
            found = false;
            /* an array of data pertaining to a specific proc */
            if (!pmix_gds_base_info_array(&info[n].value, &iptr, &size)) {
                PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                rc = PMIX_ERR_TYPE_MISMATCH;
                goto release;
            }
            /* the array has to say which proc it describes - the host
             * may do that with a rank or a procid, in any position */
            rc = pmix_gds_base_proc_array_id(iptr, size, &rank, &idpos);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
            /* cycle thru the values for this rank and store them,
             * skipping the entry that identified the array */
            for (j = 0; j < size; j++) {
                if (j == idpos) {
                    continue;
                }
                /* if the key is PMIX_QUALIFIED_VALUE, then the value
                 * consists of a data array that starts with the key-value
                 * itself followed by the qualifiers */
                pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                                    "[%s:%d] gds:hash:cache_job_info proc data for [%s:%u]: key %s",
                                    pmix_globals.myid.nspace, pmix_globals.myid.rank, trk->ns, rank,
                                    iptr[j].key);
                if (PMIX_CHECK_KEY(&iptr[j], PMIX_QUALIFIED_VALUE)) {
                    rc = pmix_gds_hash_store_qualified(ht, rank, &iptr[j].value);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        goto release;
                    }
                }
                else {
                    kv.key = iptr[j].key;
                    kv.value = &iptr[j].value;
                    /* store it in the hash_table */
                    rc = pmix_hash_store(ht, rank, &kv, NULL, 0, NULL);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        goto release;
                    }
                }
                /* if this is the appnum, pass it to the pmdl framework */
                if (PMIX_CHECK_KEY(&iptr[j], PMIX_APPNUM)) {
                    pmix_pmdl.setup_client(trk->nptr, rank, iptr[j].value.data.uint32);
                    found = true;
                    if (rank == pmix_globals.myid.rank) {
                        pmix_globals.appnum = iptr[j].value.data.uint32;
                    }
                }
            }
            if (!found) {
                /* if they didn't give us an appnum for this proc, we have
                 * to assume it is appnum=0 */
                uint32_t zero = 0;
                kv.key = PMIX_APPNUM;
                kv.value = &val;
                PMIX_VALUE_LOAD(&val, &zero, PMIX_UINT32);
                rc = pmix_hash_store(ht, rank, &kv, NULL, 0, NULL);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto release;
                }
                pmix_pmdl.setup_client(trk->nptr, rank, val.data.uint32);
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_MODEL_LIBRARY_NAME) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_PROGRAMMING_MODEL) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_MODEL_LIBRARY_VERSION) ||
                   PMIX_CHECK_KEY(&info[n], PMIX_PERSONALITY)) {
            // pass this info to the pmdl framework
            pmix_pmdl.setup_nspace(trk->nptr, &info[n]);
        } else if (PMIX_ERR_TAKE_NEXT_OPTION !=
                   (rc = pmix_gds_hash_store_lone_realm_key(trk, sid, info[n].key,
                                                             &info[n].value))) {
            /* A lone key naming a realm. The rule - this job's session,
             * this node, the one app - lives in
             * pmix_gds_hash_store_lone_realm_key() so that the other
             * paths taking one - the reply to a keyed get in
             * accept_kvs_resp(), and a realm key inside a
             * PMIX_JOB_INFO_ARRAY - cannot file it somewhere else.
             * TAKE_NEXT_OPTION means the key names no realm, and the
             * arms below handle it as job data. */
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto release;
            }
        } else {
            if (PMIX_CHECK_KEY(&info[n], PMIX_QUALIFIED_VALUE)) {
                rc = pmix_gds_hash_store_qualified(ht, PMIX_RANK_WILDCARD, &info[n].value);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto release;
                }
            } else {
                /* just a value relating to the entire job */
                kv.key = info[n].key;
                kv.value = &info[n].value;
                rc = pmix_hash_store(ht, PMIX_RANK_WILDCARD, &kv, NULL, 0, NULL);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    goto release;
                }
                /* if this is the job size, then store it in
                 * the nptr tracker and flag that we were given it */
                if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_SIZE)) {
                    flags |= PMIX_HASH_JOB_SIZE;
                } else if (PMIX_CHECK_KEY(&info[n], PMIX_NUM_NODES)) {
                    flags |= PMIX_HASH_NUM_NODES;
                } else if (PMIX_CHECK_KEY(&info[n], PMIX_MAX_PROCS)) {
                    flags |= PMIX_HASH_MAX_PROCS;
                }
                apply_job_value_effects(nptr, &info[n]);
            }
        }
    }

    /* now add any global data that was provided */
    if (!trk->gdata_added) {
        PMIX_LIST_FOREACH (kvptr, &pmix_server_globals.gdata, pmix_kval_t) {
            if (PMIX_CHECK_KEY(kvptr, PMIX_QUALIFIED_VALUE)) {
                rc = pmix_gds_hash_store_qualified(ht, PMIX_RANK_WILDCARD, kvptr->value);
            } else {
                rc = pmix_hash_store(ht, PMIX_RANK_WILDCARD, kvptr, NULL, 0, NULL);
            }
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        trk->gdata_added = true;
    }

    /* we must have the proc AND node maps */
    if (NULL != procs && NULL != nodes) {
        if (PMIX_SUCCESS != (rc = pmix_gds_hash_store_map(trk, nodes, procs, flags))) {
            PMIX_ERROR_LOG(rc);
        }
    }

release:
    if (NULL != nodes) {
        PMIx_Argv_free(nodes);
    }
    if (NULL != procs) {
        PMIx_Argv_free(procs);
    }
    return rc;
}

static pmix_status_t register_info(pmix_peer_t *peer,
                                   pmix_namespace_t *ns,
                                   pmix_buffer_t *reply)
{
    pmix_job_t *trk;
    pmix_hash_table_t *ht;
    pmix_value_t blob;
    pmix_list_t values;
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_info_t *info;
    size_t ninfo, n;
    pmix_kval_t kv, *kvptr;
    pmix_buffer_t buf;
    pmix_rank_t rank, *ranks;
    size_t nranks, ri;
    pmix_list_t results;
    char *hname;
    pmix_nodeinfo_t *nd;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "REGISTERING FOR PEER %s type %d.%d.%d",
                        PMIX_PNAME_PRINT(&peer->info->pname), peer->proc_type.major,
                        peer->proc_type.minor, peer->proc_type.release);

    trk = pmix_gds_hash_get_tracker(ns->nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }
    /* the job data is stored on the internal hash table */
    ht = &trk->internal;

    /* fetch all values from the hash table tied to rank=wildcard */
    PMIX_CONSTRUCT(&values, pmix_list_t);
    rc = pmix_hash_fetch(ht, PMIX_RANK_WILDCARD, NULL, NULL, 0, &values, NULL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_LIST_DESTRUCT(&values);
        return rc;
    }
    /* Note the rc check after every pack below. This reply is cached on
     * the nspace and handed to every remaining local client of the job,
     * so a pack that fails part way through and is not noticed does not
     * cost one client some data - it silently gives all of them a
     * truncated job description, reported as success. */
    PMIX_LIST_FOREACH(kvptr, &values, pmix_kval_t) {
        PMIX_BFROPS_PACK(rc, peer, reply, kvptr, 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_LIST_DESTRUCT(&values);
            return rc;
        }
    }
    PMIX_LIST_DESTRUCT(&values);

    /* get any session-level info for this job */
    PMIX_CONSTRUCT(&results, pmix_list_t);
    rc = pmix_gds_hash_fetch_sessioninfo(peer, NULL, trk, NULL, 0, &results);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kvptr, &results, pmix_kval_t) {
            PMIX_BFROPS_PACK(rc, peer, reply, kvptr, 1, PMIX_KVAL);
            if (PMIX_SUCCESS != rc) {
                break;
            }
        }
    }
    PMIX_LIST_DESTRUCT(&results);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* get any node-level info for this job */
    PMIX_CONSTRUCT(&results, pmix_list_t);
    rc = pmix_gds_hash_fetch_nodeinfo(peer, NULL, &trk->nodeinfo, NULL, 0, &results);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kvptr, &results, pmix_kval_t) {
            /* if the peer is earlier than v3.2.x, it is expecting
             * node info to be in the form of an array, but with the
             * hostname as the key. Detect and convert that here */
            if (PMIX_PEER_IS_EARLIER(peer, 3, 1, 100)) {
                info = (pmix_info_t *) kvptr->value->data.darray->array;
                ninfo = kvptr->value->data.darray->size;
                hname = NULL;
                nd = NULL;
                /* find the hostname */
                for (n = 0; n < ninfo; n++) {
                    if (PMIX_CHECK_KEY(&info[n], PMIX_HOSTNAME)) {
                        free(kvptr->key);
                        kvptr->key = strdup(info[n].value.data.string);
                        PMIX_BFROPS_PACK(rc, peer, reply, kvptr, 1, PMIX_KVAL);
                        hname = kvptr->key;
                        break;
                    }
                }
                /* Such a peer finds a node's array by looking the name up
                 * as a key - an exact match, with none of the alias
                 * handling our own lookups do. The node is stored under
                 * the name we keep for it, and by default that is the
                 * short one, so a peer asking by the fully qualified name
                 * (what gethostname() commonly returns) found nothing.
                 * File the array under each of the node's aliases too. */
                if (PMIX_SUCCESS == rc && NULL != hname) {
                    nd = pmix_gds_hash_check_nodename(&trk->nodeinfo, hname);
                    if (NULL != nd && NULL != nd->aliases) {
                        for (n = 0; PMIX_SUCCESS == rc && NULL != nd->aliases[n]; n++) {
                            if (0 == strcmp(nd->aliases[n], hname)) {
                                continue;
                            }
                            /* borrow the key slot - hname keeps the one it owns */
                            kvptr->key = nd->aliases[n];
                            PMIX_BFROPS_PACK(rc, peer, reply, kvptr, 1, PMIX_KVAL);
                            kvptr->key = hname;
                        }
                    }
                }
                /* our own node is the one our hostname resolves to, by
                 * name or alias - not just the one whose name is spelled
                 * identically */
                if (PMIX_SUCCESS == rc && NULL != nd &&
                    nd == pmix_gds_hash_check_nodename(&trk->nodeinfo, pmix_globals.hostname)) {
                    /* older versions are looking for node-level keys for
                     * only their own node as standalone keys */
                    for (n = 0; n < ninfo; n++) {
                        if (pmix_check_node_info(info[n].key)) {
                            kv.key = strdup(info[n].key);
                            kv.value = &info[n].value;
                            PMIX_BFROPS_PACK(rc, peer, reply, &kv, 1, PMIX_KVAL);
                            /* kv is a borrowed view of info[n] on the stack -
                             * it was never PMIX_CONSTRUCTed and its value
                             * points into the caller's array. Running the
                             * kval destructor over it would dereference an
                             * uninitialized obj_class and then free a pointer
                             * into the middle of that array. Only the key is
                             * ours to release. */
                            free(kv.key);
                            kv.key = NULL;
                        }
                    }
                }
            } else {
                PMIX_BFROPS_PACK(rc, peer, reply, kvptr, 1, PMIX_KVAL);
            }
            if (PMIX_SUCCESS != rc) {
                break;
            }
        }
    }
    PMIX_LIST_DESTRUCT(&results);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* get any app-level info for this job */
    PMIX_CONSTRUCT(&results, pmix_list_t);
    rc = pmix_gds_hash_fetch_appinfo(peer, NULL, &trk->apps, NULL, 0, &results);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kvptr, &results, pmix_kval_t) {
            PMIX_BFROPS_PACK(rc, peer, reply, kvptr, 1, PMIX_KVAL);
            if (PMIX_SUCCESS != rc) {
                break;
            }
        }
    }
    PMIX_LIST_DESTRUCT(&results);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* get the proc-level data for each proc in the job - each rank the
     * table holds data for, which is not bounded by the job's size: a host
     * that shrinks a running job lowers it without renumbering the ranks
     * that remain */
    rc = pmix_hash_stored_ranks(&ht, 1, &ranks, &nranks);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "FETCHING PROC INFO FOR NSPACE %s NPROCS %u RANKS HELD %lu",
                        ns->nspace, ns->nprocs, (unsigned long) nranks);
    for (ri = 0; ri < nranks; ri++) {
        rank = ranks[ri];
        pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                            "FETCHING PROC INFO FOR RANK %s", PMIX_RANK_PRINT(rank));
        PMIX_CONSTRUCT(&values, pmix_list_t);
        rc = pmix_hash_fetch(ht, rank, NULL, NULL, 0, &values, NULL);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_LIST_DESTRUCT(&values);
            free(ranks);
            return rc;
        }
        if (0 == pmix_list_get_size(&values)) {
            PMIX_LIST_DESTRUCT(&values);
            continue;
        }
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, peer, &buf, &rank, 1, PMIX_PROC_RANK);

        PMIX_LIST_FOREACH(kvptr, &values, pmix_kval_t) {
            if (PMIX_SUCCESS != rc) {
                break;
            }
            PMIX_BFROPS_PACK(rc, peer, &buf, kvptr, 1, PMIX_KVAL);
        }
        PMIX_LIST_DESTRUCT(&values);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&buf);
            free(ranks);
            return rc;
        }
        kv.key = PMIX_PROC_BLOB;
        kv.value = &blob;
        blob.type = PMIX_BYTE_OBJECT;
        PMIX_UNLOAD_BUFFER(&buf, blob.data.bo.bytes, blob.data.bo.size);
        PMIX_BFROPS_PACK(rc, peer, reply, &kv, 1, PMIX_KVAL);
        PMIX_VALUE_DESTRUCT(&blob);
        PMIX_DESTRUCT(&buf);
        if (PMIX_SUCCESS != rc) {
            /* this reply is cached on the nspace and handed to every
             * remaining local client, so a pack that fails here has to
             * fail the registration rather than truncate the job
             * description for all of them - see the note above */
            PMIX_ERROR_LOG(rc);
            free(ranks);
            return rc;
        }
    }
    free(ranks);

    /* Reaching here means the whole reply packed: every real failure
     * above returns directly.
     *
     * rc, though, may still hold the PMIX_ERR_NOT_FOUND that the LAST
     * rank's fetch reported, and returning that failed the entire
     * registration - the caller logs it and the client is handed no job
     * data at all. A rank with no per-rank data is ordinary, not an
     * error: the loop runs to at least ns->nprocs, so any job whose size exceeds
     * the ranks the host actually described ends on one. */
    return PMIX_SUCCESS;
}

/* What this delivery will add to ns->ndelivered once the switchyard has
 * queued it: one, unless the peer's rank was counted already - it is a
 * process that connected again (see the PMIX_REQ_CMD arm of
 * pmix_server_switchyard) */
static size_t delivery_counts(const pmix_peer_t *peer)
{
    return peer->info->jobdata_counted ? 0 : 1;
}

/* the purpose of this function is to pack the job-level
 * info stored in the pmix_namespace_t into a buffer and send
 * it to the given client */
static pmix_status_t hash_register_job_info(struct pmix_peer_t *pr, pmix_buffer_t *reply)
{
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    pmix_namespace_t *ns = peer->nptr;
    char *msg;
    pmix_status_t rc;
    pmix_job_t *trk;

    if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        /* this function is only available on servers */
        PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
        return PMIX_ERR_NOT_SUPPORTED;
    }

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "%s gds:hash:register_job_info for peer %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIX_PEER_PRINT(peer));

    /* first see if we already have processed this data
     * for another peer in this nspace so we don't waste
     * time doing it again */
    if (NULL != ns->jobbkt) {
        pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                            "[%s:%d] gds:hash:register_job_info copying prepacked payload",
                            pmix_globals.myid.nspace, pmix_globals.myid.rank);
        /* we have packed this before - can just deliver it */
        PMIX_BFROPS_COPY_PAYLOAD(rc, peer, reply, ns->jobbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        /* now see if we have delivered it to all our local clients for
         * this nspace. ndelivered counts the deliveries that have
         * *completed*, and the caller bumps it after we return - so on
         * this call it names the client before this one. Comparing it
         * with nlocalprocs directly therefore never matched during the
         * nlocalprocs deliveries that actually happen, and the cached
         * copy was held until the namespace itself went away. A job the
         * host has grown can have had more deliveries than its count
         * held at the time, so "at least" rather than "exactly". A rank
         * already counted - a process that connected again - is not
         * counted again (jobdata_counted), so it does not bring the
         * count closer either. */
        if (!PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer) &&
            ns->ndelivered + delivery_counts(peer) >= ns->nlocalprocs) {
            /* we have, so let's get rid of the packed
             * copy of the data */
            PMIX_RELEASE(ns->jobbkt);
            ns->jobbkt = NULL;
        }
        return rc;
    }

    /* setup a tracker for this nspace as we will likely
     * need it again */
    trk = pmix_gds_hash_get_tracker(ns->nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }

    /* the job info for the specified nspace has
     * been given to us in the info array - pack
     * them for delivery */
    /* pack the name of the nspace */
    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "[%s:%d] gds:hash:register_job_info packing new payload",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank);
    msg = ns->nspace;
    PMIX_BFROPS_PACK(rc, peer, reply, &msg, 1, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    rc = register_info(peer, ns, reply);
    if (PMIX_SUCCESS == rc) {
        /* if more local clients of this nspace are still to come,
         * save this packed object so we don't do this again. Counted
         * from the deliveries made, not from the job's start: a rank
         * the host adds to a running job may be the only one left */
        if (PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer) ||
            (SIZE_MAX != ns->nlocalprocs &&
             ns->ndelivered + delivery_counts(peer) < ns->nlocalprocs)) {
            PMIX_RETAIN(reply);
            ns->jobbkt = reply;
        }
    } else {
        PMIX_ERROR_LOG(rc);
    }

    return rc;
}

static pmix_status_t hash_store_job_info(const char *nspace, pmix_buffer_t *buf)
{
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_kval_t kptr, kp2, *kp3, *kp4, kv, kv2;
    pmix_value_t val;
    int32_t cnt;
    size_t nnodes, n, sz, idpos;
    uint32_t i, j, sid = UINT32_MAX;
    char **procs = NULL;
    pmix_byte_object_t *bo;
    pmix_buffer_t buf2;
    pmix_rank_t rank;
    pmix_job_t *trk;
    pmix_hash_table_t *ht;
    char **nodelist = NULL;
    pmix_nodeinfo_t *nd;
    pmix_namespace_t *ns, *nptr;
    pmix_info_t *iptr;
    pmix_session_t *s = NULL;
    pmix_apptrkr_t *apptr;
    bool found;
    bool myproc;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "[%s:%u] pmix:gds:hash store job info for nspace %s",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank, nspace);

    /* check buf data */
    if ((NULL == buf) || (0 == buf->bytes_used)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    trk = pmix_gds_hash_get_tracker(nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }
    ht = &trk->internal;

    /* retrieve the nspace pointer */
    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr) {
        /* only can happen if we are out of mem */
        return PMIX_ERR_NOMEM;
    }

    cnt = 1;
    PMIX_CONSTRUCT(&kptr, pmix_kval_t);
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &kptr, &cnt, PMIX_KVAL);
    while (PMIX_SUCCESS == rc) {
        pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                            "[%s:%u] pmix:gds:hash store job info working key %s",
                            pmix_globals.myid.nspace, pmix_globals.myid.rank,
                            PMIx_Get_attribute_name(kptr.key));
        if ((PMIX_CHECK_KEY(&kptr, PMIX_PROC_BLOB) || PMIX_CHECK_KEY(&kptr, PMIX_MAP_BLOB)) &&
            (NULL == kptr.value || PMIX_BYTE_OBJECT != kptr.value->type)) {
            /* the key says a blob, the value has to be one */
            rc = PMIX_ERR_TYPE_MISMATCH;
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&kptr);
            return rc;
        }
        if (PMIX_CHECK_KEY(&kptr, PMIX_PROC_BLOB)) {
            bo = &(kptr.value->data.bo);
            PMIX_CONSTRUCT(&buf2, pmix_buffer_t);
            PMIX_LOAD_BUFFER(pmix_client_globals.myserver, &buf2, bo->bytes, bo->size);
            /* start by unpacking the rank */
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &buf2,
                               &rank, &cnt, PMIX_PROC_RANK);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                PMIX_DESTRUCT(&buf2);
                return rc;
            }
            if (PMIX_CHECK_NSPACE(pmix_globals.myid.nspace, nptr->nspace) &&
                rank == pmix_globals.myid.rank) {
                myproc = true;
            } else {
                myproc = false;
            }
            /* unpack the blob and save the values for this rank */
            cnt = 1;
            PMIX_CONSTRUCT(&kp2, pmix_kval_t);
            PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &buf2, &kp2, &cnt, PMIX_KVAL);
            while (PMIX_SUCCESS == rc) {
                /* this is data provided by a job-level exchange, so store it
                 * in the job-level data hash_table */
                pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                    "%s pmix:gds:hash store proc info for rank %u working key %s",
                    PMIX_NAME_PRINT(&pmix_globals.myid), rank, kp2.key);
                if (PMIX_CHECK_KEY(&kp2, PMIX_QUALIFIED_VALUE)) {
                    rc = pmix_gds_hash_store_qualified(ht, rank, kp2.value);
                } else {
                    rc = pmix_hash_store(ht, rank, &kp2, NULL, 0, NULL);
                }
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&kp2);
                    PMIX_DESTRUCT(&kptr);
                    PMIX_DESTRUCT(&buf2);
                    return rc;
                }
                if (myproc) {
                    if (PMIX_CHECK_KEY(&kp2, PMIX_APPNUM)) {
                        rc = PMIx_Value_get_number(kp2.value, &pmix_globals.appnum, PMIX_UINT32);
                    } else if (PMIX_CHECK_KEY(&kp2, PMIX_NODEID)) {
                        rc = PMIx_Value_get_number(kp2.value, &pmix_globals.nodeid, PMIX_UINT32);
                    } else if (PMIX_CHECK_KEY(&kp2, PMIX_HOSTNAME) &&
                               PMIX_STRING == kp2.value->type &&
                               NULL != kp2.value->data.string) {
                        if (NULL != pmix_globals.hostname) {
                            free(pmix_globals.hostname);
                        }
                        pmix_globals.hostname = strdup(kp2.value->data.string);
                    }
                }
                cnt = 1;
                PMIX_DESTRUCT(&kp2);
                PMIX_CONSTRUCT(&kp2, pmix_kval_t);
                PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &buf2, &kp2, &cnt, PMIX_KVAL);
            }
            /* cleanup */
            PMIX_DESTRUCT(&buf2); // releases the original kptr data
            PMIX_DESTRUCT(&kp2);
        } else if (PMIX_CHECK_KEY(&kptr, PMIX_MAP_BLOB)) {
            /* transfer the byte object for unpacking */
            bo = &(kptr.value->data.bo);
            PMIX_CONSTRUCT(&buf2, pmix_buffer_t);
            PMIX_LOAD_BUFFER(pmix_client_globals.myserver, &buf2, bo->bytes, bo->size);
            /* start by unpacking the number of nodes */
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &buf2, &nnodes, &cnt, PMIX_SIZE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                PMIX_DESTRUCT(&buf2);
                return rc;
            }
            for (i = 0; i < nnodes; i++) {
                /* unpack the list of procs on each node */
                cnt = 1;
                PMIX_CONSTRUCT(&kv, pmix_kval_t);
                PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &buf2, &kv, &cnt, PMIX_KVAL);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&kptr);
                    PMIX_DESTRUCT(&buf2);
                    PMIX_DESTRUCT(&kv);
                    return rc;
                }
                /* a node's name, and the list of its peers */
                if (NULL == kv.key || NULL == kv.value || PMIX_STRING != kv.value->type) {
                    rc = PMIX_ERR_TYPE_MISMATCH;
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&kptr);
                    PMIX_DESTRUCT(&kv);
                    PMIX_DESTRUCT(&buf2);
                    PMIx_Argv_free(nodelist);
                    return rc;
                }
                /* track the nodes in this nspace */
                PMIx_Argv_append_nosize(&nodelist, kv.key);
                /* check and see if we already have this node */
                nd = pmix_gds_hash_check_nodename(&trk->nodeinfo, kv.key);
                if (NULL == nd) {
                    nd = PMIX_NEW(pmix_nodeinfo_t);
                    nd->hostname = strdup(kv.key);
                    pmix_list_append(&trk->nodeinfo, &nd->super);
                }
                /* save the list of peers for this node */
                kp3 = PMIX_NEW(pmix_kval_t);
                if (NULL == kp3) {
                    PMIX_DESTRUCT(&kptr);
                    PMIX_DESTRUCT(&kv);
                    PMIX_DESTRUCT(&buf2);
                    PMIx_Argv_free(nodelist);
                    return PMIX_ERR_NOMEM;
                }
                kp3->key = strdup(PMIX_LOCAL_PEERS);
                kp3->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
                if (NULL == kp3->value) {
                    PMIX_RELEASE(kp3);
                    PMIX_DESTRUCT(&kptr);
                    PMIX_DESTRUCT(&kv);
                    PMIX_DESTRUCT(&buf2);
                    PMIx_Argv_free(nodelist);
                    return PMIX_ERR_NOMEM;
                }
                kp3->value->type = PMIX_STRING;
                kp3->value->data.string = strdup(NULL == kv.value->data.string
                                                     ? "" : kv.value->data.string);
                /* ensure this item only appears once on the list */
                PMIX_LIST_FOREACH (kp4, &nd->info, pmix_kval_t) {
                    if (PMIX_CHECK_KEY(kp4, kp3->key)) {
                        pmix_list_remove_item(&nd->info, &kp4->super);
                        PMIX_RELEASE(kp4);
                        break;
                    }
                }
                pmix_list_append(&nd->info, &kp3->super);
                /* split the list of procs so we can store their
                 * individual location data */
                procs = PMIx_Argv_split(kp3->value->data.string, ',');
                kv2.value = &val;
                val.type = PMIX_STRING;
                /* a node in the map may hold none of the job's procs, and
                 * the split of an empty list is NULL */
                for (j = 0; NULL != procs && NULL != procs[j]; j++) {
                    /* store the hostname for each proc - again, this is
                     * data obtained via a job-level exchange, so store it
                     * in the job-level data hash_table */
                    kv2.key = PMIX_HOSTNAME;
                    val.data.string = kv.key;
                    rank = strtol(procs[j], NULL, 10);
                    pmix_output_verbose(
                        2, pmix_gds_base_framework.framework_output,
                        "[%s:%u] pmix:gds:hash store map info for rank %u working key %s",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank, rank, kv2.key);
                    /* this describes where *this* proc is running, so it
                     * belongs to that rank. Storing it against
                     * PMIX_RANK_WILDCARD would both lose the per-rank
                     * answer and leave the job-level PMIX_HOSTNAME set to
                     * whichever node happened to be processed last. */
                    rc = pmix_hash_store(ht, rank, &kv2, NULL, 0, NULL);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DESTRUCT(&kptr);
                        PMIX_DESTRUCT(&kv);
                        PMIX_DESTRUCT(&buf2);
                        PMIx_Argv_free(procs);
                        PMIx_Argv_free(nodelist);
                        return rc;
                    }
                }
                PMIx_Argv_free(procs);
                PMIX_DESTRUCT(&kv);
            }
            if (NULL != nodelist) {
                /* store the comma-delimited list of nodes hosting
                 * procs in this nspace */
                kv2.key = PMIX_NODE_LIST;
                kv2.value = &val;
                val.type = PMIX_STRING;
                val.data.string = PMIx_Argv_join(nodelist, ',');
                PMIx_Argv_free(nodelist);
                rc = pmix_hash_store(ht, PMIX_RANK_WILDCARD, &kv2, NULL, 0, NULL);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&kptr);
                    PMIX_VALUE_DESTRUCT(&val);
                    PMIX_DESTRUCT(&buf2);
                    return rc;
                }
                PMIX_VALUE_DESTRUCT(&val);
            }
            /* cleanup */
            PMIX_DESTRUCT(&buf2);
        } else if (PMIX_CHECK_KEY(&kptr, PMIX_SESSION_ID)) {
            rc = PMIx_Value_get_number(kptr.value, &sid, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            }
            s = pmix_gds_hash_check_session(trk, sid, true);
            if (PMIX_CHECK_NSPACE(nspace, pmix_globals.myid.nspace)) {
                pmix_globals.sessionid = sid;
            }
        } else if (PMIX_CHECK_KEY(&kptr, PMIX_SESSION_INFO_ARRAY)) {
            if (PMIX_SUCCESS != (rc = pmix_gds_hash_process_session_array(kptr.value, trk))) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            }
        } else if (pmix_check_session_info(kptr.key)) {
            /* a lone key must belong to this job's session */
            if (NULL == s) {
                s = pmix_gds_hash_check_session(trk, sid, true);
            }
            if (NULL == s) {
                /* the job is already bound to some other session, so
                 * there is nowhere to put this */
                rc = PMIX_ERR_BAD_PARAM;
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            }
            /* ensure the value isn't already on the session info */
            found = false;
            PMIX_LIST_FOREACH (kp3, &s->sessioninfo, pmix_kval_t) {
                if (PMIX_CHECK_KEY(kp3, kptr.key)) {
                    if (PMIX_EQUAL == PMIx_Value_compare(kp3->value, kptr.value)) {
                        found = true;
                    } else {
                        pmix_list_remove_item(&s->sessioninfo, &kp3->super);
                        PMIX_RELEASE(kp3);
                    }
                    break;
                }
            }
            if (!found) {
                /* add the provided value */
                kp3 = PMIX_NEW(pmix_kval_t);
                kp3->key = strdup(kptr.key);
                PMIX_VALUE_XFER(rc, kp3->value, kptr.value);
                pmix_list_append(&s->sessioninfo, &kp3->super);
            }
        } else if (PMIX_CHECK_KEY(&kptr, PMIX_APP_INFO_ARRAY)) {
            if (PMIX_SUCCESS != (rc = pmix_gds_hash_process_app_array(kptr.value, trk))) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            }
        } else if (pmix_check_app_info(kptr.key)) {
            /* they are passing us app-level info for a default
             * app number - have to assume it is app=0 */
            if (0 == pmix_list_get_size(&trk->apps)) {
                apptr = PMIX_NEW(pmix_apptrkr_t);
                pmix_list_append(&trk->apps, &apptr->super);
            } else if (1 < pmix_list_get_size(&trk->apps)) {
                rc = PMIX_ERR_BAD_PARAM;
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            } else {
                apptr = (pmix_apptrkr_t *) pmix_list_get_first(&trk->apps);
            }
            /* ensure the value isn't already on the app info */
            found = false;
            PMIX_LIST_FOREACH (kp3, &apptr->appinfo, pmix_kval_t) {
                if (PMIX_CHECK_KEY(kp3, kptr.key)) {
                    if (PMIX_EQUAL == PMIx_Value_compare(kp3->value, kptr.value)) {
                        found = true;
                    } else {
                        pmix_list_remove_item(&apptr->appinfo, &kp3->super);
                        PMIX_RELEASE(kp3);
                    }
                    break;
                }
            }
            if (!found) {
                /* add the provided value */
                kp3 = PMIX_NEW(pmix_kval_t);
                kp3->key = strdup(kptr.key);
                PMIX_VALUE_XFER(rc, kp3->value, kptr.value);
                pmix_list_append(&apptr->appinfo, &kp3->super);
            }
        } else if (PMIX_CHECK_KEY(&kptr, PMIX_NODE_INFO_ARRAY)) {
            rc = pmix_gds_hash_process_node_array(kptr.value, &trk->nodeinfo);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            }
        } else if (pmix_check_node_info(kptr.key)) {
            /* they are passing us the node-level info for just this
             * node - start by seeing if our node is on the list */
            nd = pmix_gds_hash_check_nodename(&trk->nodeinfo, pmix_globals.hostname);
            /* if not, then add it */
            if (NULL == nd) {
                nd = PMIX_NEW(pmix_nodeinfo_t);
                nd->hostname = strdup(pmix_globals.hostname);
                pmix_list_append(&trk->nodeinfo, &nd->super);
            }
            /* ensure the value isn't already on the node info */
            found = false;
            PMIX_LIST_FOREACH (kp3, &nd->info, pmix_kval_t) {
                if (PMIX_CHECK_KEY(kp3, kptr.key)) {
                    if (PMIX_EQUAL == PMIx_Value_compare(kp3->value, kptr.value)) {
                        found = true;
                    } else {
                        pmix_list_remove_item(&nd->info, &kp3->super);
                        PMIX_RELEASE(kp3);
                    }
                    break;
                }
            }
            if (!found) {
                /* add the provided value */
                kp3 = PMIX_NEW(pmix_kval_t);
                kp3->key = strdup(kptr.key);
                PMIX_VALUE_XFER(rc, kp3->value, kptr.value);
                pmix_list_append(&nd->info, &kp3->super);
            }
        } else if (PMIX_CHECK_KEY(&kptr, PMIX_PROC_INFO_ARRAY)) {
            /* the caching path checks this; so must the path that takes
             * the same key from a server's reply */
            if (!pmix_gds_base_info_array(kptr.value, &iptr, &sz)) {
                PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                PMIX_DESTRUCT(&kptr);
                return PMIX_ERR_TYPE_MISMATCH;
            }
            /* the array has to say which proc it describes - the host
             * may do that with a rank or a procid, in any position */
            rc = pmix_gds_base_proc_array_id(iptr, sz, &rank, &idpos);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            }
            for (n=0; n < sz; n++) {
                if (n == idpos) {
                    continue;
                }
                PMIX_CONSTRUCT(&kv, pmix_kval_t);
                kv.key = iptr[n].key;
                kv.value = &iptr[n].value;
                if (PMIX_CHECK_KEY(&kv, PMIX_QUALIFIED_VALUE)) {
                    rc = pmix_gds_hash_store_qualified(ht, rank, kv.value);
                } else {
                    rc = pmix_hash_store(ht, rank, &kv, NULL, 0, NULL);
                }
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&kptr);
                    return rc;
                }
            }
        } else {
            pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                                "[%s:%u] pmix:gds:hash store job info storing key %s for WILDCARD rank",
                                pmix_globals.myid.nspace, pmix_globals.myid.rank, kptr.key);
            if (PMIX_CHECK_KEY(&kptr, PMIX_QUALIFIED_VALUE)) {
                rc = pmix_gds_hash_store_qualified(ht, PMIX_RANK_WILDCARD, kptr.value);
            } else {
                rc = pmix_hash_store(ht, PMIX_RANK_WILDCARD, &kptr, NULL, 0, NULL);
            }
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kptr);
                return rc;
            }
            /* if this is the job size, then store it in
             * the nptr tracker */
            if (0 == nptr->nprocs && PMIX_CHECK_KEY(&kptr, PMIX_JOB_SIZE)) {
                nptr->nprocs = kptr.value->data.uint32;
            }
        }
        PMIX_DESTRUCT(&kptr);
        PMIX_CONSTRUCT(&kptr, pmix_kval_t);
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &kptr, &cnt, PMIX_KVAL);
    }
    /* need to release the leftover kptr */
    PMIX_DESTRUCT(&kptr);

    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_ERROR_LOG(rc);
    } else {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

/* One value - plain, or qualified (a PMIX_QUALIFIED_VALUE kval) - in one
 * table. */
static pmix_status_t store_value(pmix_hash_table_t *ht, pmix_rank_t rank,
                                 pmix_kval_t *kv)
{
    if (PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
        return pmix_gds_hash_store_qualified(ht, rank, kv->value);
    }
    return pmix_hash_store(ht, rank, kv, NULL, 0, NULL);
}

/* The key and qualifiers that name kv's value. For a qualified value the
 * qualifiers are copied out of its array and marked, which is how
 * pmix_hash_store() and pmix_hash_fetch() take them; free them with
 * PMIX_INFO_FREE(*quals, *nquals). */
static pmix_status_t value_name(pmix_kval_t *kv, const char **key,
                                pmix_info_t **quals, size_t *nquals)
{
    pmix_info_t *iptr;
    size_t sz, n;

    *quals = NULL;
    *nquals = 0;
    if (!PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
        *key = kv->key;
        return PMIX_SUCCESS;
    }
    if (!pmix_gds_base_info_array(kv->value, &iptr, &sz) || 0 == sz) {
        return PMIX_ERR_BAD_PARAM;
    }
    *key = iptr[0].key;
    if (1 < sz) {
        PMIX_INFO_CREATE(*quals, sz - 1);
        if (NULL == *quals) {
            return PMIX_ERR_NOMEM;
        }
        for (n = 1; n < sz; n++) {
            PMIX_INFO_XFER(&(*quals)[n - 1], &iptr[n]);
            PMIX_INFO_SET_QUALIFIER(&(*quals)[n - 1]);
        }
        *nquals = sz - 1;
    }
    return PMIX_SUCCESS;
}

/* Move the value named exactly key + quals for "rank" from one table to
 * another, if "from" holds it. Only for an entry of its own: a
 * PMIX_RANK_UNDEF store (a direct-modex reply filed under no rank) is
 * not any rank's put, and a search for it would take another rank's
 * value. */
static pmix_status_t move_value(pmix_hash_table_t *from, pmix_hash_table_t *to,
                                pmix_rank_t rank, const char *key,
                                pmix_info_t *quals, size_t nquals)
{
    return pmix_hash_move_value(from, to, rank, key, quals, nquals, NULL);
}

/* Store or delete a process's put data so that each value is held once.
 *
 * A key is in the table for the scope it was last put at: "local",
 * "remote" or "global". A key in "global" is in neither of the others for
 * that rank, so a reader on this node reads local + global and one
 * elsewhere remote + global, and both see exactly what the puts said:
 *
 *  - a PMIX_GLOBAL put replaces the value at both scopes, so it takes the
 *    key out of "local" and "remote";
 *  - a PMIX_LOCAL put of a key held in "global" replaces it for this node
 *    only: the global value moves to "remote", where it still answers
 *    readers elsewhere, and the new one goes in "local". PMIX_REMOTE is
 *    the mirror image;
 *  - PMIX_DEL_LOCAL of a key held in "global" leaves it for readers
 *    elsewhere: it moves to "remote". PMIX_DEL_REMOTE is the mirror
 *    image, and PMIX_DEL_GLOBAL takes it out of every table.
 *
 * A value is named by its key and exactly its qualifiers. A delete names
 * only the key, and takes out the plain value for it. */
static pmix_status_t store_scoped(pmix_job_t *trk, pmix_rank_t rank,
                                  pmix_scope_t scope, pmix_kval_t *kv)
{
    pmix_hash_table_t *mine = NULL, *other = NULL;
    pmix_info_t *quals = NULL;
    size_t nquals = 0;
    const char *key;
    pmix_status_t rc;

    if (PMIX_DEL_GLOBAL == scope) {
        rc = pmix_hash_remove_value(&trk->local, rank, kv->key, NULL, 0, NULL);
        if (PMIX_SUCCESS == rc) {
            rc = pmix_hash_remove_value(&trk->remote, rank, kv->key, NULL, 0, NULL);
        }
        if (PMIX_SUCCESS == rc) {
            rc = pmix_hash_remove_value(&trk->global, rank, kv->key, NULL, 0, NULL);
        }
        return rc;
    }
    if (PMIX_DEL_LOCAL == scope || PMIX_DEL_REMOTE == scope) {
        mine = (PMIX_DEL_LOCAL == scope) ? &trk->local : &trk->remote;
        other = (PMIX_DEL_LOCAL == scope) ? &trk->remote : &trk->local;
        rc = pmix_hash_remove_value(mine, rank, kv->key, NULL, 0, NULL);
        if (PMIX_SUCCESS == rc) {
            rc = move_value(&trk->global, other, rank, kv->key, NULL, 0);
        }
        return rc;
    }

    rc = value_name(kv, &key, &quals, &nquals);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    if (PMIX_GLOBAL == scope) {
        rc = store_value(&trk->global, rank, kv);
        if (PMIX_SUCCESS == rc) {
            rc = pmix_hash_remove_value(&trk->local, rank, key, quals, nquals, NULL);
        }
        if (PMIX_SUCCESS == rc) {
            rc = pmix_hash_remove_value(&trk->remote, rank, key, quals, nquals, NULL);
        }
    } else {
        mine = (PMIX_LOCAL == scope) ? &trk->local : &trk->remote;
        other = (PMIX_LOCAL == scope) ? &trk->remote : &trk->local;
        /* store first: a failed store then changes nothing, and a failed
         * move takes the new value back out, so readers at this scope
         * still see the global one */
        rc = store_value(mine, rank, kv);
        if (PMIX_SUCCESS == rc) {
            rc = move_value(&trk->global, other, rank, key, quals, nquals);
            if (PMIX_SUCCESS != rc) {
                (void) pmix_hash_remove_value(mine, rank, key, quals, nquals, NULL);
            }
        }
    }
    if (NULL != quals) {
        PMIX_INFO_FREE(quals, nquals);
    }
    return rc;
}

/* Another module holds the only copy of this value now - see
 * PMIX_GDS_DROP_PUBLISHED in gds.h. Take it out of its one table, and
 * nothing else: unlike a delete, no other table's copy is moved or
 * touched. A value that is not here is not an error. */
static pmix_status_t drop_published(const pmix_proc_t *proc, pmix_scope_t scope,
                                    const pmix_kval_t *kv)
{
    pmix_job_t *trk;
    pmix_info_t *quals = NULL;
    size_t nquals = 0;
    const char *key;
    pmix_status_t rc;

    if (NULL == proc || NULL == kv || NULL == kv->key || !PMIX_RANK_IS_VALID(proc->rank) ||
        (PMIX_LOCAL != scope && PMIX_GLOBAL != scope)) {
        return PMIX_ERR_BAD_PARAM;
    }
    trk = pmix_gds_hash_get_tracker(proc->nspace, false);
    if (NULL == trk) {
        return PMIX_SUCCESS;
    }
    rc = value_name((pmix_kval_t *) kv, &key, &quals, &nquals);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    rc = pmix_hash_remove_value((PMIX_LOCAL == scope) ? &trk->local : &trk->global,
                                proc->rank, key, quals, nquals, NULL);
    if (NULL != quals) {
        PMIX_INFO_FREE(quals, nquals);
    }
    return (PMIX_ERR_NOT_FOUND == rc) ? PMIX_SUCCESS : rc;
}

/* A value from a fence result: a rank of another server's, which reaches
 * us as that server's contribution - its remote view. It goes in
 * "remote". Nothing else stores a plain value for another server's rank
 * in "global": a group construct stores its members' data qualified by
 * the group's context ID, which a plain value never matches, and the
 * endpoint data a host hands us at the end of a construct carries the
 * scope it is to be stored at (PMIX_REMOTE). So there is no other copy
 * to replace. */
static pmix_status_t store_modex_value(pmix_job_t *trk, pmix_rank_t rank, pmix_kval_t *kv)
{
    return store_value(&trk->remote, rank, kv);
}

pmix_status_t pmix_gds_hash_store(const pmix_proc_t *proc,
                                  pmix_scope_t scope,
                                  pmix_kval_t *kv)
{
    pmix_job_t *trk;
    pmix_status_t rc;
    pmix_kval_t kp;
    pmix_rank_t rank;
    size_t j, size, idpos;
    pmix_info_t *iptr;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "%s gds:hash:hash_store for proc %s key %s type %s scope %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid), PMIX_NAME_PRINT(proc),
                        PMIx_Get_attribute_name(kv->key),
                        /* a delete carries no value */
                        (NULL == kv->value) ? "NONE"
                                            : PMIx_Data_type_string(kv->value->type),
                        PMIx_Scope_string(scope));

    if (NULL == kv->key) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* find the hash table for this nspace */
    trk = pmix_gds_hash_get_tracker(proc->nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }

    /* A delete names the same audiences as its storing counterpart but
     * removes the key instead of adding it. It carries no value, so none
     * of the array expansion below applies and none of it may run.
     *
     * pmix_hash_remove_data() translates the key through the
     * non-registering lookup, so deleting a key that was never stored
     * neither fails nor grows the keyindex with a name nobody stored.
     * That is also why "not found" is not an error here: asking for a
     * key to be gone when it already is has got what it asked for. */
    if (PMIX_DEL_INTERNAL == scope || PMIX_DEL_LOCAL == scope
        || PMIX_DEL_REMOTE == scope || PMIX_DEL_GLOBAL == scope) {
        if (PMIX_DEL_INTERNAL == scope) {
            rc = pmix_hash_remove_data(&trk->internal, proc->rank, kv->key, NULL);
        } else {
            rc = store_scoped(trk, proc->rank, scope, kv);
            if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
                return rc;
            }
            /* And the internal table. On a client it holds whatever we
             * have *read* about another process - accept_kvs_resp()
             * stores it at PMIX_INTERNAL under that process's rank - and
             * that copy is the whole reason a server tells its clients
             * about a removal at all, so it has to go too. */
            rc = pmix_hash_remove_data(&trk->internal, proc->rank, kv->key, NULL);
        }
        if (PMIX_ERR_NOT_FOUND == rc) {
            rc = PMIX_SUCCESS;
        }
        return rc;
    }

    /* if this is node/app data, then process it accordingly */
    if (PMIX_CHECK_KEY(kv, PMIX_NODE_INFO_ARRAY)) {
        rc = pmix_gds_hash_process_node_array(kv->value, &trk->nodeinfo);
        return rc;
    } else if (PMIX_CHECK_KEY(kv, PMIX_APP_INFO_ARRAY)) {
        rc = pmix_gds_hash_process_app_array(kv->value, trk);
        return rc;
    } else if (PMIX_CHECK_KEY(kv, PMIX_SESSION_INFO_ARRAY)) {
        rc = pmix_gds_hash_process_session_array(kv->value, trk);
        return rc;
    } else if (PMIX_CHECK_KEY(kv, PMIX_JOB_INFO_ARRAY)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* if the number of procs for the nspace object is new, then update it */
    if (0 == trk->nptr->nprocs && PMIX_CHECK_KEY(kv, PMIX_JOB_SIZE)) {
        trk->nptr->nprocs = kv->value->data.uint32;
    }

    /* store it in the corresponding hash table */
    if (PMIX_INTERNAL == scope) {
        /* if this is proc data, then we have to expand it and
         * store the values on that rank */
        if (PMIX_CHECK_KEY(kv, PMIX_PROC_INFO_ARRAY)) {
            /* an array of data pertaining to a specific proc */
            if (!pmix_gds_base_info_array(kv->value, &iptr, &size)) {
                PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                return PMIX_ERR_TYPE_MISMATCH;
            }
            /* the array has to say which proc it describes - the host
             * may do that with a rank or a procid, in any position */
            rc = pmix_gds_base_proc_array_id(iptr, size, &rank, &idpos);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }
            /* cycle thru the values for this rank and store them,
             * skipping the entry that identified the array */
            for (j = 0; j < size; j++) {
                if (j == idpos) {
                    continue;
                }
                if (PMIX_CHECK_KEY(&iptr[j], PMIX_QUALIFIED_VALUE)) {
                    rc = pmix_gds_hash_store_qualified(&trk->internal, rank, &iptr[j].value);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        return rc;
                    }
                    continue;
                }
                kp.key = iptr[j].key;
                kp.value = &iptr[j].value;
                pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                                    "%s gds:hash:STORE data for nspace %s rank %u: key %s",
                                    PMIX_NAME_PRINT(&pmix_globals.myid), trk->ns, rank, kp.key);
                /* store it in the hash_table */
                rc = pmix_hash_store(&trk->internal, rank, &kp, NULL, 0, NULL);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    return rc;
                }
            }
            return PMIX_SUCCESS;
        }
        /* if it isn't proc data, then store it */
        if (PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
            rc = pmix_gds_hash_store_qualified(&trk->internal, proc->rank, kv->value);
        } else {
            rc = pmix_hash_store(&trk->internal, proc->rank, kv, NULL, 0, NULL);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    } else if (PMIX_REMOTE == scope || PMIX_LOCAL == scope ||
               PMIX_GLOBAL == scope) {
        rc = store_scoped(trk, proc->rank, scope, kv);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    } else {
        return PMIX_ERR_BAD_PARAM;
    }

    return PMIX_SUCCESS;
}

/* this function is only called by the PMIx server when its
 * host has received data from some other peer. It therefore
 * always contains data solely from remote procs, and we
 * shall store it accordingly */
static pmix_status_t hash_store_modex(pmix_buffer_t *buf,
                                      const char *nspace,
                                      void *cbdata)
{
    return pmix_gds_base_store_modex(buf, nspace, _hash_store_modex, cbdata);
}

/* A blob flagged PMIX_GDS_MODEX_COMPLETE is all of the process's data:
 * take out whatever we hold for it in the remote table that the blob does
 * not carry, exactly as a tombstone for each such key would. */
static pmix_status_t drop_stale(pmix_job_t *trk, pmix_proc_t *proc, pmix_rank_t drank,
                                pmix_buffer_t *pbkt)
{
    pmix_list_t held;
    char **stale = NULL;
    pmix_proc_t dproc;
    pmix_status_t rc;
    int n;

    PMIX_CONSTRUCT(&held, pmix_list_t);
    rc = pmix_hash_fetch(&trk->remote, drank, NULL, NULL, 0, &held, NULL);
    if (PMIX_SUCCESS != rc) {
        PMIX_LIST_DESTRUCT(&held);
        /* nothing held for it, so nothing to drop */
        return (PMIX_ERR_NOT_FOUND == rc) ? PMIX_SUCCESS : rc;
    }
    rc = pmix_gds_base_modex_stale(pbkt, &held, &stale);
    PMIX_LIST_DESTRUCT(&held);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_LOAD_PROCID(&dproc, proc->nspace, drank);
    for (n = 0; NULL != stale && NULL != stale[n]; n++) {
        rc = pmix_hash_remove_data(&trk->remote, drank, stale[n], NULL);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            break;
        }
        rc = PMIX_SUCCESS;
        if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
            pmix_server_notify_deleted(&dproc, PMIX_DEL_REMOTE, stale[n], NULL);
        }
    }
    PMIx_Argv_free(stale);
    return rc;
}

static pmix_status_t _hash_store_modex(pmix_proc_t *proc,
                                       pmix_buffer_t *pbkt,
                                       uint8_t kind,
                                       uint8_t flags)
{
    pmix_job_t *trk;
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_kval_t kv;
    int32_t cnt;

    /* This store accumulates - a value replaces the one it matches and
     * everything else stays - so a delta contribution needs no different
     * handling here. It matters to a datastore that retires what an
     * earlier modex left behind; see gds/shmem3. */
    PMIX_HIDE_UNUSED_PARAMS(kind);

    if (NULL == pbkt) {
        return PMIX_SUCCESS;
    }
    /* A client of ours that committed to us: what we hold for it came
     * from its commits, at its newest, and this blob - packed before any
     * later commit - could only put an older value back. The next fence
     * contribution reads our store, so that older value would be sent
     * on, and the newer one lost. */
    if (0 != (flags & PMIX_GDS_MODEX_OWN)) {
        return PMIX_SUCCESS;
    }

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "[%s:%d] gds:hash:store_modex for nspace %s",
                        pmix_globals.myid.nspace,
                        pmix_globals.myid.rank, proc->nspace);

    /* find the hash table for this nspace */
    trk = pmix_gds_hash_get_tracker(proc->nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }

    /* this is data returned via the PMIx_Fence call when
     * data collection was requested, so it only contains
     * REMOTE/GLOBAL data. The byte object contains
     * the pmix_kval_t's published by the given proc
     */
    if (0 != (flags & PMIX_GDS_MODEX_COMPLETE)) {
        rc = drop_stale(trk, proc, (PMIX_RANK_UNDEF == proc->rank) ? 0 : proc->rank, pbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }

    /* unpack the values until we hit the end of the buffer */
    PMIX_CONSTRUCT(&kv, pmix_kval_t);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, pbkt, &kv, &cnt, PMIX_KVAL);

    while (PMIX_SUCCESS == rc) {
        /* Every path below reads through this value - the type test
         * that follows, both stores, and pmix_hash_store() itself - so
         * the check they all need is made here, once, rather than on
         * whichever one happens to carry it. A successful unpack always
         * leaves a value behind, allocating it before filling it in, so
         * a NULL is not a contribution that named no value: it is an
         * unpacker that answered success without producing one. */
        if (NULL == kv.value) {
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&kv);
            return rc;
        }
        /* An entry whose value is PMIX_UNDEF is not data - it is the
         * contributing process saying the key is gone. The modex is
         * additive, so a contribution that merely stops carrying a key
         * removes nothing here; the removal has to be stated, and this
         * is where it is acted on. We can take the key straight out,
         * unlike a datastore whose copy is in a segment it cannot
         * rewrite. */
        if (PMIX_UNDEF == kv.value->type) {
            pmix_rank_t drank = (PMIX_RANK_UNDEF == proc->rank) ? 0 : proc->rank;
            rc = pmix_hash_remove_data(&trk->remote, drank, kv.key, NULL);
            if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kv);
                return rc;
            }
            /* Our own store is corrected, but our local clients cached
             * this key when they read it - the modex answers a get from
             * the reader's own copy once it has one. Pass the removal on
             * to them, which is what finally closes the loop from the
             * process that deleted the key to a reader on another node. */
            if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
                pmix_proc_t dproc;
                PMIX_LOAD_PROCID(&dproc, proc->nspace, drank);
                pmix_server_notify_deleted(&dproc, PMIX_DEL_REMOTE, kv.key, NULL);
            }
            PMIX_DESTRUCT(&kv);
            PMIX_CONSTRUCT(&kv, pmix_kval_t);
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, pbkt, &kv, &cnt, PMIX_KVAL);
            continue;
        }
        /* if the rank is undefined, then we store it on the remote
         * table of rank=0 as we know that rank must always exist */
        rc = store_modex_value(trk, (PMIX_RANK_UNDEF == proc->rank) ? 0 : proc->rank, &kv);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&kv);
            return rc;
        }
        PMIX_DESTRUCT(&kv);
        /* continue along */
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, pbkt, &kv, &cnt, PMIX_KVAL);
    }
    PMIX_DESTRUCT(&kv);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_ERROR_LOG(rc);
    } else {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

static pmix_status_t setup_fork(const pmix_proc_t *proc, char ***env)
{

    PMIX_HIDE_UNUSED_PARAMS(proc, env);

    /* we don't need to add anything */
    return PMIX_SUCCESS;
}

static pmix_status_t nspace_add(const char *nspace, uint32_t nlocalprocs, pmix_info_t info[],
                                size_t ninfo)
{

    PMIX_HIDE_UNUSED_PARAMS(nspace, nlocalprocs, info, ninfo);

    /* we don't need to do anything here */
    return PMIX_SUCCESS;
}

static pmix_status_t nspace_del(const char *nspace)
{
    pmix_job_t *t;

    /* find the hash table for this nspace */
    PMIX_LIST_FOREACH (t, &pmix_mca_gds_hash_component.myjobs, pmix_job_t) {
        if (0 == strcmp(nspace, t->ns)) {
            /* release it */
            pmix_list_remove_item(&pmix_mca_gds_hash_component.myjobs, &t->super);
            PMIX_RELEASE(t);
            break;
        }
    }
    return PMIX_SUCCESS;
}

static pmix_status_t assemb_kvs_req(const pmix_proc_t *proc,
                                    pmix_list_t *kvs, pmix_buffer_t *buf,
                                    void *cbdata)
{
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_server_caddy_t *cd = (pmix_server_caddy_t *) cbdata;
    pmix_kval_t *kv;

    PMIX_BFROPS_PACK(rc, cd->peer, buf, proc, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_LIST_FOREACH (kv, kvs, pmix_kval_t) {
        PMIX_BFROPS_PACK(rc, cd->peer, buf, kv, 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return rc;
}

/* Replace-by-key on one of the realm lists.
 *
 * Every realm keeps its values as a list of kvals, and a value arriving
 * for a key already on it replaces it - an equal one is left alone so
 * the list does not churn. Shared so the three realms cannot drift.
 */
static pmix_status_t realm_list_set(pmix_list_t *target, const char *key,
                                    pmix_value_t *value)
{
    pmix_kval_t *kp2;
    pmix_status_t rc;

    PMIX_LIST_FOREACH (kp2, target, pmix_kval_t) {
        if (PMIX_CHECK_KEY(kp2, key)) {
            if (PMIX_EQUAL == PMIx_Value_compare(kp2->value, value)) {
                return PMIX_SUCCESS;
            }
            pmix_list_remove_item(target, &kp2->super);
            PMIX_RELEASE(kp2);
            break;
        }
    }
    kp2 = PMIX_NEW(pmix_kval_t);
    if (NULL == kp2) {
        return PMIX_ERR_NOMEM;
    }
    kp2->key = strdup(key);
    if (NULL == kp2->key) {
        PMIX_RELEASE(kp2);
        return PMIX_ERR_NOMEM;
    }
    PMIX_VALUE_XFER(rc, kp2->value, value);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(kp2);
        return rc;
    }
    pmix_list_append(target, &kp2->super);
    return PMIX_SUCCESS;
}

/* File a LONE key - one that arrived on its own rather than inside a
 * session, node or app array - in the realm its name says it belongs to.
 *
 * A key that names a realm is answered from that realm, whether or not
 * anything said so (see pmix_gds_base_request_realm()). So it has to be
 * STORED there too, or it is written where no reader of it will look.
 *
 * That was the gap behind a whole class of missing answers. The
 * registration path applied this rule; accept_kvs_resp() did not, and
 * routed by the WRAPPER the server happened to use instead - session,
 * node and app arrays to their realms, and everything else to the job.
 * A keyed PMIx_Get answered by the server returns its value BARE, with
 * no wrapper, so a session-realm value came back, was filed at job
 * level, and the fetch that immediately followed looked for it in the
 * session realm and missed. The value was on the wire and in the
 * process and still unreachable. Both paths now ask the same question
 * of the same function and put the answer in the same place.
 *
 * Returns PMIX_ERR_TAKE_NEXT_OPTION for a key with no realm of its own,
 * which the caller stores as job-level data.
 */
pmix_status_t pmix_gds_hash_store_lone_realm_key(pmix_job_t *trk, uint32_t sid,
                                                const char *key, pmix_value_t *value)
{
    pmix_session_t *s;
    pmix_nodeinfo_t *nd;
    pmix_apptrkr_t *apptr;

    switch (pmix_gds_base_request_realm(key, NULL, 0)) {
        case PMIX_REALM_SESSION:
            /* a lone key must belong to this job's session */
            s = pmix_gds_hash_check_session(trk, sid, true);
            if (NULL == s) {
                /* the job is already bound to some other session, so
                 * there is nowhere to put this */
                return PMIX_ERR_BAD_PARAM;
            }
            return realm_list_set(&s->sessioninfo, key, value);

        case PMIX_REALM_NODE:
            /* node-level info for just this node */
            nd = pmix_gds_hash_check_nodename(&trk->nodeinfo, pmix_globals.hostname);
            if (NULL == nd) {
                nd = PMIX_NEW(pmix_nodeinfo_t);
                if (NULL == nd) {
                    return PMIX_ERR_NOMEM;
                }
                nd->hostname = strdup(pmix_globals.hostname);
                pmix_set_aliases(&nd->aliases, nd->hostname);
                pmix_list_append(&trk->nodeinfo, &nd->super);
            }
            return realm_list_set(&nd->info, key, value);

        case PMIX_REALM_APP:
            /* app-level info for a default app number - assume app=0 */
            if (0 == pmix_list_get_size(&trk->apps)) {
                apptr = PMIX_NEW(pmix_apptrkr_t);
                if (NULL == apptr) {
                    return PMIX_ERR_NOMEM;
                }
                pmix_list_append(&trk->apps, &apptr->super);
            } else if (1 < pmix_list_get_size(&trk->apps)) {
                return PMIX_ERR_BAD_PARAM;
            } else {
                apptr = (pmix_apptrkr_t *) pmix_list_get_first(&trk->apps);
            }
            return realm_list_set(&apptr->appinfo, key, value);

        default:
            /* no realm of its own - the caller files it as job data */
            return PMIX_ERR_TAKE_NEXT_OPTION;
    }
}

static pmix_status_t store_session_info(pmix_nspace_t nspace, pmix_kval_t *kv)
{
    pmix_job_t *trk;
    pmix_status_t rc;

    /* find the hash table for this nspace */
    trk = pmix_gds_hash_get_tracker(nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }
    rc = pmix_gds_hash_process_session_array(kv->value, trk);
    return rc;
}

static pmix_status_t store_node_info(pmix_nspace_t nspace, pmix_kval_t *kv)
{
    pmix_job_t *trk;
    pmix_status_t rc;

    /* find the hash table for this nspace */
    trk = pmix_gds_hash_get_tracker(nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }
    rc = pmix_gds_hash_process_node_array(kv->value, &trk->nodeinfo);
    return rc;
}

static pmix_status_t store_app_info(pmix_nspace_t nspace, pmix_kval_t *kv)
{
    pmix_job_t *trk;
    pmix_status_t rc;

    /* find the hash table for this nspace */
    trk = pmix_gds_hash_get_tracker(nspace, true);
    if (NULL == trk) {
        return PMIX_ERR_NOMEM;
    }
    rc = pmix_gds_hash_process_app_array(kv->value, trk);
    return rc;
}

static pmix_status_t accept_kvs_resp(pmix_buffer_t *buf, pmix_list_t *jobvals)
{
    pmix_status_t rc = PMIX_SUCCESS;
    int32_t cnt;
    pmix_byte_object_t bo;
    pmix_buffer_t pbkt;
    pmix_kval_t kv;
    pmix_proc_t proct;
    pmix_rank_t wildrank;
    bool keep_jobdata, stamped;
    pmix_kval_t *jk;

    /* the incoming payload is provided as a set of packed
     * byte objects, one for each rank. A pmix_proc_t is the first
     * entry in the byte object. If the rank=PMIX_RANK_WILDCARD,
     * then that byte object contains job level info
     * for the provided nspace. Otherwise, the byte
     * object contains the pmix_kval_t's that were "put" by the
     * referenced process */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &bo, &cnt, PMIX_BYTE_OBJECT);
    while (PMIX_SUCCESS == rc) {
        /* setup the byte object for unpacking */
        PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
        PMIX_LOAD_BUFFER(pmix_client_globals.myserver, &pbkt, bo.bytes, bo.size);
        /* unpack the id of the providing process */
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &pbkt, &proct, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&pbkt);
            return rc;
        }
        /* remembered before the normalization below, which turns UNDEF
         * into our own rank and would hide what this object is */
        wildrank = proct.rank;
        /* if the rank is UNDEF, then we store this on our own
         * rank tables */
        if (PMIX_RANK_UNDEF == proct.rank) {
            proct.rank = pmix_globals.myid.rank;
        }

        /* Is this byte object JOB-LEVEL data, and does this client read
         * its job data somewhere other than here?
         *
         * If so it must not be stored. gds/shmem3 keeps a client's job
         * data in shared segments that the server republishes whenever
         * it changes, and the notice that carries a republication goes
         * to THAT module - so a copy kept here is never refreshed by it.
         * It is not even a fast path: it is only ever consulted when the
         * client's real store has nothing to say, which is exactly when
         * a stale copy answers in place of a miss. One local fetch that
         * missed would then be answered from this copy for the rest of
         * the run, however many times the host revised the value.
         *
         * A client whose server module IS "hash" reads job data from
         * these very tables, so for it this is not a second copy and the
         * store below is right. */
        keep_jobdata = (PMIX_RANK_WILDCARD == wildrank) &&
                       !PMIX_GDS_CHECK_COMPONENT(pmix_client_globals.myserver, "hash");
        stamped = false;

        cnt = 1;
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &pbkt, &kv, &cnt, PMIX_KVAL);
        while (PMIX_SUCCESS == rc) {
            /* if this is an info array, then store it here as dstore
             * doesn't know how to handle it */
            if (PMIX_CHECK_KEY(&kv, PMIX_SESSION_INFO_ARRAY)) {
                rc = store_session_info(proct.nspace, &kv);
            } else if (PMIX_CHECK_KEY(&kv, PMIX_NODE_INFO_ARRAY)) {
                rc = store_node_info(proct.nspace, &kv);
            } else if (PMIX_CHECK_KEY(&kv, PMIX_APP_INFO_ARRAY)) {
                rc = store_app_info(proct.nspace, &kv);
            } else if (keep_jobdata || PMIX_CHECK_KEY(&kv, PMIX_JOB_DATA_HASH)) {
                /* job-level, and this client reads its job data
                 * elsewhere - hand it back for the request in flight
                 * rather than keeping a copy nothing will refresh. The
                 * hash of the job data always comes back: the client
                 * keeps it */
                stamped = stamped || PMIX_CHECK_KEY(&kv, PMIX_JOB_DATA_HASH);
                jk = PMIX_NEW(pmix_kval_t);
                if (NULL == jk) {
                    rc = PMIX_ERR_NOMEM;
                } else {
                    jk->key = strdup(kv.key);
                    PMIX_VALUE_XFER(rc, jk->value, kv.value);
                    if (PMIX_SUCCESS == rc && NULL != jobvals) {
                        pmix_list_append(jobvals, &jk->super);
                    } else {
                        PMIX_RELEASE(jk);
                    }
                }
            } else {
                /* A LONE key, which is what a keyed PMIx_Get is answered
                 * with - no wrapper to route on. File it by what its name
                 * says it is, exactly as the registration path does, or a
                 * session-, node- or app-realm value lands at job level
                 * and the fetch that follows looks for it in its realm
                 * and misses. See pmix_gds_hash_store_lone_realm_key(). */
                pmix_job_t *ltrk = pmix_gds_hash_get_tracker(proct.nspace, true);
                if (NULL == ltrk) {
                    rc = PMIX_ERR_NOMEM;
                } else {
                    rc = pmix_gds_hash_store_lone_realm_key(ltrk, UINT32_MAX, kv.key,
                                                            kv.value);
                    if (PMIX_ERR_TAKE_NEXT_OPTION == rc) {
                        /* no realm of its own - job data */
                        rc = pmix_gds_hash_store(&proct, PMIX_INTERNAL, &kv);
                    }
                }
            }
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&kv);
                PMIX_DESTRUCT(&pbkt);
                return rc;
            }
            /* get the next one */
            PMIX_DESTRUCT(&kv);
            PMIX_CONSTRUCT(&kv, pmix_kval_t);
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, &pbkt, &kv, &cnt, PMIX_KVAL);
        }
        PMIX_DESTRUCT(&kv);
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&pbkt);
            return rc;
        }
        PMIX_DESTRUCT(&pbkt);
        /* job data that came without its hash may have replaced part of
         * what a kept hash describes: hand back a hash with no value, so
         * the client drops it */
        if (PMIX_RANK_WILDCARD == wildrank && !stamped && NULL != jobvals) {
            jk = PMIX_NEW(pmix_kval_t);
            if (NULL == jk) {
                return PMIX_ERR_NOMEM;
            }
            jk->key = strdup(PMIX_JOB_DATA_HASH);
            if (NULL == jk->key) {
                PMIX_RELEASE(jk);
                return PMIX_ERR_NOMEM;
            }
            pmix_list_append(jobvals, &jk->super);
        }
        /* get the next one */
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_client_globals.myserver, buf, &bo, &cnt, PMIX_BYTE_OBJECT);
    }
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* running off the end of the payload is how we know we are done -
     * report that to the caller as success, not as the unpack error */
    return PMIX_SUCCESS;
}

static pmix_status_t mark_modex_complete(struct pmix_peer_t *peer,
                                         pmix_list_t *nslist,
                                         pmix_buffer_t *buff)
{
    PMIX_HIDE_UNUSED_PARAMS(peer, nslist, buff);
    /* nothing to do. */
    return PMIX_SUCCESS;
}

static pmix_status_t recv_modex_complete(pmix_buffer_t *buff)
{
    PMIX_HIDE_UNUSED_PARAMS(buff);
    /* nothing to do. */
    return PMIX_SUCCESS;
}
