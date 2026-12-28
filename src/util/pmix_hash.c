/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2010      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2011-2014 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2018 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2024 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

// TODO(skg) Assert that the tma from the table and keyindex match in all
// relevant places.

#include "src/include/pmix_config.h"

#include "src/include/pmix_stdint.h"

#include <stdlib.h>
#include <string.h>

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_pointer_array.h"
#include "src/include/pmix_dictionary.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"
#include "src/mca/gds/base/base.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_output.h"

#include "src/util/pmix_hash.h"

/**
 * Utility function that takes a pointer to a pmix_keyindex_t and returns the
 * global keyindex if NULL, returns the input otherwise.
 */
static inline pmix_keyindex_t *get_keyindex_ptr(pmix_keyindex_t *input)
{
    return input ? input : &pmix_globals.keyindex;
}

/* ------------------------------------------------------------------ *
 * Releasing keys nothing uses any more
 *
 * A key that is not a reserved attribute is registered in the process's
 * key index the first time a value is stored under it, and used to stay
 * there for the life of the process - in a persistent DVM, every key
 * every job ever stored. So each such key is counted: one for every
 * stored value (pmix_dstor_t) and every qualifier that refers to it by
 * index, and nothing else does. When the count reaches zero the entry is
 * freed and its index is handed to the next key registered, so the index
 * never grows past the most keys alive at once - a persistent DVM sees
 * the same keys come and go with every job. Reuse is safe only because
 * every holder of an index is counted: anything that kept one without a
 * reference would read whatever key was given the number next. Index
 * numbers never leave the process.
 *
 * Only the process-global index is counted. It is the one a table with
 * no allocator (tma) uses; a gds/shmem3 segment has an allocator and an
 * index of its own, released with the segment. Reserved attributes are
 * never released.
 *
 * Threading: the global index changes only on the progress thread, which
 * is where everything in this file that stores or removes values runs.
 * Nothing reads the index from another thread - a lookup on the
 * application's thread uses dict_by_id, the fixed snapshot of the
 * reserved attributes, or a segment's own index - so freeing an entry
 * here cannot pull it from under a reader.
 * ------------------------------------------------------------------ */
static uint32_t *key_refs = NULL;
static size_t nkey_refs = 0;
/* numbers freed by key_retire(), for the next keys registered */
static uint32_t *free_ids = NULL;
static size_t nfree_ids = 0, free_ids_size = 0;
/* set if a count could not be kept - from then on nothing is released */
static bool key_refs_lost = false;

static inline bool key_counted(uint32_t id, pmix_tma_t *tma)
{
    return (NULL == tma && !key_refs_lost && UINT32_MAX != id &&
            (uint32_t) PMIX_INDEX_BOUNDARY <= id);
}

static void key_hold(uint32_t id, pmix_tma_t *tma)
{
    size_t slot, n;
    uint32_t *grown;

    if (!key_counted(id, tma)) {
        return;
    }
    slot = (size_t) (id - (uint32_t) PMIX_INDEX_BOUNDARY);
    if (slot >= nkey_refs) {
        n = (slot + 1 < 2 * nkey_refs) ? 2 * nkey_refs : slot + 1024;
        grown = (uint32_t *) realloc(key_refs, n * sizeof(uint32_t));
        if (NULL == grown) {
            /* a count we cannot keep is one we cannot trust to reach
             * zero - keep every key from here on, as before */
            key_refs_lost = true;
            return;
        }
        memset(&grown[nkey_refs], 0, (n - nkey_refs) * sizeof(uint32_t));
        key_refs = grown;
        nkey_refs = n;
    }
    ++key_refs[slot];
}

/* Free a key's entry and drop it from the index - the reverse of the
 * registration in lookup_key(). The slot is left empty, not reused. */
static void key_retire(uint32_t id)
{
    pmix_keyindex_t *const ki = &pmix_globals.keyindex;
    pmix_regattr_input_t *p;

    if (NULL == ki->table) {
        return;
    }
    p = (pmix_regattr_input_t *) pmix_pointer_array_get_item(ki->table, (int) id);
    if (NULL == p) {
        return;
    }
    if (NULL != ki->lookup && NULL != p->string) {
        (void) pmix_hash_table_remove_value_ptr(ki->lookup, p->string, strlen(p->string));
    }
    pmix_pointer_array_set_item(ki->table, (int) id, NULL);
    free(p->name);
    free(p->string);
    if (NULL != p->description) {
        pmix_bfrops_base_tma_argv_free(p->description, NULL);
    }
    free(p);

    /* offer the number to the next key - if it cannot be recorded it is
     * simply not reused */
    if (nfree_ids == free_ids_size) {
        size_t n = (0 == free_ids_size) ? 64 : 2 * free_ids_size;
        uint32_t *grown = (uint32_t *) realloc(free_ids, n * sizeof(uint32_t));
        if (NULL == grown) {
            return;
        }
        free_ids = grown;
        free_ids_size = n;
    }
    free_ids[nfree_ids++] = id;
}

/* A freed number for a new key in the global index, or UINT32_MAX for
 * none. Not once counting has been given up: a key whose count was lost
 * is never freed, but nor is any number reused after that point. */
static uint32_t key_reuse_id(void)
{
    if (key_refs_lost || 0 == nfree_ids) {
        return UINT32_MAX;
    }
    return free_ids[--nfree_ids];
}

static void key_drop(uint32_t id, pmix_tma_t *tma)
{
    size_t slot;

    if (!key_counted(id, tma)) {
        return;
    }
    slot = (size_t) (id - (uint32_t) PMIX_INDEX_BOUNDARY);
    if (slot >= nkey_refs || 0 == key_refs[slot]) {
        /* never counted - nothing of ours to give back */
        return;
    }
    if (0 == --key_refs[slot]) {
        key_retire(id);
    }
}

/* A key registered by a store that then failed is held by nothing */
static void key_drop_if_unused(uint32_t id, pmix_tma_t *tma)
{
    size_t slot;

    if (!key_counted(id, tma)) {
        return;
    }
    slot = (size_t) (id - (uint32_t) PMIX_INDEX_BOUNDARY);
    if (slot < nkey_refs && 0 != key_refs[slot]) {
        return;
    }
    key_retire(id);
}

/* a stored value, and the key reference that goes with it */
static pmix_dstor_t *dstor_new(uint32_t kid, pmix_tma_t *tma)
{
    pmix_dstor_t *d = pmix_dstor_new_tma(kid, tma);

    if (NULL != d) {
        key_hold(kid, tma);
    }
    return d;
}

static void dstor_release(pmix_dstor_t *d, pmix_tma_t *tma)
{
    uint32_t kid = d->index;

    pmix_dstor_release_tma(d, tma);
    key_drop(kid, tma);
}

uint32_t pmix_hash_key_refs(uint32_t id)
{
    size_t slot;

    if (!key_counted(id, NULL)) {
        return UINT32_MAX;
    }
    slot = (size_t) (id - (uint32_t) PMIX_INDEX_BOUNDARY);
    return (slot < nkey_refs) ? key_refs[slot] : 0;
}

void pmix_hash_release_key_refs(void)
{
    free(key_refs);
    key_refs = NULL;
    nkey_refs = 0;
    key_refs_lost = false;
    free(free_ids);
    free_ids = NULL;
    nfree_ids = 0;
    free_ids_size = 0;
}

/**
 * Data for a particular pmix process
 * The name association is maintained in the
 * proc_data hash table.
 */
typedef struct {
    pmix_object_t super;
    /**
     * Array of pmix_dstor_t structures containing all data received from this
     * process. Note that these are pointers because the shared-memory TMA
     * requires that these structures and their data reside on the heap.
     */
    pmix_pointer_array_t *data;
    pmix_pointer_array_t *quals;
} pmix_proc_data_t;
/* How many key slots to give a proc up front. Every proc in every
 * namespace gets one of these arrays in each of the internal, local
 * and remote tables, so the default is a memory/realloc trade made
 * across the whole job rather than a per-proc one: too low and a proc
 * that publishes a lot pays repeated reallocs, too high and a big job
 * carries slots nobody fills - and for gds/shmem3 that also inflates
 * the shared segment estimate. Registered in src/runtime/pmix_params.c
 * as pmix_hash_proc_alloc. */
int pmix_hash_proc_alloc = 128;

/* How many qualifier slots to give a proc up front. Most procs publish no
 * qualified values at all, so this stays far below pmix_hash_proc_alloc -
 * but it must not be 1. pmix_pointer_array's grow_table() rounds the new
 * size up to a multiple of the block size, so a block size of 1 grows the
 * array by exactly one slot per addition: a proc publishing q qualified
 * values did q reallocs. That is merely wasteful on the heap, and worse
 * under the gds/shmem3 TMA, where free is a no-op - each of those reallocs
 * copies the array and strands the old one in the shared segment, which is
 * part of what the segment sizing fluff is paying for. */
#define PMIX_HASH_QUAL_ALLOC 8

static void pdcon(pmix_proc_data_t *p)
{
    pmix_tma_t *const tma = pmix_obj_get_tma(&p->super);
    /* the array divides by its block size when it grows, so a value
     * the user set to zero or below has to be refused here rather than
     * become a SIGFPE later */
    const int nalloc = (0 < pmix_hash_proc_alloc) ? pmix_hash_proc_alloc : 128;

    p->data = PMIX_NEW(pmix_pointer_array_t, tma);
    pmix_pointer_array_init(p->data, nalloc, INT_MAX, nalloc);
    p->quals = PMIX_NEW(pmix_pointer_array_t, tma);
    pmix_pointer_array_init(p->quals, PMIX_HASH_QUAL_ALLOC, INT_MAX,
                            PMIX_HASH_QUAL_ALLOC);
}
size_t pmix_hash_sizeof_proc_storage(void)
{
    /* Mirror pdcon(): the object itself, plus the two pointer arrays it
     * constructs and the storage each of those allocates (the slot array
     * and its free-bit map). A caller pre-sizing a datastore before
     * filling it - gds/shmem3 has to size a shared-memory segment up
     * front - cannot see pmix_proc_data_t, so it has to ask. Keep this in
     * step with pdcon(); it is the only reason the two can drift. */
    const size_t nalloc = (0 < pmix_hash_proc_alloc)
                          ? (size_t)pmix_hash_proc_alloc : 128;
    const size_t bits_per_word = 8 * sizeof(uint64_t);

    return sizeof(pmix_proc_data_t)
           + 2 * sizeof(pmix_pointer_array_t)
           + nalloc * sizeof(void *)
           + ((nalloc + bits_per_word - 1) / bits_per_word) * sizeof(uint64_t)
           + PMIX_HASH_QUAL_ALLOC * sizeof(void *)
           + (((size_t)PMIX_HASH_QUAL_ALLOC + bits_per_word - 1) / bits_per_word)
                 * sizeof(uint64_t);
}

