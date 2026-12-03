/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "gds_shmem3_utils.h"

/**
 * Find a job tracker and take a reference to it, for a caller that is
 * not on the progress thread.
 *
 * The lock is held only across the search and the retain. What it
 * protects is the list spine - del_nspace() can splice a tracker out at
 * any moment - and the window between finding an entry and claiming it.
 * After that the reference does the work: the tracker owns the mappings
 * of its shared segments and cannot be destructed while anyone holds
 * one, so the caller can read those segments with no lock at all.
 */
pmix_status_t
pmix_gds_shmem3_acquire_job_tracker(
    const pmix_nspace_t nspace,
    pmix_gds_shmem3_job_t **job
) {
    pmix_status_t rc = PMIX_ERR_INVALID_NAMESPACE;
    pmix_gds_shmem3_job_t *ti = NULL;
    pmix_gds_shmem3_component_t *const component = &pmix_mca_gds_shmem3_component;

    *job = NULL;
    pmix_mutex_lock(&component->joblock);
    PMIX_LIST_FOREACH (ti, &component->jobs, pmix_gds_shmem3_job_t) {
        if (0 == strcmp(nspace, ti->nspace_id)) {
            PMIX_RETAIN(ti);
            *job = ti;
            rc = PMIX_SUCCESS;
            break;
        }
    }
    pmix_mutex_unlock(&component->joblock);
    return rc;
}

pmix_status_t
pmix_gds_shmem3_get_job_tracker(
    const pmix_nspace_t nspace,
    bool create,
    pmix_gds_shmem3_job_t **job
) {
    pmix_status_t rc = PMIX_SUCCESS;

    // Try to find the tracker for this job.
    pmix_gds_shmem3_job_t *ti = NULL, *ijob = NULL;
    pmix_gds_shmem3_component_t *const component = &pmix_mca_gds_shmem3_component;
    /* This runs on the progress thread, which is the only writer, so the
     * lock is not here to order it against del_nspace(). It is here to
     * keep the spine still while a reader on another thread may be
     * walking it - see the note on joblock. */
    pmix_mutex_lock(&component->joblock);
    PMIX_LIST_FOREACH (ti, &component->jobs, pmix_gds_shmem3_job_t) {
        if (0 == strcmp(nspace, ti->nspace_id)) {
            ijob = ti;
            break;
        }
    }
    pmix_mutex_unlock(&component->joblock);
    // If we didn't find the requested target and we aren't asked
    // to create a new one, then the request cannot be fulfilled.
    if (!ijob && !create) {
        rc = PMIX_ERR_INVALID_NAMESPACE;
        goto out;
    }
    // Create one if not found and asked to create one.
    if (!ijob && create) {
        ijob = PMIX_NEW(pmix_gds_shmem3_job_t);
        if (PMIX_UNLIKELY(!ijob)) {
            rc = PMIX_ERR_NOMEM;
            goto out;
        }
        ijob->nspace_id = strdup(nspace);
        if (PMIX_UNLIKELY(!ijob->nspace_id)) {
            rc = PMIX_ERR_NOMEM;
            goto out;
        }
        // See if we already have this nspace in global namespaces.
        pmix_namespace_t *nsi = NULL, *inspace = NULL;
        PMIX_LIST_FOREACH (nsi, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(nsi->nspace, nspace)) {
                inspace = nsi;
                break;
            }
        }
        // If not, create one and update global namespace list.
        if (!inspace) {
            inspace = PMIX_NEW(pmix_namespace_t);
            if (PMIX_UNLIKELY(!inspace)) {
                rc = PMIX_ERR_NOMEM;
                goto out;
            }
            inspace->nspace = strdup(nspace);
            if (PMIX_UNLIKELY(!inspace->nspace)) {
                // Nothing else has seen it: it is not on the global list
                // and the tracker is not pointing at it yet, so this is
                // the only chance to give it back.
                PMIX_RELEASE(inspace);
                rc = PMIX_ERR_NOMEM;
                goto out;
            }
            pmix_list_append(&pmix_globals.nspaces, &inspace->super);
        }
        PMIX_RETAIN(inspace);
        ijob->nspace = inspace;
        // Add it to the list of jobs I'm supporting.
        pmix_mutex_lock(&component->joblock);
        pmix_list_append(&component->jobs, &ijob->super);
        pmix_mutex_unlock(&component->joblock);
    }
