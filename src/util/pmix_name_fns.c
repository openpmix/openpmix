/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2010      Oracle and/or its affiliates.  All rights reserved.
 * Copyright (c) 2014-2016 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2016-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
#include "pmix_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "pmix_common.h"

#include "src/include/pmix_globals.h"
#include "src/threads/pmix_tsd.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_printf.h"

#define PMIX_PRINT_NAME_ARGS_MAX_SIZE 300
#define PMIX_PRINT_NAME_ARG_NUM_BUFS  16

#define PMIX_SCHEMA_DELIMITER_CHAR  '.'
#define PMIX_SCHEMA_WILDCARD_CHAR   '*'
#define PMIX_SCHEMA_WILDCARD_STRING "*"
#define PMIX_SCHEMA_INVALID_CHAR    '$'
#define PMIX_SCHEMA_INVALID_STRING  "$"

/* one-time creation of print_args_tsd_key is guarded by
 * print_args_init_lock so that two threads racing the first call to
 * get_print_name_buffer cannot both create the key (which would leak one
 * of them). fns_init is atomic so the fast path can skip the lock once
 * the key exists, while still ordering the key's publication against a
 * concurrent reader. */
static pmix_atomic_bool_t fns_init = false;
static pthread_mutex_t print_args_init_lock = PTHREAD_MUTEX_INITIALIZER;

static pmix_tsd_key_t print_args_tsd_key;
/* Handed back when a thread cannot get its buffers.  A writable array
 * rather than a pointer to a literal: these functions return char *, so
 * a caller is nominally entitled to write through the answer, and doing
 * that to a string literal is undefined.  Nothing outside this file
 * names it. */
static char pmix_print_args_null[] = "NULL";
typedef struct {
    char *buffers[PMIX_PRINT_NAME_ARG_NUM_BUFS];
    int cntr;
} pmix_print_args_buffers_t;

static void buffer_cleanup(void *value)
{
    int i;
    pmix_print_args_buffers_t *ptr;

    if (NULL != value) {
        ptr = (pmix_print_args_buffers_t *) value;
        for (i = 0; i < PMIX_PRINT_NAME_ARG_NUM_BUFS; i++) {
            free(ptr->buffers[i]);
        }
        free(ptr);
    }
}

void pmix_name_fns_finalize(void)
{
    /* the TSD key (and the per-thread buffers hung off it) are torn down
     * by pmix_tsd_keys_destruct during finalize; clear our latch here so
     * that a subsequent PMIx_Init recreates and re-registers the key
     * rather than reusing one that no longer exists. */
    pmix_atomic_unset_bool(&fns_init);
}

static pmix_print_args_buffers_t *get_print_name_buffer(void)
{
    pmix_print_args_buffers_t *ptr;
    int ret, i;

    if (!pmix_atomic_check_bool(&fns_init)) {
        /* setup the print_args function - serialize so only one thread
         * creates the key, and re-check under the lock in case another
         * thread won the race while we were blocked */
        pthread_mutex_lock(&print_args_init_lock);
        if (!pmix_atomic_check_bool(&fns_init)) {
            if (PMIX_SUCCESS != (ret = pmix_tsd_key_create(&print_args_tsd_key, buffer_cleanup))) {
                pthread_mutex_unlock(&print_args_init_lock);
                PMIX_ERROR_LOG(ret);
                return NULL;
            }
            pmix_atomic_set_bool(&fns_init);
        }
        pthread_mutex_unlock(&print_args_init_lock);
    }

    ret = pmix_tsd_getspecific(print_args_tsd_key, (void **) &ptr);
    if (PMIX_SUCCESS != ret) {
        return NULL;
    }

    if (NULL == ptr) {
        ptr = (pmix_print_args_buffers_t *) malloc(sizeof(pmix_print_args_buffers_t));
        if (NULL == ptr) {
            return NULL;
        }
        for (i = 0; i < PMIX_PRINT_NAME_ARG_NUM_BUFS; i++) {
            ptr->buffers[i] = (char *) pmix_calloc((PMIX_PRINT_NAME_ARGS_MAX_SIZE + 1), sizeof(char));
            if (NULL == ptr->buffers[i]) {
                /* unwind rather than hand back a struct with NULL buffers */
                while (i-- > 0) {
                    free(ptr->buffers[i]);
                }
                free(ptr);
                return NULL;
            }
        }
        ptr->cntr = 0;
        ret = pmix_tsd_setspecific(print_args_tsd_key, (void *) ptr);
        if (PMIX_SUCCESS != ret) {
            for (i = 0; i < PMIX_PRINT_NAME_ARG_NUM_BUFS; i++) {
                free(ptr->buffers[i]);
            }
            free(ptr);
            return NULL;
        }
    }

    return (pmix_print_args_buffers_t *) ptr;
}

