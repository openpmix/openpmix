/*
 * Copyright (c) 2010      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2012      Los Alamos National Security, Inc. All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_HASH_H
#define PMIX_HASH_H

#include "src/include/pmix_config.h"

#include "src/class/pmix_hash_table.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops_types.h"

BEGIN_C_DECLS

/* store a value in the given hash table for the specified
 * rank index.*/
PMIX_EXPORT pmix_status_t pmix_hash_store(pmix_hash_table_t *table,
                                          pmix_rank_t rank, pmix_kval_t *kin,
                                          pmix_info_t *qualifiers, size_t nquals,
                                          pmix_keyindex_t *kidx);

/* Between these two, a store into a table of a shared-memory segment keeps
 * an index of the values of the rank it last stored for, in this process's
 * own memory. Without it each store walks all the values the rank has. Put
 * them around a loop that stores many values of one rank after the other;
 * the segment must not go away before the end. A table on the heap has its
 * index anyway. Progress thread only, and not nested. */
PMIX_EXPORT void pmix_hash_fill_begin(void);
PMIX_EXPORT void pmix_hash_fill_end(void);

/* Fetch the value for a specified key and rank from within
 * the given hash_table */
/* Number of key slots initially allocated per process in the
 * datastore, and the increment its array grows by. Registered as the
 * pmix_hash_proc_alloc MCA parameter; see the note at its definition
 * in pmix_hash.c for what the trade actually is. */
PMIX_EXPORT extern int pmix_hash_proc_alloc;

/* Bytes one rank occupies in a table, over and above its hash-table
 * element: the per-proc object plus the two pointer arrays it builds.
 * A caller that must size a datastore before filling it - gds/shmem3
 * pre-sizes a shared-memory segment - cannot see that type, so it asks. */
PMIX_EXPORT size_t pmix_hash_sizeof_proc_storage(void);

/* Bytes registering one previously unseen key adds to a key index: the
 * attribute record, the three copies made of the key string, and the
 * description vector. Pair with pmix_keyindex_sizeof_storage() for
 * the empty index itself. Reported rather than restated so a caller
 * reserving the space cannot drift from the code that spends it. */
PMIX_EXPORT size_t pmix_hash_sizeof_key_entry(size_t keylen);

PMIX_EXPORT pmix_status_t pmix_hash_fetch(pmix_hash_table_t *table, pmix_rank_t rank,
                                          const char *key,
                                          pmix_info_t *qualifiers, size_t nquals,
                                          pmix_list_t *kvals,
                                          pmix_keyindex_t *kidx);

/* Every value one rank holds of "key" - the plain one and each
 * qualified one, as pmix_hash_fetch() with a NULL key would give them -
 * appended to "kvals". The cost is one pass over the rank's entries,
 * comparing key ids, and a copy of each match only. "rank" is a real
 * rank or PMIX_RANK_WILDCARD (job-level data), not PMIX_RANK_UNDEF.
 * PMIX_ERR_NOT_FOUND if it holds none; on any other failure
 * nothing is left appended. */
PMIX_EXPORT pmix_status_t pmix_hash_fetch_every(pmix_hash_table_t *table, pmix_rank_t rank,
                                                const char *key, pmix_list_t *kvals,
                                                pmix_keyindex_t *kidx);

/* Does one rank hold any value of "key"? As pmix_hash_fetch_every(),
 * copying nothing. False for anything it cannot look up. */
PMIX_EXPORT bool pmix_hash_holds(pmix_hash_table_t *table, pmix_rank_t rank,
                                 const char *key, pmix_keyindex_t *kidx);

/* Fetch "key" from the lowest-numbered rank below "maxrank" that holds
 * it - the answer a caller wants when it knows the key but not which
 * rank published it.
 *
 * This is the searching form of pmix_hash_fetch() and exists so that
 * such a search costs one pass over the entries the table actually
 * holds, rather than one full lookup per rank the job could have.
 *
 * "maxrank" bounds the search to real ranks, which is what keeps the
 * PMIX_RANK_WILDCARD and PMIX_RANK_UNDEF pseudo-rank entries - and the
 * job-level data they carry - from answering a per-rank question. Pass
 * PMIX_RANK_VALID to search every real rank the table holds; a zero
 * matches nothing.
 *
 * "key" must not be NULL: "all data for a rank" has no lowest-rank
 * answer, and a caller wanting every rank's contribution wants
 * pmix_hash_fetch() per rank instead. NULL returns PMIX_ERR_BAD_PARAM.
 */