static void pddes(pmix_proc_data_t *p)
{
    int n;
    size_t nq;
    pmix_dstor_t *d;
    pmix_qual_t *q;
    pmix_data_array_t *darray;
    pmix_tma_t *const tma = pmix_obj_get_tma(&p->super);

    /* either array may be missing if the allocator ran dry in pdcon() */
    for (n=0; NULL != p->data && n < p->data->size; n++) {
        d = (pmix_dstor_t*)pmix_pointer_array_get_item(p->data, n);
        if (NULL != d) {
            dstor_release(d, tma);
            pmix_pointer_array_set_item(p->data, n, NULL);
        }
    }
    if (NULL != p->data) {
        PMIX_RELEASE(p->data);
    }
    if (NULL == p->quals) {
        return;
    }
    for (n=0; n < p->quals->size; n++) {
        darray = (pmix_data_array_t*)pmix_pointer_array_get_item(p->quals, n);
        if (NULL != darray) {
            q = (pmix_qual_t*)darray->array;
            for (nq=0; nq < darray->size; nq++) {
                if (NULL != q[nq].value) {
                    pmix_bfrops_base_tma_value_release(&q[nq].value, tma);
                }
                key_drop(q[nq].index, tma);
            }
            pmix_tma_free(tma, darray->array);
            pmix_tma_free(tma, darray);
        }
        pmix_pointer_array_set_item(p->quals, n, NULL);
    }
    PMIX_RELEASE(p->quals);
}
static PMIX_CLASS_INSTANCE(pmix_proc_data_t,
                           pmix_object_t,
                           pdcon, pddes);

/* ------------------------------------------------------------------ *
 * Finding a value among many
 *
 * The values of a rank are in an array in no order, and looking for one
 * walks it. Every store looks first, so filling the array costs the
 * square of what goes in. That does not matter for the few dozen values
 * a rank normally has. From KEY_INDEX_MIN on there is an index: hashed
 * chains of array slots, one node for a plain value under its key, and
 * one for each qualifier of a qualified value under the key, the
 * qualifier and its value. A chain says where to look - whoever follows
 * it checks what is there.
 *
 * The index is this process's own memory. A record in a shared segment
 * has no room for it, and other processes read the record by its layout.
 * So a record of a table without an allocator is of a class that adds the
 * index to pmix_proc_data_t, and for a segment there is one index at a
 * time, for the record being filled - see pmix_hash_fill_begin().
 *
 * It is a convenience: if there is no memory for it, the array is walked.
 * ------------------------------------------------------------------ */
#define KEY_INDEX_MIN 64

typedef struct {
    uint32_t hash;
    int slot; /* in the data array, or -1 for a node not in use */
    int next; /* in its chain, or in the list of those not in use */
} key_node_t;

typedef struct {
    int first;
    int count;
} key_chain_t;

typedef struct {
    key_chain_t *chains;
    uint32_t nchains; /* a power of two */
    key_node_t *nodes;
    int nnodes;     /* allocated */
    int nused;      /* in use */
    int free_nodes; /* the first not in use, or -1 */
    bool failed;    /* could not be kept: walk the array */
} key_index_t;

typedef struct {
    pmix_proc_data_t super;
    key_index_t index;
} pmix_proc_indexed_t;

static void key_index_clear(key_index_t *ix)
{
    free(ix->chains);
    free(ix->nodes);
    memset(ix, 0, sizeof(*ix));
}

static void picon(pmix_proc_indexed_t *p)
{
    memset(&p->index, 0, sizeof(p->index));
}
static void pides(pmix_proc_indexed_t *p)
{
    key_index_clear(&p->index);
}
static PMIX_CLASS_INSTANCE(pmix_proc_indexed_t,
                           pmix_proc_data_t,
                           picon, pides);

/* the record in a segment that is being filled, and its index */
static struct {
    bool active;
    pmix_proc_data_t *proc;
    key_index_t index;
} filling = {0};

void pmix_hash_fill_begin(void)
{
    pmix_hash_fill_end();
    filling.active = true;
}

void pmix_hash_fill_end(void)
{
    key_index_clear(&filling.index);
    filling.proc = NULL;
    filling.active = false;
}

/* the index that goes with a record, if it can have one */
static key_index_t *index_of(pmix_proc_data_t *proc)
{
    if (!pmix_obj_has_tma(&proc->super)) {
        return &((pmix_proc_indexed_t *) proc)->index;
    }
    return (filling.active && proc == filling.proc) ? &filling.index : NULL;
}

static uint32_t mix(uint32_t h, const void *data, size_t len)
{
    const unsigned char *c = (const unsigned char *) data;

    while (0 < len--) {
        h = (h ^ *c++) * 16777619u;
    }
    return h;
}

static uint32_t mix_word(uint32_t h, uint32_t w)
{
    h = (h ^ w) * 0x9E3779B1u;
    return h ^ (h >> 15);
}

/* Two values that PMIx_Value_compare() calls equal must have the same
 * hash. For a type not listed that is true of the type alone. */
static uint32_t mix_value(uint32_t h, const pmix_value_t *v)
{
    if (NULL == v) {
        return h;
    }
    h = mix_word(h, v->type);
    if (pmix_bfrops_base_value_is_null_object((pmix_value_t *) v)) {
        return h;
    }
    switch (v->type) {
    case PMIX_STRING:
        return (NULL == v->data.string) ? h : mix(h, v->data.string, strlen(v->data.string));
    case PMIX_BOOL:
        return mix(h, &v->data.flag, sizeof(bool));
    case PMIX_BYTE:
        return mix(h, &v->data.byte, 1);
    case PMIX_SIZE:
        return mix(h, &v->data.size, sizeof(size_t));
    case PMIX_PID:
        return mix(h, &v->data.pid, sizeof(pid_t));
    case PMIX_INT:
    case PMIX_UINT:
        return mix(h, &v->data.integer, sizeof(int));
    case PMIX_INT8:
    case PMIX_UINT8:
        return mix(h, &v->data.int8, sizeof(int8_t));
    case PMIX_INT16:
    case PMIX_UINT16:
        return mix(h, &v->data.int16, sizeof(int16_t));
    case PMIX_INT32:
    case PMIX_UINT32:
        return mix(h, &v->data.int32, sizeof(int32_t));
    case PMIX_INT64:
    case PMIX_UINT64:
        return mix(h, &v->data.int64, sizeof(int64_t));
    case PMIX_FLOAT:
        return mix(h, &v->data.fval, sizeof(float));
    case PMIX_DOUBLE:
        return mix(h, &v->data.dval, sizeof(double));
    case PMIX_TIME:
        return mix(h, &v->data.time, sizeof(time_t));
    case PMIX_STATUS:
        return mix(h, &v->data.status, sizeof(pmix_status_t));
    case PMIX_PROC_RANK:
        return mix(h, &v->data.rank, sizeof(pmix_rank_t));
    case PMIX_BYTE_OBJECT:
        return (NULL == v->data.bo.bytes) ? h : mix(h, v->data.bo.bytes, v->data.bo.size);
    case PMIX_PROC_NSPACE:
        return pmix_util_hash_nspace(h, *v->data.nspace);
    case PMIX_PROC:
        return mix_word(pmix_util_hash_nspace(h, v->data.proc->nspace), v->data.proc->rank);
    default:
        return h;
    }
}

static uint32_t hash_plain(uint32_t kid)
{
    return mix_word(2166136261u, kid);
}

static uint32_t hash_qualifier(uint32_t qid, const pmix_value_t *v)
{
    return mix_value(mix_word(2166136261u, qid), v);
}

static uint32_t hash_qualified(uint32_t kid, uint32_t qhash)
{
    return mix_word(qhash, kid);
}

static void chain_add(key_index_t *ix, int node)
{
    key_chain_t *c = &ix->chains[ix->nodes[node].hash & (ix->nchains - 1)];

    ix->nodes[node].next = c->first;
    c->first = node;
    ++c->count;
}

static void key_index_node(key_index_t *ix, uint32_t hash, int slot)
{
    key_node_t *nodes;
    key_chain_t *chains;
    uint32_t nchains;
    int n, size;

    if (ix->failed) {
        return;
    }
    if (ix->nused == ix->nnodes) {
        if (INT_MAX / 4 < ix->nnodes) {
            goto fail;
        }
        /* twice the nodes, and as many chains */
        size = (0 == ix->nnodes) ? 4 * KEY_INDEX_MIN : 2 * ix->nnodes;
        nchains = (uint32_t) size;
        nodes = (key_node_t *) realloc(ix->nodes, size * sizeof(key_node_t));
        if (NULL == nodes) {
            goto fail;
        }
        ix->nodes = nodes;
        chains = (key_chain_t *) malloc(nchains * sizeof(key_chain_t));
        if (NULL == chains) {
            goto fail;
        }
        free(ix->chains);
        ix->chains = chains;
        ix->nchains = nchains;
        for (n = 0; n < size; n++) {
            chains[n].first = -1;
            chains[n].count = 0;
        }
        for (n = 0; n < ix->nnodes; n++) {
            chain_add(ix, n);
        }
        ix->free_nodes = -1;
        for (n = size - 1; n >= ix->nnodes; n--) {
            nodes[n].slot = -1;
            nodes[n].next = ix->free_nodes;
            ix->free_nodes = n;
        }
        ix->nnodes = size;
    }
    n = ix->free_nodes;
    ix->free_nodes = ix->nodes[n].next;
    ix->nodes[n].hash = hash;
    ix->nodes[n].slot = slot;
    chain_add(ix, n);
    ++ix->nused;
    return;

fail:
    key_index_clear(ix);
    ix->failed = true;
}