static char *print_args(char *ns, pmix_rank_t rnk)
{
    pmix_print_args_buffers_t *ptr;
    char *rank;
    int index;

    /* get the next buffer */
    ptr = get_print_name_buffer();
    if (NULL == ptr) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        return pmix_print_args_null;
    }

    /* protect against NULL nspace */
    if (NULL == ns) {
        index = ptr->cntr;
        pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "[NO-NAME]");
        ptr->cntr++;
        if (PMIX_PRINT_NAME_ARG_NUM_BUFS == ptr->cntr) {
            ptr->cntr = 0;
        }
        return ptr->buffers[index];
    }

    rank = pmix_util_print_rank(rnk);

    index = ptr->cntr;
    pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "[%s,%s]", ns, rank);
    ptr->cntr++;
    if (PMIX_PRINT_NAME_ARG_NUM_BUFS == ptr->cntr) {
        ptr->cntr = 0;
    }

    return ptr->buffers[index];
}

char *pmix_util_print_name_args(const pmix_proc_t *name)
{
    if (NULL == name) {
        return print_args(NULL, PMIX_RANK_UNDEF);
    }

    return print_args((char *) name->nspace, name->rank);
}

char *pmix_util_print_pname_args(const pmix_name_t *name)
{
    if (NULL == name) {
        return print_args(NULL, PMIX_RANK_UNDEF);
    }

    return print_args((char *) name->nspace, name->rank);
}

char *pmix_util_print_rank(const pmix_rank_t vpid)
{
    pmix_print_args_buffers_t *ptr;
    int index;

    ptr = get_print_name_buffer();

    if (NULL == ptr) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        return pmix_print_args_null;
    }

    index = ptr->cntr;
    if (PMIX_RANK_UNDEF == vpid) {
        pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "UNDEF");
    } else if (PMIX_RANK_WILDCARD == vpid) {
        pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "WILDCARD");
    } else if (PMIX_RANK_LOCAL_NODE == vpid) {
        pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "LOCAL_NODE");
    } else if (PMIX_RANK_LOCAL_PEERS == vpid) {
        pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "LOCAL_PEERS");
    } else if (PMIX_RANK_INVALID == vpid) {
        pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "INVALID");
    } else {
        /* pmix_rank_t is uint32_t and the reserved band runs from
         * PMIX_RANK_VALID (UINT32_MAX-50) up, only five of which are
         * named above - so a value this branch has to render can exceed
         * LONG_MAX where long is 32 bits, and casting it there is
         * implementation-defined: the same rank printed as a large
         * positive number on one platform and a negative one on another.
         * Render it as what it is. */
        pmix_snprintf(ptr->buffers[index], PMIX_PRINT_NAME_ARGS_MAX_SIZE, "%u",
                      (unsigned int) vpid);
    }
    ptr->cntr++;
    if (PMIX_PRINT_NAME_ARG_NUM_BUFS == ptr->cntr) {
        ptr->cntr = 0;
    }
    return ptr->buffers[index];
}