out:
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        if (ijob) {
            PMIX_RELEASE(ijob);
            ijob = NULL;
        }
    }
    *job = ijob;
    return rc;
}

/* Note what is NOT here: a lock on the sessions list.
 *
 * The jobs list needs one because a reader can walk it from the
 * application's thread (see the note on joblock). This list is walked
 * from the progress thread only, and that is what stands in for the
 * lock.
 *
 * Not because a session-realm get is served somewhere else - it is
 * served right here, out of the session segments, by fetch_sessioninfo()
 * in gds_shmem3_fetch.c. What differs is the THREAD it arrives on. A
 * request that stays inside the job realm may be answered on the
 * caller's own thread, because this module reports is_tsafe; anything
 * that reaches a realm is thread-shifted first, so the very same fetch
 * reaches here from the progress thread.
 *
 * WHAT DECIDES THAT is pmix_gds_base_request_is_plain() in
 * src/mca/gds/base/gds_base_fns.c, and it is the only thing that
 * decides it. Read its note before touching this. In particular it is
 * NOT enough that try_local_fetch() (src/client/pmix_client_get.c)
 * declines realm requests, and this comment used to say it was:
 *
 *   - try_local_fetch() is not the only door. pmix_gds_base_fetch_kv_tsafe()
 *     runs a fetch inline on the caller's thread too, and consults no
 *     pmix_get_logic_t at all - PMIx_Connect_nb uses it for a NULL-key
 *     whole-job read, which calls fetch_sessioninfo() directly.
 *   - the two ends classified a request differently. This end derives
 *     the realm from the KEY; the client end derived it from the
 *     directives it had parsed, and PMIX_JOB_INFO clears those. Such a
 *     request looked plain to the client and landed here in the session
 *     realm anyway.
 *
 * Both are now screened by the one predicate, which is made from the
 * raw request so that neither end can re-derive it differently.
 *
 * Note as well that pmix_gds_shmem3_get_session_tracker() WRITES
 * job->session on its way through here, and xfer_sessioninfo() walks
 * segments the progress thread may be replacing - so an application
 * thread arriving is a use-after-free waiting to happen, not merely a
 * torn read of the list spine.
 *
 * If that gating is ever relaxed to let a session lookup run on the
 * caller's thread, this list needs the same treatment joblock gives the
 * other one, and job->session needs a reference held across the read.
 */
pmix_gds_shmem3_session_t *
pmix_gds_shmem3_find_session(
    uint32_t sid,
    bool create
) {
    pmix_gds_shmem3_component_t *const comp = &pmix_mca_gds_shmem3_component;
    pmix_gds_shmem3_session_t *si;

    /* UINT32_MAX is how a job spells "no session named", never a session
     * of its own - see the note on pmix_gds_shmem3_session_t.id. */
    if (PMIX_UNLIKELY(UINT32_MAX == sid)) {
        return NULL;
    }

    PMIX_LIST_FOREACH(si, &comp->sessions, pmix_gds_shmem3_session_t) {
        if (si->id == sid && (uid_t)-1 == si->uid) {
            return si;
        }
    }

    if (!create) {
        return NULL;
    }

    si = PMIX_NEW(pmix_gds_shmem3_session_t);
    if (PMIX_UNLIKELY(NULL == si)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return NULL;
    }
    si->id = sid;
    /* The list takes the reference PMIX_NEW just gave us, and holds it
     * until del_session() - so a session's description outlives the jobs
     * in it, which is the whole point of a session. */
    si->listed = true;
    pmix_list_append(&comp->sessions, &si->super);
    return si;
}

/* The copy of session sid that uid's jobs share, creating it - from the
 * session's own record - if asked */
