/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2024 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_GDS_SHMEM3_UTILS_H
#define PMIX_GDS_SHMEM3_UTILS_H

#include "gds_shmem3.h"

#include "src/util/pmix_fnv.h"

#include <string.h>

#define PMIX_GDS_SHMEM3_OUT(...)                                               \
do {                                                                           \
    pmix_output(0, "gds:" PMIX_GDS_SHMEM3_NAME ":" __VA_ARGS__);               \
} while (0)

#define PMIX_GDS_SHMEM3_VOUT(...)                                              \
do {                                                                           \
    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,           \
                        "gds:" PMIX_GDS_SHMEM3_NAME ":" __VA_ARGS__);          \
} while (0)

#if PMIX_ENABLE_DEBUG
#define PMIX_GDS_SHMEM3_VVOUT(...)                                             \
do {                                                                           \
    pmix_output_verbose(8, pmix_gds_base_framework.framework_output,           \
                        "gds:" PMIX_GDS_SHMEM3_NAME ":" __VA_ARGS__);          \
} while (0)

#define PMIX_GDS_SHMEM3_VVVOUT(...)                                            \
do {                                                                           \
    pmix_output_verbose(9, pmix_gds_base_framework.framework_output,           \
                        "gds:" PMIX_GDS_SHMEM3_NAME ":" __VA_ARGS__);          \
} while (0)
#else
#define PMIX_GDS_SHMEM3_VVOUT(...)                                             \
do { } while (0)

#define PMIX_GDS_SHMEM3_VVVOUT(...)                                            \
do { } while (0)
#endif

#define PMIX_GDS_SHMEM3_VVOUT_HERE()                                           \
PMIX_GDS_SHMEM3_VVOUT("HERE AT %s,%d", __func__, __LINE__)

/* PMIX_ERROR_LOG(), for a build that writes through tma. A segment that
 * runs out of room is no error: its owner sees the mark and builds it
 * again, larger - so a failure is logged only if tma is not full. */
#define PMIX_GDS_SHMEM3_ERROR_LOG(r, tma)                                      \
do {                                                                           \
    if (!pmix_gds_shmem3_tma_full(tma)) {                                      \
        PMIX_ERROR_LOG(r);                                                     \
    }                                                                          \
} while (0)

BEGIN_C_DECLS

/* Has this segment allocator run out of room? False for NULL, and for
 * an allocator that is not one of this component's. */
PMIX_EXPORT bool
pmix_gds_shmem3_tma_full(
    pmix_tma_t *tma
);

PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_get_job_tracker(
    const pmix_nspace_t nspace,
    bool create,
    pmix_gds_shmem3_job_t **job
);

/**
 * Find the shared tracker for a session id, optionally creating and
 * registering one. No job required: a host may establish a session
 * before any job is running in it.
 */
/**
 * Publish a segment at the head of a chain.
 *
 * The node must be COMPLETE before this is called - every field set,
 * including ->prior, which this fills in from the current head. The
 * release-store is what makes those writes visible to a reader that
 * acquire-loads the head, and is the only moment the chain changes.
 *
 * Progress thread only. A chain has one publisher.
 */
static inline void
pmix_gds_shmem3_chain_publish(
    pmix_gds_shmem3_chain_t *chain,
    pmix_gds_shmem3_seg_t *seg
) {
    seg->prior = atomic_load_explicit(chain, memory_order_relaxed);
    atomic_store_explicit(chain, seg, memory_order_release);
}

/**
 * Enter a chain at its newest segment.
 *
 * Pairs with the release-store above: everything written into the node
 * before it was published is visible here. Follow ->prior from the
 * result; those pointers are immutable, so the rest of the walk needs
 * nothing further.
 *
 * Safe from any thread.
 */
static inline pmix_gds_shmem3_seg_t *
pmix_gds_shmem3_chain_head(
    const pmix_gds_shmem3_chain_t *chain
) {
    return atomic_load_explicit(chain, memory_order_acquire);
}

/**
 * Make a whole segment the only one on a chain.
 *
 * The node is published with no ->prior, so a read that enters the chain
 * from now on sees it alone. A read already walking the old nodes goes
 * on walking them - they are not changed - so they are handed back to
 * the caller to retire (pmix_gds_shmem3_retire_segs()), not to release.
 *
 * Progress thread only, like pmix_gds_shmem3_chain_publish().
 */