int pmix_util_compare_proc(const void *a, const void *b)
{
    const pmix_proc_t *proc_a = (pmix_proc_t *)a;
    const pmix_proc_t *proc_b = (pmix_proc_t *)b;

    int nspace_dif = strncmp(proc_a->nspace, proc_b->nspace, PMIX_MAX_NSLEN);
    if (nspace_dif != 0)
        return nspace_dif;

    /* pmix_rank_t is uint32_t, and the special ranks (PMIX_RANK_WILDCARD,
     * PMIX_RANK_UNDEF, ...) live at the top of the range. A plain
     * subtraction would reduce mod 2^32 and can yield the wrong sign when
     * the ranks differ by more than INT_MAX, mis-ordering a sort/search.
     * Use an explicit three-way compare. */
    if (proc_a->rank < proc_b->rank) {
        return -1;
    }
    if (proc_a->rank > proc_b->rank) {
        return 1;
    }
    return 0;
}

uint32_t pmix_util_hash_seed(const void *table)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return ((uint32_t) tv.tv_usec * 0x9E3779B1u) ^ (uint32_t) ((uintptr_t) table >> 4);
}

uint32_t pmix_util_hash_nspace(uint32_t seed, const char *nspace)
{
    uint32_t h = seed;
    size_t n;

    for (n = 0; n < PMIX_MAX_NSLEN && '\0' != nspace[n]; n++) {
        h = (h ^ (unsigned char) nspace[n]) * 16777619u;
        h ^= h >> 15;
    }
    return h;
}

uint64_t pmix_util_hash_string(uint64_t seed, const char *str)
{
    uint64_t h = seed;

    for (; '\0' != *str; str++) {
        h = (h ^ (unsigned char) *str) * UINT64_C(0x100000001b3);
        h ^= h >> 32;
    }
    return h;
}

/* What an entry of a proc set answers for. A set for matching has four
 * entries for each proc, so that each way to match is one lookup. */
typedef enum {
    SET_UNUSED = 0,
    SET_PROC,    /* this namespace and rank */
    SET_NSPACE,  /* this namespace, any rank */
    SET_RANK,    /* any namespace, this rank */
    SET_ANY
} set_kind_t;

struct pmix_proc_set_entry {
    const char *nspace;
    size_t number;
    pmix_rank_t rank;
    uint32_t hash;
    set_kind_t kind;
};

static uint32_t set_hash(const pmix_proc_set_t *set, set_kind_t kind, const char *nspace,
                         pmix_rank_t rank)
{
    uint32_t h = set->seed ^ (uint32_t) kind;

    if (SET_PROC == kind || SET_NSPACE == kind) {
        h = pmix_util_hash_nspace(h, nspace);
    }
    if (SET_PROC == kind || SET_RANK == kind) {
        h = (h ^ rank) * 0x9E3779B1u;
    }
    return h ^ (h >> 15);
}

/* the entry for this, or the unused one it would go in */
static struct pmix_proc_set_entry *set_find(const pmix_proc_set_t *set, set_kind_t kind,
                                            const char *nspace, pmix_rank_t rank)
{
    const uint32_t hash = set_hash(set, kind, nspace, rank);
    struct pmix_proc_set_entry *e;
    size_t n;

    for (n = hash & (set->capacity - 1);; n = (n + 1) & (set->capacity - 1)) {
        e = &set->entries[n];
        if (SET_UNUSED == e->kind) {
            e->hash = hash;
            return e;
        }
        if (hash == e->hash && kind == e->kind &&
            (SET_NSPACE == kind || SET_ANY == kind || rank == e->rank) &&
            (SET_RANK == kind || SET_ANY == kind ||
             0 == strncmp(nspace, e->nspace, PMIX_MAX_NSLEN))) {
            return e;
        }
    }
}

pmix_status_t pmix_proc_set_init(pmix_proc_set_t *set, size_t estimate, bool matching)
{
    memset(set, 0, sizeof(*set));
    set->matching = matching;
    if (matching) {
        estimate *= 4;
    }
    for (set->capacity = 64; set->capacity / 2 < estimate; set->capacity *= 2) {
        ;
    }
    set->entries = (struct pmix_proc_set_entry *) calloc(set->capacity,
                                                         sizeof(struct pmix_proc_set_entry));
    if (NULL == set->entries) {
        set->capacity = 0;
        return PMIX_ERR_NOMEM;
    }
    set->seed = pmix_util_hash_seed(set->entries);
    return PMIX_SUCCESS;
}