PMIX_EXPORT pmix_status_t pmix_hash_fetch_lowest_rank(pmix_hash_table_t *table,
                                                      pmix_rank_t maxrank,
                                                      const char *key,
                                                      pmix_info_t *qualifiers, size_t nquals,
                                                      pmix_list_t *kvals,
                                                      pmix_keyindex_t *kidx);

/* As pmix_hash_fetch_lowest_rank(), but only ranks for which "keep"
 * answers true are candidates - a NULL "keep" admits every rank. It lets
 * a caller search one table for the ranks a question is allowed to see,
 * which is how a PMIx_Get for PMIX_RANK_UNDEF applies the visibility
 * rule rank by rank (see the "visibility" parameter of the gds fetch).
 * "keep" is asked only about ranks that hold the key. If "answered" is
 * not NULL, the rank that answered is written there on success. */
typedef bool (*pmix_hash_rank_filter_fn_t)(pmix_rank_t rank, void *ctx);
PMIX_EXPORT pmix_status_t pmix_hash_fetch_lowest_rank_if(pmix_hash_table_t *table,
                                                         pmix_rank_t maxrank,
                                                         const char *key,
                                                         pmix_info_t *qualifiers, size_t nquals,
                                                         pmix_list_t *kvals,
                                                         pmix_keyindex_t *kidx,
                                                         pmix_hash_rank_filter_fn_t keep,
                                                         void *ctx,
                                                         pmix_rank_t *answered);

/* One past the highest real rank this table holds data for, or zero
 * if it holds none. The pseudo-rank entries (PMIX_RANK_WILDCARD and
 * the others at or above PMIX_RANK_VALID) are not counted.
 *
 * A job's ranks need not lie below its size: a host that shrinks a
 * running job lowers PMIX_JOB_SIZE but does not renumber the ranks that
 * remain, so a live rank can sit at or above the new size. A caller
 * that walks a job's ranks one by one bounds the walk with the larger
 * of this and the job's size. */
PMIX_EXPORT pmix_rank_t pmix_hash_rank_bound(pmix_hash_table_t *table);

/* The ranks that any of "tables" holds data for, ascending and each once,
 * in a malloc'd array the caller frees (NULL and 0 when there are none).
 * NULL entries in "tables" are skipped, and the pseudo-ranks are not
 * included. A walk over a job's ranks visits these and no others: a rank
 * that holds nothing contributes nothing, so walking every rank below the
 * job's size costs one lookup per rank of the job however few of them
 * this process holds anything for. */
PMIX_EXPORT pmix_status_t pmix_hash_stored_ranks(pmix_hash_table_t **tables, size_t ntables,
                                                 pmix_rank_t **ranks, size_t *nranks);

/* remove the specified key-value from the given hash_table.
 * A named key removes the rank's unqualified value for it - the one a
 * fetch of that key with no qualifiers returns - and leaves any value
 * stored under the key with qualifiers (PMIX_QUALIFIED_VALUE).
 * A NULL key will result in removal of all data for the
 * given rank. A rank of PMIX_RANK_WILDCARD indicates that
 * the specified key  is to be removed from the data for all
 * ranks in the table. Combining key=NULL with rank=PMIX_RANK_WILDCARD
 * will therefore result in removal of all data from the
 * table */
PMIX_EXPORT pmix_status_t pmix_hash_remove_data(pmix_hash_table_t *table,
                                                pmix_rank_t rank,
                                                const char *key,
                                                pmix_keyindex_t *kidx);

/* Remove from one rank the value stored under exactly "key" and these
 * qualifiers: with none, the unqualified value; with some, the value
 * stored under that same set of qualifiers (not one that has more).
 * "rank" names one entry of the table - PMIX_RANK_WILDCARD and
 * PMIX_RANK_UNDEF are entries, not searches. Removing a value that is not
 * there succeeds. */
PMIX_EXPORT pmix_status_t pmix_hash_remove_value(pmix_hash_table_t *table,
                                                 pmix_rank_t rank, const char *key,
                                                 pmix_info_t *qualifiers, size_t nquals,
                                                 pmix_keyindex_t *kidx);

/* Move the value stored under exactly "key" and these qualifiers for
 * "rank" from one table to another, as pmix_hash_remove_value() names it.
 * Nothing to move succeeds; a failed store leaves it where it was. */