static void key_index_unnode(key_index_t *ix, uint32_t hash, int slot)
{
    key_chain_t *c = &ix->chains[hash & (ix->nchains - 1)];
    int *link, n;

    for (link = &c->first; 0 <= *link; link = &ix->nodes[*link].next) {
        n = *link;
        if (hash == ix->nodes[n].hash && slot == ix->nodes[n].slot) {
            *link = ix->nodes[n].next;
            --c->count;
            ix->nodes[n].slot = -1;
            ix->nodes[n].next = ix->free_nodes;
            ix->free_nodes = n;
            --ix->nused;
            return;
        }
    }
}

/* add the value in this slot to the index, or take it out */
static void key_index_value(key_index_t *ix, pmix_proc_data_t *proc, const pmix_dstor_t *d,
                            int slot, bool add)
{
    void (*const fn)(key_index_t *, uint32_t, int) = add ? key_index_node : key_index_unnode;
    pmix_data_array_t *darray;
    pmix_qual_t *q;
    size_t n;

    if (UINT32_MAX == d->qualindex) {
        fn(ix, hash_plain(d->index), slot);
        return;
    }
    darray = (pmix_data_array_t *) pmix_pointer_array_get_item(proc->quals, (int) d->qualindex);
    if (NULL == darray) {
        return;
    }
    q = (pmix_qual_t *) darray->array;
    for (n = 0; n < darray->size && !ix->failed; n++) {
        fn(ix, hash_qualified(d->index, hash_qualifier(q[n].index, q[n].value)), slot);
    }
}

/* The index of this record if there is one to use. It is made here, once
 * the record has enough values. */
static key_index_t *key_index_get(pmix_proc_data_t *proc)
{
    key_index_t *ix;
    pmix_dstor_t *d;
    int n;

    if (KEY_INDEX_MIN > pmix_pointer_array_get_occupancy(proc->data)) {
        return NULL;
    }
    if (filling.active && pmix_obj_has_tma(&proc->super) && proc != filling.proc) {
        key_index_clear(&filling.index);
        filling.proc = proc;
    }
    ix = index_of(proc);
    if (NULL == ix || ix->failed) {
        return NULL;
    }
    if (0 == ix->nnodes) {
        for (n = 0; n < proc->data->size && !ix->failed; n++) {
            d = (pmix_dstor_t *) pmix_pointer_array_get_item(proc->data, n);
            if (NULL != d) {
                key_index_value(ix, proc, d, n, true);
            }
        }
    }
    return ix->failed ? NULL : ix;
}

/* a value was put in this slot, or is about to be taken out of it */
static void key_index_update(pmix_proc_data_t *proc, const pmix_dstor_t *d, int slot, bool add)
{
    key_index_t *ix = index_of(proc);

    if (NULL != ix && 0 != ix->nnodes) {
        key_index_value(ix, proc, d, slot, add);
    }
}

/* The qualifiers a value is looked for with */
typedef struct {
    uint32_t id;
    uint32_t hash;
    pmix_value_t *value;
} want_t;

#define WANT_LOCAL 8

typedef struct {
    want_t local[WANT_LOCAL];
    want_t *q;
    size_t n;
} wanted_t;

static void wanted_free(wanted_t *w)
{
    if (w->q != w->local) {
        free(w->q);
    }
}

/* Take the entries marked as qualifiers from an array. False if one has a
 * key that was never registered: nothing can be stored under it. Looked up
 * without registering it - see pmix_hash_fetch() */
static bool wanted_load(wanted_t *w, pmix_info_t *qualifiers, size_t nquals,
                        pmix_keyindex_t *keyindex)
{
    pmix_regattr_input_t *p;
    size_t m;

    w->q = w->local;
    w->n = 0;
    for (m = 0; NULL != qualifiers && m < nquals; m++) {
        if (PMIX_INFO_IS_QUALIFIER(&qualifiers[m])) {
            ++w->n;
        }
    }
    if (0 == w->n) {
        return true;
    }
    if (WANT_LOCAL < w->n) {
        w->q = (want_t *) malloc(w->n * sizeof(want_t));
        if (NULL == w->q) {
            return false;
        }
    }
    w->n = 0;
    for (m = 0; m < nquals; m++) {
        if (!PMIX_INFO_IS_QUALIFIER(&qualifiers[m])) {
            continue;
        }
        p = pmix_hash_find_key(UINT32_MAX, qualifiers[m].key, keyindex);
        if (NULL == p) {
            wanted_free(w);
            return false;
        }
        w->q[w->n].id = p->index;
        w->q[w->n].value = &qualifiers[m].value;
        w->q[w->n].hash = hash_qualifier(p->index, &qualifiers[m].value);
        ++w->n;
    }
    return true;
}

static int want_compare(const void *a, const void *b)
{
    const uint32_t x = ((const want_t *) a)->hash;
    const uint32_t y = ((const want_t *) b)->hash;

    return (x > y) - (x < y);
}

/* Are all the wanted qualifiers among those of a stored value? */
static bool wanted_held(const wanted_t *w, const pmix_data_array_t *darray)
{
    pmix_qual_t *held = (pmix_qual_t *) darray->array;
    want_t *sorted;
    size_t m, n, lo, hi;

    if (w->n * darray->size > 4096) {
        /* too many to compare each with each */
        sorted = (want_t *) malloc(darray->size * sizeof(want_t));
        if (NULL != sorted) {
            for (n = 0; n < darray->size; n++) {
                sorted[n].id = held[n].index;
                sorted[n].value = held[n].value;
                sorted[n].hash = hash_qualifier(held[n].index, held[n].value);
            }
            qsort(sorted, darray->size, sizeof(want_t), want_compare);
            for (m = 0; m < w->n; m++) {
                /* the first with this hash */
                lo = 0;
                hi = darray->size;
                while (lo < hi) {
                    n = lo + (hi - lo) / 2;
                    if (sorted[n].hash < w->q[m].hash) {
                        lo = n + 1;
                    } else {
                        hi = n;
                    }
                }
                while (lo < darray->size && sorted[lo].hash == w->q[m].hash &&
                       (sorted[lo].id != w->q[m].id ||
                        PMIX_EQUAL != PMIx_Value_compare(w->q[m].value, sorted[lo].value))) {
                    ++lo;
                }
                if (lo == darray->size || sorted[lo].hash != w->q[m].hash) {
                    break;
                }
            }
            free(sorted);
            return m == w->n;
        }
    }
    for (m = 0; m < w->n; m++) {
        for (n = 0; n < darray->size; n++) {
            if (held[n].index == w->q[m].id &&
                PMIX_EQUAL == PMIx_Value_compare(w->q[m].value, held[n].value)) {
                break;
            }
        }
        if (n == darray->size) {
            return false;
        }
    }
    return true;
}

/* The slots that can hold a value of this key with these qualifiers, to be
 * walked with slot_next() */
typedef struct {
    pmix_proc_data_t *proc;
    key_index_t *ix;
    uint32_t hash;
    int node; /* with an index */
    int slot, nseen, occupancy; /* without */
} slot_walk_t;

static void slot_first(slot_walk_t *w, pmix_proc_data_t *proc, uint32_t kid,
                       const wanted_t *want)
{
    key_chain_t *c, *best = NULL;
    uint32_t h;
    size_t n;

    memset(w, 0, sizeof(*w));
    w->proc = proc;
    w->ix = key_index_get(proc);
    if (NULL == w->ix) {
        /* Stop once every stored entry has been seen rather than at the
         * end of the allocation. The two are far apart: a proc_data's
         * array is created with 128 slots (see pdcon) and a proc
         * typically publishes a handful of keys. Holes are possible once
         * anything has been removed, so the bound counts entries seen
         * rather than indices visited. */
        w->occupancy = pmix_pointer_array_get_occupancy(proc->data);
        return;
    }
    for (n = 0; n < want->n; n++) {
        /* any of them leads there, so take the one with the least to
         * look at */
        h = hash_qualified(kid, want->q[n].hash);
        c = &w->ix->chains[h & (w->ix->nchains - 1)];
        if (NULL == best || c->count < best->count) {
            best = c;
            w->hash = h;
        }
    }
    if (NULL == best) {
        w->hash = hash_plain(kid);
        best = &w->ix->chains[w->hash & (w->ix->nchains - 1)];
    }
    w->node = best->first;
}

static pmix_dstor_t *slot_next(slot_walk_t *w, int *slot)
{
    pmix_dstor_t *d;

    if (NULL == w->ix) {
        while (w->slot < w->proc->data->size && w->nseen < w->occupancy) {
            *slot = w->slot++;
            d = (pmix_dstor_t *) pmix_pointer_array_get_item(w->proc->data, *slot);
            if (NULL != d) {
                ++w->nseen;
                return d;
            }
        }
        return NULL;
    }
    while (0 <= w->node) {
        key_node_t *node = &w->ix->nodes[w->node];
        w->node = node->next;
        if (node->hash == w->hash) {
            *slot = node->slot;
            return (pmix_dstor_t *) pmix_pointer_array_get_item(w->proc->data, *slot);
        }
    }
    return NULL;
}

static pmix_dstor_t *lookup_keyval(pmix_proc_data_t *proc, uint32_t kid,
                                   pmix_info_t *qualifiers, size_t nquals,
                                   pmix_keyindex_t *kidx);
static pmix_proc_data_t *lookup_proc(pmix_hash_table_t *jtable, uint32_t id, bool create);
static void erase_qualifiers(pmix_proc_data_t *proc,
                             uint32_t index);
static pmix_dstor_t *lookup_exact(pmix_proc_data_t *proc_data, uint32_t kid,
                                  pmix_info_t *qualifiers, size_t nquals,
                                  pmix_keyindex_t *keyindex, int *slot);
static void drop_entry(pmix_proc_data_t *proc_data, pmix_dstor_t *d, int slot,
                       pmix_tma_t *tma);