static inline pmix_gds_shmem3_seg_t *
pmix_gds_shmem3_chain_replace(
    pmix_gds_shmem3_chain_t *chain,
    pmix_gds_shmem3_seg_t *seg
) {
    seg->prior = NULL;
    return atomic_exchange_explicit(chain, seg, memory_order_acq_rel);
}

/**
 * Empty a chain, handing back what was on it to retire - for a client
 * that has to give its generations back before it can map the next one
 * where they are. Same discipline as pmix_gds_shmem3_chain_replace().
 */
static inline pmix_gds_shmem3_seg_t *
pmix_gds_shmem3_chain_take(
    pmix_gds_shmem3_chain_t *chain
) {
    return atomic_exchange_explicit(chain, NULL, memory_order_acq_rel);
}

/**
 * Begin a read of anything this component shares with other threads -
 * a job tracker found through the job directory, a chain, a segment.
 *
 * Returns a ticket to hand to pmix_gds_shmem3_read_end(). Between the
 * two, nothing the read can reach is given back: what the progress
 * thread takes out of reach is retired, and released only once every
 * read that began before that has ended. One atomic increment here and
 * one decrement at the end - no lock, and nothing that waits.
 *
 * Reads may nest. Safe from any thread.
 */
PMIX_EXPORT uint64_t
pmix_gds_shmem3_read_begin(void);

PMIX_EXPORT void
pmix_gds_shmem3_read_end(
    uint64_t ticket
);

/** Retire a chain of segments of this job - nodes reached by following
 *  ->prior from seg, which nothing can reach any more. They are released,
 *  and their arena slots freed, once no read can still be among them.
 *  Holds a reference on the job until then. Progress thread only. */
PMIX_EXPORT void
pmix_gds_shmem3_retire_segs(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_seg_t *seg
);

/** Retire anything else: call fn(arg) once no read can still reach arg.
 *  Progress thread only. */
PMIX_EXPORT void
pmix_gds_shmem3_retire(
    void (*fn)(void *),
    void *arg
);

/** Release what has been retired and can no longer be reached. Never
 *  waits. True if nothing retired is left. Progress thread only. */
PMIX_EXPORT bool
pmix_gds_shmem3_reclaim(void);

/** Release everything retired, waiting for the reads that could still
 *  reach it to end. For a client that has to have an arena slot back
 *  before it can map there; reads never wait on the progress thread, so
 *  this cannot deadlock against one. Progress thread only - and never
 *  from inside a read. */
PMIX_EXPORT void
pmix_gds_shmem3_reclaim_wait(void);

/** Call fn for each segment of this job that is retired and not yet
 *  released - still mapped, so still occupying wherever it was placed. */
PMIX_EXPORT void
pmix_gds_shmem3_retired_visit(
    pmix_gds_shmem3_job_t *job,
    void (*fn)(pmix_gds_shmem3_job_t *, pmix_shmem_t *, void *),
    void *ctx
);

/** As pmix_gds_shmem3_retired_visit(), with each retired chain node -
 *  for its generation, which the handle does not carry. */
PMIX_EXPORT void
pmix_gds_shmem3_retired_visit_segs(
    pmix_gds_shmem3_job_t *job,
    void (*fn)(pmix_gds_shmem3_seg_t *, void *),
    void *ctx
);

/* ------------------------------------------------------------------
 * Tombstones - see pmix_gds_shmem3_tombstone_index_t.
 * ------------------------------------------------------------------ */

static inline size_t
pmix_gds_shmem3_tombstone_slot(
    const pmix_gds_shmem3_tombstone_index_t *ix,
    pmix_rank_t rank,
    const char *key
) {
    uint64_t h = pmix_fnv1a64(PMIX_FNV1A64_INIT, &rank, sizeof(rank));
    if (NULL != key) {
        h = pmix_fnv1a64(h, key, strlen(key));
    }
    return (size_t)h & (ix->nbuckets - 1);
}

/** The newest record that may be for this rank and key: follow ->prior,
 *  and match both, since a bucket is shared. Any thread. */
static inline pmix_gds_shmem3_tombstone_t *
pmix_gds_shmem3_tombstone_by_key(
    pmix_gds_shmem3_tombstone_index_t *ix,
    pmix_rank_t rank,
    const char *key
) {
    return atomic_load_explicit(
        &ix->heads[pmix_gds_shmem3_tombstone_slot(ix, rank, key)],
        memory_order_acquire
    );
}

