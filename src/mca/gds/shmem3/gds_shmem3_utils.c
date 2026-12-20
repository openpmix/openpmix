/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "gds_shmem3_utils.h"

#include <sched.h>

/* ------------------------------------------------------------------
 * Reads, and giving back what they could still reach.
 *
 * A read on the application's thread (this module is is_tsafe) walks a
 * job tracker, its chains and the segments they map, while the progress
 * thread may be taking any of those away: a job is deregistered, a whole
 * generation replaces the chain behind it. Nothing it takes away is
 * given back while a read that could still reach it is in progress.
 *
 * The scheme is epoch-based and has two parts.
 *
 * A read registers in the current epoch by counting itself into the
 * counter for that epoch's parity, and re-reads the epoch: if it moved
 * in between, the count may have come too late to be seen, so the read
 * backs out and tries again. That re-read is the whole trick - with
 * sequentially consistent operations on both sides, either the progress
 * thread sees the count, or the read sees the new epoch and therefore
 * (since the epoch moves after the unlink) the state that no longer
 * leads to what was taken away.
 *
 * The progress thread, having made something unreachable, stamps it
 * with the current epoch E. It moves the epoch on only when no read is
 * counted in the parity it is moving to - the one two epochs back - and
 * a thing stamped E is released once the epoch has reached E + 2. By
 * then the move to E + 2 has seen no read of epoch E or earlier, and any
 * read of a later epoch began after the thing was unreachable.
 *
 * A read costs an increment and a decrement, and never waits. Only the
 * progress thread waits, and only in pmix_gds_shmem3_reclaim_wait(),
 * for reads that are already running to finish.
 * ------------------------------------------------------------------ */

uint64_t
pmix_gds_shmem3_read_begin(void)
{
    pmix_gds_shmem3_component_t *const c = &pmix_mca_gds_shmem3_component;

    for (;;) {
        const uint64_t e = atomic_load(&c->epoch);
        atomic_fetch_add(&c->readers[e & 1], 1);
        if (e == atomic_load(&c->epoch)) {
            return e;
        }
        /* the epoch moved before our count could be relied on to be
         * seen - count ourselves into the new one instead */
        atomic_fetch_sub(&c->readers[e & 1], 1);
    }
}

void
pmix_gds_shmem3_read_end(
    uint64_t ticket
) {
    atomic_fetch_sub_explicit(
        &pmix_mca_gds_shmem3_component.readers[ticket & 1], 1,
        memory_order_release
    );
}

/* Something taken out of every read's reach and not yet given back. */
typedef struct {
    pmix_list_item_t super;
    /** The epoch when it became unreachable. */
    uint64_t epoch;
    /** A chain of retired segments, and the job they belong to (which
     *  this holds a reference on), or NULL. */
    pmix_gds_shmem3_job_t *job;
    pmix_gds_shmem3_seg_t *segs;
    /** Or anything else. */
    void (*fn)(void *);
    void *arg;
} retired_t;

static void
retired_construct(
    retired_t *r
) {
    r->epoch = 0;
    r->job = NULL;
    r->segs = NULL;
    r->fn = NULL;
    r->arg = NULL;
}

static PMIX_CLASS_INSTANCE(retired_t, pmix_list_item_t, retired_construct, NULL);

/* Give one retired thing back. */
static void
retired_release(
    retired_t *r
) {
    pmix_gds_shmem3_seg_t *seg = r->segs;

    while (NULL != seg) {
        pmix_gds_shmem3_seg_t *const prior = seg->prior;
        pmix_gds_shmem3_seg_release(seg);
        seg = prior;
    }
    if (NULL != r->fn) {
        r->fn(r->arg);
    }
    /* last: the job's destructor unmaps the arena these were in */
    if (NULL != r->job) {
        PMIX_RELEASE(r->job);
    }
    PMIX_RELEASE(r);
}

static void
retire_item(
    retired_t *r
) {
    pmix_gds_shmem3_component_t *const c = &pmix_mca_gds_shmem3_component;

    /* Stamped after the unlink the caller has already done: a read that
     * sees this epoch or a later one began after that unlink. */
    r->epoch = atomic_load(&c->epoch);
    pmix_list_append(&c->retired, &r->super);
    (void)pmix_gds_shmem3_reclaim();
}