pmix_status_t pmix_hash_store(pmix_hash_table_t *table,
                              pmix_rank_t rank, pmix_kval_t *kin,
                              pmix_info_t *qualifiers, size_t nquals,
                              pmix_keyindex_t *kidx)
{
    pmix_proc_data_t *proc_data;
    uint32_t kid;
    pmix_dstor_t *hv;
    pmix_regattr_input_t *p;
    pmix_status_t rc;
    pmix_data_array_t *darray;
    pmix_qual_t *qarray;
    pmix_value_t *newval;
    size_t n, m = 0;
    int idx;
    pmix_tma_t *const tma = pmix_obj_get_tma(&table->super);
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);

    pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                        "%s HASH:STORE:QUAL table %s rank %s key %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        (NULL == table->ht_label) ? "UNKNOWN" : table->ht_label,
                        PMIX_RANK_PRINT(rank), (NULL == kin) ? "NULL KVAL" : kin->key);

    if (PMIX_UNLIKELY(NULL == kin)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* lookup the key's corresponding index - this should be
     * moved to the periphery of the PMIx library so we can
     * refer to the key numerically throughout the internals
     */
    p = pmix_hash_lookup_key(UINT32_MAX, kin->key, keyindex);
    if (PMIX_UNLIKELY(NULL == p)) {
        /* An unknown key is registered here, so for a key that is given
         * the only way to get nothing back is a failed allocation - and
         * through a segment's allocator that means the segment is full,
         * which its owner checks for. */
        pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                            "%s CANNOT REGISTER KEY: %s",
                            PMIX_NAME_PRINT(&pmix_globals.myid),
                            (NULL == kin->key) ? "NULL" : kin->key);
        return (NULL == kin->key) ? PMIX_ERR_BAD_PARAM : PMIX_ERR_NOMEM;
    }
    kid = p->index;

    /* lookup the proc data object for this proc - create
     * it if we don't already have it */
    if (PMIX_UNLIKELY(NULL == (proc_data = lookup_proc(table, rank, true)))) {
        key_drop_if_unused(kid, tma);
        return PMIX_ERR_NOMEM;
    }

    /* see if we already have this key-value: this key with these
     * qualifiers and no others, as any other is another value */
    hv = lookup_exact(proc_data, kid, qualifiers, nquals, keyindex, &idx);
    if (NULL != hv) {
        if (PMIX_UNLIKELY(9 < pmix_output_get_verbosity(pmix_gds_base_framework.framework_output))) {
            // Note that this doesn't have to use a TMA because it is just a
            // temporary value.
            char *tmp;
            tmp = PMIx_Value_string(hv->value);
            pmix_output(0, "%s PREEXISTING ENTRY FOR PROC %s KEY %s: %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIX_RANK_PRINT(rank), kin->key, tmp);
            free(tmp);
        }
        /* yes we do - so just replace the current value if it changed */
        if (NULL != hv->value) {
            if (PMIX_EQUAL == PMIx_Value_compare(hv->value, kin->value)) {
                pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                                    "EQUAL VALUE - IGNORING");
                return PMIX_SUCCESS;
            }
            if (PMIX_UNLIKELY(9 < pmix_output_get_verbosity(pmix_gds_base_framework.framework_output))) {
                // Note that this doesn't have to use a TMA because it is just a
                // temporary value.
                char *tmp;
                tmp = PMIx_Value_string(kin->value);
                pmix_output(0, "%s KEY %s VALUE UPDATING TO: %s",
                            PMIX_NAME_PRINT(&pmix_globals.myid), kin->key, tmp);
                free(tmp);
            }
        }
        /* Make the new copy before letting go of the old one. Releasing
         * first and then failing to copy leaves this entry in the table
         * under its key with no value behind it, and nothing downstream
         * is prepared for that: make_copy() hands the stored value
         * straight to PMIx_Value_xfer(), which reads src->type without
         * looking, so the next fetch of this key takes the process down.
         * Copying first costs one value's worth of storage for the
         * duration and leaves a failed update with the entry exactly as
         * it was.
         * TODO(skg) eventually, we want to eliminate this copy */
        rc = pmix_bfrops_base_tma_copy_value(&newval, kin->value, PMIX_VALUE, tma);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_TMA_ERROR_LOG(rc, tma);
            /* a failed copy still hands back the value it started */
            if (NULL != newval) {
                pmix_bfrops_base_tma_value_release(&newval, tma);
            }
            return rc;
        }
        if (NULL != hv->value) {
            pmix_bfrops_base_tma_value_release(&hv->value, tma);
        }
        hv->value = newval;
        return PMIX_SUCCESS;
    }

    /* we don't already have it, so create it */
    hv = dstor_new(kid, tma);
    if (PMIX_UNLIKELY(NULL == hv)) {
        key_drop_if_unused(kid, tma);
        return PMIX_ERR_NOMEM;
    }
    if (NULL != qualifiers) {
        /* count the number of actual qualifiers */
        for (n=0, m=0; n < nquals; n++) {
            if (PMIX_INFO_IS_QUALIFIER(&qualifiers[n])) {
                ++m;
            }
        }
        if (0 < m) {
            darray = (pmix_data_array_t*)pmix_tma_malloc(tma, sizeof(pmix_data_array_t));
            if (PMIX_UNLIKELY(NULL == darray)) {
                dstor_release(hv, tma);
                return PMIX_ERR_NOMEM;
            }
            /* zero-initialize so a partially-filled array can be safely
             * released by erase_qualifiers() on an error path below */
            darray->array = (pmix_qual_t*)pmix_tma_calloc(tma, m, sizeof(pmix_qual_t));
            if (PMIX_UNLIKELY(NULL == darray->array)) {
                pmix_tma_free(tma, darray);
                dstor_release(hv, tma);
                return PMIX_ERR_NOMEM;
            }
            /* A pmix_qual_t is not one of the PMIx data types, so there
             * is no honest value to put here - but the field must not be
             * left holding whatever the allocator handed back either,
             * because under the gds/shmem3 TMA that allocator is a
             * segment other processes map and read. */
            darray->type = PMIX_UNDEF;
            darray->size = m;
            idx = pmix_pointer_array_add(proc_data->quals, darray);
            if (PMIX_UNLIKELY(0 > idx)) {
                /* pmix_pointer_array_add answers a negative status when
                 * it cannot grow, and qualindex is unsigned: storing
                 * that would give this value an index the array can
                 * never be asked for, so it would be kept and never
                 * found again while the store reported success */
                pmix_tma_free(tma, darray->array);
                pmix_tma_free(tma, darray);
                dstor_release(hv, tma);
                return PMIX_ERR_OUT_OF_RESOURCE;
            }
            hv->qualindex = (uint32_t)idx;
            qarray = (pmix_qual_t*)darray->array;
            for (n=0, m=0; n < nquals; n++) {
                if (PMIX_INFO_IS_QUALIFIER(&qualifiers[n])) {
                    p = pmix_hash_lookup_key(UINT32_MAX, qualifiers[n].key, keyindex);
                    if (PMIX_UNLIKELY(NULL == p)) {
                        /* a failed allocation - see the key itself, above */
                        pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                                            "%s CANNOT REGISTER KEY: %s",
                                            PMIX_NAME_PRINT(&pmix_globals.myid),
                                            qualifiers[n].key);
                        erase_qualifiers(proc_data, hv->qualindex);
                        dstor_release(hv, tma);
                        return PMIX_ERR_NOMEM;
                    }
                    qarray[m].index = p->index;
                    key_hold(p->index, tma);
                    rc = pmix_bfrops_base_tma_copy_value(&qarray[m].value, &qualifiers[n].value, PMIX_VALUE, tma);
                    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                        PMIX_TMA_ERROR_LOG(rc, tma);
                        erase_qualifiers(proc_data, hv->qualindex);
                        dstor_release(hv, tma);
                        return rc;
                    }
                    ++m;
                }
            }
        }
    }

    /* TODO(skg) eventually, we want to eliminate this copy */
    rc = pmix_bfrops_base_tma_copy_value(&hv->value, kin->value, PMIX_VALUE, tma);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_TMA_ERROR_LOG(rc, tma);
        if (UINT32_MAX != hv->qualindex) {
            /* release the associated qualifiers */
            erase_qualifiers(proc_data, hv->qualindex);
        }
        dstor_release(hv, tma);
        return rc;
    }
    if (PMIX_UNLIKELY(9 < pmix_output_get_verbosity(pmix_gds_base_framework.framework_output))) {
        // Note that this doesn't have to use a TMA because it is just a
        // temporary value.
        char *v = PMIx_Value_string(kin->value);
        pmix_output(0, "%s ADDING KEY %s VALUE %s FOR RANK %s WITH %u QUALS TO TABLE %s",
                    PMIX_NAME_PRINT(&pmix_globals.myid),
                    kin->key, v,
                    PMIX_RANK_PRINT(rank), (unsigned)m,
                    (NULL == table->ht_label) ? "UNKNOWN" : table->ht_label);
        free(v);
    }
    idx = pmix_pointer_array_add(proc_data->data, hv);
    if (PMIX_UNLIKELY(0 > idx)) {
        /* not added, so nothing would ever find it - or free it */
        if (UINT32_MAX != hv->qualindex) {
            erase_qualifiers(proc_data, hv->qualindex);
        }
        dstor_release(hv, tma);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    key_index_update(proc_data, hv, idx, true);
    return PMIX_SUCCESS;
}