/** As pmix_gds_shmem3_tombstone_by_key(), for any key of this rank:
 *  follow ->rank_prior. Any thread. */
static inline pmix_gds_shmem3_tombstone_t *
pmix_gds_shmem3_tombstone_by_rank(
    pmix_gds_shmem3_tombstone_index_t *ix,
    pmix_rank_t rank
) {
    return atomic_load_explicit(
        &ix->heads[ix->nbuckets + pmix_gds_shmem3_tombstone_slot(ix, rank, NULL)],
        memory_order_acquire
    );
}

/** Record that this job stops answering for rank's key at these
 *  generations. Progress thread only. */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_tombstone_add(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    const char *key,
    uint32_t generation,
    uint32_t local_generation
);

/** Publish a new index holding only the records keep() says to, and
 *  retire the old one; keep NULL keeps them all, in a larger index. With
 *  a keep() that drops nothing, the index stays as it is. Keeps
 *  everything if the new one cannot be made. True if a new one was
 *  published. Progress thread only. */
PMIX_EXPORT bool
pmix_gds_shmem3_tombstone_rebuild(
    pmix_gds_shmem3_job_t *job,
    bool (*keep)(const pmix_gds_shmem3_tombstone_t *, void *),
    void *ctx
);

/** Free an index and its records. Only where no read can reach it. */
PMIX_EXPORT void
pmix_gds_shmem3_tombstone_index_free(
    void *ix
);

/** Republish the job directory from the job list - after the list has
 *  changed. The directory it replaces is retired. Progress thread only. */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_publish_jobdir(void);

/**
 * Tear a whole chain down, newest first.
 *
 * Only safe where no reader can be walking it - a job tracker's
 * destructor, which runs only after the job has left the job directory
 * and been reclaimed. A chain readers may still be in is retired
 * instead (pmix_gds_shmem3_retire_segs).
 */
PMIX_EXPORT void
pmix_gds_shmem3_chain_destruct(
    pmix_gds_shmem3_chain_t *chain
);

/** Give one chain node and its segment back. Same restriction as
 *  pmix_gds_shmem3_chain_destruct(): no reader may be walking it - the
 *  retired list's reclaim and a job tracker's destructor. */
PMIX_EXPORT void
pmix_gds_shmem3_seg_release(
    pmix_gds_shmem3_seg_t *seg
);

/** Apply a session description from either source - the host's own
 *  PMIx_server_register_session, or a PMIX_SESSION_INFO_ARRAY inside a
 *  job registration. Publishes a segment only for what has changed.
 *  Pass job=NULL to let it find one in the session. */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_session_describe(
    pmix_gds_shmem3_session_t *sesh,
    pmix_gds_shmem3_job_t *job,
    pmix_info_t info[],
    size_t ninfo
);

/** Publish the job segment just built, making it readable. */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_publish_job_segment(
    pmix_gds_shmem3_job_t *job
);

/** Publish the session segment just built, making it readable. Same
 *  discipline as the modex: complete before published, never rewritten. */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_publish_session_segment(
    pmix_gds_shmem3_session_t *sesh
);

/** The session's own record - its whole description, and no segments -
 *  creating it if asked. See pmix_gds_shmem3_session_t.uid. */
PMIX_EXPORT pmix_gds_shmem3_session_t *
pmix_gds_shmem3_find_session(
    uint32_t sid,
    bool create
);

/** Fold a description of session sid into the session's own record, so a
 *  copy made for a user arriving later starts from all of it: each key
 *  replaces the one the record holds, and a key it does not hold is
 *  added. */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_session_record(
    uint32_t sid,
    const pmix_info_t info[],
    size_t ninfo
);

/** The copy of session sid to answer a read from: uid's own, if there is
 *  one, else any copy holding segments - a server made every copy, and
 *  can read any of them. NULL if there is none. */
PMIX_EXPORT pmix_gds_shmem3_session_t *
pmix_gds_shmem3_session_to_read(
    uint32_t sid,
    uid_t uid
);

/** A job of this user's leaves its copy of a session: the copy goes when
 *  the last of them has. Called when the job comes off the component's
 *  list, on the progress thread - not from its destructor. Does not give
 *  back the job's own reference. */
PMIX_EXPORT void
pmix_gds_shmem3_session_leave(
    pmix_gds_shmem3_session_t *sesh
);