void
pmix_gds_shmem3_retire_segs(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_seg_t *seg
) {
    if (NULL == seg) {
        return;
    }
    retired_t *const r = PMIX_NEW(retired_t);
    if (PMIX_UNLIKELY(NULL == r)) {
        /* Better to keep them mapped for the life of the job than to
         * release them under a reader. */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    PMIX_RETAIN(job);
    r->job = job;
    r->segs = seg;
    retire_item(r);
}

void
pmix_gds_shmem3_retire(
    void (*fn)(void *),
    void *arg
) {
    retired_t *const r = PMIX_NEW(retired_t);
    if (PMIX_UNLIKELY(NULL == r)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    r->fn = fn;
    r->arg = arg;
    retire_item(r);
}

/* Move the epoch on, if no read is counted in the parity it moves to. */
static void
try_advance(void)
{
    pmix_gds_shmem3_component_t *const c = &pmix_mca_gds_shmem3_component;
    const uint64_t e = atomic_load(&c->epoch);

    if (0 == atomic_load(&c->readers[(e + 1) & 1])) {
        atomic_store(&c->epoch, e + 1);
    }
}

bool
pmix_gds_shmem3_reclaim(void)
{
    pmix_gds_shmem3_component_t *const c = &pmix_mca_gds_shmem3_component;
    retired_t *r;

    if (0 == pmix_list_get_size(&c->retired)) {
        return true;
    }
    /* Twice: with no read in progress, that is enough to release
     * everything retired up to now. */
    try_advance();
    try_advance();
    const uint64_t e = atomic_load(&c->epoch);
    /* The list is in stamp order, so stop at the first that must wait. */
    while (NULL != (r = (retired_t *)pmix_list_get_first(&c->retired)) &&
           (pmix_list_item_t *)r != pmix_list_get_end(&c->retired) &&
           r->epoch + 2 <= e) {
        pmix_list_remove_item(&c->retired, &r->super);
        retired_release(r);
    }
    return 0 == pmix_list_get_size(&c->retired);
}

void
pmix_gds_shmem3_reclaim_wait(void)
{
    while (!pmix_gds_shmem3_reclaim()) {
        /* A read is a walk of memory that never waits on anything, so
         * the ones in progress finish; let them. */
        sched_yield();
    }
}

void
pmix_gds_shmem3_retired_visit(
    pmix_gds_shmem3_job_t *job,
    void (*fn)(pmix_gds_shmem3_job_t *, pmix_shmem_t *, void *),
    void *ctx
) {
    retired_t *r;

    PMIX_LIST_FOREACH (r, &pmix_mca_gds_shmem3_component.retired, retired_t) {
        if (r->job != job) {
            continue;
        }
        for (pmix_gds_shmem3_seg_t *seg = r->segs; NULL != seg; seg = seg->prior) {
            fn(job, seg->shmem3, ctx);
        }
    }
}

void
pmix_gds_shmem3_retired_visit_segs(
    pmix_gds_shmem3_job_t *job,
    void (*fn)(pmix_gds_shmem3_seg_t *, void *),
    void *ctx
) {
    retired_t *r;

    PMIX_LIST_FOREACH (r, &pmix_mca_gds_shmem3_component.retired, retired_t) {
        if (r->job != job) {
            continue;
        }
        for (pmix_gds_shmem3_seg_t *seg = r->segs; NULL != seg; seg = seg->prior) {
            fn(seg, ctx);
        }
    }
}

/* The fewest buckets an index starts with, and how full one may get -
 * records per bucket, on average - before it is built again larger. */
#define TOMBSTONE_MIN_BUCKETS 64
#define TOMBSTONE_LOAD        2

static pmix_gds_shmem3_tombstone_index_t *
tombstone_index_new(
    size_t nrecords
) {
    size_t n = TOMBSTONE_MIN_BUCKETS;

    /* the heads take 2 * n pointers, and n may double once more */
    while (n < nrecords && n <= SIZE_MAX / (4 * sizeof(pmix_gds_shmem3_tombstone_t *))) {
        n *= 2;
    }
    pmix_gds_shmem3_tombstone_index_t *const ix =
        pmix_calloc(1, sizeof(*ix) + 2 * n * sizeof(ix->heads[0]));
    if (PMIX_UNLIKELY(NULL == ix)) {
        return NULL;
    }
    ix->nbuckets = n;
    atomic_init(&ix->count, 0);
    for (size_t b = 0; b < 2 * n; b++) {
        atomic_init(&ix->heads[b], NULL);
    }
    return ix;
}

/* Publish a complete record onto both its buckets. A reader that loads
 * either head after the release-store sees the record whole. */
static pmix_status_t
tombstone_insert(
    pmix_gds_shmem3_tombstone_index_t *ix,
    pmix_rank_t rank,
    const char *key,
    uint32_t generation,
    uint32_t local_generation
) {
    pmix_gds_shmem3_tombstone_t *const t = pmix_calloc(1, sizeof(*t));
    if (PMIX_UNLIKELY(NULL == t)) {
        return PMIX_ERR_NOMEM;
    }
    t->key = strdup(key);
    if (PMIX_UNLIKELY(NULL == t->key)) {
        free(t);
        return PMIX_ERR_NOMEM;
    }
    t->rank = rank;
    t->generation = generation;
    t->local_generation = local_generation;

    _Atomic(pmix_gds_shmem3_tombstone_t *) *const kb =
        &ix->heads[pmix_gds_shmem3_tombstone_slot(ix, rank, key)];
    _Atomic(pmix_gds_shmem3_tombstone_t *) *const rb =
        &ix->heads[ix->nbuckets + pmix_gds_shmem3_tombstone_slot(ix, rank, NULL)];
    t->prior = atomic_load_explicit(kb, memory_order_relaxed);
    t->rank_prior = atomic_load_explicit(rb, memory_order_relaxed);
    atomic_store_explicit(kb, t, memory_order_release);
    atomic_store_explicit(rb, t, memory_order_release);
    atomic_store_explicit(&ix->count, atomic_load_explicit(&ix->count, memory_order_relaxed) + 1,
                          memory_order_release);
    return PMIX_SUCCESS;
}

void
pmix_gds_shmem3_tombstone_index_free(
    void *arg
) {
    pmix_gds_shmem3_tombstone_index_t *const ix = arg;

    if (NULL == ix) {
        return;
    }
    /* every record is on exactly one rank bucket */
    for (size_t b = 0; b < ix->nbuckets; b++) {
        pmix_gds_shmem3_tombstone_t *t =
            atomic_load_explicit(&ix->heads[ix->nbuckets + b], memory_order_relaxed);
        while (NULL != t) {
            pmix_gds_shmem3_tombstone_t *const prior = t->rank_prior;
            free(t->key);
            free(t);
            t = prior;
        }
    }
    free(ix);
}

/* Copy into "to" every record of "from" that keep() says to keep (all,
 * for no keep). The order within a bucket is not kept: every reader
 * asks whether any record matches, never which came first. */
static pmix_status_t
tombstone_copy_into(
    pmix_gds_shmem3_tombstone_index_t *from,
    pmix_gds_shmem3_tombstone_index_t *to,
    bool (*keep)(const pmix_gds_shmem3_tombstone_t *, void *),
    void *ctx
) {
    for (size_t b = 0; b < from->nbuckets; b++) {
        for (pmix_gds_shmem3_tombstone_t *t =
                 atomic_load_explicit(&from->heads[from->nbuckets + b], memory_order_relaxed);
             NULL != t; t = t->rank_prior) {
            if (NULL != keep && !keep(t, ctx)) {
                continue;
            }
            pmix_status_t rc = tombstone_insert(to, t->rank, t->key, t->generation,
                                                t->local_generation);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                return rc;
            }
        }
    }
    return PMIX_SUCCESS;
}

bool
pmix_gds_shmem3_tombstone_rebuild(
    pmix_gds_shmem3_job_t *job,
    bool (*keep)(const pmix_gds_shmem3_tombstone_t *, void *),
    void *ctx
) {
    pmix_gds_shmem3_tombstone_index_t *const old =
        atomic_load_explicit(&job->tombstones, memory_order_relaxed);
    size_t kept = 0;

    if (NULL == old) {
        return false;
    }
    /* sized for what is kept, so count it first */
    for (size_t b = 0; b < old->nbuckets; b++) {
        for (pmix_gds_shmem3_tombstone_t *t =
                 atomic_load_explicit(&old->heads[old->nbuckets + b], memory_order_relaxed);
             NULL != t; t = t->rank_prior) {
            if (NULL == keep || keep(t, ctx)) {
                kept++;
            }
        }
    }
    if (NULL != keep && kept == atomic_load_explicit(&old->count, memory_order_relaxed)) {
        return false;
    }
    pmix_gds_shmem3_tombstone_index_t *ix = NULL;
    if (0 < kept) {
        ix = tombstone_index_new(kept);
        if (PMIX_UNLIKELY(NULL == ix)) {
            return false;
        }
        if (PMIX_UNLIKELY(PMIX_SUCCESS != tombstone_copy_into(old, ix, keep, ctx))) {
            /* keeping too much costs time; dropping too much, answers */
            pmix_gds_shmem3_tombstone_index_free(ix);
            return false;
        }
    }
    PMIX_GDS_SHMEM3_VOUT("%s: namespace=%s keeps %zu of %zu tombstones", __func__,
                         job->nspace_id, kept,
                         atomic_load_explicit(&old->count, memory_order_relaxed));
    atomic_store_explicit(&job->tombstones, ix, memory_order_release);
    /* a read that loaded the old one may still be in it */
    pmix_gds_shmem3_retire(pmix_gds_shmem3_tombstone_index_free, old);
    return true;
}

pmix_status_t
pmix_gds_shmem3_tombstone_add(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    const char *key,
    uint32_t generation,
    uint32_t local_generation
) {
    pmix_gds_shmem3_tombstone_index_t *ix =
        atomic_load_explicit(&job->tombstones, memory_order_relaxed);

    if (NULL == ix) {
        ix = tombstone_index_new(0);
        if (PMIX_UNLIKELY(NULL == ix)) {
            return PMIX_ERR_NOMEM;
        }
        /* empty, so nothing about it needs ordering until a record is
         * published into it below */
        atomic_store_explicit(&job->tombstones, ix, memory_order_release);
    }
    else if (atomic_load_explicit(&ix->count, memory_order_relaxed) >=
             TOMBSTONE_LOAD * ix->nbuckets) {
        /* full: build it again with twice the buckets, keeping all */
        pmix_gds_shmem3_tombstone_rebuild(job, NULL, NULL);
        ix = atomic_load_explicit(&job->tombstones, memory_order_relaxed);
        if (NULL == ix) {
            return PMIX_ERR_NOMEM;
        }
    }
    return tombstone_insert(ix, rank, key, generation, local_generation);
}

pmix_status_t
pmix_gds_shmem3_publish_jobdir(void)
{
    pmix_gds_shmem3_component_t *const c = &pmix_mca_gds_shmem3_component;
    const size_t n = pmix_list_get_size(&c->jobs);
    pmix_gds_shmem3_jobdir_t *dir, *old;
    pmix_gds_shmem3_job_t *ji;
    size_t i = 0;

    dir = (pmix_gds_shmem3_jobdir_t *)
        malloc(sizeof(*dir) + n * sizeof(dir->jobs[0]));
    if (PMIX_UNLIKELY(NULL == dir)) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_LIST_FOREACH (ji, &c->jobs, pmix_gds_shmem3_job_t) {
        dir->jobs[i++] = ji;
    }
    dir->njobs = i;
    old = atomic_exchange_explicit(&c->jobdir, dir, memory_order_acq_rel);
    if (NULL != old) {
        pmix_gds_shmem3_retire(free, old);
    }
    return PMIX_SUCCESS;
}

pmix_gds_shmem3_job_t *
pmix_gds_shmem3_find_job_reading(
    const pmix_nspace_t nspace
) {
    const pmix_gds_shmem3_jobdir_t *const dir = atomic_load_explicit(
        &pmix_mca_gds_shmem3_component.jobdir, memory_order_acquire
    );

    if (NULL == dir) {
        return NULL;
    }
    for (size_t i = 0; i < dir->njobs; i++) {
        if (0 == strcmp(nspace, dir->jobs[i]->nspace_id)) {
            return dir->jobs[i];
        }
    }
    return NULL;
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
    /* Progress thread only, and the only writer of this list - a reader
     * on another thread finds jobs through the directory instead. */
    PMIX_LIST_FOREACH (ti, &component->jobs, pmix_gds_shmem3_job_t) {
        if (0 == strcmp(nspace, ti->nspace_id)) {
            ijob = ti;
            break;
        }
    }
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
        // Add it to the list of jobs I'm supporting, and let readers find it.
        pmix_list_append(&component->jobs, &ijob->super);
        rc = pmix_gds_shmem3_publish_jobdir();
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            pmix_list_remove_item(&component->jobs, &ijob->super);
            goto out;
        }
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
 * A reader on the application's thread finds a job through the job
 * directory, which is republished whenever the jobs list changes (see
 * the note on jobdir). This list has no such counterpart: it is walked
 * from the progress thread only, and that is what stands in for one.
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
 * caller's thread, this list needs the same treatment jobdir gives the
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

/*
 * vim: ft=cpp ts=4 sts=4 sw=4 expandtab
 */