void pmix_proc_set_fini(pmix_proc_set_t *set)
{
    free(set->entries);
    memset(set, 0, sizeof(*set));
}

static bool set_put(pmix_proc_set_t *set, set_kind_t kind, const char *nspace,
                    pmix_rank_t rank, size_t number)
{
    struct pmix_proc_set_entry *e = set_find(set, kind, nspace, rank);

    if (SET_UNUSED != e->kind) {
        if (number < e->number) {
            e->number = number;
        }
        return false;
    }
    e->kind = kind;
    e->nspace = nspace;
    e->rank = rank;
    e->number = number;
    ++set->used;
    return true;
}

pmix_status_t pmix_proc_set_add(pmix_proc_set_t *set, const char *nspace, pmix_rank_t rank,
                                size_t number)
{
    struct pmix_proc_set_entry *old = set->entries, *e;
    const size_t oldcap = set->capacity;
    size_t n;

    if (set->capacity / 2 < set->used + 4) {
        e = (struct pmix_proc_set_entry *) calloc(2 * oldcap, sizeof(*e));
        if (NULL == e) {
            return PMIX_ERR_NOMEM;
        }
        set->entries = e;
        set->capacity = 2 * oldcap;
        for (n = 0; n < oldcap; n++) {
            if (SET_UNUSED != old[n].kind) {
                *set_find(set, old[n].kind, old[n].nspace, old[n].rank) = old[n];
            }
        }
        free(old);
    }
    if (set_put(set, SET_PROC, nspace, rank, number)) {
        ++set->nprocs;
    }
    if (set->matching) {
        (void) set_put(set, SET_NSPACE, nspace, rank, number);
        (void) set_put(set, SET_RANK, nspace, rank, number);
        (void) set_put(set, SET_ANY, nspace, rank, number);
    }
    return PMIX_SUCCESS;
}

static bool set_look(const pmix_proc_set_t *set, set_kind_t kind, const char *nspace,
                     pmix_rank_t rank, size_t *lowest)
{
    const struct pmix_proc_set_entry *e = set_find(set, kind, nspace, rank);

    if (SET_UNUSED == e->kind) {
        return false;
    }
    if (e->number < *lowest) {
        *lowest = e->number;
    }
    return true;
}

bool pmix_proc_set_has(const pmix_proc_set_t *set, const char *nspace, pmix_rank_t rank,
                       size_t *number)
{
    size_t lowest = SIZE_MAX;

    if (!set_look(set, SET_PROC, nspace, rank, &lowest)) {
        return false;
    }
    if (NULL != number) {
        *number = lowest;
    }
    return true;
}

bool pmix_proc_set_match(const pmix_proc_set_t *set, const char *nspace, pmix_rank_t rank,
                         size_t *number)
{
    size_t lowest = SIZE_MAX;
    bool found;

    if (PMIX_RANK_WILDCARD == rank) {
        if (PMIx_Nspace_invalid(nspace)) {
            found = set_look(set, SET_ANY, "", 0, &lowest);
        } else {
            found = set_look(set, SET_NSPACE, nspace, 0, &lowest);
            found |= set_look(set, SET_NSPACE, "", 0, &lowest);
        }
    } else if (PMIx_Nspace_invalid(nspace)) {
        found = set_look(set, SET_RANK, "", rank, &lowest);
        found |= set_look(set, SET_RANK, "", PMIX_RANK_WILDCARD, &lowest);
    } else {
        found = set_look(set, SET_PROC, nspace, rank, &lowest);
        found |= set_look(set, SET_PROC, nspace, PMIX_RANK_WILDCARD, &lowest);
        found |= set_look(set, SET_PROC, "", rank, &lowest);
        found |= set_look(set, SET_PROC, "", PMIX_RANK_WILDCARD, &lowest);
    }
    if (found && NULL != number) {
        *number = lowest;
    }
    return found;
}