PMIX_EXPORT pmix_gds_shmem3_session_t *
pmix_gds_shmem3_get_session_tracker(
    pmix_gds_shmem3_job_t *job,
    uint32_t sid,
    bool create
);

PMIX_EXPORT bool
pmix_gds_shmem3_hostnames_eq(
    const char *h1,
    const char *h2
);

/**
 * Sets shmem3 to the appropriate pmix_shmem_t *.
 */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_get_job_shmem3_by_id(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_shmem_t **shmem3
);

PMIX_EXPORT void
pmix_gds_shmem3_set_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_status_flag_t flag
);

PMIX_EXPORT void
pmix_gds_shmem3_clear_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_status_flag_t flag
);

PMIX_EXPORT void
pmix_gds_shmem3_clearall_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id
);

PMIX_EXPORT bool
pmix_gds_shmem3_has_status(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_status_flag_t flag
);

/* One past the number of the newest local generation this process
 * holds, or 0 if it holds none: a tombstone recorded now shadows the
 * local generations below this number, and none published after it.
 * Taken from the head rather than from the running counter so that a
 * tombstone recorded before the first local generation shadows nothing
 * in it. It is a number, not a length: a whole generation that replaces
 * the chain behind it still carries the next number. */
static inline uint32_t
pmix_gds_shmem3_local_count(
    pmix_gds_shmem3_job_t *job
) {
    pmix_gds_shmem3_seg_t *head = pmix_gds_shmem3_chain_head(&job->local_chain);
    return (NULL == head) ? 0 : head->generation + 1;
}

static inline pmix_tma_t *
pmix_gds_shmem3_get_job_tma(
    pmix_gds_shmem3_job_t *job
) {
    return &job->smdata->tma;
}

static inline pmix_tma_t *
pmix_gds_shmem3_get_session_tma(
    pmix_gds_shmem3_job_t *job
) {
    // smdata lives in the session's shared-memory segment, so it is NULL
    // until that segment has been constructed (server) or attached
    // (client). Do not form &NULL->tma.
    if (NULL == job->session || NULL == job->session->smdata) {
        return NULL;
    }
    return &job->session->smdata->tma;
}

static inline void
pmix_gds_shmem3_vout_smdata(
    pmix_gds_shmem3_job_t *job
) {
    PMIX_GDS_SHMEM3_VOUT(
        "shmem3_hdr@%p, "
        "shmem3_data@%p, "
        "smdata tma@%p, "
        "appinfo@%p, "
        "nodeinfo@%p, "
        "local_hashtab@%p",
        (void *)job->shmem3->hdr_address,
        (void *)job->shmem3->data_address,
        (void *)&job->smdata->tma,
        (void *)job->smdata->appinfo,
        (void *)job->smdata->nodeinfo,
        (void *)job->smdata->local_hashtab
    );
}

static inline void
pmix_gds_shmem3_vout_smmodex(
    pmix_gds_shmem3_job_t *job
) {
    PMIX_GDS_SHMEM3_VOUT(
        "modex_shmem3@%p, "
        "smmodex@%p, "
        "smmodex tma@%p, "
        "hashtab@%p, "
        "keyindex@%p (table@%p, next_id=%u)",
        (void *)job->modex_shmem3->data_address,
        (void *)job->smmodex,
        (void *)&job->smmodex->tma,
        (void *)job->smmodex->hashtab,
        (void *)job->smmodex->keyindex,
        (NULL == job->smmodex->keyindex)
            ? NULL : (void *)job->smmodex->keyindex->table,
        (NULL == job->smmodex->keyindex)
            ? 0u : (unsigned)job->smmodex->keyindex->next_id
    );
}

static inline void
pmix_gds_shmem3_vout_smsession(
    pmix_gds_shmem3_session_t *sesh
) {
    PMIX_GDS_SHMEM3_VOUT(
        "shmem3_hdr@%p, "
        "shmem3_data@%p, "
        "smdata tma@%p, "
        "sessioninfo@%p, "
        "nodeinfo@%p",
        (void *)sesh->shmem3->hdr_address,
        (void *)sesh->shmem3->data_address,
        (void *)&sesh->smdata->tma,
        (void *)sesh->smdata->sessioninfo,
        (void *)sesh->smdata->nodeinfo
    );
}

END_C_DECLS

#endif

/*
 * vim: ft=cpp ts=4 sts=4 sw=4 expandtab
 */