static pmix_gds_shmem3_session_t *
find_session_copy(
    uint32_t sid,
    uid_t uid,
    bool create
) {
    pmix_gds_shmem3_component_t *const comp = &pmix_mca_gds_shmem3_component;
    pmix_gds_shmem3_session_t *si, *own;

    PMIX_LIST_FOREACH(si, &comp->sessions, pmix_gds_shmem3_session_t) {
        if (si->id == sid && si->uid == uid) {
            return si;
        }
    }
    if (!create) {
        return NULL;
    }
    own = pmix_gds_shmem3_find_session(sid, true);
    if (NULL == own) {
        return NULL;
    }

    si = PMIX_NEW(pmix_gds_shmem3_session_t);
    if (PMIX_UNLIKELY(NULL == si)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return NULL;
    }
    si->id = sid;
    si->uid = uid;
    /* Everything the session has been told so far: the first of this
     * user's jobs to build the copy's segment writes it there */
    if (NULL != own->sinfo && 0 < own->nsinfo) {
        PMIX_INFO_CREATE(si->sinfo, own->nsinfo);
        if (PMIX_UNLIKELY(NULL == si->sinfo)) {
            PMIX_RELEASE(si);
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return NULL;
        }
        si->nsinfo = own->nsinfo;
        for (size_t n = 0; n < own->nsinfo; n++) {
            PMIX_INFO_XFER(&si->sinfo[n], &own->sinfo[n]);
        }
    }
    /* Listed, so that a description arriving later reaches it, until the
     * last of this user's jobs leaves it (pmix_gds_shmem3_session_leave)
     * or the host ends the session */
    si->listed = true;
    pmix_list_append(&comp->sessions, &si->super);
    return si;
}

pmix_status_t
pmix_gds_shmem3_session_record(
    uint32_t sid,
    const pmix_info_t info[],
    size_t ninfo
) {
    pmix_gds_shmem3_session_t *own;
    pmix_info_t *merged;
    size_t n, m, nmerged;
    bool *replaced;

    if (UINT32_MAX == sid || NULL == info || 0 == ninfo) {
        return PMIX_SUCCESS;
    }
    own = pmix_gds_shmem3_find_session(sid, true);
    if (PMIX_UNLIKELY(NULL == own)) {
        return PMIX_ERR_NOMEM;
    }

    /* Which of the held keys the new description restates */
    replaced = (bool *) calloc(own->nsinfo + 1, sizeof(bool));
    if (PMIX_UNLIKELY(NULL == replaced)) {
        return PMIX_ERR_NOMEM;
    }
    nmerged = 0;
    for (n = 0; n < own->nsinfo; n++) {
        for (m = 0; m < ninfo; m++) {
            if (PMIX_CHECK_KEY(&own->sinfo[n], info[m].key)) {
                replaced[n] = true;
                break;
            }
        }
        if (!replaced[n]) {
            nmerged++;
        }
    }
    for (m = 0; m < ninfo; m++) {
        /* the id names the session; it is not part of its description */
        if (!PMIX_CHECK_KEY(&info[m], PMIX_SESSION_ID)) {
            nmerged++;
        }
    }

    PMIX_INFO_CREATE(merged, nmerged);
    if (PMIX_UNLIKELY(NULL == merged && 0 < nmerged)) {
        free(replaced);
        return PMIX_ERR_NOMEM;
    }
    nmerged = 0;
    for (n = 0; n < own->nsinfo; n++) {
        if (!replaced[n]) {
            PMIX_INFO_XFER(&merged[nmerged++], &own->sinfo[n]);
        }
    }
    for (m = 0; m < ninfo; m++) {
        if (!PMIX_CHECK_KEY(&info[m], PMIX_SESSION_ID)) {
            PMIX_INFO_XFER(&merged[nmerged++], (pmix_info_t *) &info[m]);
        }
    }
    free(replaced);
    if (NULL != own->sinfo) {
        PMIX_INFO_FREE(own->sinfo, own->nsinfo);
    }
    own->sinfo = merged;
    own->nsinfo = nmerged;
    return PMIX_SUCCESS;
}

pmix_gds_shmem3_session_t *
pmix_gds_shmem3_session_to_read(
    uint32_t sid,
    uid_t uid
) {
    pmix_gds_shmem3_session_t *si, *any = NULL;

    if (UINT32_MAX == sid) {
        return NULL;
    }
    si = find_session_copy(sid, uid, false);
    if (NULL != si) {
        return si;
    }
    PMIX_LIST_FOREACH(si, &pmix_mca_gds_shmem3_component.sessions,
                      pmix_gds_shmem3_session_t) {
        if (si->id == sid && (uid_t)-1 != si->uid &&
            NULL != pmix_gds_shmem3_chain_head(&si->segments)) {
            any = si;
            break;
        }
    }
    return any;
}