PMIX_EXPORT pmix_status_t pmix_hash_move_value(pmix_hash_table_t *from, pmix_hash_table_t *to,
                                               pmix_rank_t rank, const char *key,
                                               pmix_info_t *qualifiers, size_t nquals,
                                               pmix_keyindex_t *kidx);

PMIX_EXPORT void pmix_hash_register_key(uint32_t inid,
                                        pmix_regattr_input_t *ptr,
                                        pmix_keyindex_t *kidx);

/* Repopulate a keyindex's string -> entry lookup from its pointer
 * array. Call this after modifying the array directly - adding,
 * removing, or renumbering entries without going through
 * pmix_hash_register_key() - or the two sides will disagree. */
PMIX_EXPORT void pmix_hash_keyindex_rebuild(pmix_keyindex_t *kidx);

/* Discard the reference counts kept for the keys registered in the
 * process-global index - called when that index is destroyed. */
PMIX_EXPORT void pmix_hash_release_key_refs(void);

/* How many stored values and qualifiers refer to the non-reserved key
 * with this id in the process-global index, or UINT32_MAX if it is not
 * counted (reserved, or counting has been given up). For tests. */
PMIX_EXPORT uint32_t pmix_hash_key_refs(uint32_t id);

/* Translate a key to its keyindex entry, registering the key (and thus
 * assigning it an index) if it is not already known. This is the form
 * the store path wants: storing a value is precisely the point at which
 * a new key legitimately acquires an index. */
PMIX_EXPORT pmix_regattr_input_t* pmix_hash_lookup_key(uint32_t inid,
                                                       const char *key,
                                                       pmix_keyindex_t *kidx);

/* Same translation, but return NULL instead of registering an unknown
 * key. This is the form every read-only path wants. Registering on a
 * lookup would grow the keyindex without bound - one entry for every
 * key anyone ever asked for and did not find - and would be fatal for a
 * keyindex living in a shared-memory segment that the caller has mapped
 * read-only. A key that was never stored cannot be found anyway, so the
 * answer is the same either way. */
PMIX_EXPORT pmix_regattr_input_t* pmix_hash_find_key(uint32_t inid,
                                                     const char *key,
                                                     pmix_keyindex_t *kidx);

#define PMIX_HASH_TRACE_KEY_ACTUAL(s, r, k, id, tbl, v)                     \
do {                                                                        \
    const char *_k;                                                         \
    char *_v;                                                               \
    pmix_regattr_input_t *_p;                                               \
    if (NULL == (k) && UINT32_MAX != id) {                                  \
        _p = pmix_hash_lookup_key((id), NULL, NULL);                        \
        if (NULL == _p) {                                                   \
            _k = "KEY NOT FOUND";                                           \
        } else {                                                            \
            _k = _p->string;                                                \
        }                                                                   \
    } else if (NULL != (k)) {                                               \
        _k = (k);                                                           \
    } else {                                                                \
        _k = NULL;                                                          \
    }                                                                       \
    if (NULL != _k) {                                                       \
        if (0 == strcmp((s), _k)) {                                         \
            if (NULL != (v)) {                                              \
                _v = PMIx_Value_string(v);                                  \
            } else {                                                        \
                _v = strdup("\tValue is NULL");                             \
            }                                                               \
            pmix_output(0, "[%s:%s:%d] %s: Rank %s Key %s\n%s\n\n",         \
                        __FILE__, __func__, __LINE__,                       \
                        (tbl)->ht_label, PMIX_RANK_PRINT(r),                \
                        PMIx_Get_attribute_name(_k), _v);                   \
            free(_v);                                                       \
        }                                                                   \
    }                                                                       \
} while(0)

#define PMIX_HASH_TRACE_KEY(c, r, s, k, id, v, tbl)             \
do {                                                            \
    if (0 == strcasecmp(c, "SERVER") &&                         \
        PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {             \
        PMIX_HASH_TRACE_KEY_ACTUAL(s, r, k, id, tbl, v);           \
    } else if (0 == strcasecmp(c, "CLIENT") &&                  \
               !PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {     \
        PMIX_HASH_TRACE_KEY_ACTUAL(s, r, k, id, tbl, v);        \
    }                                                           \
} while (0)

END_C_DECLS

#endif /* PMIX_HASH_H */