static pmix_status_t make_copy(pmix_regattr_input_t *p,
                               pmix_dstor_t *hv,
                               pmix_list_t *kvals,
                               pmix_proc_data_t *proc_data,
                               pmix_keyindex_t *const keyindex)
{
    pmix_kval_t *kv;
    pmix_data_array_t *darray;
    pmix_qual_t *quals;
    pmix_info_t *iptr;
    pmix_status_t rc;
    size_t nq, m;

    if (UINT32_MAX != hv->qualindex) {
        /* this is a qualified value - need to return it as such */
        PMIX_KVAL_NEW(kv, PMIX_QUALIFIED_VALUE);
        if (NULL == kv) {
            return PMIX_ERR_NOMEM;
        }
        darray = (pmix_data_array_t*)pmix_pointer_array_get_item(proc_data->quals, hv->qualindex);
        if (NULL == darray) {
            PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
            PMIX_RELEASE(kv);
            return PMIX_ERR_NOT_FOUND;
        }
        quals = (pmix_qual_t*)darray->array;
        nq = darray->size;
        /* PMIx_Data_array_create is two allocations and reports only the
         * first: it answers with a descriptor whose "array" is NULL when
         * the element block could not be had */
        PMIX_DATA_ARRAY_CREATE(darray, nq+1, PMIX_INFO);
        if (NULL == darray || NULL == darray->array) {
            PMIX_RELEASE(kv);
            if (NULL != darray) {
                PMIX_DATA_ARRAY_FREE(darray);
            }
            return PMIX_ERR_NOMEM;
        }
        iptr = (pmix_info_t*)darray->array;
        /* the first location is the actual value. Report a transfer that
         * fails rather than discarding it: the xfer sets the
         * destination's type before it can fail, so a value that would
         * not copy leaves an element naming a type with nothing behind
         * it - and this array is what a PMIx_Get of a qualified value
         * hands back to the application */
        PMIX_LOAD_KEY(iptr[0].key, p->string);
        rc = PMIx_Value_xfer(&iptr[0].value, hv->value);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(kv);
            PMIX_DATA_ARRAY_FREE(darray);
            return rc;
        }
        /* now add the qualifiers */
        for (m=0; m < nq; m++) {
            p = pmix_hash_lookup_key(quals[m].index, NULL, keyindex);
            if (NULL == p) {
                /* should never happen */
                PMIX_RELEASE(kv);
                PMIX_DATA_ARRAY_FREE(darray);
                return PMIX_ERR_BAD_PARAM;
            }
            PMIX_LOAD_KEY(iptr[m+1].key, p->string);
            rc = PMIx_Value_xfer(&iptr[m+1].value, quals[m].value);
            if (PMIX_SUCCESS != rc) {
                PMIX_RELEASE(kv);
                PMIX_DATA_ARRAY_FREE(darray);
                return rc;
            }
            PMIX_INFO_SET_QUALIFIER(&iptr[m+1]);
        }
        kv->value->type = PMIX_DATA_ARRAY;
        kv->value->data.darray = darray;
        pmix_list_append(kvals, &kv->super);
    } else {
        PMIX_KVAL_NEW(kv, p->string);
        if (NULL == kv) {
            return PMIX_ERR_NOMEM;
        }
        rc = PMIx_Value_xfer(kv->value, hv->value);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(kv);
            return rc;
        }
        pmix_list_append(kvals, &kv->super);
    }
    return PMIX_SUCCESS;
}

// TODO(skg) We may have to provide a different fetch entry point with different
// semantics for gds shmem to further reduce memory usage. For now this seems to
/* Give back everything appended at or after "mark".
 *
 * A fetch either contributes its entries or contributes none. The
 * caller's list is shared across a whole walk - gds/shmem3 fetches each
 * segment of a chain onto the same list - so a fetch that gives up part
 * way must take back what it put there, and only what it put there.
 *
 * Leaving them is not a leak; the list is destructed either way. It is
 * worse than a leak. The caller filters what a fetch returns - dropping
 * keys a tombstone says are deleted, and keys a newer segment already
 * answered - and it runs those filters only when the fetch reports
 * success. Entries left behind by a failure therefore skip both: a
 * deleted key comes back, and a superseded value comes back beside the
 * one that replaced it. The second is the worse of the two, because
 * process_values() decides between "the value" and "an aggregate of
 * everything" by counting the list - so a scalar get returns a data
 * array instead.
 */
static void give_back(pmix_list_t *kvals, size_t mark)
{
    pmix_kval_t *kv;

    while (pmix_list_get_size(kvals) > mark) {
        kv = (pmix_kval_t *) pmix_list_remove_last(kvals);
        if (NULL == kv) {
            break;
        }
        PMIX_RELEASE(kv);
    }
}

// work for our current use case.
pmix_status_t pmix_hash_fetch(pmix_hash_table_t *table,
                              pmix_rank_t rank,
                              const char *key,
                              pmix_info_t *qualifiers, size_t nquals,
                              pmix_list_t *kvals,
                              pmix_keyindex_t *kidx)
{
    pmix_status_t rc;
    pmix_proc_data_t *proc_data;
    pmix_dstor_t *hv;
    uint32_t id, kid=UINT32_MAX;
    char *node;
    /* Only ever set on the "NULL != key" path below, and only ever read
     * on that same path - but the two are separated by the search loop,
     * so the compiler cannot see the correlation and reports it as
     * possibly-uninitialized. It is a false positive, and it is also
     * fatal: PMIx builds -Werror under --enable-devel-check, and GCC
     * raises it at -O1, which is what a sanitizer build uses. So the
     * tree could not be built with -fsanitize=address at all.
     *
     * Initializing it is the honest fix rather than a pragma. It costs
     * a store the optimizer removes, and if the correlation is ever
     * broken by a later edit the result is a deterministic NULL
     * dereference in make_copy() rather than a wild pointer. */
    pmix_regattr_input_t *p = NULL;
    int n;
    bool fullsearch = false;
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);

    pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                        "%s HASH:FETCH table %s id %s key %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        (NULL == table->ht_label) ? "UNKNOWN" : table->ht_label,
                        PMIX_RANK_PRINT(rank), (NULL == key) ? "NULL" : key);

    /* - PMIX_RANK_UNDEF should return following statuses
     *     PMIX_ERR_NOT_FOUND | PMIX_SUCCESS
     * - specified rank can return following statuses
     *     PMIX_ERR_NOT_FOUND | PMIX_ERR_NOT_FOUND | PMIX_SUCCESS
     * special logic is basing on these statuses on a client and a server */
    if (PMIX_RANK_UNDEF == rank) {
        rc = pmix_hash_table_get_first_key_uint32(table, &id, (void **) &proc_data,
                                                  (void **) &node);
        if (PMIX_SUCCESS != rc) {
            pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                                "HASH:FETCH[%s:%d] proc data for rank %s not found",
                                __func__, __LINE__, PMIX_RANK_PRINT(rank));
            return PMIX_ERR_NOT_FOUND;
        }
        fullsearch = true;
    } else {
        id = rank;
    }

    if (NULL != key) {
        /* lookup the key's corresponding index - this should be
         * moved to the periphery of the PMIx library so we can
         * refer to the key numerically throughout the internals.
         *
         * Note that we deliberately do NOT register the key if it is
         * missing. A key nobody ever stored cannot be in this table, so
         * "not found" is the right answer - and registering it here
         * would grow the keyindex on every failed fetch. It would also
         * be fatal for a keyindex that lives in a shared-memory segment
         * the caller has mapped read-only. */
        p = pmix_hash_find_key(UINT32_MAX, key, keyindex);
        if (NULL == p) {
            /* this key has never been stored anywhere */
            return PMIX_ERR_NOT_FOUND;
        }
        kid = p->index;
    }

    rc = PMIX_SUCCESS;
    while (PMIX_SUCCESS == rc) {
        proc_data = lookup_proc(table, id, false);
        if (NULL == proc_data) {
            pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                        "HASH:FETCH[%s:%d] proc data for rank %s not found - key %s",
                        __func__, __LINE__,
                        PMIX_RANK_PRINT(rank), key);
            return PMIX_ERR_NOT_FOUND;
        }

        /* if the key is NULL, then the user wants -all- data
         * put by the specified rank */
        if (NULL == key) {
            /* what this fetch adds, so it can take it back if it cannot
             * finish - see give_back() */
            const size_t mark = pmix_list_get_size(kvals);
            /* copy the data */
            for (n=0; n < proc_data->data->size; n++) {
                hv = (pmix_dstor_t*)pmix_pointer_array_get_item(proc_data->data, n);
                if (NULL != hv) {
                    p = pmix_hash_lookup_key(hv->index, NULL, keyindex);
                    if (NULL == p) {
                        /* an id this build cannot translate - a peer
                         * with attributes we do not have. Contribute
                         * nothing rather than a prefix of what this
                         * table holds. */
                        give_back(kvals, mark);
                        return PMIX_ERR_NOT_FOUND;
                    }
                    pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                                        "%s FETCH NULL LOOKING AT %s",
                                        PMIX_NAME_PRINT(&pmix_globals.myid), p->name);
                    /* if the rank is UNDEF, we ignore reserved keys */
                    if (PMIX_RANK_UNDEF == rank &&
                        PMIX_CHECK_RESERVED_KEY(p->string)) {
                        continue;
                    }
                    if (9 < pmix_output_get_verbosity(pmix_gds_base_framework.framework_output)) {
                        char *_tmp = PMIx_Value_string(hv->value);
                        pmix_output(0, "%s INCLUDE %s VALUE %s FROM TABLE %s FOR RANK %s",
                                        PMIX_NAME_PRINT(&pmix_globals.myid), p->name,
                                        _tmp, (NULL == table->ht_label) ? "UNKNOWN" : table->ht_label,
                                        PMIX_RANK_PRINT(rank));
                        free(_tmp);
                    }
                    rc = make_copy(p, hv, kvals, proc_data, keyindex);
                    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                        give_back(kvals, mark);
                        return rc;
                    }
                }
            }
            return PMIX_SUCCESS;
        } else {
            /* find the value from within this data object */
            hv = lookup_keyval(proc_data, kid, qualifiers, nquals, keyindex);
            if (NULL != hv) {
                rc = make_copy(p, hv, kvals, proc_data, keyindex);
                break;
            } else if (!fullsearch) {
                pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                                    "HASH:FETCH data for key %s not found", key);
                return PMIX_ERR_NOT_FOUND;
            }
        }

        rc = pmix_hash_table_get_next_key_uint32(table, &id, (void **) &proc_data, node,
                                                 (void **) &node);
        if (PMIX_SUCCESS != rc) {
            pmix_output_verbose(10, pmix_gds_base_framework.framework_output,
                                "%s:%d HASH:FETCH data for key %s not found",
                                __func__, __LINE__, key);
            return PMIX_ERR_NOT_FOUND;
        }
    }

    return rc;
}

/* Every value "rank" holds of "key": the plain one and each qualified
 * one. One pass over what the rank holds, comparing key ids, and only
 * the matches are copied. */
