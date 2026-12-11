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
PMIX_EXPORT pmix_status_t
pmix_gds_shmem3_modex_replay(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_seg_t *seg,
    pmix_hash_table_t *ht,
    pmix_keyindex_t *keyindex
);

#endif