void
pmix_gds_shmem3_session_leave(
    pmix_gds_shmem3_session_t *sesh
) {
    if (NULL == sesh) {
        return;
    }
    /* A user's copy of a named session goes with the last of that user's
     * jobs in it: nothing else can be reading it, and its segment files
     * belong to that user. The session itself - its own record - stays
     * until the host ends it.
     *
     * Only the list's reference is given back here; each job gives back
     * its own when it is destructed. This has to run on the progress
     * thread, which owns the session list. */
    if (UINT32_MAX != sesh->id && (uid_t)-1 != sesh->uid && 0 < sesh->njobs) {
        sesh->njobs--;
        if (0 == sesh->njobs && sesh->listed) {
            sesh->listed = false;
            pmix_list_remove_item(&pmix_mca_gds_shmem3_component.sessions, &sesh->super);
            PMIX_RELEASE(sesh);
        }
    }
}

pmix_gds_shmem3_session_t *
pmix_gds_shmem3_get_session_tracker(
    pmix_gds_shmem3_job_t *job,
    uint32_t sid,
    bool create
) {
    // This is an error: we should always be given a job.
    if (PMIX_UNLIKELY(!job)) {
        return NULL;
    }

    /* A wildcard request asks for whatever this job already has, which is
     * the private object job_construct() gave it until something names a
     * session for it. */
    if (UINT32_MAX == sid) {
        return job->session;
    }

    /* Already pointing at the session being asked for. */
    if (NULL != job->session && sid == job->session->id) {
        return job->session;
    }

    /* Pointing at a *different* named session. This is an error: a job
     * belongs to one session. */
    if (PMIX_UNLIKELY(NULL != job->session &&
                      UINT32_MAX != job->session->id)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return NULL;
    }

    /* So the job either has nothing or is still holding the unnamed
     * default, and this id decides which object it should point at: the
     * copy of the session that this job's user's jobs share.
     *
     * The list is searched on the tracker's own id rather than on
     * smdata->id, which is what makes this reachable at all: smdata is
     * inside the segment, so a search that reads it can only find
     * sessions whose segment already exists - and the caller that has to
     * be answered first is the one deciding whether to build that
     * segment. */
    pmix_gds_shmem3_session_t *si = find_session_copy(sid, job->uid, create);
    if (NULL == si) {
        return NULL;
    }

    PMIX_RETAIN(si);
    si->njobs++;
    if (NULL != job->session) {
        // Give back the unnamed default this replaces.
        PMIX_RELEASE(job->session);
    }
    job->session = si;
    return si;
}

bool
pmix_gds_shmem3_hostnames_eq(
    const char *h1,
    const char *h2
) {
    // A node array may identify its node by nodeid alone, so a tracked
    // node can legitimately carry no hostname. Treat a missing name as
    // "does not match" rather than handing NULL to strcmp().
    if (NULL == h1 || NULL == h2) {
        return false;
    }
    return (0 == strcmp(h1, h2));
}

pmix_status_t
pmix_gds_shmem3_get_job_shmem3_by_id(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_shmem_t **shmem3
) {
    switch (shmem3_id) {
        case PMIX_GDS_SHMEM3_JOB_ID:
            *shmem3 = job->shmem3;
            break;
        case PMIX_GDS_SHMEM3_SESSION_ID:
            // job_construct() allocates the session object, so this is
            // normally set - but job_destruct() walks every segment id,
            // including on a job whose construction did not complete.
            if (NULL == job->session) {
                return PMIX_ERR_NOT_FOUND;
            }
            *shmem3 = job->session->shmem3;
            break;
        case PMIX_GDS_SHMEM3_MODEX_ID:
            *shmem3 = job->modex_shmem3;
            break;
        case PMIX_GDS_SHMEM3_LOCAL_ID:
            *shmem3 = job->local_shmem3;
            break;
        case PMIX_GDS_SHMEM3_INVALID_ID:
        default:
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            abort();
            return PMIX_ERR_BAD_PARAM;
    }
    return PMIX_SUCCESS;
}