static pmix_status_t every_value(pmix_hash_table_t *table, pmix_rank_t rank,
                                 const char *key, pmix_list_t *kvals,
                                 pmix_keyindex_t *kidx, bool *held)
{
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);
    pmix_regattr_input_t *p;
    pmix_proc_data_t *proc_data;
    pmix_dstor_t *hv;
    pmix_status_t rc;
    const size_t mark = (NULL == kvals) ? 0 : pmix_list_get_size(kvals);
    bool any = false;

    /* a table id: a real rank, or PMIX_RANK_WILDCARD for job-level
     * data; PMIX_RANK_UNDEF is a search, which this is not */
    if (NULL == table || NULL == key || PMIX_RANK_UNDEF == rank) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* never registers: see pmix_hash_fetch() */
    p = pmix_hash_find_key(UINT32_MAX, key, keyindex);
    if (NULL == p) {
        return PMIX_ERR_NOT_FOUND;
    }
    proc_data = lookup_proc(table, rank, false);
    if (NULL == proc_data) {
        return PMIX_ERR_NOT_FOUND;
    }
    for (int n = 0; n < proc_data->data->size; n++) {
        hv = (pmix_dstor_t *) pmix_pointer_array_get_item(proc_data->data, n);
        if (NULL == hv || hv->index != p->index) {
            continue;
        }
        any = true;
        if (NULL == kvals) {
            break;
        }
        rc = make_copy(p, hv, kvals, proc_data, keyindex);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            give_back(kvals, mark);
            return rc;
        }
    }
    if (NULL != held) {
        *held = any;
    }
    return any ? PMIX_SUCCESS : PMIX_ERR_NOT_FOUND;
}

pmix_status_t pmix_hash_fetch_every(pmix_hash_table_t *table, pmix_rank_t rank,
                                    const char *key, pmix_list_t *kvals,
                                    pmix_keyindex_t *kidx)
{
    if (NULL == kvals) {
        return PMIX_ERR_BAD_PARAM;
    }
    return every_value(table, rank, key, kvals, kidx, NULL);
}

bool pmix_hash_holds(pmix_hash_table_t *table, pmix_rank_t rank, const char *key,
                     pmix_keyindex_t *kidx)
{
    bool held = false;

    (void) every_value(table, rank, key, NULL, kidx, &held);
    return held;
}

pmix_status_t pmix_hash_fetch_lowest_rank(pmix_hash_table_t *table,
                                          pmix_rank_t maxrank,
                                          const char *key,
                                          pmix_info_t *qualifiers, size_t nquals,
                                          pmix_list_t *kvals,
                                          pmix_keyindex_t *kidx)
{
    return pmix_hash_fetch_lowest_rank_if(table, maxrank, key, qualifiers, nquals,
                                          kvals, kidx, NULL, NULL, NULL);
}

pmix_status_t pmix_hash_fetch_lowest_rank_if(pmix_hash_table_t *table,
                                             pmix_rank_t maxrank,
                                             const char *key,
                                             pmix_info_t *qualifiers, size_t nquals,
                                             pmix_list_t *kvals,
                                             pmix_keyindex_t *kidx,
                                             pmix_hash_rank_filter_fn_t keep,
                                             void *ctx,
                                             pmix_rank_t *answered)
{
    pmix_proc_data_t *proc_data;
    pmix_regattr_input_t *p;
    uint32_t id, kid, best = 0;
    bool found = false;
    char *node;
    pmix_status_t rc;
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);

    /* "all data for a rank" has no lowest-rank answer to give, and the
     * caller wants every rank's contribution rather than one of them */
    if (PMIX_UNLIKELY(NULL == key)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* a key nobody ever stored cannot be in this table. Look without
     * registering, for the reasons given in pmix_hash_fetch. */
    p = pmix_hash_find_key(UINT32_MAX, key, keyindex);
    if (NULL == p) {
        return PMIX_ERR_NOT_FOUND;
    }
    kid = p->index;

    /* Walk the entries that are actually present rather than probing
     * every rank the job could have. The two differ by a lot: a client
     * that has not fenced has an empty "local" and "remote" table, and
     * asking each of them for nprocs ranks it does not hold is where a
     * PMIx_Get(NULL, key) at scale spends its time.
     *
     * Entries are visited in bucket order, so the whole table has to be
     * seen before the lowest-ranked match is known. That is the ordering
     * the ascending per-rank loop this replaces produced, and callers
     * depend on it - two ranks can hold the same key. */
    rc = pmix_hash_table_get_first_key_uint32(table, &id, (void **) &proc_data,
                                              (void **) &node);
    while (PMIX_SUCCESS == rc) {
        /* Bound the search to the job's real ranks. This is what keeps
         * the PMIX_RANK_WILDCARD and PMIX_RANK_UNDEF pseudo-rank entries
         * - and the job-level data they carry - out of a per-rank
         * search. A job whose size is not known yet has nothing to
         * match, which is also what the loop this replaces did. */
        /* the key first: the filter can cost a lookup of its own, and
         * most entries will not hold the key */
        if (id < maxrank && (!found || id < best) && NULL != proc_data &&
            NULL != lookup_keyval(proc_data, kid, qualifiers, nquals, keyindex) &&
            (NULL == keep || keep((pmix_rank_t) id, ctx))) {
            best = id;
            found = true;
        }
        rc = pmix_hash_table_get_next_key_uint32(table, &id, (void **) &proc_data, node,
                                                 (void **) &node);
    }

    if (!found) {
        return PMIX_ERR_NOT_FOUND;
    }

    if (NULL != answered) {
        *answered = (pmix_rank_t) best;
    }
    /* Build the answer through the ordinary path so the copy and
     * qualified-value handling live in exactly one place. */
    return pmix_hash_fetch(table, (pmix_rank_t) best, key, qualifiers, nquals, kvals, kidx);
}

pmix_rank_t pmix_hash_rank_bound(pmix_hash_table_t *table)
{
    pmix_rank_t bound = 0;
    uint32_t id;
    void *proc_data, *node;
    int rc;

    rc = pmix_hash_table_get_first_key_uint32(table, &id, &proc_data, &node);
    while (PMIX_SUCCESS == rc) {
        if (PMIX_RANK_IS_VALID(id) && bound <= id) {
            bound = id + 1;
        }
        rc = pmix_hash_table_get_next_key_uint32(table, &id, &proc_data, node, &node);
    }
    return bound;
}

static int rank_compare(const void *a, const void *b)
{
    const pmix_rank_t x = *(const pmix_rank_t *) a;
    const pmix_rank_t y = *(const pmix_rank_t *) b;

    return (x > y) - (x < y);
}

pmix_status_t pmix_hash_stored_ranks(pmix_hash_table_t **tables, size_t ntables,
                                     pmix_rank_t **ranks, size_t *nranks)
{
    pmix_rank_t *r;
    size_t total = 0, n = 0, m, t;
    uint32_t id;
    void *proc_data, *node;
    int rc;

    *ranks = NULL;
    *nranks = 0;
    for (t = 0; t < ntables; t++) {
        if (NULL != tables[t]) {
            total += pmix_hash_table_get_size(tables[t]);
        }
    }
    if (0 == total) {
        return PMIX_SUCCESS;
    }
    r = (pmix_rank_t *) malloc(total * sizeof(pmix_rank_t));
    if (NULL == r) {
        return PMIX_ERR_NOMEM;
    }
    for (t = 0; t < ntables; t++) {
        if (NULL == tables[t]) {
            continue;
        }
        rc = pmix_hash_table_get_first_key_uint32(tables[t], &id, &proc_data, &node);
        while (PMIX_SUCCESS == rc && n < total) {
            if (PMIX_RANK_IS_VALID(id)) {
                r[n++] = (pmix_rank_t) id;
            }
            rc = pmix_hash_table_get_next_key_uint32(tables[t], &id, &proc_data, node, &node);
        }
    }
    if (0 == n) {
        free(r);
        return PMIX_SUCCESS;
    }
    qsort(r, n, sizeof(pmix_rank_t), rank_compare);
    for (m = 0, t = 0; t < n; t++) {
        if (0 == m || r[m - 1] != r[t]) {
            r[m++] = r[t];
        }
    }
    *ranks = r;
    *nranks = m;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_hash_remove_data(pmix_hash_table_t *table,
                                    pmix_rank_t rank, const char *key,
                                    pmix_keyindex_t *kidx)
{
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_proc_data_t *proc_data;
    pmix_dstor_t *d;
    uint32_t id, kid=UINT32_MAX;
    int n;
    char *node;
    pmix_regattr_input_t *p;
    pmix_tma_t *const tma = pmix_obj_get_tma(&table->super);
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);

    if (NULL != key) {
        /* removing a key we never registered is a no-op, so look
         * without registering - see the note in pmix_hash_fetch */
        p = pmix_hash_find_key(UINT32_MAX, key, keyindex);
        if (PMIX_UNLIKELY(NULL == p)) {
            /* this key has never been stored anywhere */
            return PMIX_ERR_NOT_FOUND;
        }
        kid = p->index;
    }

    /* if the rank is wildcard, we want to apply this to
     * all rank entries */
    if (PMIX_RANK_WILDCARD == rank) {
        rc = pmix_hash_table_get_first_key_uint32(table, &id, (void **) &proc_data,
                                                  (void **) &node);
        while (PMIX_SUCCESS == rc) {
            if (NULL != proc_data) {
                if (NULL == key) {
                    PMIX_RELEASE(proc_data);
                } else {
                    d = lookup_exact(proc_data, kid, NULL, 0, keyindex, &n);
                    if (NULL != d) {
                        drop_entry(proc_data, d, n, tma);
                    }
                }
            }
            rc = pmix_hash_table_get_next_key_uint32(table, &id, (void **) &proc_data, node,
                                                     (void **) &node);
        }
        if (NULL == key) {
            /* Every proc_data above has been released, but the table is
             * still holding a pointer to each of them. The per-rank path
             * below removes its entry before releasing it, and this one
             * has to do the same or it leaves the table full of freed
             * objects - a lookup then hands one back and the caller uses
             * it. It cannot be done inside the loop without invalidating
             * the iteration, so it is done in one sweep here. */
            pmix_hash_table_remove_all(table);
        }
        return PMIX_SUCCESS;
    }

    /* lookup the specified proc */
    if (NULL == (proc_data = lookup_proc(table, rank, false))) {
        /* no data for this proc */
        return PMIX_SUCCESS;
    }

    /* if key is NULL, remove all data for this proc */
    if (NULL == key) {
        for (n=0; n < proc_data->data->size; n++) {
            d = (pmix_dstor_t*)pmix_pointer_array_get_item(proc_data->data, n);
            if (NULL != d) {
                drop_entry(proc_data, d, n, tma);
            }
        }
        /* remove the proc_data object itself from the jtable */
        pmix_hash_table_remove_value_uint32(table, rank);
        /* cleanup */
        PMIX_RELEASE(proc_data);
        return PMIX_SUCCESS;
    }

    /* remove this item - the unqualified one. A value stored under the
     * same key with qualifiers is a different value, which a fetch of the
     * key without qualifiers never returns; taking the first entry with
     * the key, whichever it was, could remove one of those and leave the
     * value the caller named in place. */
    d = lookup_exact(proc_data, kid, NULL, 0, keyindex, &n);
    if (NULL != d) {
        drop_entry(proc_data, d, n, tma);
    }

    return PMIX_SUCCESS;
}

