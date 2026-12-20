/*
 * Copyright (c) 2022      Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2024-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_GDS_SHMEM3_FETCH_H
#define PMIX_GDS_SHMEM3_FETCH_H

#include "gds_shmem3.h"

PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_fetch(
    struct pmix_peer_t *peer,
    const pmix_proc_t *proc,
    pmix_scope_t scope,
    bool copy,
    const char *key,
    pmix_info_t qualifiers[],
    size_t nqual,
    pmix_realm_t realm,
    bool visibility,
    bool exact,
    pmix_list_t *kvs
);

/**
 * Store into a modex generation being built everything an older one
 * still answers for - every rank's values, less what a tombstone has
 * withdrawn from that generation. Values go in through the same stores
 * a contribution uses, so replaying generations oldest first and then
 * storing the contribution leaves the table holding what a datastore
 * handed all of them in order would hold. Server, progress thread.
 */
/**
 * Everything the published modex chain holds for one rank, newest value
 * of each key, deletions taken out - what a NULL-key read of the chain
 * returns. Appended to kvs. PMIX_ERR_NOT_FOUND if it holds nothing.
 * Server, progress thread.
 */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_modex_held(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    pmix_list_t *kvs
);

/**
 * Everything one table of the published local chain holds for one rank -
 * its PMIX_GLOBAL table if "global", else its PMIX_LOCAL one - newest
 * value of each key, withdrawn keys taken out. Appended to kvs, and an
 * entry already on kvs shadows one the chain holds with the same key and
 * qualifiers, as a newer generation's does. PMIX_ERR_NOT_FOUND if that
 * table holds nothing for the rank. Server, progress thread.
 */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_local_held(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    bool global,
    pmix_list_t *kvs
);

/**
 * As pmix_gds_shmem3_local_held(), for one key only: every value of it,
 * the plain one and each qualified one, the newest of each. Copies
 * nothing of the rank's other keys.
 */
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_local_held_key(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    bool global,
    const char *key,
    pmix_list_t *kvs
);

/** Does the job data hold a value of rank's key? Any segment of the
 *  job chain. */
PMIX_EXPORT bool
pmix_gds_shmem3_job_holds(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    const char *key
);

/** Does this modex or local generation hold a value of rank's key? */
PMIX_EXPORT bool
pmix_gds_shmem3_seg_holds(
    pmix_gds_shmem3_seg_t *seg,
    pmix_rank_t rank,
    const char *key
);

/** Does any segment on one of the job's chains - job, modex or local -
 *  hold a value of rank's key, current or not? */
PMIX_EXPORT bool
pmix_gds_shmem3_chains_hold(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    const char *key
);

/**
 * Does one table of the published local chain hold a current value of
 * this identity for the rank - "key" with exactly these qualifiers, or
 * with none? A keyed read, so it costs a lookup per generation rather
 * than a copy of the rank's data. True on PMIX_ERR_NOMEM too: a caller
 * that goes on to read the table hits the same failure and reports it.
 * Server, progress thread.
 */
PMIX_EXPORT bool
pmix_gds_shmem3_local_holds(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    bool global,
    const char *key,
    pmix_info_t *qualifiers,
    size_t nqual
);

PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_modex_replay(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_seg_t *seg,
    pmix_hash_table_t *ht,
    pmix_keyindex_t *keyindex
);

#endif