static inline pmix_gds_shmem3_status_t *
get_job_shmem3_status_flagp(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id
) {
    switch (shmem3_id) {
        case PMIX_GDS_SHMEM3_JOB_ID:
            return &job->shmem3_status;
        case PMIX_GDS_SHMEM3_SESSION_ID:
            return &job->session->shmem3_status;
        case PMIX_GDS_SHMEM3_MODEX_ID:
            return &job->modex_shmem3_status;
        case PMIX_GDS_SHMEM3_LOCAL_ID:
            return &job->local_shmem3_status;
        case PMIX_GDS_SHMEM3_INVALID_ID:
        default:
            // This is a fatal internal error.
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            abort();
            return NULL;
    }
}

void
pmix_gds_shmem3_set_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_status_flag_t flag
) {
    *get_job_shmem3_status_flagp(job, shmem3_id) |= flag;
}

void
pmix_gds_shmem3_clear_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_status_flag_t flag
) {
    *get_job_shmem3_status_flagp(job, shmem3_id) &= ~flag;
}

void
pmix_gds_shmem3_clearall_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id
) {
    *get_job_shmem3_status_flagp(job, shmem3_id) = 0;
}

bool
pmix_gds_shmem3_has_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_status_flag_t flag
) {
    return (*get_job_shmem3_status_flagp(job, shmem3_id) & flag);
}

/* How many values pmix_gds_shmem3_hold_back() has kept out of segments.
 * A builder compares it before and after it writes a segment and marks
 * the segment incomplete if it moved. Segments are built only by the
 * server, on its progress thread, so a plain counter is enough; it only
 * ever grows, which makes a nested build (a session array inside a job's
 * data) mark the outer segment too - conservative, never wrong. */
static size_t heldback = 0;

size_t
pmix_gds_shmem3_heldback_count(void)
{
    return heldback;
}

bool
pmix_gds_shmem3_hold_back(
    const pmix_value_t *v
) {
    if (pmix_gds_shmem3_segment_can_hold(v)) {
        return false;
    }
    heldback += 1;
    return true;
}

/* Can this value live in a segment?
 *
 * A segment is read by other processes at the address the server wrote
 * it, so everything a value reaches has to be inside the segment. Most
 * types are copied whole by the segment's allocator. Three are not: a
 * cpuset and a topology hold an hwloc object, and a data buffer its
 * bytes, which their copy routines allocate from the copier's own heap
 * whatever allocator they are handed. A reader dereferencing one gets an
 * address in somebody else's process. Such a value is left out of the
 * segment - it stays in the server's own datastore, which answers for it
 * - and the segment is marked incomplete. Arrays are checked element by
 * element, since one of those can sit inside an info or value array. */
bool
pmix_gds_shmem3_segment_can_hold(
    const pmix_value_t *v
) {
    const pmix_data_array_t *d;
    size_t n;

    if (NULL == v) {
        return true;
    }
    switch (v->type) {
        case PMIX_PROC_CPUSET:
        case PMIX_TOPO:
        case PMIX_DATA_BUFFER:
            return false;
        case PMIX_DATA_ARRAY:
            d = v->data.darray;
            if (NULL == d || NULL == d->array) {
                return true;
            }
            switch (d->type) {
                case PMIX_PROC_CPUSET:
                case PMIX_TOPO:
                case PMIX_DATA_BUFFER:
                    return 0 == d->size;
                case PMIX_INFO:
                    for (n = 0; n < d->size; n++) {
                        if (!pmix_gds_shmem3_segment_can_hold(
                                &((const pmix_info_t *) d->array)[n].value)) {
                            return false;
                        }
                    }
                    return true;
                case PMIX_VALUE:
                    for (n = 0; n < d->size; n++) {
                        if (!pmix_gds_shmem3_segment_can_hold(
                                &((const pmix_value_t *) d->array)[n])) {
                            return false;
                        }
                    }
                    return true;
                default:
                    return true;
            }
        default:
            return true;
    }
}

/*
 * vim: ft=cpp ts=4 sts=4 sw=4 expandtab
 */