/* The value stored under this key and with these qualifiers - exactly
 * these, or these and perhaps more. If there are several, the one in the
 * lowest slot. */
static pmix_dstor_t *find_value(pmix_proc_data_t *proc_data, uint32_t kid,
                                pmix_info_t *qualifiers, size_t nquals,
                                pmix_keyindex_t *keyindex, bool exact, int *slot)
{
    pmix_dstor_t *d, *found = NULL;
    pmix_data_array_t *darray;
    slot_walk_t walk;
    wanted_t want;
    int n;

    if (!wanted_load(&want, qualifiers, nquals, keyindex)) {
        return NULL;
    }
    slot_first(&walk, proc_data, kid, &want);
    while (NULL != (d = slot_next(&walk, &n))) {
        if (kid != d->index || (NULL != found && *slot < n)) {
            continue;
        }
        if (0 == want.n) {
            if (UINT32_MAX != d->qualindex) {
                continue;
            }
        } else {
            if (UINT32_MAX == d->qualindex) {
                continue;
            }
            darray = (pmix_data_array_t *) pmix_pointer_array_get_item(proc_data->quals,
                                                                       (int) d->qualindex);
            if (NULL == darray || (exact && darray->size != want.n) ||
                !wanted_held(&want, darray)) {
                continue;
            }
        }
        found = d;
        *slot = n;
        if (NULL == walk.ix || 0 == want.n) {
            /* the lowest, or the only one there can be */
            break;
        }
    }
    wanted_free(&want);
    return found;
}

/* The entry stored under exactly this key and these qualifiers - the
 * same number of them, each equal. If there is none, lookup_keyval() takes
 * an entry whose qualifiers include the ones asked for, which is right for
 * a read and wrong for storing, removing or moving one value: K{a} would
 * act on K{a,b}. Only entries marked as qualifiers count. Sets *slot to its
 * index. */
static pmix_dstor_t *lookup_exact(pmix_proc_data_t *proc_data, uint32_t kid,
                                  pmix_info_t *qualifiers, size_t nquals,
                                  pmix_keyindex_t *keyindex, int *slot)
{
    return find_value(proc_data, kid, qualifiers, nquals, keyindex, true, slot);
}

static void drop_entry(pmix_proc_data_t *proc_data, pmix_dstor_t *d, int slot,
                       pmix_tma_t *tma)
{
    key_index_update(proc_data, d, slot, false);
    if (NULL != d->value) {
        pmix_bfrops_base_tma_value_release(&d->value, tma);
    }
    if (UINT32_MAX != d->qualindex) {
        erase_qualifiers(proc_data, d->qualindex);
    }
    key_drop(d->index, tma);
    pmix_tma_free(tma, d);
    pmix_pointer_array_set_item(proc_data->data, slot, NULL);
}

pmix_status_t pmix_hash_remove_value(pmix_hash_table_t *table,
                                     pmix_rank_t rank, const char *key,
                                     pmix_info_t *qualifiers, size_t nquals,
                                     pmix_keyindex_t *kidx)
{
    pmix_proc_data_t *proc_data;
    pmix_dstor_t *d;
    pmix_regattr_input_t *p;
    pmix_tma_t *const tma = pmix_obj_get_tma(&table->super);
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);
    int slot;

    if (NULL == key) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* a key never registered was never stored - see pmix_hash_fetch */
    p = pmix_hash_find_key(UINT32_MAX, key, keyindex);
    if (NULL == p) {
        return PMIX_SUCCESS;
    }
    proc_data = lookup_proc(table, rank, false);
    if (NULL == proc_data) {
        return PMIX_SUCCESS;
    }
    d = lookup_exact(proc_data, p->index, qualifiers, nquals, keyindex, &slot);
    if (NULL != d) {
        drop_entry(proc_data, d, slot, tma);
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_hash_move_value(pmix_hash_table_t *from, pmix_hash_table_t *to,
                                   pmix_rank_t rank, const char *key,
                                   pmix_info_t *qualifiers, size_t nquals,
                                   pmix_keyindex_t *kidx)
{
    pmix_proc_data_t *proc_data;
    pmix_dstor_t *d;
    pmix_regattr_input_t *p;
    pmix_kval_t kv;
    pmix_status_t rc;
    pmix_tma_t *const tma = pmix_obj_get_tma(&from->super);
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);
    int slot;

    if (NULL == key) {
        return PMIX_ERR_BAD_PARAM;
    }
    p = pmix_hash_find_key(UINT32_MAX, key, keyindex);
    if (NULL == p) {
        return PMIX_SUCCESS;
    }
    proc_data = lookup_proc(from, rank, false);
    if (NULL == proc_data) {
        return PMIX_SUCCESS;
    }
    d = lookup_exact(proc_data, p->index, qualifiers, nquals, keyindex, &slot);
    if (NULL == d) {
        return PMIX_SUCCESS;
    }
    /* store first, so a failure leaves the value where it was */
    PMIX_CONSTRUCT(&kv, pmix_kval_t);
    kv.key = (char *) key;
    kv.value = d->value;
    rc = pmix_hash_store(to, rank, &kv, qualifiers, nquals, kidx);
    kv.key = NULL;
    kv.value = NULL;
    PMIX_DESTRUCT(&kv);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    drop_entry(proc_data, d, slot, tma);
    return PMIX_SUCCESS;
}

/**
 * Find data for a given key in a given pmix_list_t.
 */
static pmix_dstor_t *lookup_keyval(pmix_proc_data_t *proc_data, uint32_t kid,
                                   pmix_info_t *qualifiers, size_t nquals,
                                   pmix_keyindex_t *kidx)
{
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);
    pmix_dstor_t *d;
    int slot;

    /* the one with just these qualifiers, if there is one */
    d = find_value(proc_data, kid, qualifiers, nquals, keyindex, true, &slot);
    if (NULL == d && 0 < nquals) {
        d = find_value(proc_data, kid, qualifiers, nquals, keyindex, false, &slot);
    }
    return d;
}

/**
 * Find proc_data_t container associated with given
 * pmix_identifier_t.
 */
static pmix_proc_data_t *lookup_proc(pmix_hash_table_t *jtable, uint32_t id, bool create)
{
    pmix_proc_data_t *proc_data = NULL;

    pmix_hash_table_get_value_uint32(jtable, id, (void **) &proc_data);
    if (NULL == proc_data && create) {
        /* The proc clearly exists, so create a data structure for it */
        if (pmix_obj_has_tma(&jtable->super)) {
            proc_data = PMIX_NEW(pmix_proc_data_t, pmix_obj_get_tma(&jtable->super));
        } else {
            proc_data = (pmix_proc_data_t *) PMIX_NEW(pmix_proc_indexed_t);
        }
        if (PMIX_UNLIKELY(NULL == proc_data)) {
            return NULL;
        }
        /* The constructor cannot report that its arrays were not
         * allocated, and a record the table did not take would hold
         * values nothing can find - so check both here. */
        if (PMIX_UNLIKELY(NULL == proc_data->data || NULL == proc_data->data->addr ||
                          NULL == proc_data->quals || NULL == proc_data->quals->addr ||
                          PMIX_SUCCESS != pmix_hash_table_set_value_uint32(jtable, id,
                                                                           proc_data))) {
            PMIX_RELEASE(proc_data);
            return NULL;
        }
    }

    return proc_data;
}

/* Add an entry to the string -> entry side of the index. The entry is
 * borrowed; keyindex->table owns it. */
static void add_to_lookup(pmix_keyindex_t *keyindex,
                          pmix_regattr_input_t *ptr)
{
    if (NULL == keyindex->lookup || NULL == ptr->string) {
        return;
    }
    pmix_hash_table_set_value_ptr(keyindex->lookup, ptr->string,
                                  strlen(ptr->string), ptr);
}

void pmix_hash_keyindex_rebuild(pmix_keyindex_t *kidx)
{
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);
    pmix_regattr_input_t *ptr;
    int id;

    if (NULL == keyindex->lookup || NULL == keyindex->table) {
        return;
    }
    pmix_hash_table_remove_all(keyindex->lookup);
    for (id = 0; id < keyindex->table->size; id++) {
        ptr = pmix_pointer_array_get_item(keyindex->table, id);
        if (NULL != ptr) {
            add_to_lookup(keyindex, ptr);
        }
    }
}

void pmix_hash_register_key(uint32_t inid,
                            pmix_regattr_input_t *ptr,
                            pmix_keyindex_t *kidx)
{
    pmix_regattr_input_t *p = NULL;
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);

    /* constructed but never sized - there is nowhere to put this. See
     * keyindex_construct() and pmix_keyindex_init(). */
    if (NULL == keyindex->table) {
        return;
    }
    if (UINT32_MAX == inid) {
        uint32_t id = UINT32_MAX;

        /* a number a released key gave back, if there is one - only the
         * global index releases keys; see key_retire() */
        if (&pmix_globals.keyindex == keyindex) {
            id = key_reuse_id();
        }
        if (UINT32_MAX == id) {
            id = keyindex->next_id;
            keyindex->next_id += 1;
        }
        /* store the pointer in the array */
        pmix_pointer_array_set_item(keyindex->table, (int) id, ptr);
        ptr->index = id;
        add_to_lookup(keyindex, ptr);
        return;
    }

    /* check to see if this key was already registered */
    p = pmix_pointer_array_get_item(keyindex->table, inid);
    if (NULL != p) {
        /* already have this one */
        return;
    }
    /* store the pointer in the table */
    pmix_pointer_array_set_item(keyindex->table, inid, ptr);
    add_to_lookup(keyindex, ptr);
}

// skg: Note that one may have to add a TMA wrapper for this call if changes are
// made to how pmix_hash operates. Something for developers to keep in mind.
/* Is this a key index other than the process-global one? Only
 * gds/shmem3 has any - one per shared segment - and they behave
 * differently for reserved keys; see resolve_reserved() below. */
static inline bool is_private_keyindex(pmix_keyindex_t *kidx)
{
    return (NULL != kidx && &pmix_globals.keyindex != kidx);
}

/* Resolve a reserved attribute against the process-global index.
 *
 * A key index that lives in a shared-memory segment does not carry the
 * reserved attributes, and must not: their ids come from the dictionary
 * and are identical in every process by construction (see
 * contrib/dictionary_ids.txt), so numbering them again per segment would
 * be several hundred entries of pure duplication - and every one of them
 * allocated out of the segment, on the server, for every generation.
 *
 * So a private index holds only the keys whose ids genuinely cannot be
 * agreed in advance: the non-reserved ones, minted per process in order
 * of first encounter. The two are told apart by the id itself, which is
 * below the boundary for exactly the reserved half - the boundary THAT
 * INDEX was numbered against, which it carries, because the process
 * reading a segment need not be the release that wrote it.
 *
 * Returns the global entry for a reserved key, or NULL to say "not
 * reserved - use the private index". */
static pmix_regattr_input_t *resolve_reserved(uint32_t inid, const char *key,
                                             uint32_t boundary)
{
    pmix_regattr_input_t *ptr;

    /* Read the IMMUTABLE view, never pmix_globals.keyindex.
     *
     * This runs on whatever thread called PMIx_Get - a gds module that
     * reports is_tsafe answers a keyed get inline - while the progress
     * thread is free to register a non-reserved key into the mutable
     * index, which reallocs its pointer array and regrows its lookup
     * table, freeing the old storage of each. Reading either from here
     * is a use-after-free waiting for the two to coincide. The reserved
     * entries are complete before the progress thread starts and never
     * change afterwards, so the snapshot taken there answers this
     * without synchronization. */
    if (UINT32_MAX != inid) {
        /* an id below the boundary is reserved by definition */
        /* THE WRITER'S boundary, carried on the index, not this
         * build's - see the note on pmix_keyindex_t.boundary. An older
         * peer numbered its private keys from a lower one, and reading
         * them against ours reports them as whatever attribute we have
         * at that id. */
        if (boundary <= inid) {
            return NULL;
        }
        if (NULL == pmix_globals.dict_by_id) {
            return NULL;
        }
        return pmix_pointer_array_get_item(pmix_globals.dict_by_id, (int) inid);
    }

    if (NULL == key || 0 == strlen(key) || NULL == pmix_globals.dict_by_name) {
        return NULL;
    }
    ptr = NULL;
    if (PMIX_SUCCESS != pmix_hash_table_get_value_ptr(pmix_globals.dict_by_name,
                                                      key, strlen(key),
                                                      (void **) &ptr)) {
        return NULL;
    }
    /* The global index also holds this process's *own* non-reserved
     * keys, numbered from the boundary up. Those say nothing about how
     * another process numbered the same key, so they are not an answer
     * here. */
    if (NULL != ptr && (uint32_t) PMIX_INDEX_BOUNDARY <= ptr->index) {
        /* our own global index, so our own boundary is the right test */
        return NULL;
    }
    return ptr;
}

static pmix_regattr_input_t* lookup_key(uint32_t inid,
                                        const char *key,
                                        pmix_keyindex_t *kidx,
                                        bool register_if_missing)
{
    int id;
    pmix_regattr_input_t *ptr = NULL;
    pmix_keyindex_t *const keyindex = get_keyindex_ptr(kidx);

    if (is_private_keyindex(kidx)) {
        ptr = resolve_reserved(inid, key, keyindex->boundary);
        if (NULL != ptr) {
            return ptr;
        }
        if (UINT32_MAX != inid && keyindex->boundary > inid) {
            /* a reserved id this build does not know - a peer that has
             * attributes we do not. Nothing to translate it to, which is
             * the honest answer rather than a wrong one. */
            return NULL;
        }
    }

    if (UINT32_MAX == inid) {
        if (NULL == key) {
            /* they have to give us something! */
            return NULL;
        }
        if (NULL != keyindex->lookup && 0 < strlen(key)) {
            void *found = NULL;
            if (PMIX_SUCCESS == pmix_hash_table_get_value_ptr(keyindex->lookup, key,
                                                              strlen(key), &found)) {
                return (pmix_regattr_input_t*)found;
            }
        } else {
            /* no lookup side available - fall back on scanning the
             * table we do have */
            for (id = 0; NULL != keyindex->table && id < keyindex->table->size; id++) {
                ptr = pmix_pointer_array_get_item(keyindex->table, id);
                if (NULL != ptr && NULL != ptr->string) {
                    if (0 == strcmp(key, ptr->string)) {
                        return ptr;
                    }
                }
            }
        }

        if (!register_if_missing) {
            /* the caller only wanted to know whether this key is known,
             * so tell them it isn't rather than minting an index for it */
            return NULL;
        }

        /* We didn't find it - register it.
         *
         * Allocate through the keyindex's own allocator, not the heap.
         * A keyindex can live in a shared-memory segment (gds/shmem3
         * keeps one beside the modex data it describes), and every
         * pointer reachable from it is read by other processes that
         * mapped that segment. A heap pointer stored here is valid only
         * in the process that minted it, so a reader dereferences an
         * address that means nothing in its own space. The TMA helpers
         * fall back to plain malloc/strdup when there is no allocator,
         * which is the ordinary process-global case - and this is what
         * keyindex_destruct() has always assumed, since it frees these
         * with pmix_tma_free(). */
        pmix_tma_t *const tma = pmix_obj_get_tma(&keyindex->super);

        ptr = (pmix_regattr_input_t*)pmix_tma_malloc(tma, sizeof(pmix_regattr_input_t));
        if (PMIX_UNLIKELY(NULL == ptr)) {
            return NULL;
        }
        ptr->name = pmix_tma_strdup(tma, key);
        ptr->string = pmix_tma_strdup(tma, key);
        ptr->type = PMIX_UNDEF; // we don't know what type the user will set
        ptr->description = (char**)pmix_tma_malloc(tma, 2 * sizeof(char*));
        if (PMIX_UNLIKELY(NULL == ptr->name || NULL == ptr->string ||
                          NULL == ptr->description)) {
            /* An entry whose string did not copy is worse than no entry:
             * add_to_lookup() declines to index a NULL string, so the
             * key would be registered under an id nothing can look up by
             * name - every later reference to it would mint another one -
             * and make_copy() loads that string as the key it reports to
             * the application. The entry was never handed to the
             * keyindex, so nothing else will ever free it: release what
             * we took here. */
            pmix_tma_free(tma, ptr->description);
            pmix_tma_free(tma, ptr->name);
            pmix_tma_free(tma, ptr->string);
            pmix_tma_free(tma, ptr);
            return NULL;
        }
        ptr->description[0] = pmix_tma_strdup(tma, "USER DEFINED");
        ptr->description[1] = NULL;
        pmix_hash_register_key(UINT32_MAX, ptr, keyindex);
        return ptr;
    }

    /* get the pointer from the table - if it is a reserved key, then
     * it had to be registered at the beginning of time. If it is a
     * non-reserved key, then it had to be registered or else the caller
     * would not have an index to pass us. Thus, the pointer is either
     * found or not - we don't register it if not found. */
    if (NULL == keyindex->table) {
        return NULL;
    }
    ptr = pmix_pointer_array_get_item(keyindex->table, inid);
    return ptr;
}

pmix_regattr_input_t* pmix_hash_lookup_key(uint32_t inid,
                                           const char *key,
                                           pmix_keyindex_t *kidx)
{
    return lookup_key(inid, key, kidx, true);
}

size_t pmix_hash_sizeof_key_entry(size_t keylen)
{
    /* Mirror the registration branch of lookup_key() above: the attribute
     * record, its two copies of the key string, the two-element
     * description vector and the string it holds, the slot the pointer
     * array takes, and the third copy of the key that the lookup table
     * makes for itself.
     *
     * Three copies of the key string is the part worth knowing, because a
     * caller reserving space for a key index will otherwise reach for
     * PMIX_MAX_KEYLEN and be wrong by more than an order of magnitude:
     * real keys run tens of bytes against a 511-byte maximum. */
    static const size_t description_len = sizeof("USER DEFINED");

    return sizeof(pmix_regattr_input_t)
           + 2 * (keylen + 1)
           + 2 * sizeof(char *)
           + description_len
           + sizeof(void *)
           + keylen;
}

pmix_regattr_input_t* pmix_hash_find_key(uint32_t inid,
                                         const char *key,
                                         pmix_keyindex_t *kidx)
{
    return lookup_key(inid, key, kidx, false);
}

static void erase_qualifiers(pmix_proc_data_t *proc,
                             uint32_t index)
{
    pmix_data_array_t *darray;
    pmix_qual_t *qarray;
    size_t n;
    pmix_tma_t *const tma = pmix_obj_get_tma(&proc->super);

    darray = (pmix_data_array_t*)pmix_pointer_array_get_item(proc->quals, index);
    if (NULL == darray || NULL == darray->array) {
        return;
    }
    qarray = (pmix_qual_t*)darray->array;
    for (n=0; n < darray->size; n++) {
        if (NULL != qarray[n].value) {
            pmix_bfrops_base_tma_value_release(&qarray[n].value, tma);
        }
        key_drop(qarray[n].index, tma);
    }
    pmix_tma_free(tma, qarray);
    pmix_tma_free(tma, darray);
    pmix_pointer_array_set_item(proc->quals, index, NULL);
}
