/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2022-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2024 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "gds_shmem3.h"
#include "gds_shmem3_utils.h"
#include "gds_shmem3_store.h"
#include "gds_shmem3_fetch.h"

#include "src/include/pmix_dictionary.h"

#include "src/util/pmix_fnv.h"
#include "src/util/pmix_hash.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_string_copy.h"
#include "src/util/pmix_vmem.h"

#include "src/client/pmix_client_ops.h"
#include "src/server/pmix_server_ops.h"

#include "src/mca/bfrops/base/bfrop_base_tma.h"

#include <ctype.h>
#include <errno.h>
#ifdef HAVE_MALLOC_TRIM
#include <malloc.h>
#endif
#include <sys/resource.h>
#include <unistd.h>

//
// Notes for developers:
// We cannot use PMIX_CONSTRUCT for data that are stored in shared memory
// because their address is on the stack of the process in which they are
// constructed.
//

// Some items for future consideration:
// * Address FT case at some point. We need to have a broader conversion about
//   how we go about doing this. Ralph has some ideas.

/**
 * Key names used to find shared-memory segment info.
 */
#define SHMEM3_SEG_BLOB_KEY "PMIX_GDS_SHMEM3_SEG_BLOB"
#define SHMEM3_SEG_NSID_KEY "PMIX_GDS_SHMEM3_NSPACEID"
#define SHMEM3_SEG_SMID_KEY "PMIX_GDS_SHMEM3_SMSEGID"
/* The segment's name. Nothing by that name exists - the server removes
 * it as soon as the segment is made - so a client never opens it: it is
 * how a client tells the segments it holds from the ones it does not. */
#define SHMEM3_SEG_PATH_KEY "PMIX_GDS_SHMEM3_SEG_PATH"
/* Where in the message's descriptor list (pmix_buffer_t.fds) the
 * read-only descriptor a client maps the segment from sits. */
#define SHMEM3_SEG_FDIX_KEY "PMIX_GDS_SHMEM3_SEG_FDIX"
#define SHMEM3_SEG_SIZE_KEY "PMIX_GDS_SHMEM3_SEG_SIZE"
#define SHMEM3_SEG_HADR_KEY "PMIX_GDS_SHMEM3_SEG_HADR"
/* Session id, on a SESSION blob only. A client needs it to decide which
 * session tracker a segment belongs to, and it cannot read that out of
 * the segment: the answer is what says whether to map the segment at
 * all. Appended, so an older peer simply skips it. */
#define SHMEM3_SEG_SSID_KEY "PMIX_GDS_SHMEM3_SEG_SSID"
#define SHMEM3_SEG_GEN_KEY  "PMIX_GDS_SHMEM3_SEG_GEN"
/* A key this job has stopped answering for, as "<rank>:<key>". The
 * segments still contain it - they are never rewritten - so a client
 * attaching after the removal has to be told, or it would read what
 * every process already attached has been told to ignore. */
#define SHMEM3_TOMBSTONE_KEY "PMIX_GDS_SHMEM3_TOMBSTONE"
#define SHMEM3_SEG_ARBS_KEY "PMIX_GDS_SHMEM3_SEG_ARBS"
#define SHMEM3_SEG_ARSZ_KEY "PMIX_GDS_SHMEM3_SEG_ARSZ"
/* On a modex or local generation: "1" when it holds everything its
 * chain answers for, so a client makes it the only generation on that
 * chain and gives back the ones it replaces, as the server did; "0" when
 * it carries only what changed. Absent from an older server, which never
 * gives a generation back - so a client hearing nothing keeps every
 * generation, as it always did. Appended, so an older client skips it
 * and does the same. */
#define SHMEM3_SEG_WHOLE_KEY "PMIX_GDS_SHMEM3_SEG_WHOLE"


#define EMSG_SHMEM3_IS_BROKEN "\n***\nAn unrecoverable error occurred in the " \
"gds/shmem3 component.\nResolve this issue by disabling it. Set in your "      \
"environment the following:\nPMIX_MCA_gds=hash\n***\n"

/**
 * Stores packed job information.
 */
typedef struct {
    pmix_object_t super;
    /** Session ID associated with this job. */
    uint32_t session_id;
    /** Size of packed data. */
    size_t packed_size;
    /** Number of elements the local hash table needs - one per rank. */
    size_t hash_table_size;
    /** Number of key/value pairs those elements will hold between them. */
    size_t nkvals;
} pmix_gds_shmem3_packed_local_job_info_t;
PMIX_CLASS_DECLARATION(pmix_gds_shmem3_packed_local_job_info_t);

/**
 * Stores modex sizing information.
 */
typedef struct {
    size_t size;
    /* nearer what it will need than size, which is the most it could */
    size_t likely;
    size_t num_ht_elements;
    /* Upper bound on the distinct keys this modex will register. The
     * segment's key index is sized from it, and must be sized from the
     * SAME number the estimate reserved for - the allocator behind it
     * cannot grow, so an index that rehashes runs off the end. */
    size_t nkvals;
} pmix_gds_shmem3_modex_info_t;

static void
packed_job_info_construct(
    pmix_gds_shmem3_packed_local_job_info_t *pji
) {
    pji->session_id = UINT32_MAX;
    pji->packed_size = 0;
    pji->hash_table_size = 0;
    pji->nkvals = 0;
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_packed_local_job_info_t,
    pmix_object_t,
    packed_job_info_construct,
    // Destruct is the same as above because we just invalidate the data.
    packed_job_info_construct
);

/**
 * Store unpacked shared-memory segment information.
 */
typedef struct {
    pmix_object_t super;
    char *nsid;
    pmix_gds_shmem3_job_shmem3_id_t smid;
    char *seg_path;
    /** The descriptor to map the segment from, taken out of the message
     *  that carried the blob; -1 if there was none. Closed with the blob
     *  unless it is handed to a segment handle first. */
    int seg_fd;
    size_t seg_size;
    size_t seg_hadr;
    /** Session id from a SESSION blob; UINT32_MAX if none was sent. */
    uint32_t ssid;
    /** Where this segment sits in its chain, as the SERVER ordered them.
     *  UINT32_MAX means the server did not send one - an older peer -
     *  in which case the client falls back to ordering by arrival. */
    uint32_t generation;
    /** The job's address-space arena, if it has one. Carried on every
     *  seg blob rather than only the first, so a client that has not yet
     *  reserved it learns of it from whichever blob reaches it first. */
    size_t arena_base;
    size_t arena_size;
    /** A modex or local generation that stands alone - see
     *  pmix_gds_shmem3_seg_t.whole - and whether the server said either
     *  way, which an older one does not. */
    bool whole;
    bool says_whole;
} pmix_gds_shmem3_unpacked_seg_blob_t;
PMIX_CLASS_DECLARATION(pmix_gds_shmem3_unpacked_seg_blob_t);

static void
unpacked_seg_blob_construct(
    pmix_gds_shmem3_unpacked_seg_blob_t *ub
) {
    ub->nsid = NULL;
    ub->smid = PMIX_GDS_SHMEM3_INVALID_ID;
    ub->seg_path = NULL;
    ub->seg_fd = -1;
    ub->seg_size = 0;
    ub->seg_hadr = 0;
    ub->ssid = UINT32_MAX;
    ub->generation = UINT32_MAX;
    ub->arena_base = 0;
    ub->arena_size = 0;
    ub->whole = false;
    ub->says_whole = false;
}

static void
unpacked_seg_blob_destruct(
    pmix_gds_shmem3_unpacked_seg_blob_t *ub
) {
    free(ub->nsid);
    free(ub->seg_path);
    if (0 <= ub->seg_fd) {
        (void)close(ub->seg_fd);
    }
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_unpacked_seg_blob_t,
    pmix_object_t,
    unpacked_seg_blob_construct,
    unpacked_seg_blob_destruct
);

/**
 * String to size_t.
 */
static inline pmix_status_t
strtost(
    const char *str,
    int base,
    size_t *maybe_val
) {
    *maybe_val = 0;

    errno = 0;
    char *end = NULL;
    const long long val = strtoll(str, &end, base);
    const int err = errno;

    if ((err == ERANGE && val == LLONG_MAX) ||
        (err == ERANGE && val == LLONG_MIN) ||
        end == str || *end != '\0') {
        return PMIX_ERROR;
    }
    // Every caller wants a size or an address. A negative reaches them as
    // a very large size_t - SIZE_MAX for "-1" - which then fails as an
    // absurd segment size or an unmappable address, some distance from
    // the malformed string that produced it. Refuse it here instead.
    if (val < 0) {
        return PMIX_ERROR;
    }
    *maybe_val = (size_t)val;
    return PMIX_SUCCESS;
}

/**
 * Stores TMA memory allocation information.
 *
 * One of these sits immediately ahead of every block the TMA hands out, so
 * the block carries its own size. Two properties matter:
 *
 * - It must stay a multiple of 8 bytes. addr_align() keeps the bump pointer
 *   8-byte aligned, and the payload address is the header address plus this
 *   size, so a header that is not a multiple of 8 would misalign every
 *   object in the segment.
 * - It lives in the segment, but nothing outside this file reads it, so it
 *   is not part of the shared *layout*: clients reach in-segment objects
 *   through pointers, never by walking allocations. It therefore does not
 *   belong in PMIX_GDS_SHMEM3_LAYOUT_ID and does not require a rename.
 *
 * This replaced a side hash table (addr -> extent) that the allocator
 * maintained on the process heap. That table cost two heap allocations and
 * a ptr-keyed hash insert on *every* allocation - and, because free is a
 * no-op here, it only ever grew, then had to be walked entry by entry at
 * teardown. All of it existed to answer one question, asked only by
 * tma_realloc(): how big was this block? A header answers it for the price
 * of 16 bytes of segment space, which is noise against the sizing fluff
 * these segments already carry.
 */
typedef struct {
    /** Size of allocation. */
    size_t extent;
    /** Marks the header as one this allocator wrote; see tma_realloc(). */
    uint64_t magic;
} pmix_gds_shmem3_tma_alloc_t;

/** Distinguishes our header from whatever else a bad pointer points at. */
#define PMIX_GDS_SHMEM3_TMA_ALLOC_MAGIC 0x504d495833544d41ULL // "PMIX3TMA"

static void
shmem3_allocator_construct(
    pmix_gds_shmem3_alloc_ctx_t *a
) {
    memset(&a->tma, 0, sizeof(a->tma));
    a->shmem3 = NULL;
    a->next = NULL;
    a->exhausted = false;
}

static void
shmem3_allocator_destruct(
    pmix_gds_shmem3_alloc_ctx_t *a
) {
    pmix_tma_deregister(&a->tma);
    a->shmem3 = NULL;
    a->next = NULL;
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_alloc_ctx_t,
    pmix_object_t,
    shmem3_allocator_construct,
    shmem3_allocator_destruct
);

/**
 * Architecture-specific address alignment.
 */
static inline void *
addr_align(
    void *base,
    size_t size
) {
#if 0 // Helpful debug
    PMIX_GDS_SHMEM3_VVOUT("------------------------ADDRINN=%p,%zd", base, size);
#endif
    void *const res = (void *)(((uintptr_t)base + size + 7) & ~(uintptr_t)0x07);
#if 0 // Helpful debug
    // Make sure that it's 8-byte aligned.
    assert ((uintptr_t)res % 8 == 0);
    PMIX_GDS_SHMEM3_VVOUT("------------------------ADDROUT=%p,%zd", res, size);
#endif
    return res;
}

static inline pmix_gds_shmem3_alloc_ctx_t *
tma_get_alloc_ctx(
    pmix_tma_t *tma
) {
    return tma->data_context;
}

static inline void *
tma_get_curraddr(
    pmix_tma_t *tma
) {
    return tma_get_alloc_ctx(tma)->next;
}

static inline void
tma_set_curraddr(
    pmix_tma_t *tma,
    void *newaddr
) {
    tma_get_alloc_ctx(tma)->next = newaddr;
}

/* How much of its segment an allocator has handed out */
static inline size_t
alloc_ctx_used(
    const pmix_gds_shmem3_alloc_ctx_t *ctx
) {
    return (size_t)((uintptr_t)ctx->next - (uintptr_t)ctx->shmem3->data_address);
}

/* A build ran out of room - see tma_out_of_space(). */
static inline bool
alloc_ctx_exhausted(
    const pmix_gds_shmem3_alloc_ctx_t *ctx
) {
    return NULL != ctx && ctx->exhausted;
}

/* A segment is built and is about to be published: note in the chain node
 * how much of it was used, and let go of its allocator. Nothing allocates
 * in a sealed segment. A segment attached by a client has none. */
static inline void
alloc_ctx_finish(
    pmix_gds_shmem3_alloc_ctx_t **ctx,
    pmix_gds_shmem3_seg_t *seg
) {
    if (NULL != *ctx) {
        seg->used = alloc_ctx_used(*ctx);
        PMIX_RELEASE(*ctx);
        *ctx = NULL;
    }
}

/**
 * The segment cannot satisfy a request: note it and let the allocation
 * fail. Every segment the server builds is unpublished while it is
 * written, so its owner answers this by giving the segment back and
 * building it again in a larger one - see server_store_modex(),
 * server_build_local(), server_register_new_job_info(),
 * publish_session_update() and server_add_job_data().
 */
static inline void
tma_out_of_space(
    pmix_tma_t *tma
) {
    errno = ENOMEM;
    tma_get_alloc_ctx(tma)->exhausted = true;
}

static inline bool
tma_alloc_request_will_overflow(
    pmix_tma_t *tma,
    size_t alloc_size
) {
    const pmix_gds_shmem3_alloc_ctx_t *const ctx = tma_get_alloc_ctx(tma);
    const pmix_shmem_t *const backing_store = ctx->shmem3;

    const uintptr_t hdr_baseptr = (uintptr_t)backing_store->hdr_address;
    const uintptr_t data_baseptr = (uintptr_t)backing_store->data_address;
    const uintptr_t data_ptr_pos = (uintptr_t)tma_get_curraddr(tma);
    // Size of 'lost capacity` because of segment header.
    const size_t lost_capacity = (size_t)(data_baseptr - hdr_baseptr);
    const size_t bytes_used = (size_t)(data_ptr_pos - data_baseptr);

    // The sum is what gets compared, so a request large enough to wrap it
    // would pass the test and the bump allocator would then hand out
    // addresses past the end of the segment - silently, into memory
    // clients have mapped. Treat a wrap as the overflow it is.
    bool wo = (bytes_used + alloc_size) < bytes_used ||
              (bytes_used + alloc_size) > (backing_store->size - lost_capacity);

    if (PMIX_UNLIKELY(wo)) {
        tma_out_of_space(tma);
    }
    return wo;
}

/**
 * Returns the bookkeeping header for a block this allocator handed out.
 */
static inline pmix_gds_shmem3_tma_alloc_t *
tma_alloc_header(
    void *ptr
) {
    return (pmix_gds_shmem3_tma_alloc_t *)
        ((char *)ptr - sizeof(pmix_gds_shmem3_tma_alloc_t));
}

/**
 * Carves a block of the requested size out of the segment, stamping its
 * header. The caller owns initializing the returned storage.
 *
 * Nothing zeroes the block, and nothing needs to: pmix_shmem_segment_create()
 * makes a new memfd, sized from empty, so every page of a fresh segment
 * reads as zero and every block this hands out comes from space no caller has
 * yet touched. Writing zeros over zeros only forced the whole segment
 * resident up front - the largest avoidable cost in building one - instead of
 * letting demand paging bring in what is actually used. If that guarantee
 * ever weakens, restore the memset here rather than at the call sites.
 */
static inline void *
tma_carve(
    pmix_tma_t *tma,
    size_t size
) {
    const size_t hdrsize = sizeof(pmix_gds_shmem3_tma_alloc_t);
    // The header comes out of the segment too, so it is part of the request
    // as far as the capacity check is concerned. Adding it must not be what
    // wraps the sum.
    if (PMIX_UNLIKELY(SIZE_MAX - hdrsize < size)) {
        tma_out_of_space(tma);
        return NULL;
    }
    if (PMIX_UNLIKELY(tma_alloc_request_will_overflow(tma, size + hdrsize))) {
        return NULL;
    }
    pmix_gds_shmem3_tma_alloc_t *const hdr = tma_get_curraddr(tma);
    hdr->extent = size;
    hdr->magic = PMIX_GDS_SHMEM3_TMA_ALLOC_MAGIC;

    void *const base = (char *)hdr + hdrsize;
    tma_set_curraddr(tma, addr_align(base, size));
    return base;
}

static inline void *
tma_malloc(
    pmix_tma_t *tma,
    size_t size
) {
    if (0 == size) {
        return NULL;
    }
    return tma_carve(tma, size);
}

static inline void *
tma_calloc(
    struct pmix_tma *tma,
    size_t nmemb,
    size_t size
) {
    // Same reasoning as tma_alloc_request_will_overflow(): a product that
    // wraps produces a small allocation for a large request.
    if (0 != nmemb && SIZE_MAX / nmemb < size) {
        tma_out_of_space(tma);
        return NULL;
    }
    const size_t real_size = nmemb * size;
    if (0 == real_size) {
        return NULL;
    }
    // See tma_carve(): a fresh segment is already zero.
    return tma_carve(tma, real_size);
}

static inline void *
tma_realloc(
    pmix_tma_t *tma,
    void *ptr,
    size_t new_size
) {
    // Behave like malloc
    if (NULL == ptr) {
        return tma_malloc(tma, new_size);
    }
    // Behave like free
    if (0 == new_size) {
        pmix_tma_free(tma, ptr);
        return NULL;
    }
    // Every block we hand out carries its size just ahead of it. A pointer
    // that does not is one this allocator never produced, which means the
    // caller has crossed a heap block with a segment block - keep saying so
    // rather than copying from an extent we invented.
    pmix_gds_shmem3_tma_alloc_t *const hdr = tma_alloc_header(ptr);
    if (PMIX_UNLIKELY(PMIX_GDS_SHMEM3_TMA_ALLOC_MAGIC != hdr->magic)) {
        errno = EFAULT;
        perror(EMSG_SHMEM3_IS_BROKEN);
        abort();
    }
    const size_t old_size = hdr->extent;
    if (new_size != old_size) {
        void *new_base = pmix_tma_malloc(tma, new_size);
        if (NULL == new_base) {
            // As realloc(): the old block is untouched, and the caller is
            // told it did not grow.
            return NULL;
        }
        // Move min(new_size, old_size) into new space.
        memmove(new_base, ptr, new_size < old_size ? new_size : old_size);
        pmix_tma_free(tma, ptr);
        return new_base;
    }
    return ptr;
}

static inline char *
tma_strdup(
    pmix_tma_t *tma,
    const char *s
) {
    const size_t size = strlen(s) + 1;

    void *const base = tma_carve(tma, size);
    if (PMIX_UNLIKELY(NULL == base)) {
        return NULL;
    }
    return (char *)memmove(base, s, size);
}

static inline void
tma_free(
    struct pmix_tma *tma,
    void *ptr
) {
    PMIX_HIDE_UNUSED_PARAMS(tma, ptr);
    // We don't do anything for free.
}

static void
tma_init_function_pointers(
    pmix_tma_t *tma
) {
    tma->tma_malloc = tma_malloc;
    tma->tma_calloc = tma_calloc;
    tma->tma_realloc = tma_realloc;
    tma->tma_strdup = tma_strdup;
    tma->tma_free = tma_free;
}

bool
pmix_gds_shmem3_tma_full(
    pmix_tma_t *tma
) {
    return NULL != tma && tma_malloc == tma->tma_malloc &&
           NULL != tma->data_context && tma_get_alloc_ctx(tma)->exhausted;
}

/* Lay a root structure of root_size bytes down at the base of a segment,
 * zeroed, and make the allocator that hands out the rest. */
static pmix_status_t
alloc_ctx_new(
    pmix_shmem_t *shmem3,
    size_t root_size,
    pmix_gds_shmem3_alloc_ctx_t **out
) {
    pmix_gds_shmem3_alloc_ctx_t *ctx = PMIX_NEW(pmix_gds_shmem3_alloc_ctx_t);
    if (PMIX_UNLIKELY(NULL == ctx)) {
        return PMIX_ERR_NOMEM;
    }
    tma_init_function_pointers(&ctx->tma);
    ctx->tma.data_context = ctx;
    ctx->shmem3 = shmem3;
    ctx->next = addr_align(shmem3->data_address, root_size);

    pmix_status_t rc = pmix_tma_register(&ctx->tma);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_RELEASE(ctx);
        return rc;
    }
    memset(shmem3->data_address, 0, root_size);
    *out = ctx;
    return PMIX_SUCCESS;
}

/* The three classes below live only in segments, so none has a
 * destructor: what they hold goes when the segment does. */
static void
host_alias_construct(
    pmix_gds_shmem3_host_alias_t *a
) {
    a->name = NULL;
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_host_alias_t,
    pmix_list_item_t,
    host_alias_construct,
    NULL
);

static void
nodeinfo_construct(
    pmix_gds_shmem3_nodeinfo_t *n
) {
    pmix_tma_t *const tma = pmix_obj_get_tma(&n->super.super);

    n->nodeid = UINT32_MAX;
    n->hostname = NULL;
    n->aliases = PMIX_NEW(pmix_list_t, tma);
    n->info = PMIX_NEW(pmix_list_t, tma);
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_nodeinfo_t,
    pmix_list_item_t,
    nodeinfo_construct,
    NULL
);

static void
job_construct(
    pmix_gds_shmem3_job_t *job
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    // Backing store ownership
    job->uid = geteuid();
    // Namespace identification
    job->nspace_id = NULL;
    job->nspace = NULL;
    // Session
    job->session = PMIX_NEW(pmix_gds_shmem3_session_t);
    // Job
    job->chain_incomplete = false;
    job->shmem3_status = 0;
    job->shmem3 = PMIX_NEW(pmix_shmem_t);
    job->smdata = NULL;
    job->alloc = NULL;
    // Modex
    job->modex_shmem3_status = 0;
    job->modex_generation = 0;
    job->modex_bytes = 0;
    job->modex_tried = 0;
    job->modex_shmem3 = PMIX_NEW(pmix_shmem_t);
    job->smmodex = NULL;
    job->modex_alloc = NULL;
    job->modex_build_whole = false;
    job->modex_merge_bytes = 0;
    job->modex_merge_keys = 0;
    atomic_init(&job->modex_incomplete, false);
    // Local chain
    job->local_shmem3_status = 0;
    job->local_shmem3 = PMIX_NEW(pmix_shmem_t);
    job->smlocal = NULL;
    job->local_alloc = NULL;
    job->local_generation = 0;
    atomic_init(&job->local_chain, NULL);
    job->local_build_whole = false;
    job->local_pending = NULL;
    job->job_generation = 0;
    atomic_init(&job->job_chain, NULL);
    atomic_init(&job->modex_chain, NULL);
    atomic_init(&job->tombstones, NULL);
    // Address-space arena
    job->arena_base = 0;
    job->arena_size = 0;
    job->arena_static_used = 0;
    job->arena_slot_bytes = 0;
    job->arena_slots = 0;
    // Connection info
    job->conni = NULL;
}

static const char *
get_shmem3_id_name(
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id
) {
    switch (shmem3_id) {
        case PMIX_GDS_SHMEM3_JOB_ID:
            return "smdata";
        case PMIX_GDS_SHMEM3_MODEX_ID:
            return "smmodex";
        case PMIX_GDS_SHMEM3_LOCAL_ID:
            return "smlocal";
        case PMIX_GDS_SHMEM3_SESSION_ID:
            return "smsession";
        case PMIX_GDS_SHMEM3_INVALID_ID:
        default:
            PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
            // This is an internal error.
            abort();
            return NULL;
    }
}

/* Report a segment's utilization. Takes the segment's allocator
 * rather than a (job, id) pair because the session's segment belongs to
 * the session object, which has no job to be asked about. */
static void
emit_segment_usage_stats(
    const pmix_gds_shmem3_alloc_ctx_t *ctx,
    const char *smname
) {
    const size_t shmem3_size = ctx->shmem3->size;
    const size_t bytes_used = alloc_ctx_used(ctx);
    const float utilization = (bytes_used / (float)shmem3_size) * 100.0;

    PMIX_GDS_SHMEM3_VOUT(
        "%s memory statistics: "
        "segment size=%zd, bytes used=%zd, utilization=%.2f %%",
        smname, shmem3_size, bytes_used, utilization
    );
}

/**
 * Give back the modex BUILD slot: a generation that was never published.
 *
 * Readers reach a generation only through publish_modex_generation(), so
 * nothing can have this one mapped, and it can be unmapped and its
 * memory given back outright. Leaves job->modex_shmem3 NULL.
 */
static void
release_modex_build(
    pmix_gds_shmem3_job_t *job
) {
    if (NULL == job->modex_shmem3) {
        return;
    }
    if (NULL != job->modex_alloc) {
        // Emit usage status before we potentially destroy the segment.
        emit_segment_usage_stats(job->modex_alloc, get_shmem3_id_name(PMIX_GDS_SHMEM3_MODEX_ID));
        PMIX_RELEASE(job->modex_alloc);
        job->modex_alloc = NULL;
    }
    /* Releases memory for the structures located in shared-memory.
     * This will also unmap in case we need to later remap something
     * in the address space covered by this. */
    PMIX_RELEASE(job->modex_shmem3);
    job->modex_shmem3 = NULL;
    job->smmodex = NULL;
    job->modex_shmem3_status = 0;
    job->modex_build_whole = false;
}

/* The local chain's build slot - see release_modex_build(). */
static void
release_local_build(
    pmix_gds_shmem3_job_t *job
) {
    if (NULL == job->local_shmem3) {
        return;
    }
    if (NULL != job->local_alloc) {
        // Emit usage status before we potentially destroy the segment.
        emit_segment_usage_stats(job->local_alloc, get_shmem3_id_name(PMIX_GDS_SHMEM3_LOCAL_ID));
        PMIX_RELEASE(job->local_alloc);
        job->local_alloc = NULL;
    }
    PMIX_RELEASE(job->local_shmem3);
    job->local_shmem3 = NULL;
    job->smlocal = NULL;
    job->local_shmem3_status = 0;
    job->local_build_whole = false;
}

/* The job segment's build slot - see release_modex_build(). Its published
 * segments are on job->job_chain, which this leaves alone. */
static void
release_job_build(
    pmix_gds_shmem3_job_t *job
) {
    if (NULL == job->shmem3) {
        return;
    }
    if (NULL != job->alloc) {
        // Emit usage status before we potentially destroy the segment.
        emit_segment_usage_stats(job->alloc, get_shmem3_id_name(PMIX_GDS_SHMEM3_JOB_ID));
        PMIX_RELEASE(job->alloc);
        job->alloc = NULL;
    }
    PMIX_RELEASE(job->shmem3);
    job->shmem3 = NULL;
    job->smdata = NULL;
    job->shmem3_status = 0;
}

/* The session segment's build slot - see release_modex_build(). Its
 * published segments are on sesh->segments, which this leaves alone. */
static void
release_session_build(
    pmix_gds_shmem3_session_t *sesh
) {
    if (NULL == sesh->shmem3) {
        return;
    }
    if (NULL != sesh->alloc) {
        // Emit usage status before we potentially destroy the segment.
        emit_segment_usage_stats(sesh->alloc, get_shmem3_id_name(PMIX_GDS_SHMEM3_SESSION_ID));
        PMIX_RELEASE(sesh->alloc);
        sesh->alloc = NULL;
    }
    PMIX_RELEASE(sesh->shmem3);
    sesh->shmem3 = NULL;
    sesh->smdata = NULL;
    sesh->shmem3_status = 0;
}

/* A job or session segment build ran out of room - see tma_out_of_space(). */
static inline bool
job_build_exhausted(
    pmix_gds_shmem3_job_t *job
) {
    return alloc_ctx_exhausted(job->alloc);
}

static inline bool
session_build_exhausted(
    pmix_gds_shmem3_session_t *sesh
) {
    return NULL != sesh && alloc_ctx_exhausted(sesh->alloc);
}

/* Give the job's arena back to the state it was in before a build that
 * failed, once that build's segment is released. A build that reserved
 * the arena gives the whole of it back - nothing else can have been
 * placed in it, since segments are built one at a time on the progress
 * thread - so the next attempt reserves one sized for itself. Otherwise
 * the build took only the static space after static_used_before. */
static void
arena_rewind(
    pmix_gds_shmem3_job_t *job,
    size_t arena_size_before,
    size_t static_used_before
) {
    if (0 != arena_size_before) {
        job->arena_static_used = static_used_before;
        return;
    }
    if (0 != job->arena_size) {
        pmix_vmem_release(job->arena_base, job->arena_size);
        job->arena_base = 0;
        job->arena_size = 0;
        job->arena_static_used = 0;
        job->arena_slot_bytes = 0;
        job->arena_slots = 0;
    }
}

static void
job_destruct(
    pmix_gds_shmem3_job_t *job
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();

    if (job->nspace_id) {
        free(job->nspace_id);
    }
    if (job->nspace) {
        PMIX_RELEASE(job->nspace);
    }

    if (job->conni) {
        PMIX_RELEASE(job->conni);
    }

    /* The published generations. Each holds its own segment handle.
     * Nothing can be reading them: this runs only once the job has left
     * the job directory and its retirement has been reclaimed. */
    pmix_gds_shmem3_chain_destruct(&job->job_chain);
    pmix_gds_shmem3_chain_destruct(&job->modex_chain);
    pmix_gds_shmem3_chain_destruct(&job->local_chain);
    if (NULL != job->local_pending) {
        PMIX_RELEASE(job->local_pending);
        job->local_pending = NULL;
    }
    /* Nothing can still be reading these - we are the destructor, which
     * runs only once no read that could find this tracker is left. */
    pmix_gds_shmem3_tombstone_index_free(
        atomic_load_explicit(&job->tombstones, memory_order_acquire));
    atomic_store_explicit(&job->tombstones, NULL, memory_order_relaxed);

    /* The session's segment is deliberately not in here: it belongs to
     * the session object, which more than one job may hold, and is given
     * back by session_destruct() when the last of them lets go. */
    /* The job's BUILD slot. Its published segments are on the chain,
     * which gave them back above; this is the handle the slot was left
     * holding - either a segment that was being written when the job
     * went away, or the empty one publishing hands back. Either way
     * nothing ever saw it, so nothing can be reading it. */
    release_job_build(job);

    /* Neither the job's nor the session's published segments are in the
     * block below: both are held by chains, which gave them back above.
     * What is left is the modex BUILD slot - a generation that was being
     * assembled when this job went away and was never published. */
    release_modex_build(job);
    release_local_build(job);

    /* The arena goes last: releasing it unmaps everything inside it, so
     * every segment that was carved from it has to have let go first.
     * The session segment is never carved from it - see the refusal in
     * shmem3_segment_create_and_attach() - because a session outlives
     * the job that first described it, and unmapping a shared session's
     * segment along with this job's arena would pull it out from under
     * whoever still holds a reference. */
    if (0 != job->arena_size) {
        pmix_vmem_release(job->arena_base, job->arena_size);
        job->arena_base = 0;
        job->arena_size = 0;
    }

    /* The job left its session when it came off the component's list
     * (drop_job_tracker(), del_nspace()); this is only its reference */
    if (job->session) {
        PMIX_RELEASE(job->session);
        job->session = NULL;
    }
}

/* Give a chain node and its segment back.
 *
 * A chain node is a plain allocation rather than a pmix_object_t: it is
 * never referenced by anything but the chain, and a refcount would
 * suggest it can be released from more than one place - which is exactly
 * what a lock-free chain must not permit. Only a caller that knows no
 * reader can be walking it may call this; see
 * pmix_gds_shmem3_chain_destruct().
 */
void
pmix_gds_shmem3_seg_release(
    pmix_gds_shmem3_seg_t *seg
) {
    if (NULL == seg) {
        return;
    }
    if (NULL != seg->shmem3) {
        PMIX_RELEASE(seg->shmem3);
    }
    free(seg);
}

void
pmix_gds_shmem3_chain_destruct(
    pmix_gds_shmem3_chain_t *chain
) {
    pmix_gds_shmem3_seg_t *seg = pmix_gds_shmem3_chain_head(chain);

    atomic_store_explicit(chain, NULL, memory_order_release);
    while (NULL != seg) {
        pmix_gds_shmem3_seg_t *const prior = seg->prior;
        pmix_gds_shmem3_seg_release(seg);
        seg = prior;
    }
}

/**
 * Publish the generation just built, making it visible to readers.
 *
 * Until this runs, the segment is described only by the build fields on
 * the job tracker, which no reader touches - so a generation under
 * construction cannot be read half-built. Publishing is a single
 * release-store onto the chain, which is why this needs no lock: there
 * is no window in which a reader sees anything partial.
 *
 * The node takes ownership of the segment handle and the build slot gets
 * a fresh one, so the two never both own it.
 *
 * A whole generation - see job->modex_build_whole - is published with no
 * ->prior and the chain it replaces is retired: given back once no read
 * can still be walking it. On the server, giving one back closes its
 * descriptors and frees its arena slot; a client that has it mapped
 * keeps its mapping until it gives back its own copy.
 */
/* A segment this process built is cut to what its allocator handed out
 * and sealed before anyone is told of it, so that from then on no one -
 * this process included - can write it. One it attached as a reader needs
 * nothing: it was sealed by its maker. */
static pmix_status_t
seal_if_built_here(
    pmix_shmem_t *shmem3,
    const pmix_gds_shmem3_alloc_ctx_t *alloc
) {
    if (NULL == shmem3 || !shmem3->creator || shmem3->sealed) {
        return PMIX_SUCCESS;
    }
    if (NULL != alloc &&
        PMIX_SUCCESS != pmix_shmem_segment_trim(shmem3, alloc_ctx_used(alloc))) {
        /* longer than it need be, and otherwise what it should be */
        PMIX_GDS_SHMEM3_VOUT("%s: could not trim %s", __func__, shmem3->backing_path);
    }
    return pmix_shmem_segment_seal(shmem3);
}

/* A record shadows a modex generation up to the one it was recorded at,
 * and a local generation below the count it was recorded at - see
 * tombstoned(). Does it shadow this one, and does this one hold its key?
 * Only then is the record still doing anything. */
static bool
seg_needs(
    pmix_gds_shmem3_seg_t *seg,
    const pmix_gds_shmem3_tombstone_t *t
) {
    if (PMIX_GDS_SHMEM3_MODEX_ID == seg->smid) {
        return seg->generation <= t->generation && pmix_gds_shmem3_seg_holds(seg, t->rank, t->key);
    }
    if (PMIX_GDS_SHMEM3_LOCAL_ID == seg->smid) {
        return seg->generation < t->local_generation && pmix_gds_shmem3_seg_holds(seg, t->rank, t->key);
    }
    return false;
}

typedef struct {
    const pmix_gds_shmem3_tombstone_t *t;
    bool needed;
} prune_ctx_t;

static void
note_retired_need(
    pmix_gds_shmem3_seg_t *seg,
    void *arg
) {
    prune_ctx_t *const ctx = arg;

    if (!ctx->needed && seg_needs(seg, ctx->t)) {
        ctx->needed = true;
    }
}

/* Keep a record while something it shadows can still be read: a modex
 * or local generation holding its key, on a chain or retired and not yet
 * released (a read may still be in it), or the job's own data, which is
 * never re-published. */
static bool
tombstone_still_shadows(
    const pmix_gds_shmem3_tombstone_t *t,
    void *arg
) {
    pmix_gds_shmem3_job_t *const job = arg;
    pmix_gds_shmem3_seg_t *seg;

    if (pmix_gds_shmem3_job_holds(job, t->rank, t->key)) {
        return true;
    }
    for (seg = pmix_gds_shmem3_chain_head(&job->modex_chain); NULL != seg; seg = seg->prior) {
        if (seg_needs(seg, t)) {
            return true;
        }
    }
    for (seg = pmix_gds_shmem3_chain_head(&job->local_chain); NULL != seg; seg = seg->prior) {
        if (seg_needs(seg, t)) {
            return true;
        }
    }
    prune_ctx_t ctx = {.t = t, .needed = false};
    pmix_gds_shmem3_retired_visit_segs(job, note_retired_need, &ctx);
    return ctx.needed;
}

/* Drop the records nothing is left to shadow. Run once a whole
 * generation has replaced a chain: what the chain held is then either
 * released or retired, and a retired generation still counts. One a
 * whole generation leaves behind still retired is dropped at the next
 * whole generation of either chain. */
static void
prune_tombstones(
    pmix_gds_shmem3_job_t *job
) {
    if (NULL == atomic_load_explicit(&job->tombstones, memory_order_relaxed)) {
        return;
    }
    if (!pmix_gds_shmem3_tombstone_rebuild(job, tombstone_still_shadows, job)) {
        return;
    }
    /* the cached job-info reply carries the records it had */
    if (NULL != job->conni) {
        PMIX_RELEASE(job->conni);
        job->conni = NULL;
    }
}

static pmix_status_t
publish_modex_generation(
    pmix_gds_shmem3_job_t *job
) {
    if (!pmix_gds_shmem3_has_status(job, PMIX_GDS_SHMEM3_MODEX_ID,
                                    PMIX_GDS_SHMEM3_ATTACHED)) {
        return PMIX_SUCCESS;
    }
    pmix_status_t rc = seal_if_built_here(job->modex_shmem3, job->modex_alloc);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    pmix_gds_shmem3_seg_t *seg = pmix_calloc(1, sizeof(*seg));
    if (PMIX_UNLIKELY(NULL == seg)) {
        return PMIX_ERR_NOMEM;
    }
    /* Fill the node in completely before publishing it - a reader that
     * loads the head must never see a half-built one. */
    seg->smid = PMIX_GDS_SHMEM3_MODEX_ID;
    seg->status = job->modex_shmem3_status;
    seg->shmem3 = job->modex_shmem3;
    seg->smdata = job->smmodex;
    alloc_ctx_finish(&job->modex_alloc, seg);
    seg->generation = job->modex_generation;
    seg->whole = job->modex_build_whole;

    if (seg->whole) {
        /* Everything the chain answered for is in this one, so it
         * replaces the chain. A read already walking the old generations
         * keeps them until it ends; they are given back after that. */
        pmix_gds_shmem3_retire_segs(
            job, pmix_gds_shmem3_chain_replace(&job->modex_chain, seg)
        );
        atomic_store_explicit(&job->modex_incomplete, false,
                              memory_order_release);
        prune_tombstones(job);
    }
    else {
        pmix_gds_shmem3_chain_publish(&job->modex_chain, seg);
    }
    job->modex_build_whole = false;

    /* The build slot starts empty again. Nothing reads these, so there
     * is no ordering requirement against the store above. */
    job->modex_shmem3 = PMIX_NEW(pmix_shmem_t);
    job->smmodex = NULL;
    pmix_gds_shmem3_clearall_status(job, PMIX_GDS_SHMEM3_MODEX_ID);
    return PMIX_SUCCESS;
}

/**
 * Publish the local generation just built - same discipline as
 * publish_modex_generation(). Both ends call it: the server once a build
 * is whole, a client once it has attached one.
 */
static pmix_status_t
publish_local_generation(
    pmix_gds_shmem3_job_t *job
) {
    if (!pmix_gds_shmem3_has_status(job, PMIX_GDS_SHMEM3_LOCAL_ID,
                                    PMIX_GDS_SHMEM3_ATTACHED)) {
        return PMIX_SUCCESS;
    }
    pmix_status_t rc = seal_if_built_here(job->local_shmem3, job->local_alloc);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    pmix_gds_shmem3_seg_t *seg = pmix_calloc(1, sizeof(*seg));
    if (PMIX_UNLIKELY(NULL == seg)) {
        return PMIX_ERR_NOMEM;
    }
    seg->smid = PMIX_GDS_SHMEM3_LOCAL_ID;
    seg->status = job->local_shmem3_status;
    seg->shmem3 = job->local_shmem3;
    seg->smdata = job->smlocal;
    alloc_ctx_finish(&job->local_alloc, seg);
    seg->generation = job->local_generation;
    seg->whole = job->local_build_whole;

    if (seg->whole) {
        // See publish_modex_generation().
        pmix_gds_shmem3_retire_segs(
            job, pmix_gds_shmem3_chain_replace(&job->local_chain, seg)
        );
        prune_tombstones(job);
    }
    else {
        pmix_gds_shmem3_chain_publish(&job->local_chain, seg);
    }
    job->local_build_whole = false;

    job->local_shmem3 = PMIX_NEW(pmix_shmem_t);
    job->smlocal = NULL;
    pmix_gds_shmem3_clearall_status(job, PMIX_GDS_SHMEM3_LOCAL_ID);
    return PMIX_SUCCESS;
}

/* Note that this job is about to take on a new local generation - see
 * advance_modex_generation(). The first one is generation zero. */
static void
advance_local_generation(
    pmix_gds_shmem3_job_t *job
) {
    if (NULL != pmix_gds_shmem3_chain_head(&job->local_chain)) {
        atomic_fetch_add_explicit(&job->local_generation, 1,
                                  memory_order_relaxed);
    }
}

/**
 * Publish the job segment just built, making it readable.
 *
 * Same discipline as the modex and the session: until this runs the
 * segment is described only by the build fields, which no reader
 * touches, so a reader cannot see one half-built. Publishing is a
 * single release-store and needs no lock.
 */
pmix_status_t
pmix_gds_shmem3_publish_job_segment(
    pmix_gds_shmem3_job_t *job
) {
    if (NULL == job->smdata) {
        return PMIX_SUCCESS;
    }
    pmix_status_t rc = seal_if_built_here(job->shmem3, job->alloc);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    pmix_gds_shmem3_seg_t *seg = pmix_calloc(1, sizeof(*seg));
    if (PMIX_UNLIKELY(NULL == seg)) {
        return PMIX_ERR_NOMEM;
    }
    seg->smid = PMIX_GDS_SHMEM3_JOB_ID;
    seg->status = job->shmem3_status;
    seg->shmem3 = job->shmem3;
    seg->smdata = job->smdata;
    alloc_ctx_finish(&job->alloc, seg);

    seg->generation = job->job_generation;
    pmix_gds_shmem3_chain_publish(&job->job_chain, seg);
    job->job_generation += 1;

    /* The build slot starts empty again; the node owns the segment. */
    job->shmem3 = PMIX_NEW(pmix_shmem_t);
    job->smdata = NULL;
    job->shmem3_status = 0;
    return PMIX_SUCCESS;
}

/**
 * Publish the session segment just built, making it readable.
 *
 * Same discipline as publish_modex_generation(): until this runs the
 * segment is described only by the build fields on the session object,
 * which no reader touches, so a reader cannot see one half-built.
 * Publishing is a single release-store and needs no lock.
 */
pmix_status_t
pmix_gds_shmem3_publish_session_segment(
    pmix_gds_shmem3_session_t *sesh
) {
    if (NULL == sesh || NULL == sesh->smdata) {
        return PMIX_SUCCESS;
    }
    pmix_status_t rc = seal_if_built_here(sesh->shmem3, sesh->alloc);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    pmix_gds_shmem3_seg_t *seg = pmix_calloc(1, sizeof(*seg));
    if (PMIX_UNLIKELY(NULL == seg)) {
        return PMIX_ERR_NOMEM;
    }
    seg->smid = PMIX_GDS_SHMEM3_SESSION_ID;
    seg->status = sesh->shmem3_status;
    seg->shmem3 = sesh->shmem3;
    seg->smdata = sesh->smdata;
    alloc_ctx_finish(&sesh->alloc, seg);
    seg->generation = sesh->generation;

    pmix_gds_shmem3_chain_publish(&sesh->segments, seg);
    sesh->generation += 1;

    /* The build slot starts empty again; the node owns the segment now. */
    sesh->shmem3 = PMIX_NEW(pmix_shmem_t);
    sesh->smdata = NULL;
    sesh->shmem3_status = 0;
    return PMIX_SUCCESS;
}

/**
 * Note that this job has taken on a new modex generation.
 *
 * Both ends do this, and for different reasons: the server needs a
 * number that names the next segment, and both need one that dates
 * a tombstone. See pmix_gds_shmem3_job_t.modex_generation - a client
 * that never advanced it made every tombstone shadow every generation.
 */
static void
advance_modex_generation(
    pmix_gds_shmem3_job_t *job
) {
    /* Atomic because a read on another thread compares a tombstone
     * against it. A plain increment would be a torn read there; nothing
     * else about it needs ordering, since a tombstone carries its own
     * copy of the number it was recorded at. */
    atomic_fetch_add_explicit(&job->modex_generation, 1,
                              memory_order_relaxed);
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_job_t,
    pmix_list_item_t,
    job_construct,
    job_destruct
);

static void
app_construct(
    pmix_gds_shmem3_app_t *a
) {
    pmix_tma_t *const tma = pmix_obj_get_tma(&a->super.super);

    a->appnum = 0;
    a->appinfo = PMIX_NEW(pmix_list_t, tma);
    a->nodeinfo = PMIX_NEW(pmix_list_t, tma);
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_app_t,
    pmix_list_item_t,
    app_construct,
    NULL
);

static void
session_construct(
    pmix_gds_shmem3_session_t *s
) {
    s->id = UINT32_MAX;
    s->uid = (uid_t)-1;
    s->njobs = 0;
    s->listed = false;
    s->sinfo = NULL;
    s->nsinfo = 0;
    s->described = false;
    s->generation = 0;
    s->shmem3 = PMIX_NEW(pmix_shmem_t);
    s->shmem3_status = 0;
    s->smdata = NULL;
    s->alloc = NULL;
    s->chain_incomplete = false;
    atomic_init(&s->segments, NULL);
}

static void
session_destruct(
    pmix_gds_shmem3_session_t *s
) {
    /* Nothing unlinks here. The component's list holds a reference of
     * its own, so a session on it cannot reach this destructor. For the
     * session's own record, only del_session() takes that reference back:
     * a session is not over because its last job ended - a session with
     * no jobs running is an ordinary state, and another job may be about
     * to be launched into it - so only the host can say, through
     * PMIx_server_deregister_session(). A user's copy is let go sooner,
     * when the last of that user's jobs in it is
     * (pmix_gds_shmem3_session_leave): its segment files are that user's,
     * and must not outlive the user's jobs. */
    /* Every segment describing this session. They are the session's own:
     * this used to be job_destruct()'s job, which works only while every
     * session has exactly one job - the first job destructed would unmap
     * them while every other holder's reference still said the object,
     * and the smdata pointing into that mapping, was alive. A reference
     * counts the object; releasing here makes it count the mappings
     * too. */
    pmix_gds_shmem3_chain_destruct(&s->segments);
    /* A segment that was being built when this session went away - never
     * published, so nothing can be reading it. */
    release_session_build(s);
    if (NULL != s->sinfo) {
        PMIX_INFO_FREE(s->sinfo, s->nsinfo);
        s->sinfo = NULL;
        s->nsinfo = 0;
    }
    s->described = false;
    // Invalidate the shmem3 flags.
    s->shmem3_status = 0;
    s->smdata = NULL;
}

PMIX_CLASS_INSTANCE(
    pmix_gds_shmem3_session_t,
    pmix_list_item_t,
    session_construct,
    session_destruct
);

static pmix_status_t
session_smdata_construct(
    pmix_gds_shmem3_job_t *job,
    uint32_t sid
) {
    pmix_status_t rc = PMIX_SUCCESS;
    // Setup the shared information structure. It will be at the base address of
    // the shared-memory segment. The memory is already allocated, so let the
    // session know about its data located at the base of the segment.
    rc = alloc_ctx_new(job->session->shmem3, sizeof(*job->session->smdata), &job->session->alloc);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    job->session->smdata = job->session->shmem3->data_address;
    pmix_tma_t *const tma = &job->session->alloc->tma;
    // Now that we know the TMA, initialize smdata structures using it.
    job->session->smdata->id = sid;

    job->session->smdata->sessioninfo = PMIX_NEW(pmix_list_t, tma);
    if (!job->session->smdata->sessioninfo) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }

    job->session->smdata->nodeinfo = PMIX_NEW(pmix_list_t, tma);
    if (!job->session->smdata->nodeinfo) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }
    pmix_gds_shmem3_vout_smsession(job->session);
out:
    if (PMIX_SUCCESS != rc) {
        if (job->session->smdata->sessioninfo) {
            PMIX_RELEASE(job->session->smdata->sessioninfo);
        }
        if (job->session->smdata->nodeinfo) {
            PMIX_RELEASE(job->session->smdata->nodeinfo);
        }
    }
    return rc;
}

static pmix_status_t
job_smdata_construct(
    pmix_gds_shmem3_job_t *job,
    size_t htsize,
    size_t nkeys
) {
    pmix_status_t rc = PMIX_SUCCESS;
    // Setup the shared information structure. It will be at the base address of
    // the shared-memory segment. The memory is already allocated, so let the
    // job know about its data located at the base of the segment.
    rc = alloc_ctx_new(job->shmem3, sizeof(*job->smdata), &job->alloc);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    job->smdata = job->shmem3->data_address;
    pmix_tma_t *const tma = &job->alloc->tma;
    // Now that we know the TMA, initialize smdata structures using it.
    job->smdata->nodeinfo = PMIX_NEW(pmix_list_t, tma);
    if (!job->smdata->nodeinfo) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }

    job->smdata->appinfo = PMIX_NEW(pmix_list_t, tma);
    if (!job->smdata->appinfo) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }
    // Will always have local data, so set it up.
    job->smdata->local_hashtab = PMIX_NEW(pmix_hash_table_t, tma);
    if (!job->smdata->local_hashtab) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }
    rc = pmix_hash_table_init(job->smdata->local_hashtab, htsize);
    if (PMIX_SUCCESS != rc) {
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }
    // The indices in that table are meaningless without the translation,
    // and the translation cannot be the process-global one because
    // clients do not share our numbering. Build it in the segment so it
    // travels with the data it describes.
    job->smdata->keyindex = PMIX_NEW(pmix_keyindex_t, tma);
    if (!job->smdata->keyindex) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }
    /* Sized to this segment's own key count, and it must be the same
     * count the estimate reserved for: the allocator behind it cannot
     * grow, so an index that rehashes here runs off the end of the
     * segment. */
    rc = pmix_keyindex_init(job->smdata->keyindex, nkeys);
    if (PMIX_SUCCESS != rc) {
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        goto out;
    }

    pmix_gds_shmem3_vout_smdata(job);
out:
    if (PMIX_SUCCESS != rc) {
        if (job->smdata->nodeinfo) {
            PMIX_RELEASE(job->smdata->nodeinfo);
        }
        if (job->smdata->appinfo) {
            PMIX_RELEASE(job->smdata->appinfo);
        }
        if (job->smdata->local_hashtab) {
            PMIX_RELEASE(job->smdata->local_hashtab);
        }
        if (job->smdata->keyindex) {
            PMIX_RELEASE(job->smdata->keyindex);
        }
    }
    return rc;
}

static pmix_status_t
shared_modex_construct(
    pmix_shmem_t *shm,
    pmix_gds_shmem3_shared_modex_data_t **out,
    pmix_gds_shmem3_alloc_ctx_t **ctx,
    size_t htsize,
    size_t nkeys,
    bool scoped
) {
    pmix_status_t rc = PMIX_SUCCESS;
    // Setup the shared information structure. It will be at the base address of
    // the shared-memory segment. The memory is already allocated, so let the
    // job know about its data located at the base of the segment.
    pmix_gds_shmem3_shared_modex_data_t *sm = shm->data_address;
    rc = alloc_ctx_new(shm, sizeof(*sm), ctx);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    *out = sm;
    pmix_tma_t *const tma = &(*ctx)->tma;
    // Now that we know the TMA, initialize smdata structures using it.
    sm->hashtab = PMIX_NEW(pmix_hash_table_t, tma);
    if (!sm->hashtab) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        return rc;
    }
    rc = pmix_hash_table_init(sm->hashtab, htsize);
    if (PMIX_SUCCESS != rc) {
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        return rc;
    }
    // A local generation keeps its PMIX_GLOBAL values apart.
    if (scoped) {
        sm->globaltab = PMIX_NEW(pmix_hash_table_t, tma);
        if (!sm->globaltab) {
            rc = PMIX_ERR_NOMEM;
            PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
            return rc;
        }
        rc = pmix_hash_table_init(sm->globaltab, htsize);
        if (PMIX_SUCCESS != rc) {
            PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
            return rc;
        }
    }

    // The indices stored in those tables are meaningless without the
    // translation, and the translation cannot be the process-global one
    // because clients do not share our numbering. Build it here, in the
    // segment, so it travels with the data it describes.
    sm->keyindex = PMIX_NEW(pmix_keyindex_t, tma);
    if (!sm->keyindex) {
        rc = PMIX_ERR_NOMEM;
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        return rc;
    }
    /* Sized to this segment's own key count - see the note in
     * job_smdata_construct(). */
    rc = pmix_keyindex_init(sm->keyindex, nkeys);
    if (PMIX_SUCCESS != rc) {
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
        return rc;
    }
    return rc;
}

static pmix_status_t
modex_smdata_construct(
    pmix_gds_shmem3_job_t *job,
    size_t htsize,
    size_t nkeys
) {
    pmix_status_t rc = shared_modex_construct(job->modex_shmem3, &job->smmodex, &job->modex_alloc,
                                              htsize, nkeys, false);
    if (PMIX_SUCCESS == rc) {
        pmix_gds_shmem3_vout_smmodex(job);
    }
    return rc;
}

/**
 * The name of a segment: unique on this host, and the same in every
 * process that holds the segment, since a client tells one generation of
 * a segment from the next by it. It names a memfd, not a file - nothing
 * is ever opened by it. Returns NULL on error.
 */
static inline const char *
get_shmem3_backing_path(
    pmix_gds_shmem3_job_t *job,
    const char *id
) {
    static char path[PMIX_PATH_MAX] = {'\0'};
    size_t nw = snprintf(
        path, PMIX_PATH_MAX, "%s-gds-%s.%s-%s.%s.%d",
        PACKAGE_NAME, PMIX_GDS_SHMEM3_NAME,
        pmix_globals.hostname, job->nspace_id, id, getpid()
    );
    if (nw >= PMIX_PATH_MAX) {
        return NULL;
    }
    return path;
}

/**
 * Returns a valid shared-memory session name or NULL on error.
 */
static inline const char *
get_shmem3_session_name(
    uint32_t session_id,
    uint32_t generation
) {
    static char name[64] = {'\0'};
    /* The generation has to be in the name, for the same reason it is in
     * a modex segment's: segment names are built from it, so two
     * segments describing one session would collide. It is also what a
     * client tells the generations apart by. */
    size_t nw = snprintf(
        name, sizeof(name), "session.%zx.%u",
        (size_t)session_id, (unsigned)generation
    );
    if (nw >= sizeof(name)) {
        return NULL;
    }
    return name;
}

/**
 * The rule to use when a segment has to place itself independently.
 *
 * See VMEM_HOLE_BIGGEST_OFFSET: the midpoint of the biggest hole is where
 * every implementation of this idea in the stack converges, so it is the
 * worst place to put something that another process also has to map.
 */
static inline pmix_vmem_hole_kind_t
segment_hole_kind(void)
{
    return pmix_gds_shmem3_offset_placement
        ? VMEM_HOLE_BIGGEST_OFFSET
        : VMEM_HOLE_BIGGEST;
}

/* How many segments a chain holds.
 *
 * Only ever asked of a chain this process publishes to, and only from
 * the progress thread, so the walk cannot race a publisher. It starts
 * from the same acquire-load a reader uses regardless - the head is
 * atomic and the nodes behind it are immutable.
 */
static size_t
chain_length(
    pmix_gds_shmem3_chain_t *chain
) {
    size_t n = 0;
    for (pmix_gds_shmem3_seg_t *seg = pmix_gds_shmem3_chain_head(chain);
         NULL != seg; seg = seg->prior) {
        n++;
    }
    return n;
}

static void
client_modex_give_up(
    pmix_gds_shmem3_job_t *job
);

/**
 * A value that differs between jobs and is the same everywhere within
 * one, used to keep concurrent jobs' segments from being placed on top
 * of each other.
 *
 * The namespace is the right thing to derive it from: it is unique
 * within the scope of the resource manager, which is exactly the scope
 * over which two jobs can be resident on a node at once, and every
 * process of a job knows it. It matters that this is a pure function of
 * the name and nothing else - a server and its clients never compare
 * notes about the address, they each compute it and are expected to
 * arrive at the same one.
 *
 * FNV-1a, because it is four lines and the requirement is only that
 * different names land in different places, not that anything is hard to
 * guess. A collision costs a failed reservation and a fall back to
 * placing segments individually, which is where we were before.
 */
static inline uint64_t
nspace_scatter(
    const char *nspace
) {
    if (NULL == nspace) {
        return 0;
    }
    return pmix_fnv1a64(PMIX_FNV1A64_INIT, nspace, strlen(nspace));
}

/**
 * Is [addr, addr+size) inside this job's arena?
 */
static inline bool
addr_in_arena(
    const pmix_gds_shmem3_job_t *job,
    uintptr_t addr,
    size_t size
) {
    if (0 == job->arena_size || 0 == size) {
        return false;
    }
    if (addr < job->arena_base || size > job->arena_size) {
        return false;
    }
    // Written as a subtraction so the sum cannot wrap.
    return (addr - job->arena_base) <= (job->arena_size - size);
}

/* Which delivery a seg blob arrived on.
 *
 * This has to be carried rather than inferred, because it decides what a
 * failed attach is allowed to do about itself and the two answers are
 * opposites.
 *
 * At INIT the client is inside PMIx_Init reading the job-info reply. A
 * segment it cannot map is answered by abandoning this module wholesale:
 * PMIX_ERR_TAKE_NEXT_OPTION travels up to fallback_to_hash(), which
 * re-points the namespace at gds/hash and re-requests the job data in that
 * module's format - which the server allows only while this is the one
 * client of the namespace, failing PMIx_Init otherwise. Dropping the tracker is part of that - nothing will
 * read it again.
 *
 * Afterwards there is no such move to make. A modex generation cannot be
 * re-delivered in another module's format, and neither can an update to
 * job or session data: both arrive on a one-way notification with no
 * re-request behind it. So a failure has to cost only the segment that
 * failed. Dropping the tracker there takes down the job and session
 * segments this client has been reading happily since PMIx_Init, so
 * pmix_gds_shmem3_fetch() then answers every lookup for its OWN
 * namespace with PMIX_ERR_INVALID_NAMESPACE - there being no tracker to
 * acquire. That is openpmix#4156, and it was fixed for the modex by
 * testing the segment id. That test was a proxy for this distinction and
 * only covered the case that had been noticed; a job or session segment
 * arriving on an update took the other arm and dropped the tracker
 * exactly as the modex used to.
 *
 * Be precise about what the APPLICATION sees, because it is not that: an
 * ordinary PMIx_Get misses locally, goes up to the server, and is
 * answered correctly, so the cost is a round trip per lookup for the
 * rest of the run. It takes PMIX_OPTIONAL - which confines the request
 * to this process - to see it at all, which is what
 * test/unit/update_attach_fail asks with and why it had to.
 */
typedef enum {
    /** The job-info reply, inside PMIx_Init. A failure may fall back. */
    PMIX_GDS_SHMEM3_ATTACH_INIT = 0,
    /** Anything described after that - a modex generation at a fence, or
     *  an update to job or session data. A failure costs one segment. */
    PMIX_GDS_SHMEM3_ATTACH_UPDATE
} pmix_gds_shmem3_attach_ctx_t;

/* Give up the list's reference to a job tracker that readers can no
 * longer find - once no read that could have found it is in progress,
 * since its destructor detaches the segments such a read is walking. */
static void
release_job_tracker(
    void *arg
) {
    pmix_gds_shmem3_job_t *job = (pmix_gds_shmem3_job_t *)arg;
    PMIX_RELEASE(job);
}

/* Take a job off the list and out of readers' reach, and retire the
 * list's reference to it. */
static void
unlist_job_tracker(
    pmix_gds_shmem3_job_t *job
) {
    pmix_gds_shmem3_component_t *const component = &pmix_mca_gds_shmem3_component;

    pmix_list_remove_item(&component->jobs, &job->super);
    if (PMIX_SUCCESS != pmix_gds_shmem3_publish_jobdir()) {
        /* The directory still names it, so it must outlive any reader:
         * keep the reference, and the job's mappings, for good. */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    pmix_gds_shmem3_retire(release_job_tracker, job);
}

/**
 * Take a job tracker off the component list and give up our reference.
 *
 * A reader on another thread may be inside the tracker right now, having
 * found it through the job directory - so the reference is retired, not
 * released, and the destructor that detaches its segments runs only
 * once no such read is in progress.
 */
static void
drop_job_tracker(
    pmix_gds_shmem3_job_t *job
) {
    /* The job has left its session: a user's copy goes with the last of
     * that user's jobs. This is said here, on the progress thread, and
     * not in the job's destructor, which runs whenever the retired
     * reference is finally given back - and leaving takes the copy off
     * the component's session list, which the progress thread walks. */
    pmix_gds_shmem3_session_leave(job->session);
    unlist_job_tracker(job);
}

/**
 * Attaches to the given shared-memory segment.
 */
static pmix_status_t
shmem3_attach(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    uintptr_t req_addr,
    pmix_gds_shmem3_attach_ctx_t ctx
) {
    pmix_status_t rc = PMIX_SUCCESS;

    pmix_shmem_t *shmem3;
    rc = pmix_gds_shmem3_get_job_shmem3_by_id(
        job, shmem3_id, &shmem3
    );
    if (PMIX_UNLIKELY(rc != PMIX_SUCCESS)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* If this address is inside the arena we reserved for the job, then
     * we are not asking for it - we are already holding it, and mapping
     * over our own reservation cannot be refused. That is the point of
     * having reserved it: the client's address space has moved on since
     * PMIx_Init, but this range has been ours the whole time. */
    const pmix_shmem_flags_t aflags =
        addr_in_arena(job, req_addr, shmem3->size)
            ? PMIX_SHMEM_MAP_OVER_RESERVATION
            : PMIX_SHMEM_MUST_MAP_AT_RADDR;

    rc = pmix_shmem_segment_attach(
        shmem3, req_addr, aflags, PMIX_GDS_SHMEM3_LAYOUT_ID
    );
    if (PMIX_UNLIKELY(pmix_gds_shmem3_force_client_attach_failure)) {
        // Testing only: pretend the fixed-address attach failed so the
        // client exercises the switch to hash. The shared "out" cleanup
        // below detaches the segment if the real attach actually succeeded.
        rc = PMIX_ERR_NOT_AVAILABLE;
    }
    if (PMIX_UNLIKELY(pmix_gds_shmem3_force_update_attach_failure &&
                      PMIX_GDS_SHMEM3_ATTACH_UPDATE == ctx &&
                      PMIX_GDS_SHMEM3_MODEX_ID != shmem3_id)) {
        /* Testing only: fail a job or session segment that arrives after
         * PMIx_Init. Neither of the parameters above can reach that -
         * force_client_attach_failure fails the init attach too, so the
         * client leaves PMIx_Init on hash, and the modex one is scoped to
         * the modex. */
        rc = PMIX_ERR_NOT_AVAILABLE;
    }
    if (PMIX_UNLIKELY(pmix_gds_shmem3_force_modex_attach_failure &&
                      PMIX_GDS_SHMEM3_MODEX_ID == shmem3_id)) {
        /* Testing only: fail just this segment. Unlike the parameter
         * above, this leaves the client on shmem3 through PMIx_Init and
         * so reaches the fence-time attach - the path that has no GDS
         * fallback to take. */
        rc = PMIX_ERR_NOT_AVAILABLE;
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        // We were given a fixed base address but could not map the segment
        // there in this process's address space -- its VM layout (ASLR,
        // what else is already mapped) differs from the process that chose
        // the address. This is not fatal: signal the framework to fall
        // back to the next GDS module (e.g. hash) for this client instead
        // of aborting PMIx_Init.
        if (PMIX_ERR_NOT_AVAILABLE == rc) {
            PMIX_GDS_SHMEM3_VOUT(
                "%s: could not attach segment at required address 0x%zx; "
                "falling back to the next GDS module",
                __func__, (size_t)req_addr
            );
            rc = PMIX_ERR_TAKE_NEXT_OPTION;
        }
        else if (PMIX_ERR_FILE_OPEN_FAILURE == rc) {
            // The server described the segment but sent no descriptor to
            // map it from. It holds the same data and answers for it,
            // applying the access rule as it does; take it from there.
            PMIX_GDS_SHMEM3_VOUT(
                "%s: no descriptor for the segment; falling back to "
                "the next GDS module", __func__
            );
            rc = PMIX_ERR_TAKE_NEXT_OPTION;
        }
        else if (PMIX_ERR_NOT_SUPPORTED == rc) {
            // The segment was written by a process that lays these
            // structures out differently than we do - most often a
            // --enable-debug build talking to a default one, since that
            // moves obj_magic_id into the front of pmix_object_t. Reading
            // it would put every field at the wrong offset, so decline the
            // segment and let this client use hash instead.
            PMIX_GDS_SHMEM3_VOUT(
                "%s: segment layout does not match ours (expected 0x%08x); "
                "falling back to the next GDS module",
                __func__, (unsigned)PMIX_GDS_SHMEM3_LAYOUT_ID
            );
            rc = PMIX_ERR_TAKE_NEXT_OPTION;
        }
        goto out;
    }
    PMIX_GDS_SHMEM3_VOUT(
        "%s: mmapd at address=0x%zx", __func__, (size_t)shmem3->hdr_address
    );
out:
    if (PMIX_SUCCESS != rc) {
        (void)pmix_shmem_segment_detach(shmem3);
        if (PMIX_GDS_SHMEM3_ATTACH_UPDATE == ctx) {
            /* Only this segment is lost. Everything else this client has
             * been reading since PMIx_Init is mapped and perfectly good,
             * so keep the tracker: dropping it took those down too, and
             * left the client answering every job-level lookup for its
             * OWN namespace with PMIX_ERR_INVALID_NAMESPACE - long after
             * the delivery that caused it. See openpmix#4156, which is
             * this failure for the modex; a job or session segment
             * arriving on an update reached it the same way, because the
             * test here used to be on the segment id rather than on how
             * the segment arrived.
             *
             * What the client loses is the shared copy of what that one
             * segment held - and it must now DECLINE to answer for that
             * realm locally, which is what the flag below arranges.
             *
             * It is tempting to think the loss takes care of itself,
             * and this comment used to say so: a chain the segment was
             * never added to does not answer for its keys, so the miss
             * goes to the server like any other. That is true only of a
             * key the segment INTRODUCED. An update mostly carries keys
             * whose values CHANGED, and for those the older segment is
             * still on the chain and still answers - job_fetch() stops
             * at the newest segment holding the key. So the client did
             * not miss; it returned the value the missed segment had
             * been published to replace, with PMIX_SUCCESS, for the
             * rest of the run, while every peer that mapped the segment
             * read the new one. A silent wrong answer, and a divergence
             * between processes on one node.
             *
             * Clearing the status is what leaves a later generation -
             * or a later update - free to attach cleanly. */
            if (PMIX_GDS_SHMEM3_SESSION_ID == shmem3_id) {
                if (NULL != job->session) {
                    job->session->chain_incomplete = true;
                }
            }
            else if (PMIX_GDS_SHMEM3_MODEX_ID == shmem3_id) {
                /* The modex has a flag of its own. Setting the job's
                 * here, as this used to, made every NULL-key read of the
                 * job's own data go to the server for the rest of the
                 * run - nothing but a job or session delivery clears
                 * it - while modex reads went on answering from a chain
                 * missing this generation. */
                client_modex_give_up(job);
                job->modex_build_whole = false;
            }
            else if (PMIX_GDS_SHMEM3_LOCAL_ID == shmem3_id) {
                /* A missed local generation costs only speed - see
                 * pmix_gds_shmem3_job_t.local_build_whole - so there is
                 * nothing to decline. */
                job->local_build_whole = false;
            }
            else {
                job->chain_incomplete = true;
            }
            pmix_gds_shmem3_clearall_status(job, shmem3_id);
        }
        else {
            /* Inside PMIx_Init. The caller is about to switch this peer
             * to another module and re-request its job data, so nothing
             * will read this tracker again. */
            drop_job_tracker(job);
        }
    }
    else {
        pmix_gds_shmem3_set_status(
            job, shmem3_id, PMIX_GDS_SHMEM3_ATTACHED
        );
    }
    return rc;
}

static inline pmix_status_t
init_client_side_sm_data(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id
) {
    switch (shmem3_id) {
        case PMIX_GDS_SHMEM3_JOB_ID:
            job->smdata = job->shmem3->data_address;
            pmix_gds_shmem3_vout_smdata(job);
            break;
        case PMIX_GDS_SHMEM3_SESSION_ID:
            job->session->smdata = job->session->shmem3->data_address;
            pmix_gds_shmem3_vout_smsession(job->session);
            break;
        case PMIX_GDS_SHMEM3_MODEX_ID:
            job->smmodex = job->modex_shmem3->data_address;
            pmix_gds_shmem3_vout_smmodex(job);
            break;
        case PMIX_GDS_SHMEM3_LOCAL_ID:
            job->smlocal = job->local_shmem3->data_address;
            break;
        case PMIX_GDS_SHMEM3_INVALID_ID:
        default:
            PMIX_ERROR_LOG(PMIX_ERROR);
            abort();
            return PMIX_ERROR;
    }
    // Segment is ready for use by the client.
    pmix_gds_shmem3_set_status(job, shmem3_id, PMIX_GDS_SHMEM3_READY_FOR_USE);

    /* A modex generation becomes visible to this process's readers here,
     * whole - the same discipline the server follows. Until now it was
     * described only by the build fields, which no reader consults. */
    if (PMIX_GDS_SHMEM3_MODEX_ID == shmem3_id) {
        return publish_modex_generation(job);
    }
    if (PMIX_GDS_SHMEM3_LOCAL_ID == shmem3_id) {
        return publish_local_generation(job);
    }
    if (PMIX_GDS_SHMEM3_SESSION_ID == shmem3_id) {
        return pmix_gds_shmem3_publish_session_segment(job->session);
    }
    /* Only the job segment is left: the switch above abort()s on any
     * other id, so there is no fourth case to fall through to. */
    return pmix_gds_shmem3_publish_job_segment(job);
}

static pmix_status_t
shmem3_segment_attach_and_init(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_unpacked_seg_blob_t *seginfo,
    pmix_gds_shmem3_attach_ctx_t ctx
) {
    pmix_status_t rc = PMIX_SUCCESS;

    pmix_shmem_t *shmem3;
    rc = pmix_gds_shmem3_get_job_shmem3_by_id(
        job, seginfo->smid, &shmem3
    );
    if (PMIX_UNLIKELY(rc != PMIX_SUCCESS)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    // Initialize the segment path.
    const size_t buffmax = sizeof(shmem3->backing_path);
    pmix_string_copy(shmem3->backing_path, seginfo->seg_path, buffmax);
    // Initialize the segment size.
    shmem3->size = seginfo->seg_size;
    /* And what to map it from, which the handle now owns: it is closed
     * once the segment is mapped, or with the handle */
    if (0 <= shmem3->fd) {
        (void)close(shmem3->fd);
    }
    shmem3->fd = seginfo->seg_fd;
    seginfo->seg_fd = -1;

    const uintptr_t req_addr = (uintptr_t)seginfo->seg_hadr;
    rc = shmem3_attach(job, seginfo->smid, req_addr, ctx);
    if (PMIX_UNLIKELY(rc != PMIX_SUCCESS)) {
        return rc;
    }
    // Now we can safely initialize our shared data structures.
    rc = init_client_side_sm_data(job, seginfo->smid);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        /* Undo the attach. Leaving it mapped and marked ready leaves
         * this handle claiming a segment nothing finished setting up -
         * and pmix_shmem_segment_attach() refuses a handle that is
         * already attached, so the NEXT delivery of this segment kind
         * could never map either. One failed allocation would cost the
         * rest of the run's deliveries rather than this one. */
        (void)pmix_shmem_segment_detach(shmem3);
        pmix_gds_shmem3_clearall_status(job, seginfo->smid);
        return rc;
    }
    /* We are a reader of this segment, so take write access away and let
     * the MMU keep us honest. Everything here is either read in place or
     * copied out; the one thing that used to write was a hash-table
     * lookup recording the table's key type, which no longer does so for
     * a TMA table.
     *
     * This is worth more than the assertion it replaces. A stray write
     * from a reader does not hurt the reader - it corrupts a structure
     * some *other* process is walking, and surfaces there, later, as
     * something that looks nothing like its cause. Protected, it is a
     * SIGSEGV on the instruction responsible.
     *
     * A failure here is not fatal: the segment is perfectly readable
     * either way, we simply do not get the guard. Say so and carry on
     * rather than failing an attach that otherwise succeeded. */
    if (PMIX_SUCCESS != pmix_shmem_segment_protect_data(shmem3)) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: could not drop write access to %s (continuing read-write)",
            __func__, shmem3->backing_path
        );
    }
    return rc;
}

/**
 * Reserve this job's address-space arena.
 *
 * Called by the server once, before it creates the first of the job's
 * segments, and mirrored by each client the first time it is told about
 * the arena - which is inside PMIx_Init, while the client's address space
 * is still close to empty and a fixed address is still easy to come by.
 * That timing is the whole idea: the address a client will need at fence
 * time, when it is full of MPI, is claimed while it is not.
 *
 * A failure here is not one: without an arena every segment places itself
 * as it did before, which is what the caller does anyway when the arena
 * cannot hold what it is asked for.
 */
static void
arena_reserve(
    pmix_gds_shmem3_job_t *job,
    size_t job_segsize
) {
    if (0 == pmix_gds_shmem3_arena_slot_size) {
        // Explicitly disabled.
        return;
    }
    if (0 != job->arena_size) {
        // Already have one.
        return;
    }

    /* Ask what the segment will actually occupy, rather than assuming it
     * is the size we asked for: a segment maps a page of header ahead of
     * its data. Carving to the requested size instead left every segment
     * overlapping the next by that page. */
    /* Room for the job's own segment AND for the ones a host publishes
     * later by adding to a registered job. Sizing this for exactly one -
     * which the job's own then filled - meant every later job segment
     * was placed from the server's own address map and offered to
     * clients at an address nothing had reserved. */
    size_t job_slots = pmix_gds_shmem3_arena_job_slots;
    if (0 == job_slots) {
        job_slots = 1;
    }
    const size_t one_static = pmix_shmem_utils_segment_footprint(job_segsize);
    if (one_static > SIZE_MAX / job_slots) {
        return;
    }
    const size_t statics = one_static * job_slots;
    size_t slot = pmix_shmem_utils_pad_to_page(
        pmix_gds_shmem3_arena_slot_size
    );
    /* A job whose job-level data alone exceeds the configured slot is
     * one whose modex will not be small either. Do not hand it slots it
     * is guaranteed to overflow. */
    if (slot < one_static) {
        slot = one_static;
    }

    /* One slot per modex generation that can be mapped at once: the
     * chain's max_generations and the one being built behind them. The
     * bitmap in arena_alloc_modex() is what caps it at 32. */
    size_t slots = pmix_gds_shmem3_arena_modex_slots;
    if (0 == slots) {
        return;
    }
    /* The local chain takes its generations from the same slots, so
     * reserve as many again for it. The reservation commits no memory. */
    slots *= 2;
    if (slots > 32) {
        slots = 32;
    }
    // Guard the arithmetic rather than trust two tunables to be sane.
    if (slot > (SIZE_MAX - statics) / slots) {
        return;
    }
    const size_t total = statics + (slots * slot);

    uintptr_t base = 0;
    if (PMIX_SUCCESS != pmix_vmem_reserve(segment_hole_kind(),
                                          nspace_scatter(job->nspace_id),
                                          total, &base)) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: could not reserve a %zu B arena for namespace=%s; "
            "segments will be placed individually",
            __func__, total, job->nspace_id
        );
        return;
    }
    job->arena_base = base;
    job->arena_size = total;
    job->arena_static_used = 0;
    job->arena_slot_bytes = slot;
    job->arena_slots = slots;

    PMIX_GDS_SHMEM3_VOUT(
        "%s: reserved arena [0x%zx, 0x%zx) (%zu B, %zu slots of %zu B) "
        "for namespace=%s",
        __func__, (size_t)base, (size_t)(base + total), total, slots, slot,
        job->nspace_id
    );
}

/**
 * Hand out arena space for a segment that lives as long as the job does.
 *
 * Returns false if there is no arena or it cannot hold this, in which
 * case the caller places the segment the old way.
 */
static bool
arena_alloc_static(
    pmix_gds_shmem3_job_t *job,
    size_t size,
    uintptr_t *addr
) {
    if (0 == job->arena_size || 0 == job->arena_slots) {
        return false;
    }
    const size_t statics =
        job->arena_size - (job->arena_slots * job->arena_slot_bytes);
    if (size > statics - job->arena_static_used) {
        return false;
    }
    *addr = job->arena_base + job->arena_static_used;
    job->arena_static_used += size;
    return true;
}

/**
 * Where the modex slots begin - everything below this is the static
 * region the job segment came out of.
 */
static inline uintptr_t
arena_modex_base(
    const pmix_gds_shmem3_job_t *job
) {
    return job->arena_base + job->arena_size
           - (job->arena_slots * job->arena_slot_bytes);
}

/**
 * Mark the slot a mapped segment occupies, if it is in the arena.
 */
static inline void
note_slot_in_use(
    const pmix_gds_shmem3_job_t *job,
    const pmix_shmem_t *shmem3,
    uint32_t *inuse
) {
    if (NULL == shmem3 || !shmem3->attached || NULL == shmem3->hdr_address) {
        return;
    }
    const uintptr_t addr = (uintptr_t)shmem3->hdr_address;
    const uintptr_t mbase = arena_modex_base(job);

    if (addr < mbase || addr >= job->arena_base + job->arena_size) {
        // Placed outside the arena; owns no slot.
        return;
    }
    *inuse |= (uint32_t)1 << ((addr - mbase) / job->arena_slot_bytes);
}

/* note_slot_in_use() as a pmix_gds_shmem3_retired_visit() callback */
static void
note_retired_slot(
    pmix_gds_shmem3_job_t *job,
    pmix_shmem_t *shmem3,
    void *ctx
) {
    note_slot_in_use(job, shmem3, (uint32_t *)ctx);
}

/**
 * Hand out an arena slot for a new modex generation.
 *
 * A generation cannot simply take the slot before last. It used to be
 * true that at most one was live at a time, and this alternated between
 * two slots on that basis; it stopped being true when a contribution
 * became able to carry only what changed. A delta generation leaves
 * every generation before it mapped and answerable on job->modex_chain,
 * so the slot each of those sits in is still in use, and writing over
 * one would take away data nothing else holds a copy of.
 *
 * So read the occupancy off the segments themselves - the build slots,
 * every generation on the two chains, and every generation a whole one
 * replaced that a read may still be walking - rather than keeping a
 * count. Deriving it means there is no allocation tally to be left stale
 * by a path that releases a generation without telling us. A chain
 * holds at most pmix_gds_shmem3_max_generations, so the walk is short.
 *
 * Returns false when every slot is taken, which is not an error: the
 * caller places the generation outside the arena exactly as it would
 * have without one.
 */
static bool
arena_alloc_modex(
    pmix_gds_shmem3_job_t *job,
    size_t size,
    uintptr_t *addr
) {
    uint32_t inuse = 0;

    if (0 == job->arena_size || 0 == job->arena_slots) {
        return false;
    }
    if (size > job->arena_slot_bytes) {
        return false;
    }

    /* Give back whatever retired generation no read is still walking,
     * so its slot is free - without waiting for one that is. */
    (void)pmix_gds_shmem3_reclaim();

    /* The local chain draws on the same slots - see "Local data" in
     * shmem3.rst - so both chains and both build slots are occupancy. */
    note_slot_in_use(job, job->modex_shmem3, &inuse);
    for (pmix_gds_shmem3_seg_t *seg =
             pmix_gds_shmem3_chain_head(&job->modex_chain);
         NULL != seg; seg = seg->prior) {
        note_slot_in_use(job, seg->shmem3, &inuse);
    }
    note_slot_in_use(job, job->local_shmem3, &inuse);
    for (pmix_gds_shmem3_seg_t *seg =
             pmix_gds_shmem3_chain_head(&job->local_chain);
         NULL != seg; seg = seg->prior) {
        note_slot_in_use(job, seg->shmem3, &inuse);
    }
    pmix_gds_shmem3_retired_visit(job, note_retired_slot, &inuse);

    for (size_t slot = 0; slot < job->arena_slots; ++slot) {
        if (0 == (inuse & ((uint32_t)1 << slot))) {
            *addr = arena_modex_base(job) + (slot * job->arena_slot_bytes);
            return true;
        }
    }
    PMIX_GDS_SHMEM3_VOUT(
        "%s: all %zu modex slots are in use for namespace=%s; placing "
        "generation %u outside the arena",
        __func__, job->arena_slots, job->nspace_id, job->modex_generation
    );
    return false;
}

/* The largest footprint a segment may have, and what sets it: the
 * max_segment_size parameter if it is set, else the node's physical
 * memory - and never past the file-size limit, since growing a memfd
 * beyond that raises SIGXFSZ, which ends the process. SIZE_MAX if
 * nothing can be found to bound it. */
static size_t
segment_size_ceiling(
    const char **what
) {
    size_t ceiling = SIZE_MAX;
    struct rlimit rl;

    *what = "no limit";
    if (0 < pmix_gds_shmem3_max_segment_size) {
        ceiling = pmix_gds_shmem3_max_segment_size;
        *what = "the gds_shmem3_max_segment_size parameter";
    }
    else {
        const long pages = sysconf(_SC_PHYS_PAGES);
        const long psize = sysconf(_SC_PAGE_SIZE);
        if (0 < pages && 0 < psize &&
            (size_t)pages <= SIZE_MAX / (size_t)psize) {
            ceiling = (size_t)pages * (size_t)psize;
            *what = "the node's physical memory";
        }
    }
    if (0 == getrlimit(RLIMIT_FSIZE, &rl) && RLIM_INFINITY != rl.rlim_cur &&
        (uintmax_t)rl.rlim_cur < (uintmax_t)ceiling) {
        ceiling = (size_t)rl.rlim_cur;
        *what = "the process's file-size limit (RLIMIT_FSIZE)";
    }
    return ceiling;
}

/* Data stored in one go that is worth handing the heap back for. Less than
 * this and what is left behind is not worth the walk over the heap. */
#define PMIX_GDS_SHMEM3_LARGE_STORE ((size_t)16 * 1024 * 1024)

/* Give the system back the heap that storing "nbytes" of data left free.
 *
 * Those bytes reached us in messages and were unpacked into the heap
 * before they were copied into a segment, and the C library keeps what
 * is freed for the next request. After a large store that can be twice
 * what the segment holds, for as long as the process lives. Only the
 * modex and local stores call this: the others are rare. */
static void
return_freed_memory(
    size_t nbytes
) {
#ifdef HAVE_MALLOC_TRIM
    if (PMIX_GDS_SHMEM3_LARGE_STORE <= nbytes) {
        (void)malloc_trim(0);
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(nbytes);
#endif
}

/* How many bytes of data a segment has room for */
static size_t
segment_capacity(
    const pmix_shmem_t *shmem3
) {
    const size_t header = pmix_shmem_utils_segment_footprint(0);

    return (NULL == shmem3 || shmem3->size < header) ? 0 : shmem3->size - header;
}

/* The size to build a segment at. Every build asks here first, so this is
 * the one place that decides it.
 *
 * "estimate" is the most the data is expected to need, and is generous:
 * the segment is cut to what was used before it is published, so the
 * excess costs nothing but the address space, briefly. "likely" is nearer
 * what it will need. "tried" is the capacity of the segment that has just
 * proved too small (segment_capacity()), or zero for the first build.
 *
 * - The first build of a modex or local generation is kept to an arena
 *   slot when the data is likely to fit one, even if the estimate would
 *   not: a slot's address is one every client can map at.
 * - Each build after that is at least twice the size of the one before.
 * - None is larger than the ceiling. An estimate past it is built at the
 *   ceiling, since it says nothing about whether the data fits; only when
 *   a segment that size has been filled is the data refused. */
static pmix_status_t
segment_build_size(
    const pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    size_t estimate,
    size_t likely,
    size_t tried,
    size_t *size
) {
    const char *what;
    const size_t ceiling = segment_size_ceiling(&what);
    const size_t header = pmix_shmem_utils_segment_footprint(0);
    const size_t page = pmix_shmem_utils_pad_to_page(1);
    size_t most = 0, want = estimate;

    if (PMIX_UNLIKELY(SIZE_MAX == header || SIZE_MAX == page)) {
        return PMIX_ERROR;
    }
    if (ceiling > header) {
        most = (ceiling - header) / page * page;
    }
    if (0 == most || tried >= most) {
        PMIX_GDS_SHMEM3_OUT(
            "the %s segment for namespace=%s would need more than the "
            "%zu B allowed by %s; its data is not stored",
            get_shmem3_id_name(shmem3_id), job->nspace_id, ceiling, what
        );
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    if (0 < tried) {
        const size_t twice = (tried > SIZE_MAX / 2) ? SIZE_MAX : 2 * tried;
        want = (want > twice) ? want : twice;
    }
    else if ((PMIX_GDS_SHMEM3_MODEX_ID == shmem3_id ||
              PMIX_GDS_SHMEM3_LOCAL_ID == shmem3_id) &&
             0 != job->arena_size && header < job->arena_slot_bytes) {
        const size_t slot = job->arena_slot_bytes - header;
        if (want > slot && likely <= slot) {
            want = slot;
        }
    }
    if (want > most) {
        want = most;
    }
    /* never nothing, or a full one would say no size had been tried */
    *size = (want < page) ? page : want;
    return PMIX_SUCCESS;
}

/**
 * Create and attach to a shared-memory segment, of a size
 * segment_build_size() gave.
 */
static pmix_status_t
shmem3_segment_create_and_attach(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    const char *segment_name,
    size_t segment_size
) {
    pmix_status_t rc = PMIX_SUCCESS;
    // Pad given size to fill remaining space on the last page.
    const size_t real_segsize = pmix_shmem_utils_pad_to_page(segment_size);
    // The segment's name, unique on this host.
    const char *segment_path = get_shmem3_backing_path(job, segment_name);
    if (PMIX_UNLIKELY(!segment_path)) {
        rc = PMIX_ERROR;
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    PMIX_GDS_SHMEM3_VOUT(
        "%s: segment name is %s (size=%zd B)",
        __func__, segment_path, real_segsize
    );
    // Get a handle to the appropriate shmem3.
    pmix_shmem_t *shmem3;
    rc = pmix_gds_shmem3_get_job_shmem3_by_id(job, shmem3_id, &shmem3);
    if (PMIX_UNLIKELY(rc != PMIX_SUCCESS)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    /* A build that failed hands its slot a new, empty handle; if that
     * allocation failed too, the slot has none. */
    if (PMIX_UNLIKELY(NULL == shmem3)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    // Create a shared-memory segment backing store at the given path.
    rc = pmix_shmem_segment_create(
        shmem3, real_segsize, segment_path, PMIX_GDS_SHMEM3_LAYOUT_ID
    );
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    // Place the segment. Out of the job's arena where it fits, because a
    // reserved address is one every client can be sure of holding too;
    // otherwise from a hole located here and now, which is what the arena
    // exists to avoid having to do.
    //
    // Carve by what the mapping will occupy, not by what we asked to
    // store: pmix_shmem_segment_create() put a page of header in front of
    // it, and shmem3->size below reports the larger number.
    const size_t mapped_size = pmix_shmem_utils_segment_footprint(
        real_segsize
    );
    uintptr_t arena_addr = 0;
    bool from_arena;
    switch (shmem3_id) {
        case PMIX_GDS_SHMEM3_SESSION_ID:
            /* Never out of this job's arena. The session's segment is
             * released with the session object, which can outlive this
             * job and be held by other jobs, while job_destruct() unmaps
             * the arena wholesale - so a session placed inside it would
             * go away under a live holder.
             *
             * This is stated rather than left to fall out. The static
             * region now holds several job segments (see
             * arena_job_slots), so a session segment WOULD fit in it -
             * arithmetic no longer refuses what the teardown requires,
             * and this arm is the only thing that does. */
            from_arena = false;
            break;
        case PMIX_GDS_SHMEM3_MODEX_ID:
        case PMIX_GDS_SHMEM3_LOCAL_ID:
            from_arena = arena_alloc_modex(job, mapped_size, &arena_addr);
            break;
        default:
            from_arena = arena_alloc_static(job, mapped_size, &arena_addr);
            break;
    }

    if (from_arena) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: %s placed in arena at address=0x%zx",
            __func__, segment_name, (size_t)arena_addr
        );
        rc = pmix_shmem_segment_attach(
            shmem3, arena_addr, PMIX_SHMEM_MAP_OVER_RESERVATION,
            PMIX_GDS_SHMEM3_LAYOUT_ID
        );
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            // Mapping over our own reservation cannot lose a race for the
            // address, so this is a real failure, not a lost hole.
            PMIX_ERROR_LOG(rc);
            goto out_release;
        }
    }
    else {
        // Find a hole in virtual memory and attach the segment there.
        //
        // The hole is located by scanning /proc/self/maps and is then claimed
        // by a separate mmap(); those two steps are not atomic. PMIx runs its
        // internal work on a single progress thread, so PMIx never races
        // itself here -- but the address space is process-wide, so other
        // activity in the process can take the located hole in between:
        // another thread, the dynamic loader (dlopen as components/namespaces
        // come up), the C allocator growing an arena via mmap, or
        // AddressSanitizer's own mappings. This is rare in general but
        // considerably more likely under ASAN and during MPI_Comm_spawn.
        // Because the server chooses this address (clients are later told
        // whichever one we land on), recover from a lost hole by selecting a
        // new one and retrying rather than failing the spawned job's
        // PMIx_Init.
        //
        // Note what this retry cannot do anything about: it re-picks an
        // address that is free *here*, and the client that has to map at the
        // same one is a different process. That is the failure the arena
        // above addresses, and reaching this path means we are back to
        // hoping - which is why the placement rule matters here most.
        //
        // Bypass shmem3_attach() here: on a failed map it reports a
        // client-style address mismatch and tears the job down, which is
        // wrong for the server, which chose the address and can simply try
        // another hole.
        enum { MAX_ATTACH_ATTEMPTS = 16 };
        /* Spread by namespace here too, for the same reason the arena
         * does. Segment id and attempt go into it as well: without them
         * this job's three segments would each be pointed at one address
         * and a retry would keep naming the one it just lost. */
        const uint64_t scatter =
            nspace_scatter(job->nspace_id) + (uint64_t)shmem3_id;
        for (int attempt = 1; ; ++attempt) {
            size_t base_addr = 0;
            rc = pmix_vmem_find_hole_scattered(
                segment_hole_kind(), scatter + (uint64_t)attempt,
                &base_addr, real_segsize
            );
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                goto out_release;
            }
            PMIX_GDS_SHMEM3_VOUT(
                "%s: %s found vmhole at address=0x%zx (attempt %d)",
                __func__, segment_name, base_addr, attempt
            );
            rc = pmix_shmem_segment_attach(
                shmem3, (uintptr_t)base_addr, PMIX_SHMEM_MUST_MAP_AT_RADDR,
                PMIX_GDS_SHMEM3_LAYOUT_ID
            );
            if (PMIX_LIKELY(PMIX_SUCCESS == rc)) {
                break;
            }
            // Only the "could not map at the requested address" case is
            // retryable; pmix_shmem_segment_attach() already detached its
            // failed attempt.
            if (PMIX_ERR_NOT_AVAILABLE != rc ||
                attempt >= MAX_ATTACH_ATTEMPTS) {
                PMIX_ERROR_LOG(rc);
                goto out_release;
            }
        }
    }
    pmix_gds_shmem3_set_status(job, shmem3_id, PMIX_GDS_SHMEM3_ATTACHED);
out:
    if (PMIX_SUCCESS == rc) {
        // I created it, so note that it is mine.
        pmix_gds_shmem3_set_status(
            job, shmem3_id, PMIX_GDS_SHMEM3_MINE
        );
    }
    return rc;
out_release:
    /* Let go of the failed segment. It is a memfd, never sealed, so what
     * holds its memory is the handle's descriptors: closing them gives it
     * back, rather than leaving it held for as long as the handle sits in
     * its slot. */
    (void)pmix_shmem_segment_detach(shmem3);
    if (0 <= shmem3->fd) {
        (void)close(shmem3->fd);
        shmem3->fd = -1;
    }
    if (0 <= shmem3->wfd) {
        (void)close(shmem3->wfd);
        shmem3->wfd = -1;
    }

    /* The tracker stays, whichever build this was.
     *
     * After registration a job's clients are attached and reading - a
     * modex generation, a session update and an addition to a registered
     * job all build on such a job - and dropping the tracker would take
     * away the job and session segments they have held since PMIx_Init:
     * that is openpmix#4156 again, by way of a transient failure (no VM
     * hole found) rather than a client that could not map.
     *
     * During registration the caller is still using the tracker: it gives
     * back its build slots (release_registration_build()) and may build
     * again. A registration that fails for good leaves the tracker with an
     * empty job chain, which is what the next client to connect looks for
     * to build the job data again - see server_register_job_info(). */
    return rc;
}

static pmix_status_t
module_init(
    pmix_info_t info[],
    size_t ninfo
) {
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);
    PMIX_GDS_SHMEM3_VVOUT_HERE();

    /* Every segment is a memfd, sealed once it is written, and only a
     * server or launcher makes them. Where that cannot be done - an old
     * kernel, or a sandbox that blocks memfd or /proc - this module is
     * not used at all, and the data is kept in another one: there is no
     * unsealed way to hand a segment out. A client or tool only maps the
     * descriptors it is handed, which needs none of that, so it does not
     * ask. */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) ||
        PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        pmix_status_t rc = pmix_shmem_probe();
        if (PMIX_SUCCESS != rc) {
            pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                                "gds:shmem3: segments cannot be made here (%s): not used",
                                PMIx_Error_string(rc));
            return PMIX_ERR_NOT_SUPPORTED;
        }
    }

    PMIX_CONSTRUCT(&pmix_mca_gds_shmem3_component.jobs, pmix_list_t);
    PMIX_CONSTRUCT(&pmix_mca_gds_shmem3_component.retired, pmix_list_t);
    atomic_init(&pmix_mca_gds_shmem3_component.jobdir, NULL);
    atomic_init(&pmix_mca_gds_shmem3_component.epoch, 0);
    atomic_init(&pmix_mca_gds_shmem3_component.readers[0], 0);
    atomic_init(&pmix_mca_gds_shmem3_component.readers[1], 0);
    PMIX_CONSTRUCT(&pmix_mca_gds_shmem3_component.sessions, pmix_list_t);
    return PMIX_SUCCESS;
}

static void
module_finalize(void)
{
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    /* No read can be in progress once the library is finalizing, so what
     * is retired can all go now - and has to go before the jobs, since
     * some of it holds a reference on one. */
    pmix_gds_shmem3_reclaim_wait();
    free(atomic_exchange(&pmix_mca_gds_shmem3_component.jobdir, NULL));
    PMIX_DESTRUCT(&pmix_mca_gds_shmem3_component.retired);
    /* Jobs first: each holds a reference on its session, so this is what
     * lets the session list's own references be the last ones out. */
    PMIX_LIST_DESTRUCT(&pmix_mca_gds_shmem3_component.jobs);
    /* Any session the host never deregistered. Finalize is the backstop
     * for those, not the intended path - see del_session(). */
    PMIX_LIST_DESTRUCT(&pmix_mca_gds_shmem3_component.sessions);
}

static pmix_status_t
assign_module(
    pmix_info_t *info,
    size_t ninfo,
    int *priority
) {
    static const int max_priority = 100;
    *priority = PMIX_GDS_SHMEM3_DEFAULT_PRIORITY;
    // The incoming info always overrides anything in the
    // environment as it is set by the application itself.
    bool specified = false;
    for (size_t n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GDS_MODULE)) {
            char **options = NULL;
            // The directive comes from the application or the environment,
            // so it may be malformed - a non-string value, or a string
            // that splits to nothing. Neither names us, but neither is a
            // request for somebody else either, so keep the default bid.
            if (PMIX_STRING != info[n].value.type ||
                NULL == info[n].value.data.string) {
                break;
            }
            options = PMIx_Argv_split(info[n].value.data.string, ',');
            if (NULL == options) {
                break;
            }
            specified = true; // They specified who they want.
            if (0 <= PMIx_Argv_idx(options, PMIX_GDS_SHMEM3_NAME)) {
                // They specifically asked for us.
                *priority = max_priority;
            }
            PMIx_Argv_free(options);
            break;
        }
    }
    // If they don't want us, then disqualify ourselves.
    if (specified && *priority != max_priority) {
        *priority = 0;
    }
    return PMIX_SUCCESS;
}

static pmix_status_t
server_cache_job_info(
    struct pmix_namespace_t *ns,
    pmix_info_t info[],
    size_t ninfo
) {
    PMIX_HIDE_UNUSED_PARAMS(ns, info, ninfo);
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    // We don't support this operation.
    return PMIX_ERR_NOT_SUPPORTED;
}

/**
 * Create the job's segment, and the session's if this job is the first
 * to describe its session. job_tried and session_tried are the
 * capacities of the segments an earlier build filled, or zero - see
 * segment_build_size().
 */
static pmix_status_t
prepare_shmem3_stores_for_local_job_data(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_packed_local_job_info_t *pji,
    size_t job_tried,
    size_t session_tried
) {
    pmix_status_t rc = PMIX_SUCCESS;
    static const float fluff = 3.0;
    const size_t kvsize = (sizeof(pmix_kval_t) + sizeof(pmix_value_t));
    // Elements the table needs - one per rank it will hold.
    const size_t htsize = pji->hash_table_size;
    // Key/value pairs those elements hold between them. The table is
    // sized by the first number and its contents by this one; they are
    // not interchangeable, and using htsize for both is what made the
    // table thousands of times larger than it had to be.
    const size_t nkvals = pji->nkvals;
    // Calculate a rough estimate on the amount of storage required to store the
    // values associated with the pmix_gds_shmem3_shared_job_data_t. Err on the
    // side of overestimation.
    size_t estimate = sizeof(*job->smdata);
    // We need to store a hash table in the shared-memory segment, so calculate
    // a rough estimate on the memory required for its storage.
    estimate += sizeof(pmix_hash_table_t);
    estimate += pmix_hash_table_sizeof_storage(htsize);
    // Each element points at a per-rank structure with its own arrays.
    estimate += htsize * pmix_hash_sizeof_proc_storage();
    // Add a little extra to compensate for the value storage requirements. Here
    // we add an additional storage space for each key/value pair.
    estimate += nkvals * kvsize;
    /* The keyindex that translates the indices in that table lives in
     * this segment too, sized for the key count we pass to
     * pmix_keyindex_init() below - the two have to agree, since the
     * allocator cannot grow. On top of that each distinct key costs a
     * record and three copies of its own string. Bound the entry count
     * by nkvals - the real number of distinct keys is normally far
     * smaller, which is why the index is sized rather than fixed.
     *
     * The key *lengths* are bounded by the data, not by PMIX_MAX_KEYLEN:
     * every one of these keys arrived in the buffer we just packed, so
     * their strings cannot total more than it holds. Reserving the
     * 511-byte maximum for each instead made this term alone dwarf the
     * payload it was protecting.
     *
     * Leaving this out is not a slow leak: the TMA behind the segment
     * is a bump allocator with nowhere to grow, so every registration
     * would run off the end of its segment and be built again at twice
     * the size - see server_register_new_job_info(). */
    estimate += pmix_keyindex_sizeof_storage(nkvals);
    estimate += nkvals * pmix_hash_sizeof_key_entry(0);
    /* Three copies per registered key, plus the copy newkval() strdups
     * for every value that lands on a list rather than in the table. */
    estimate += 4 * pji->packed_size;
    // Finally add the data size contribution, plus a little extra.
    estimate += pji->packed_size;
    // Include some extra fluff that empirically seems reasonable.
    estimate *= fluff;
    // Adjust (increase or decrease) segment size by the given parameter size.
    estimate *= pmix_gds_shmem3_segment_size_multiplier;
    size_t seg_size;
    rc = segment_build_size(
        job, PMIX_GDS_SHMEM3_JOB_ID, estimate, estimate, job_tried, &seg_size);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        return rc;
    }
    /* Reserve this job's address space before placing anything in it.
     * Everything below, and every modex this job ever produces, is then
     * carved from a range that clients will hold too - which is what a
     * fixed-address attach needs and cannot otherwise be given, because
     * the client that has to honor it does not exist yet. */
    arena_reserve(job, seg_size);
    // Create and attach to the shared-memory segment associated with this job.
    // This will be the backing store for data associated with static, read-only
    // data shared between the server and its clients.
    rc = shmem3_segment_create_and_attach(
        job, PMIX_GDS_SHMEM3_JOB_ID, "jobdata", seg_size);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* Now the session. A named session is shared: point this job at the
     * one object every job in that session holds, creating it if this is
     * the first to describe it. An unnamed one (UINT32_MAX) stays the
     * private object the job was constructed with. */
    if (NULL == pmix_gds_shmem3_get_session_tracker(
                    job, pji->session_id, true)) {
        rc = PMIX_ERR_NOT_FOUND;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* A session that already has a published segment is one another job
     * in the same session put there. Nothing more to do: this job now
     * describes that segment to its clients rather than making a second
     * copy of it.
     *
     * Ask the CHAIN, not the build slot - the slot is emptied when a
     * segment is published, so it says nothing about what the session
     * already holds. */
    if (NULL != pmix_gds_shmem3_chain_head(&job->session->segments)) {
        return job_smdata_construct(job, htsize, pji->nkvals);
    }

    /* Note that we recycle the estimate calculated above because we
     * know that it will be at least as big as we need for this session
     * information. */
    rc = segment_build_size(
        job, PMIX_GDS_SHMEM3_SESSION_ID, estimate, estimate, session_tried,
        &seg_size);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        return rc;
    }
    const char *session_name =
        get_shmem3_session_name(pji->session_id, 0);
    if (PMIX_UNLIKELY(!session_name)) {
        rc = PMIX_ERROR;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    rc = shmem3_segment_create_and_attach(
        job, PMIX_GDS_SHMEM3_SESSION_ID, session_name, seg_size);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    // Construct shared-memory data structures for job and session.
    rc = job_smdata_construct(job, htsize, pji->nkvals);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, pmix_gds_shmem3_get_job_tma(job));
        return rc;
    }

    rc = session_smdata_construct(job, pji->session_id);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, pmix_gds_shmem3_get_session_tma(job));
        return rc;
    }

    /* If the host described this session through
     * PMIx_server_register_session, that description has been waiting for
     * a segment to live in - a session can be registered before any job
     * is running in it, and the segment is placed in, and named after, a
     * job. This is the first job, so write it now. What the job's own
     * session array adds or changes was merged into it before the build
     * began - see merge_own_session_array(). */
    if (NULL != job->session->sinfo && !job->session->described) {
        pmix_value_t sval;
        rc = pmix_gds_base_wrap_session_info(
            job->session->id, job->session->sinfo, job->session->nsinfo, &sval
        );
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        rc = pmix_gds_shmem3_store_session_array(job, &sval);
        pmix_gds_base_release_session_info(&sval);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_GDS_SHMEM3_ERROR_LOG(rc, pmix_gds_shmem3_get_session_tma(job));
        }
    }
    return rc;
}

/* Describe one segment into buffer, and put a copy of its read-only
 * descriptor on msg - the message the description will travel in -
 * recording where in msg's list it went. */
static inline pmix_status_t
pack_shmem3_connection_info(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_seg_t *which,
    pmix_peer_t *peer,
    pmix_buffer_t *buffer,
    pmix_buffer_t *msg
) {
    pmix_status_t rc = PMIX_SUCCESS;

    PMIX_GDS_SHMEM3_VVOUT(
        "%s:%s for peer (ID=%d) namespace=%s", __func__,
        PMIX_NAME_PRINT(&pmix_globals.myid),
        peer->info->peerid, job->nspace_id
    );

    /* The modex is described from the newest published generation, not
     * from the build slot - see pack_shmem3_seg_blob(). */
    pmix_shmem_t *shmem3;
    const pmix_gds_shmem3_seg_t *described = which;
    if (NULL != which) {
        /* a named segment on a chain - see pack_shmem3_seg_blob() */
        shmem3 = which->shmem3;
    }
    else if (PMIX_GDS_SHMEM3_MODEX_ID == shmem3_id ||
             PMIX_GDS_SHMEM3_LOCAL_ID == shmem3_id) {
        pmix_gds_shmem3_seg_t *const head = pmix_gds_shmem3_chain_head(
            (PMIX_GDS_SHMEM3_LOCAL_ID == shmem3_id) ? &job->local_chain : &job->modex_chain);
        if (PMIX_UNLIKELY(NULL == head)) {
            rc = PMIX_ERR_NOT_FOUND;
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        shmem3 = head->shmem3;
        described = head;
    }
    else {
        rc = pmix_gds_shmem3_get_job_shmem3_by_id(
            job, shmem3_id, &shmem3
        );
        if (PMIX_UNLIKELY(rc != PMIX_SUCCESS)) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }

    pmix_kval_t kv;
    do {
        // Pack the namespace name.
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_NSID_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        kv.value->data.string = strdup(job->nspace_id);
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_DESTRUCT(&kv);
        // Pack the shmem3 ID as string.
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_SMID_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        int nw = pmix_asprintf(&kv.value->data.string, "%zd", (size_t)shmem3_id);
        if (PMIX_UNLIKELY(nw == -1)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_DESTRUCT(&kv);
        // Pack the segment's name.
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_PATH_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        kv.value->data.string = strdup(shmem3->backing_path);
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_DESTRUCT(&kv);
        // The descriptor to map it from, and where it sits in the message.
        size_t fdix;
        // Only a sealed segment is ever handed out, and by reference: every
        // reply that carries it shares the one descriptor the segment holds.
        rc = pmix_bfrops_base_buffer_add_fd_ref(
            msg, pmix_shmem_segment_reader(shmem3), &fdix
        );
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_FDIX_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        nw = pmix_asprintf(&kv.value->data.string, "%zu", fdix);
        if (PMIX_UNLIKELY(nw == -1)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_DESTRUCT(&kv);
        // Pack attach size to shared-memory segment.
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_SIZE_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        nw = pmix_asprintf(&kv.value->data.string, "%zx", shmem3->size);
        if (PMIX_UNLIKELY(nw == -1)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_DESTRUCT(&kv);
        // Pack the addresses used to attach to the shared-memory segment.
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_HADR_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        nw = pmix_asprintf(
            &kv.value->data.string, "%zx", (size_t)shmem3->hdr_address
        );
        if (PMIX_UNLIKELY(nw == -1)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        /* The session id, on a session blob only. It says which session
         * tracker this segment belongs to, which a client cannot work out
         * from the segment because the answer decides whether to map it.
         * A job that named no session sends nothing, and its receiver
         * keeps the private tracker it was constructed with.
         *
         * It goes here, ahead of the exits below, because those exits are
         * for keys that only some blobs carry: one for a job without an
         * arena, one for any blob but a modex or local one - which a
         * session blob always is. Placed after them, as it was, the id
         * was never sent, so no client learned its session's id and two
         * jobs in one session never shared a tracker. The receiver reads
         * keys by name, so where it sits is not part of the format.
         *
         * A session blob is never packed for a job without a session
         * tracker: pack_shmem3_seg_blob() returns before describing one,
         * and the by-id lookup above refuses the segment - so the id is
         * safe to read here. */
        if (PMIX_GDS_SHMEM3_SESSION_ID == shmem3_id &&
            UINT32_MAX != job->session->id) {
            PMIX_DESTRUCT(&kv);
            PMIX_CONSTRUCT(&kv, pmix_kval_t);
            kv.key = strdup(SHMEM3_SEG_SSID_KEY);
            kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
            if (PMIX_UNLIKELY(NULL == kv.value)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                break;
            }
            kv.value->type = PMIX_STRING;
            nw = pmix_asprintf(
                &kv.value->data.string, "%zu", (size_t)job->session->id
            );
            if (PMIX_UNLIKELY(nw == -1)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                break;
            }
            PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        if (0 == job->arena_size) {
            // Nothing more to say - this job has no arena.
            break;
        }
        PMIX_DESTRUCT(&kv);
        /* Describe the arena. This rides on every seg blob rather than
         * only the first, so a client reserves it on the strength of
         * whichever one reaches it first and does not depend on the
         * order they were packed in. */
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_ARBS_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        nw = pmix_asprintf(
            &kv.value->data.string, "%zx", (size_t)job->arena_base
        );
        if (PMIX_UNLIKELY(nw == -1)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_DESTRUCT(&kv);
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_ARSZ_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        nw = pmix_asprintf(&kv.value->data.string, "%zx", job->arena_size);
        if (PMIX_UNLIKELY(nw == -1)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        if (PMIX_GDS_SHMEM3_MODEX_ID != shmem3_id &&
            PMIX_GDS_SHMEM3_LOCAL_ID != shmem3_id) {
            break;
        }
        PMIX_DESTRUCT(&kv);
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_GEN_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        if (PMIX_UNLIKELY(-1 == pmix_asprintf(&kv.value->data.string, "%zu",
                                              (size_t)(NULL == described ? 0
                                                       : described->generation)))) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_DESTRUCT(&kv);
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        kv.key = strdup(SHMEM3_SEG_WHOLE_KEY);
        kv.value = (pmix_value_t *)pmix_calloc(1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv.key || NULL == kv.value)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        kv.value->type = PMIX_STRING;
        kv.value->data.string =
            strdup((NULL != described && described->whole) ? "1" : "0");
        if (PMIX_UNLIKELY(NULL == kv.value->data.string)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
    } while (false);
    PMIX_DESTRUCT(&kv);

    return rc;
}

/**
 * Emits the contents of an pmix_gds_shmem3_unpacked_seg_blob_t.
 */
static inline void
vout_unpacked_seg_blob(
    pmix_gds_shmem3_unpacked_seg_blob_t *usb,
    const char *called_by
) {
#if (PMIX_ENABLE_DEBUG == 0)
    PMIX_HIDE_UNUSED_PARAMS(usb, called_by);
#endif
    PMIX_GDS_SHMEM3_VVOUT(
        "%s: "
        SHMEM3_SEG_NSID_KEY "=%s "
        SHMEM3_SEG_SMID_KEY "=%u "
        SHMEM3_SEG_PATH_KEY "=%s "
        SHMEM3_SEG_SIZE_KEY "=%zd "
        SHMEM3_SEG_HADR_KEY "=0x%zx",
        called_by, usb->nsid, (unsigned)usb->smid,
        usb->seg_path, usb->seg_size, usb->seg_hadr
    );
}

/**
 * Sets shared-memory connection information from a pmix_kval_t by unpacking the
 * blob and saving the values for the caller. If successful, returns relevant
 * data associated with the unpacked data.
 */
static inline pmix_status_t
unpack_shmem3_connection_info(
    pmix_kval_t *kvbo,
    pmix_buffer_t *msg,
    pmix_gds_shmem3_unpacked_seg_blob_t *usb
) {
    pmix_status_t rc = PMIX_SUCCESS;

    // Make sure this is the expected type.
    if (PMIX_UNLIKELY(PMIX_BYTE_OBJECT != kvbo->value->type)) {
        rc = PMIX_ERR_TYPE_MISMATCH;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    pmix_buffer_t buffer;
    PMIX_CONSTRUCT(&buffer, pmix_buffer_t);

    PMIX_LOAD_BUFFER(
        pmix_client_globals.myserver,
        &buffer,
        kvbo->value->data.bo.bytes,
        kvbo->value->data.bo.size
    );

    pmix_kval_t kv;
    while (true) {
        PMIX_CONSTRUCT(&kv, pmix_kval_t);

        int32_t count = 1;
        PMIX_BFROPS_UNPACK(
            rc, pmix_client_globals.myserver,
            &buffer, &kv, &count, PMIX_KVAL
        );
        if (PMIX_SUCCESS != rc) {
            break;
        }

        // Every element of a seg blob is packed as a string; anything
        // else means the blob is not one of ours, and val would not be
        // a pointer we can hand to pmix_asprintf()/strtost().
        if (PMIX_UNLIKELY(NULL == kv.value ||
                          PMIX_STRING != kv.value->type ||
                          NULL == kv.value->data.string)) {
            rc = PMIX_ERR_TYPE_MISMATCH;
            PMIX_ERROR_LOG(rc);
            break;
        }
        const char *const val = kv.value->data.string;
        if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_NSID_KEY)) {
            int nw = pmix_asprintf(&usb->nsid, "%s", val);
            if (PMIX_UNLIKELY(nw == -1)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_SMID_KEY)) {
            size_t st_shmem3_id;
            rc = strtost(val, 10, &st_shmem3_id);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
            usb->smid = (pmix_gds_shmem3_job_shmem3_id_t)st_shmem3_id;
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_PATH_KEY)) {
            int nw = pmix_asprintf(&usb->seg_path, "%s", val);
            if (PMIX_UNLIKELY(nw == -1)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_FDIX_KEY)) {
            /* taken out of the message, so this blob owns it whatever
             * becomes of the blob; a second index for one blob replaces
             * the first */
            size_t fdix;
            rc = strtost(val, 10, &fdix);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
            if (0 <= usb->seg_fd) {
                (void)close(usb->seg_fd);
            }
            usb->seg_fd = pmix_bfrops_base_buffer_take_fd(msg, fdix);
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_SIZE_KEY)) {
            rc = strtost(val, 16, &usb->seg_size);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_HADR_KEY)) {
            rc = strtost(val, 16, &usb->seg_hadr);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_ARBS_KEY)) {
            rc = strtost(val, 16, &usb->arena_base);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_ARSZ_KEY)) {
            rc = strtost(val, 16, &usb->arena_size);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_GEN_KEY)) {
            size_t st_gen = 0;
            /* kv is destructed once the loop is left - not here too */
            if (PMIX_SUCCESS != (rc = strtost(val, 10, &st_gen))) {
                PMIX_ERROR_LOG(rc);
                break;
            }
            usb->generation = (uint32_t)st_gen;
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_WHOLE_KEY)) {
            usb->whole = (0 == strcmp(val, "1"));
            usb->says_whole = true;
        }
        else if (PMIX_CHECK_KEY(&kv, SHMEM3_SEG_SSID_KEY)) {
            /* Decimal, as SMID is; only a session blob carries it, and
             * absent means the sending job named no session. */
            size_t st_ssid;
            rc = strtost(val, 10, &st_ssid);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
            usb->ssid = (uint32_t)st_ssid;
        }
        else {
            /* A key we have not been taught to hear. Skip it.
             *
             * This blob grows the way every other PMIx wire structure
             * grows - by appending - and the project's own rule is that
             * a reader tolerates what it does not recognize. Refusing
             * the whole blob instead makes every future addition a flag
             * day: a server that has learned to send one more field
             * cannot talk to a client that has not yet learned to read
             * it, and the client does not degrade, it fails PMIx_Init.
             *
             * That is not hypothetical - it is what a newer server
             * describing its address-space arena to an older client
             * does, and the xversion CI job is where it shows up. The
             * fields such a client skips are ones it has no use for by
             * construction: it does not know the feature they describe,
             * so it does exactly what it did before they existed. */
            PMIX_GDS_SHMEM3_VOUT(
                "%s: ignoring unrecognized seg blob key=%s",
                __func__, (NULL == kv.key) ? "(null)" : kv.key
            );
        }
        // Done with this one.
        PMIX_DESTRUCT(&kv);
    }
    // Catch last kval.
    PMIX_DESTRUCT(&kv);
    PMIX_DESTRUCT(&buffer);

    if (PMIX_UNLIKELY(PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc)) {
        PMIX_ERROR_LOG(rc);
        rc = PMIX_ERR_UNPACK_FAILURE;
        PMIX_ERROR_LOG(rc);
    }
    else {
        vout_unpacked_seg_blob(usb, __func__);
        rc = PMIX_SUCCESS;
    }
    return rc;
}

/**
 * Fetches a complete copy of the job-level information.
 */
static pmix_status_t
fetch_local_job_data(
    const char *nspace,
    pmix_cb_t *job_cb
) {
    pmix_status_t rc = PMIX_SUCCESS;

    pmix_proc_t wildcard;
    PMIX_LOAD_PROCID(&wildcard, nspace, PMIX_RANK_WILDCARD);

    job_cb->key = NULL;
    job_cb->proc = &wildcard;
    job_cb->copy = true;

    job_cb->scope = PMIX_LOCAL;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, job_cb);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    return rc;
}

static inline pmix_status_t
get_local_job_data_info(
    pmix_cb_t *job_cb,
    pmix_gds_shmem3_packed_local_job_info_t *pji
) {
    pmix_status_t rc = PMIX_SUCCESS;
    /* Entries in job->smdata->local_hashtab. That table is keyed by RANK,
     * so what goes in it is one element per rank a PMIX_PROC_INFO_ARRAY
     * describes, plus a single element for PMIX_RANK_WILDCARD that every
     * plain job-level key shares - see
     * pmix_gds_shmem3_store_local_job_data_in_shmem3(). Counting the
     * *infos* inside each array, and one per plain key, described a table
     * that does not exist. */
    size_t nprocarrays = 0;
    bool have_job_level_kv = false;
    /* How many key/value pairs go into that table between them. This is a
     * different quantity from the element count, and the estimate below
     * needs both: the elements size the table, the pairs size the values
     * hanging off it and the key index describing them. Conflating the
     * two is what made the element count wrong in the first place. */
    size_t nkvals = 0;
    uint32_t sid = UINT32_MAX;

    pmix_buffer_t data;
    PMIX_CONSTRUCT(&data, pmix_buffer_t);

    pmix_kval_t *kvi;
    PMIX_LIST_FOREACH (kvi, &job_cb->kvs, pmix_kval_t) {
        // Calculate some statistics so we can make an educated estimate on the
        // size of structures we need for our backing store.
        if (PMIX_DATA_ARRAY == kvi->value->type &&
            NULL != kvi->value->data.darray &&
            NULL != kvi->value->data.darray->array &&
            0 != kvi->value->data.darray->size) {
            /* A PMIX_PROC_INFO_ARRAY becomes one hash-table entry: every
             * info in it is stored against the single rank the array
             * describes. */
            if (PMIX_CHECK_KEY(kvi, PMIX_PROC_INFO_ARRAY)) {
                nprocarrays += 1;
                nkvals += kvi->value->data.darray->size;
            }
            /* See if this is the job's session ID. If so, capture it.
             *
             * Only look inside an array whose elements really are
             * pmix_info_t. A host is free to hand us a PMIX_DATA_ARRAY of
             * anything - procs, strings, scalars - and reading element
             * zero of one of those as a pmix_info_t makes PMIX_CHECK_KEY
             * walk up to PMIX_MAX_KEYLEN bytes off the end of an
             * allocation that may be eight bytes long. */
            if (PMIX_INFO == kvi->value->data.darray->type) {
                pmix_info_t *info;
                info = (pmix_info_t *)kvi->value->data.darray->array;
                if (PMIX_CHECK_KEY(&info[0], PMIX_SESSION_ID)) {
                    rc = PMIx_Value_get_number(
                        &info[0].value, &sid, PMIX_UINT32
                    );
                    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                        PMIX_ERROR_LOG(rc);
                        goto out;
                    }
                }
            }
        }
        /* Just a key/value pair. They all go into the hash table under
         * PMIX_RANK_WILDCARD, so however many there are they share one
         * entry between them. */
        else {
            have_job_level_kv = true;
            nkvals += 1;
        }

        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &data, kvi, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            goto out;
        }
    }
    pji->session_id = sid;
    pji->packed_size = data.bytes_used;
    /* Entries, not capacity: pmix_hash_table_init() applies the density
     * ratio itself, so passing it a capacity double-applied it. */
    pji->hash_table_size = nprocarrays + (have_job_level_kv ? 1 : 0);
    pji->nkvals = nkvals;
out:
    PMIX_DESTRUCT(&data);
    return rc;
}

/* Pack one blob describing one segment. */
static pmix_status_t
pack_one_seg_blob(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_seg_t *which,
    struct pmix_peer_t *peer,
    pmix_buffer_t *reply
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_buffer_t buff;

    do {
        PMIX_CONSTRUCT(&buff, pmix_buffer_t);

        rc = pack_shmem3_connection_info(
            job, shmem3_id, which, peer, &buff, reply
        );
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }

        pmix_value_t blob = {
            .type = PMIX_BYTE_OBJECT
        };
        pmix_kval_t kv = {
            .key = SHMEM3_SEG_BLOB_KEY,
            .value = &blob
        };

        PMIX_UNLOAD_BUFFER(&buff, blob.data.bo.bytes, blob.data.bo.size);
        PMIX_BFROPS_PACK(rc, peer, reply, &kv, 1, PMIX_KVAL);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
        }
        PMIX_VALUE_DESTRUCT(&blob);
    } while (false);
    PMIX_DESTRUCT(&buff);

    return rc;
}

/* Pack a whole chain, OLDEST first.
 *
 * Order is load-bearing: the client publishes each segment as it
 * attaches it, so describing them oldest-first leaves its chain in the
 * same order as ours - newest at the head, which is where a read starts.
 * Recursive because the chain runs the other way and its depth is the
 * number of updates, which is small. */
static pmix_status_t
pack_seg_chain(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    pmix_gds_shmem3_seg_t *seg,
    struct pmix_peer_t *peer,
    pmix_buffer_t *reply
) {
    pmix_status_t rc;

    if (NULL == seg) {
        return PMIX_SUCCESS;
    }
    rc = pack_seg_chain(job, shmem3_id, seg->prior, peer, reply);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    return pack_one_seg_blob(job, shmem3_id, seg, peer, reply);
}

static inline pmix_status_t
pack_shmem3_seg_blob(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_job_shmem3_id_t shmem3_id,
    struct pmix_peer_t *peer,
    pmix_buffer_t *reply
) {
    /* Only describe a segment that is ready for use - anything else is
     * half-built and must not be shared with a client.
     *
     * The modex and the session are chains: the build slot holds
     * whatever is being assembled now, which is exactly what a client
     * must not be pointed at, so what gets described is what has been
     * published. A session ships its WHOLE chain, because an update
     * carries only what changed and a client needs the segments behind
     * it to answer for everything else. The modex ships only its newest,
     * which is what it has always done - a client already holding older
     * generations keeps them, and one attaching now is told about the
     * rest at its next fence. */
    if (PMIX_GDS_SHMEM3_MODEX_ID == shmem3_id) {
        pmix_gds_shmem3_seg_t *const head =
            pmix_gds_shmem3_chain_head(&job->modex_chain);
        if (NULL == head) {
            return PMIX_SUCCESS;
        }
        return pack_one_seg_blob(job, shmem3_id, head, peer, reply);
    }
    if (PMIX_GDS_SHMEM3_SESSION_ID == shmem3_id) {
        if (NULL == job->session) {
            return PMIX_SUCCESS;
        }
        return pack_seg_chain(
            job, shmem3_id,
            pmix_gds_shmem3_chain_head(&job->session->segments),
            peer, reply
        );
    }
    /* The local chain ships whole, oldest first, like the job's: every
     * generation carries only what was committed since the one before,
     * so a client needs all of them, and one that missed a generation -
     * or attaches late - picks it up on the next delivery. A client skips
     * what it already holds, by path. */
    if (PMIX_GDS_SHMEM3_LOCAL_ID == shmem3_id) {
        return pack_seg_chain(
            job, shmem3_id,
            pmix_gds_shmem3_chain_head(&job->local_chain),
            peer, reply
        );
    }
    /* The job's data is a chain too - a host adding to it after the job
     * was registered publishes a segment carrying what is new - so ship
     * all of it, oldest first. */
    return pack_seg_chain(
        job, shmem3_id,
        pmix_gds_shmem3_chain_head(&job->job_chain),
        peer, reply
    );
}

/* Pack this job's tombstones for a connecting client - see
 * SHMEM3_TOMBSTONE_KEY. Packs nothing, successfully, for the ordinary
 * job nobody has deleted from. */
static pmix_status_t
pack_tombstones(
    pmix_gds_shmem3_job_t *job,
    pmix_peer_t *peer,
    pmix_buffer_t *buffer
) {
    pmix_gds_shmem3_tombstone_t *t;
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_kval_t kv;
    pmix_gds_shmem3_tombstone_index_t *const ix =
        atomic_load_explicit(&job->tombstones, memory_order_acquire);

    /* every record is on exactly one rank bucket */
    for (size_t b = 0; NULL != ix && b < ix->nbuckets; b++) {
        for (t = atomic_load_explicit(&ix->heads[ix->nbuckets + b], memory_order_acquire);
             NULL != t; t = t->rank_prior) {
            if (NULL == t->key) {
                continue;
            }
            PMIX_CONSTRUCT(&kv, pmix_kval_t);
            kv.key = strdup(SHMEM3_TOMBSTONE_KEY);
            kv.value = (pmix_value_t *) pmix_calloc(1, sizeof(pmix_value_t));
            if (PMIX_UNLIKELY(NULL == kv.key || NULL == kv.value)) {
                PMIX_DESTRUCT(&kv);
                return PMIX_ERR_NOMEM;
            }
            kv.value->type = PMIX_STRING;
            if (0 > pmix_asprintf(&kv.value->data.string, "%s:%u:%s",
                                  job->nspace_id, (unsigned) t->rank, t->key)) {
                PMIX_DESTRUCT(&kv);
                return PMIX_ERR_NOMEM;
            }
            PMIX_BFROPS_PACK(rc, peer, buffer, &kv, 1, PMIX_KVAL);
            PMIX_DESTRUCT(&kv);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                return rc;
            }
        }
    }
    return PMIX_SUCCESS;
}

static pmix_status_t
cache_connection_info_for_job_shmem3(
    pmix_gds_shmem3_job_t *job
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_peer_t *const me = pmix_globals.mypeer;

    // Create a new buffer that will store the
    // job's shared-memory connection info.
    job->conni = PMIX_NEW(pmix_buffer_t);
    if (PMIX_UNLIKELY(!job->conni)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    // Pack the payload for delivery. Note that the message we are going to send
    // is simply the shared memory connection information that is shared among
    // clients on a single node.
    // Start with the namespace name.
    PMIX_BFROPS_PACK(rc, me, job->conni, &job->nspace_id, 1, PMIX_STRING);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    // Pack the shared-memory segment information.
    // First for the job.
    rc = pack_shmem3_seg_blob(
        job, PMIX_GDS_SHMEM3_JOB_ID, me, job->conni
    );
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    // The local chain, ahead of the tombstones: a tombstone is dated
    // against the local generations its receiver holds when it records
    // it, so they have to be in place first or it shadows none of them.
    rc = pack_shmem3_seg_blob(
        job, PMIX_GDS_SHMEM3_LOCAL_ID, me, job->conni
    );
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    // Anything this job has stopped answering for. The segments still
    // contain it, so a client attaching now has to be told, or it would
    // read what every already-attached process has been told to ignore.
    rc = pack_tombstones(job, me, job->conni);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    // Then for the session info.
    rc = pack_shmem3_seg_blob(
        job, PMIX_GDS_SHMEM3_SESSION_ID, me, job->conni
    );
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        // Falling through here let the keyindex pack below overwrite rc,
        // so a failure to describe the session segment was reported as
        // success and the client attached the job segment alone. Note
        // that "there is no session segment ready to share" is not this
        // case: pack_shmem3_seg_blob() returns success for that.
        goto out;
    }
    // Nothing else to describe. The key indices the client needs in
    // order to read either segment live inside that segment, so there is
    // no dictionary to reconcile between the two processes.
out:
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(job->conni);
    }
    return rc;
}

/* Give back what a registration build that failed left in the build
 * slots: the job's segment and its arena space, and the session's
 * segment if no other job had already published one. What was
 * published is left alone. Leaves both slots empty, ready to build
 * again. */
static pmix_status_t
release_registration_build(
    pmix_gds_shmem3_job_t *job,
    size_t arena_size_before,
    size_t static_used_before
) {
    pmix_gds_shmem3_session_t *const sesh = job->session;
    pmix_status_t rc = PMIX_SUCCESS;

    if (NULL == pmix_gds_shmem3_chain_head(&job->job_chain)) {
        release_job_build(job);
        arena_rewind(job, arena_size_before, static_used_before);
        /* a slot left without a handle is refused by the next create */
        job->shmem3 = PMIX_NEW(pmix_shmem_t);
        if (PMIX_UNLIKELY(NULL == job->shmem3)) {
            rc = PMIX_ERR_NOMEM;
        }
    }
    if (NULL != sesh && NULL == pmix_gds_shmem3_chain_head(&sesh->segments)) {
        release_session_build(sesh);
        /* The description went into the segment just given back; it is
         * still held where it came from (sesh->sinfo, or the job data),
         * and the next build writes it again. */
        sesh->described = false;
        sesh->shmem3 = PMIX_NEW(pmix_shmem_t);
        if (PMIX_UNLIKELY(NULL == sesh->shmem3)) {
            rc = PMIX_ERR_NOMEM;
        }
    }
    return rc;
}

/* Make a registration's segments readable, whole. Until now they were
 * described only by the build fields, which no reader touches. */
static pmix_status_t
publish_registration(
    pmix_gds_shmem3_job_t *job
) {
    pmix_status_t rc;

    pmix_gds_shmem3_set_status(
        job, PMIX_GDS_SHMEM3_JOB_ID, PMIX_GDS_SHMEM3_READY_FOR_USE
    );
    pmix_gds_shmem3_set_status(
        job, PMIX_GDS_SHMEM3_SESSION_ID, PMIX_GDS_SHMEM3_READY_FOR_USE
    );
    /* The job's goes first: a client told about the session before the
     * job would find a job tracker with nothing in it. If the job's is
     * not readable, neither is the session's made readable after it: the
     * caller is told, and no client is described a job with nothing in
     * it. */
    rc = pmix_gds_shmem3_publish_job_segment(job);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    rc = pmix_gds_shmem3_publish_session_segment(job->session);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
    }
    return rc;
}

/* A session the host registered ahead of its first job is held, not
 * written, until that job's registration builds the session's segment
 * (see prepare_shmem3_stores_for_local_job_data()). The job's own
 * PMIX_SESSION_INFO_ARRAY for the session has to reach that segment too,
 * and the store meets it only after the held description has been
 * written - so it used to be merged into what is held and go no further.
 * Merge it now, before the build, so the build writes the whole of it.
 * As everywhere else a session is described again, a key the job states
 * replaces the one the host registered. A session that has a segment
 * already, or none held, is left to the store, which handles both.
 *
 * The job is pointed at its session here, as the build would do first
 * thing anyway (pmix_gds_shmem3_get_session_tracker() returns the same
 * object when asked again). */
static pmix_status_t
merge_own_session_array(
    pmix_gds_shmem3_job_t *job,
    pmix_list_t *job_data,
    uint32_t session_id
) {
    pmix_gds_shmem3_session_t *sesh;
    pmix_kval_t *kv;
    pmix_info_t *info;
    size_t ninfo;
    uint32_t sid;

    if (UINT32_MAX == session_id) {
        return PMIX_SUCCESS;
    }
    sesh = pmix_gds_shmem3_get_session_tracker(job, session_id, true);
    if (PMIX_UNLIKELY(NULL == sesh)) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (NULL == sesh->sinfo || NULL != pmix_gds_shmem3_chain_head(&sesh->segments)) {
        return PMIX_SUCCESS;
    }
    PMIX_LIST_FOREACH (kv, job_data, pmix_kval_t) {
        if (!PMIX_CHECK_KEY(kv, PMIX_SESSION_INFO_ARRAY) ||
            !pmix_gds_base_info_array(kv->value, &info, &ninfo) || 0 == ninfo ||
            !PMIX_CHECK_KEY(&info[0], PMIX_SESSION_ID) ||
            PMIX_SUCCESS != PMIx_Value_get_number(&info[0].value, &sid, PMIX_UINT32) ||
            sid != sesh->id) {
            continue;
        }
        return pmix_gds_shmem3_session_describe(sesh, job, info, ninfo);
    }
    return PMIX_SUCCESS;
}

static pmix_status_t
server_register_new_job_info(
    pmix_gds_shmem3_job_t *job
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    pmix_status_t rc = PMIX_SUCCESS;

    // Ask for a complete copy of the job-level information.
    pmix_cb_t job_cb;
    PMIX_CONSTRUCT(&job_cb, pmix_cb_t);

    pmix_gds_shmem3_packed_local_job_info_t pji;
    PMIX_CONSTRUCT(&pji, pmix_gds_shmem3_packed_local_job_info_t);

    /* The job's user, which says whose copy of a session it shares: the
     * server's record of the job's owner (pmix_access_t). The host named
     * it, or it is the user the job's clients were registered with, all
     * of which must be the same one (_register_client); a client of the
     * job has connected by now, so it is known. The session copy is
     * chosen below, and the job keeps it. */
    if (NULL != job->nspace && PMIX_OWNER_UNKNOWN != job->nspace->access.source) {
        job->uid = job->nspace->access.uid;
    }

    rc = fetch_local_job_data(job->nspace_id, &job_cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    // Pack the data so we can see how large it is. This will help inform how
    // large to make the shared-memory segments associated with these data.
    rc = get_local_job_data_info(&job_cb, &pji);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    rc = merge_own_session_array(job, &job_cb.kvs, pji.session_id);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    /* The segments are sized from an estimate before anything is stored,
     * and the allocator behind them cannot grow. Nothing reads either
     * segment until the store publishes it at the end, so a build that
     * runs out of room is given back and done again with the segment
     * that filled at least twice the size, as server_store_modex() does
     * for a modex. Any other failure is given back too, so that the next
     * client to connect can build the job data afresh. */
    const size_t arena_size_before = job->arena_size;
    const size_t static_used_before = job->arena_static_used;
    size_t job_tried = 0, session_tried = 0;
    for (;;) {
        rc = prepare_shmem3_stores_for_local_job_data(job, &pji, job_tried,
                                                      session_tried);
        if (PMIX_SUCCESS == rc) {
            rc = pmix_gds_shmem3_store_local_job_data_in_shmem3(job, &job_cb.kvs);
        }
        /* The mark, not rc: not every failed allocation below
         * pmix_hash_store() comes back as an error. */
        const bool job_full = job_build_exhausted(job);
        const bool session_full = session_build_exhausted(job->session);
        const bool exhausted = job_full || session_full;
        if (PMIX_SUCCESS == rc && !exhausted) {
            rc = publish_registration(job);
            if (PMIX_SUCCESS == rc) {
                break;
            }
        }
        if (job_full) {
            job_tried = segment_capacity(job->shmem3);
        }
        if (session_full) {
            session_tried = segment_capacity(job->session->shmem3);
        }
        pmix_status_t lrc =
            release_registration_build(job, arena_size_before, static_used_before);
        if (PMIX_SUCCESS != lrc) {
            rc = lrc;
            break;
        }
        if (!exhausted) {
            break;
        }
        PMIX_GDS_SHMEM3_VOUT(
            "%s: job data for namespace=%s needs more than it was given "
            "(job segment full: %s, session segment full: %s); building it "
            "again with twice that",
            __func__, job->nspace_id,
            job_full ? "yes" : "no", session_full ? "yes" : "no"
        );
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
    }
out:
    PMIX_DESTRUCT(&job_cb);
    PMIX_DESTRUCT(&pji);
    return rc;
}

/**
 *
 */
static pmix_status_t
server_register_job_info(
    struct pmix_peer_t *peer_struct,
    pmix_buffer_t *reply
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_peer_t *const peer = (pmix_peer_t *)peer_struct;

    if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        // This function is only available on servers.
        PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
        return PMIX_ERR_NOT_SUPPORTED;
    }

    // Create the job tracker for this peer's nspace.
    pmix_gds_shmem3_job_t *job;
    rc = pmix_gds_shmem3_get_job_tracker(peer->nptr->nspace, true, &job);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    do {
        // First see if we already have processed this
        // data so we don't waste time doing it again.
        if (job->conni) {
            break;
        }
        /* No cached reply does not mean no job data. Every path that
         * changes what a client attaching now must be told - a local
         * generation, a deleted key, a session or job update - drops
         * the reply so the next one describes the change, and the
         * segments it describes are already built and published. Only
         * describe them again.
         *
         * Building the job data a second time is not merely wasted
         * work. The registration segment is always named "jobdata", so
         * a second one collides with the first: the create removes the
         * live file as a leftover and puts the new one at that path, in
         * the next arena slot. The reply then describes the first
         * segment's address and size at a path holding the second
         * segment's contents, and a client that maps it follows
         * pointers laid out for the other slot - a SIGSEGV on its first
         * fetch, for a client that connects after its namespace's first
         * fence. */
        if (NULL == pmix_gds_shmem3_chain_head(&job->job_chain)) {
            PMIX_GDS_SHMEM3_VVOUT(
                "%s: %s registering new job info for namespace=%s", __func__,
                PMIX_NAME_PRINT(&pmix_globals.myid), job->nspace_id
            );

            rc = server_register_new_job_info(job);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }

        rc = cache_connection_info_for_job_shmem3(job);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
    } while (false);

    /* Copy the cached description, and the descriptors it points into,
     * over to the reply. The description names each descriptor by where
     * it sits in the cache's list, so the reply must carry none ahead of
     * them. */
    if (PMIX_LIKELY(PMIX_SUCCESS == rc) && 0 != reply->nfds) {
        rc = PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_LIKELY(PMIX_SUCCESS == rc)) {
        PMIX_BFROPS_COPY_PAYLOAD(rc, peer, reply, job->conni);
    }
    if (PMIX_LIKELY(PMIX_SUCCESS == rc)) {
        rc = pmix_bfrops_base_buffer_copy_fds(reply, job->conni);
    }
    else {
        PMIX_ERROR_LOG(rc);
    }
    return rc;
}

/* Did this delivery refuse a segment? See
 * client_connect_to_shmem3_from_buffi(), which resets it. */
static bool shmem3_delivery_refused = false;

/* Client: stop answering from the modex chain as if it held everything.
 *
 * A generation is about to be missed - it could not be mapped, or there
 * is nowhere to map it - so what the chain holds stops being the whole
 * history: a key the missed generation changed would be answered from
 * an older one. Give the chain back. Whatever arrives after this is a
 * run of the newest generations, which answers a keyed read rightly - a
 * key it holds is at its newest, one it lacks misses and goes to the
 * server - but not a NULL-key one, which modex_incomplete declines until
 * a whole generation arrives. */
static void
client_modex_give_up(
    pmix_gds_shmem3_job_t *job
) {
    atomic_store_explicit(&job->modex_incomplete, true, memory_order_release);
    pmix_gds_shmem3_retire_segs(
        job, pmix_gds_shmem3_chain_take(&job->modex_chain)
    );
}

/* Does any segment on this chain occupy part of [addr, addr + len)? */
static bool
chain_overlaps(
    pmix_gds_shmem3_chain_t *chain,
    uintptr_t addr,
    size_t len
) {
    for (pmix_gds_shmem3_seg_t *seg = pmix_gds_shmem3_chain_head(chain);
         NULL != seg; seg = seg->prior) {
        const pmix_shmem_t *const shm = seg->shmem3;
        if (NULL == shm || !shm->attached || NULL == shm->hdr_address) {
            continue;
        }
        const uintptr_t base = (uintptr_t)shm->hdr_address;
        /* already the footprint, header page included */
        const size_t blen = shm->size;
        if (addr < base + blen && base < addr + len) {
            return true;
        }
    }
    return false;
}

typedef struct {
    uintptr_t addr;
    size_t len;
    bool hit;
} overlap_ctx_t;

/* chain_overlaps() for a segment retired and not yet given back - a
 * pmix_gds_shmem3_retired_visit() callback */
static void
note_retired_overlap(
    pmix_gds_shmem3_job_t *job,
    pmix_shmem_t *shm,
    void *arg
) {
    overlap_ctx_t *const ctx = (overlap_ctx_t *)arg;

    PMIX_HIDE_UNUSED_PARAMS(job);
    if (NULL == shm || !shm->attached || NULL == shm->hdr_address) {
        return;
    }
    const uintptr_t base = (uintptr_t)shm->hdr_address;
    /* already the footprint, header page included */
    const size_t blen = shm->size;
    if (ctx->addr < base + blen && base < ctx->addr + ctx->len) {
        ctx->hit = true;
    }
}

/**
 * Client: decide whether to map a modex or local generation, and make
 * room for it. True to map it.
 *
 * In the arena, a segment is mapped MAP_FIXED over ground this process
 * already holds, so mapping onto a segment it still has mapped would
 * not fail - it would silently replace it under whoever is reading it.
 * The server placed this generation in a slot that is free by ITS
 * reckoning, which this client's can differ from: it may still hold a
 * generation the server has given back (one it has retired but a read
 * is still walking, or a chain it never saw replaced, having been
 * absent from the fence that built the whole generation). So:
 *
 *  - a slot one of this chain's generations holds is given back first:
 *    a whole generation replaces the chain anyway, and for one that
 *    carries only what changed, the chain is given up (see
 *    client_modex_give_up());
 *  - a slot the other chain holds is not ours to give back, and this
 *    generation is not mapped - see below;
 *  - a slot a retired generation holds is waited for: the reads still
 *    walking it are short, and never wait on anything.
 *
 * A chain is also kept to max_generations here, as the server keeps
 * its own: a client that missed the fence building a whole generation
 * goes on receiving what changed since, and would otherwise grow its
 * chain without end. The chain is given up and this one starts it
 * again.
 *
 * Not mapping a local generation costs only speed (see
 * pmix_gds_shmem3_job_t.local_build_whole); not mapping a modex one
 * gives up the modex chain.
 *
 * An older server says nothing about whole generations, and never gives
 * one back: keep everything it sends, as before.
 */
static bool
client_admit_generation(
    pmix_gds_shmem3_job_t *job,
    const pmix_gds_shmem3_unpacked_seg_blob_t *usb
) {
    const bool modex = (PMIX_GDS_SHMEM3_MODEX_ID == usb->smid);
    pmix_gds_shmem3_chain_t *const mine =
        modex ? &job->modex_chain : &job->local_chain;
    pmix_gds_shmem3_chain_t *const other =
        modex ? &job->local_chain : &job->modex_chain;
    const uintptr_t addr = (uintptr_t)usb->seg_hadr;
    /* the server sends the segment's footprint (its pmix_shmem_t size),
     * so this is the length the attach maps - see shmem3_attach() */
    const size_t len = usb->seg_size;
    const bool in_arena = addr_in_arena(job, addr, len);
    bool take = false;

    if (!usb->says_whole) {
        return true;
    }
    if (in_arena && chain_overlaps(other, addr, len)) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: %s generation %u for namespace=%s would be mapped over one "
            "of the %s chain's; not mapping it", __func__,
            get_shmem3_id_name(usb->smid), (unsigned)usb->generation,
            usb->nsid, modex ? "local" : "modex"
        );
        if (modex) {
            client_modex_give_up(job);
        }
        return false;
    }
    if (in_arena && chain_overlaps(mine, addr, len)) {
        take = true;
    }
    if (!usb->whole && chain_length(mine) >= pmix_gds_shmem3_max_generations) {
        take = true;
    }
    if (take) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: giving back the %s chain for namespace=%s to take "
            "generation %u", __func__, get_shmem3_id_name(usb->smid),
            usb->nsid, (unsigned)usb->generation
        );
        /* Given up rather than just taken, even for a whole one: until
         * it is published, a NULL-key read must not take the empty
         * chain for the whole story. Publishing it clears the flag. */
        if (modex) {
            client_modex_give_up(job);
        }
        else {
            pmix_gds_shmem3_retire_segs(job, pmix_gds_shmem3_chain_take(mine));
        }
    }
    if (in_arena) {
        overlap_ctx_t ctx = {.addr = addr, .len = len, .hit = false};
        pmix_gds_shmem3_retired_visit(job, note_retired_overlap, &ctx);
        if (ctx.hit) {
            pmix_gds_shmem3_reclaim_wait();
        }
    }
    return true;
}

static pmix_status_t
unpack_shmem3_seg_blob_and_attach_if_necessary(
    pmix_kval_t *kvbo,
    pmix_buffer_t *msg,
    pmix_gds_shmem3_attach_ctx_t ctx
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    pmix_status_t rc = PMIX_SUCCESS;

    pmix_gds_shmem3_unpacked_seg_blob_t usb;
    PMIX_CONSTRUCT(&usb, pmix_gds_shmem3_unpacked_seg_blob_t);
    do {
        rc = unpack_shmem3_connection_info(kvbo, msg, &usb);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        /* Everything below assumes the blob described a segment this
         * build knows how to place, and named the job and the file. Only
         * the sender guarantees that, and the sender may be a different
         * release: an id outside our enum reaches the default arm of
         * pmix_gds_shmem3_get_job_shmem3_by_id(), which abort()s, and a
         * missing nspace reaches strcmp() with NULL.
         *
         * Skip such a blob rather than failing - the same forward
         * compatibility the unrecognized-key arm one level up keeps, and
         * the one the fields of this blob get in
         * unpack_shmem3_connection_info(). A segment kind we have never
         * heard of is one we have no use for by construction. */
        if (PMIX_GDS_SHMEM3_JOB_ID != usb.smid &&
            PMIX_GDS_SHMEM3_SESSION_ID != usb.smid &&
            PMIX_GDS_SHMEM3_MODEX_ID != usb.smid &&
            PMIX_GDS_SHMEM3_LOCAL_ID != usb.smid) {
            PMIX_GDS_SHMEM3_VOUT(
                "%s: ignoring seg blob for unrecognized segment id=%u",
                __func__, (unsigned)usb.smid
            );
            break;
        }
        if (NULL == usb.nsid || NULL == usb.seg_path) {
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        // Get the associated job tracker.
        pmix_gds_shmem3_job_t *job;
        rc = pmix_gds_shmem3_get_job_tracker(usb.nsid, true, &job);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        /* Claim the job's arena the first time we are told about it.
         *
         * This is the moment that matters. We are inside PMIx_Init, the
         * address space is nearly as empty as it will ever be, and the
         * range we are claiming is the one the server will place THIS
         * job's later segments in - including the modex, which does not
         * exist yet and will be handed to us at a fence, by which time
         * this process is full of whatever it went on to load. Taking the
         * address now is what makes that later attach a certainty rather
         * than a coin toss.
         *
         * Failing is survivable and deliberately quiet: without the
         * reservation each attach falls back to asking for its address
         * and hoping, which is exactly what this component did before. */
        if (0 != usb.arena_size && 0 == job->arena_size) {
            if (PMIX_SUCCESS == pmix_vmem_reserve_at(
                    (uintptr_t)usb.arena_base, usb.arena_size)) {
                job->arena_base = (uintptr_t)usb.arena_base;
                job->arena_size = usb.arena_size;
                PMIX_GDS_SHMEM3_VOUT(
                    "%s: reserved arena [0x%zx, 0x%zx) for namespace=%s",
                    __func__, usb.arena_base,
                    usb.arena_base + usb.arena_size, usb.nsid
                );
            }
            else {
                PMIX_GDS_SHMEM3_VOUT(
                    "%s: could not reserve arena [0x%zx, 0x%zx) for "
                    "namespace=%s; attaching without one",
                    __func__, usb.arena_base,
                    usb.arena_base + usb.arena_size, usb.nsid
                );
            }
        }
        /* A session blob that names a session belongs to a shared
         * tracker. Point this job at the one object every local job in
         * that session holds, so a second namespace on this node maps
         * the segment once between them rather than once apiece - and so
         * the already-attached test just below sees the mapping the
         * first of them made.
         *
         * Creating it here is the point of carrying the id on the wire:
         * this is the first anyone on a client hears of the session, and
         * the id could not have come out of the segment, because whether
         * to map the segment is the question being answered. */
        if (PMIX_GDS_SHMEM3_SESSION_ID == usb.smid && UINT32_MAX != usb.ssid) {
            if (NULL == pmix_gds_shmem3_get_session_tracker(
                            job, usb.ssid, true)) {
                rc = PMIX_ERR_NOT_FOUND;
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        /* Make sure we aren't already attached to the given shmem3.
         *
         * A published modex generation is on the chain rather than in
         * the build slot, so ask the chain for it: the slot is empty
         * between generations, and a blob we already acted on would
         * otherwise look new and be mapped a second time. The same blob
         * does arrive more than once - mark_modex_complete() sends one
         * to every local peer. */
        pmix_shmem_t *cur = NULL;
        bool held = false;
        {
            pmix_gds_shmem3_seg_t *seg = NULL;
            if (PMIX_GDS_SHMEM3_MODEX_ID == usb.smid) {
                seg = pmix_gds_shmem3_chain_head(&job->modex_chain);
            }
            else if (PMIX_GDS_SHMEM3_LOCAL_ID == usb.smid) {
                seg = pmix_gds_shmem3_chain_head(&job->local_chain);
            }
            else if (PMIX_GDS_SHMEM3_JOB_ID == usb.smid) {
                seg = pmix_gds_shmem3_chain_head(&job->job_chain);
            }
            else if (NULL != job->session) {
                seg = pmix_gds_shmem3_chain_head(&job->session->segments);
            }
            if (NULL != seg) {
                cur = seg->shmem3;
                held = true;
            }
            /* The WHOLE chain, not just its head: a session ships every
             * segment it has, so a client rebuilding one walks past
             * blobs it already holds. Matching only the head would map
             * each of those a second time. */
            for (; NULL != seg; seg = seg->prior) {
                if (NULL != seg->shmem3 &&
                    0 == strcmp(seg->shmem3->backing_path, usb.seg_path)) {
                    cur = seg->shmem3;
                    break;
                }
            }
        }
        if (held) {
            /* Same segment: nothing to do. The path is what tells the
             * generations apart - the server names each modex segment
             * after its generation, so a different path under the same
             * id means a newer modex we have not mapped yet. Comparing
             * paths rather than adding a counter to the blob keeps this
             * off the wire entirely. */
            if (NULL != cur && 0 == strcmp(cur->backing_path, usb.seg_path)) {
                break;
            }
            /* A newer one. Let go of ours before mapping it: each process
             * holds the old segment through its own mapping, so dropping
             * our handle cannot disturb a peer that is still on it. */
            PMIX_GDS_SHMEM3_VOUT(
                "%s: replacing segment %s with %s for namespace=%s",
                __func__, (NULL == cur) ? "(none)" : cur->backing_path,
                usb.seg_path, usb.nsid
            );
            if (PMIX_GDS_SHMEM3_MODEX_ID == usb.smid) {
                /* Nothing to set aside: the generation we hold was
                 * published onto the chain as soon as it was attached,
                 * and the build slot has been empty since. It stays on
                 * the chain whatever arrives now - a generation is never
                 * unmapped, so the chain only grows and a read walking
                 * it cannot have a segment taken away underneath, which
                 * is what lets the walk run with no lock. A newer
                 * generation that repeats a key makes the older copy
                 * redundant rather than wrong: the walk stops at the
                 * newest segment holding the key, and a deleted key is
                 * shadowed by the PMIX_UNDEF entry the newer one
                 * carries. */
                /* We are about to map a generation we have not held
                 * before, which is the same step the server counts on
                 * its side. Both have to count it: the number is what
                 * dates a tombstone, and one that never moves makes
                 * every tombstone shadow every generation. A server
                 * that sends its number has it taken below instead. */
                if (UINT32_MAX == usb.generation) {
                    advance_modex_generation(job);
                }
            }
            /* Every kind grows a chain now, so there is no arm here
               that has to refuse one. */
        }

        /* Refuse a segment OLDER than the one at the head of the chain
         * it would join.
         *
         * A client publishes what it attaches at the head, so its chain
         * is in ATTACH order - and a read stops at the newest segment
         * holding a key. Those agree only while the client takes every
         * segment in the order the server published them. One failed
         * attach breaks that: a client that missed generation 2, took 3,
         * and is offered 2 again on the next notice would put 2 in front
         * of 3 and answer from the older of the two for every key both
         * carry - a wrong answer produced by the retry that was supposed
         * to repair things.
         *
         * The chain cannot take it in the right place instead: nodes are
         * published at the head and never moved or removed, which is
         * exactly what lets a reader walk it with no lock.
         *
         * So decline it and say the realm is incomplete, which sends
         * every read of that realm to the server. Correct and slower,
         * where publishing it is fast and wrong. A client stays that way
         * until the server publishes a segment newer than everything it
         * holds - one restating everything would restore it outright,
         * and is the shape a job or session ought to grow.
         *
         * A server that sends no generation (an older peer) leaves this
         * at UINT32_MAX and gets the previous behavior. */
        if (UINT32_MAX != usb.generation &&
            PMIX_GDS_SHMEM3_MODEX_ID != usb.smid) {
            pmix_gds_shmem3_chain_t *const chain =
                (PMIX_GDS_SHMEM3_LOCAL_ID == usb.smid) ? &job->local_chain
                : (PMIX_GDS_SHMEM3_SESSION_ID == usb.smid && NULL != job->session)
                    ? &job->session->segments : &job->job_chain;
            pmix_gds_shmem3_seg_t *const head =
                pmix_gds_shmem3_chain_head(chain);
            if (NULL != head && UINT32_MAX != head->generation &&
                usb.generation <= head->generation) {
                PMIX_GDS_SHMEM3_VOUT(
                    "%s: %s segment generation %u for namespace=%s is not "
                    "newer than the %u already held; declining it rather "
                    "than putting it in front of newer data",
                    __func__, get_shmem3_id_name(usb.smid),
                    (unsigned)usb.generation, usb.nsid,
                    (unsigned)head->generation
                );
                /* A local generation declined costs only speed: the keys
                 * it carried miss and are asked of the server, and a key
                 * it replaced was withdrawn when it was committed (see
                 * server_local_committed()). Nothing older can answer
                 * wrongly, so the realm stays readable. */
                if (PMIX_GDS_SHMEM3_LOCAL_ID == usb.smid) {
                    rc = PMIX_SUCCESS;
                    break;
                }
                if (PMIX_GDS_SHMEM3_SESSION_ID == usb.smid) {
                    if (NULL != job->session) {
                        job->session->chain_incomplete = true;
                    }
                } else {
                    job->chain_incomplete = true;
                }
                shmem3_delivery_refused = true;
                rc = PMIX_SUCCESS;
                break;
            }
        }

        /* A local generation takes the server's number, which the blob
         * carries: it is what orders the chain (the refusal above) and
         * what a tombstone is dated against (pmix_gds_shmem3_local_count),
         * and a client that declined or missed one must not let its own
         * count fall behind the server's. */
        if (PMIX_GDS_SHMEM3_LOCAL_ID == usb.smid) {
            if (UINT32_MAX != usb.generation) {
                atomic_store_explicit(&job->local_generation, usb.generation,
                                      memory_order_relaxed);
            } else {
                advance_local_generation(job);
            }
        }
        /* The modex likewise, when the server says: a client that gave
         * up its chain, or missed a fence, keeps the server's numbering
         * rather than its own count of what it happened to map. */
        if (PMIX_GDS_SHMEM3_MODEX_ID == usb.smid &&
            UINT32_MAX != usb.generation) {
            atomic_store_explicit(&job->modex_generation, usb.generation,
                                  memory_order_relaxed);
        }
        if ((PMIX_GDS_SHMEM3_MODEX_ID == usb.smid ||
             PMIX_GDS_SHMEM3_LOCAL_ID == usb.smid) &&
            !client_admit_generation(job, &usb)) {
            rc = PMIX_SUCCESS;
            break;
        }
        /* A modex generation that carries only what changed, arriving
         * at a chain that holds nothing - a client attaching after its
         * job has fenced, which is told only the newest - is the newest
         * of the history and not the whole of it. */
        if (PMIX_GDS_SHMEM3_MODEX_ID == usb.smid && usb.says_whole &&
            !usb.whole &&
            NULL == pmix_gds_shmem3_chain_head(&job->modex_chain)) {
            atomic_store_explicit(&job->modex_incomplete, true,
                                  memory_order_release);
        }
        /* A whole one carries the server's flag to the build fields
         * publish_modex_generation() reads. */
        if (PMIX_GDS_SHMEM3_MODEX_ID == usb.smid) {
            job->modex_build_whole = usb.whole;
        }
        else if (PMIX_GDS_SHMEM3_LOCAL_ID == usb.smid) {
            job->local_build_whole = usb.whole;
        }
        // Looks like we have to attach and initialize it.
        rc = shmem3_segment_attach_and_init(job, &usb, ctx);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            /* A segment we could not map after PMIx_Init makes for a
             * slower client, not a broken one, and there is no "next
             * option" to take by then anyway. PMIX_GDS_RECV_MODEX_COMPLETE
             * resolves one module and the modex cannot be re-delivered in
             * another's format; an update to job or session data arrives
             * on a one-way notification with no re-request behind it at
             * all. Reporting the failure upward put
             * PMIX_ERR_TAKE_NEXT_OPTION in the application's hands as the
             * return of PMIx_Fence, where it was either checked and
             * treated as a failed fence or - more often - not checked at
             * all. Say what happened and carry on; the data is still
             * reachable, one request to the server at a time.
             * See openpmix#4156. */
            if (PMIX_ERR_TAKE_NEXT_OPTION == rc &&
                PMIX_GDS_SHMEM3_ATTACH_UPDATE == ctx) {
                PMIX_GDS_SHMEM3_VOUT(
                    "%s: could not map the %s segment for namespace=%s; "
                    "this process will fetch what it holds from its "
                    "server instead of reading it from shared memory",
                    __func__, get_shmem3_id_name(usb.smid), usb.nsid
                );
                shmem3_delivery_refused = true;
                rc = PMIX_SUCCESS;
                break;
            }
            break;
        }
        /* Attached. If nothing has been refused in this delivery, the
         * client now holds everything the server described - the whole
         * chain is sent on every notice and the client skips what it
         * already has - so this realm may answer locally again. */
        if (PMIX_GDS_SHMEM3_ATTACH_UPDATE == ctx && !shmem3_delivery_refused) {
            if (PMIX_GDS_SHMEM3_SESSION_ID == usb.smid) {
                if (NULL != job->session) {
                    job->session->chain_incomplete = false;
                }
            } else if (PMIX_GDS_SHMEM3_MODEX_ID != usb.smid &&
                       PMIX_GDS_SHMEM3_LOCAL_ID != usb.smid) {
                job->chain_incomplete = false;
            }
        }
    } while (false);
    PMIX_DESTRUCT(&usb);

    return rc;
}

static pmix_status_t
del_key(
    const pmix_proc_t *proc,
    const char *key
);

/* Record a key the server has stopped answering for, from the job-info
 * reply. The value is "<nspace>:<rank>:<key>" - the key may itself
 * contain a colon, so only the first two separators are significant.
 * The rank is decimal digits only, and must fit a pmix_rank_t. */
static pmix_status_t
unpack_tombstone(
    pmix_kval_t *kv
) {
    char *sep1, *sep2, *end = NULL;
    pmix_proc_t proc;
    unsigned long rank;

    if (NULL == kv->value || PMIX_STRING != kv->value->type
        || NULL == kv->value->data.string) {
        return PMIX_ERR_TYPE_MISMATCH;
    }
    sep1 = strchr(kv->value->data.string, ':');
    if (NULL == sep1) {
        return PMIX_ERR_BAD_PARAM;
    }
    sep2 = strchr(sep1 + 1, ':');
    if (NULL == sep2 || sep2 == sep1 + 1) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* strtoul() would also take a sign or leading space */
    if (!isdigit((unsigned char) sep1[1])) {
        return PMIX_ERR_BAD_PARAM;
    }
    errno = 0;
    rank = strtoul(sep1 + 1, &end, 10);
    if (end != sep2 || ERANGE == errno || (unsigned long) (pmix_rank_t) rank != rank ||
        PMIX_RANK_UNDEF == (pmix_rank_t) rank) {
        return PMIX_ERR_BAD_PARAM;
    }
    *sep1 = '\0';
    *sep2 = '\0';
    PMIX_LOAD_PROCID(&proc, kv->value->data.string, (pmix_rank_t) rank);
    return del_key(&proc, sep2 + 1);
}

static pmix_status_t
client_connect_to_shmem3_from_buffi(
    pmix_buffer_t *buff,
    pmix_gds_shmem3_attach_ctx_t ctx
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    pmix_status_t rc = PMIX_SUCCESS;

    /* Nothing refused YET in this delivery. A segment that is refused
     * sets this, and it stays set for the rest of the delivery, so a
     * segment attaching after one was refused does not get to say the
     * chain is whole again. Progress-thread only: both callers -
     * store_job_info() and client_accept_update() - run there. */
    shmem3_delivery_refused = false;
    /* whether this delivery described any segment at all */
    bool described = false;

    pmix_kval_t kval;
    while (true) {
        PMIX_CONSTRUCT(&kval, pmix_kval_t);

        int32_t nvals = 1;
        PMIX_BFROPS_UNPACK(
            rc, pmix_client_globals.myserver,
            buff, &kval, &nvals , PMIX_KVAL
        );
        if (PMIX_SUCCESS != rc) {
            break;
        }

        if (PMIX_CHECK_KEY(&kval, SHMEM3_SEG_BLOB_KEY)) {
            described = true;
            rc = unpack_shmem3_seg_blob_and_attach_if_necessary(&kval, buff, ctx);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                break;
            }
        }
        else if (PMIX_CHECK_KEY(&kval, SHMEM3_TOMBSTONE_KEY)) {
            rc = unpack_tombstone(&kval);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                break;
            }
        }
        else {
            /* A key this build has not been taught to read. Skip it.
             *
             * Refusing the whole delivery instead makes every future
             * addition a flag day - and, at PMIx_Init, fails the init
             * outright rather than degrading. It is the same rule the
             * inner unpacker keeps for the fields of a seg blob, which
             * the note in unpack_shmem3_connection_info() spells out;
             * the two ends of one stream disagreed about it, and the
             * comment in this file claiming they agreed was reading the
             * inner one. */
            PMIX_GDS_SHMEM3_VOUT(
                "%s: ignoring unrecognized key=%s", __func__,
                (NULL == kval.key) ? "(null)" : kval.key
            );
        }
        PMIX_DESTRUCT(&kval);
    };
    // Release the leftover kval.
    PMIX_DESTRUCT(&kval);

    // A segment could not be attached at its required fixed address;
    // propagate the signal unchanged so the client switches to hash
    // rather than treating it as a fatal unpack failure.
    if (PMIX_ERR_TAKE_NEXT_OPTION == rc) {
        return rc;
    }
    if (PMIX_UNLIKELY(PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc)) {
        rc = PMIX_ERR_UNPACK_FAILURE;
        return rc;
    }
    // The job data at init always describes the job's segments. One that
    // describes none was written for another module: the namespace
    // switched datastores after this client was told shmem3. Report hash,
    // as for a failed attach - the server takes it, being on hash already.
    if (PMIX_GDS_SHMEM3_ATTACH_INIT == ctx && !described) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: job data describes no segment", __func__
        );
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }
    return PMIX_SUCCESS;
}

static pmix_status_t
store_job_info(
    const char *nspace,
    pmix_buffer_t *buff
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();

    PMIX_GDS_SHMEM3_VOUT(
        "%s:%s for namespace=%s", __func__,
        PMIX_NAME_PRINT(&pmix_globals.myid), nspace
    );
    // Done. Before this point the server should have populated the
    // shared-memory segment with the relevant data.
    //
    // This is the one delivery a failed attach can answer by falling
    // back to another module, because PMIx_Init re-requests the job data
    // and the server can re-register it in that module's format.
    return client_connect_to_shmem3_from_buffi(
        buff, PMIX_GDS_SHMEM3_ATTACH_INIT
    );
}

/**
 * Returns size required to store modex data.
 *
 * Two different things are estimated here, from two different sizes.
 * The VALUES of every proc in the contribution land in this one segment,
 * so their storage is sized from the whole contribution (job->modex_bytes).
 * The KEYS are registered once however many procs carry them, and procs
 * normally carry the same ones, so the key index is sized from the first
 * proc's blob (buff). Sizing the values from that blob as well, as this
 * once did, came up short by roughly the number of procs.
 *
 * Both remain estimates - a great many small keys cost more than their
 * packed size suggests - so server_store_modex() builds again, larger,
 * when a segment runs out of room (see job->modex_tried).
 */
static pmix_gds_shmem3_modex_info_t
get_modex_sizing_data(
    const pmix_gds_shmem3_job_t *job,
    const pmix_buffer_t *buff
) {
    const size_t kval_size = sizeof(pmix_kval_t);
    const size_t nbytes = (job->modex_bytes > buff->bytes_used)
                        ? job->modex_bytes : buff->bytes_used;
    // The default values if not provided with modex size info. More fluff than
    // in other places because this calculation is more imprecise. In many ways
    // this is okay because mmap() implements demand paging.
    float fluff = 5.0;
    // Multiplier to fudge compression factor. zlib max compression is 5:1.
    size_t segment_size = nbytes * 5;
    // Get an estimate on the number of distinct keys we need to store.
    const size_t nkvals = ((buff->bytes_used * 5) / (float)kval_size) + kval_size;
    /* The modex table is keyed by RANK, not by key: pmix_hash_store()
     * looks up one pmix_proc_data_t per rank and hangs that rank's values
     * off it in a pointer array. So the table needs one element per rank
     * whose data lands in this segment - the procs of this namespace,
     * since a blob for another namespace goes to that job's own segment -
     * and not, as it used to compute, one per byte-group of payload. At
     * 32 ranks that was the difference between 32 elements and tens of
     * thousands, every one of which had to be zeroed into a fresh
     * mapping before the first value could be stored.
     *
     * nprocs comes from the host's PMIX_JOB_SIZE and is not guaranteed to
     * have arrived; the table grows itself if this is short, so a floor
     * of one is a slow path rather than a wrong answer. */
    size_t nranks = (size_t)job->nspace->nprocs;
    if (0 == nranks) {
        nranks = 1;
    }
    // Entries, not capacity: pmix_hash_table_init() applies the density
    // ratio itself, so handing it a capacity would double-apply it.
    const size_t nhtelems = nranks;
    // We also need storage space for the hash table, its elements, and the
    // per-rank structures those elements point at.
    segment_size += sizeof(pmix_hash_table_t);
    segment_size += pmix_hash_table_sizeof_storage(nhtelems);
    segment_size += nranks * pmix_hash_sizeof_proc_storage();
    /* The keyindex that translates the indices in that hash table lives
     * in this segment too, sized for the same nkvals we hand
     * modex_smdata_construct() - the two have to agree, since an index
     * that has to grow strands its old storage in a segment that cannot
     * take it back. Each distinct key then costs a record plus three
     * copies of its own string. We cannot know the number of distinct
     * keys without unpacking, so bound it by what one proc's blob could
     * hold; a later proc that brings many keys of its own is a larger
     * segment's job (see job->modex_tried).
     *
     * The key *lengths* are bounded by the blob, not by PMIX_MAX_KEYLEN.
     * Every key here arrived in a buffer being unpacked, so the key
     * strings cannot total more than that buffer decompresses to.
     * Reserving 511 bytes for each instead made this one term roughly
     * fifty times the payload - by far the largest thing in this
     * estimate, and the reason a 1.3 MB modex was getting an 80 MB
     * segment. */
    segment_size += pmix_keyindex_sizeof_storage(nkvals);
    segment_size += nkvals * pmix_hash_sizeof_key_entry(0);
    // Three copies of every key string, against a payload already scaled
    // by the compression factor above.
    segment_size += 3 * (buff->bytes_used * 5);
    /* A whole generation holds what the chain behind it holds as well,
     * and that is measured rather than estimated: what those segments'
     * allocators handed out. Its keys go into this segment's index too,
     * which is sized once. */
    segment_size += job->modex_merge_bytes;
    const size_t nkeys = nkvals + job->modex_merge_keys;
    segment_size += pmix_keyindex_sizeof_storage(nkeys)
                  - pmix_keyindex_sizeof_storage(nkvals);
    /* What it is likely to need: the same structures, with the payload as
     * it arrived rather than as far as it could decompress. */
    const size_t likely = segment_size - (nbytes * 5) - 3 * (buff->bytes_used * 5)
                        + (2 * nbytes);
    // Include some extra fluff that empirically seems reasonable.
    segment_size *= fluff;
    // Adjust (increase or decrease) segment size by the given parameter size.
    segment_size *= pmix_gds_shmem3_segment_size_multiplier;

    pmix_gds_shmem3_modex_info_t result = {
        .size = segment_size,
        .likely = likely,
        .num_ht_elements = nhtelems,
        .nkvals = nkeys
    };
    return result;
}

/**
 * Stop answering for this key.
 *
 * The data itself stays where it is: it lives in a shared segment that
 * local clients have mapped, and such a segment is never written again.
 * The removal is recorded instead, and every read consults the record.
 *
 * Called on the server when a deregistration or a client's delete
 * retracts a key, and on each client when its server passes that on.
 * Only a key one of the job's segments holds is recorded; a client
 * that has yet to map a modex generation records every notice. A client that attaches afterwards is given the
 * server's records in the job-info reply, which is why the cached reply
 * is dropped here. Records go once nothing is left for them to shadow -
 * see prune_tombstones().
 */
static pmix_status_t
del_key(
    const pmix_proc_t *proc,
    const char *key
) {
    pmix_gds_shmem3_job_t *job;
    pmix_gds_shmem3_tombstone_t *t;
    pmix_status_t rc;

    if (NULL == proc || NULL == key) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* do not create a tracker for a namespace we know nothing about -
     * there is no data of ours for the key to shadow */
    rc = pmix_gds_shmem3_get_job_tracker(proc->nspace, false, &job);
    if (PMIX_SUCCESS != rc) {
        return PMIX_SUCCESS;
    }
    const uint32_t generation =
        atomic_load_explicit(&job->modex_generation, memory_order_relaxed);
    const uint32_t local_generation = pmix_gds_shmem3_local_count(job);

    /* A key no segment holds has nothing for a record to shadow. On the
     * server, our own store applies the delete to what was committed
     * since the last generation, and a client that attaches later maps
     * only what is on the chains now.
     *
     * A client may take the same test once it holds a modex generation:
     * every generation it maps after that carries a higher number than
     * the one a record made now is dated with, so the record could only
     * ever shadow what it holds already. Until then its modex count is
     * zero, the number the first generation it maps will carry, and a
     * notice can reach it before that generation is mapped - so it
     * records the notice, and the record shadows that generation. */
    if (!pmix_gds_shmem3_chains_hold(job, proc->rank, key) &&
        (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) ||
         NULL != pmix_gds_shmem3_chain_head(&job->modex_chain))) {
        return PMIX_SUCCESS;
    }

    /* Already shadowed at or past this generation? Then recording it
     * again would not change any answer - tombstoned() is satisfied by
     * ANY matching entry, so the one already there says everything a
     * new one would. It is a pure read of the key's bucket.
     *
     * Only the progress thread writes here, so no lock is needed to
     * make the look-then-publish safe against another writer, and a
     * reader cannot see a record before it is whole. */
    pmix_gds_shmem3_tombstone_index_t *const ix =
        atomic_load_explicit(&job->tombstones, memory_order_relaxed);
    for (t = (NULL == ix) ? NULL : pmix_gds_shmem3_tombstone_by_key(ix, proc->rank, key);
         NULL != t; t = t->prior) {
        if (t->rank == proc->rank && NULL != t->key &&
            0 == strcmp(t->key, key) && generation <= t->generation &&
            local_generation <= t->local_generation) {
            return PMIX_SUCCESS;
        }
    }
    rc = pmix_gds_shmem3_tombstone_add(job, proc->rank, key, generation, local_generation);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        return rc;
    }

    /* the cached job-info reply still says the key exists, and it is
     * what the next client to attach is handed - build a fresh one */
    if (NULL != job->conni) {
        PMIX_RELEASE(job->conni);
        job->conni = NULL;
    }
    return PMIX_SUCCESS;
}

static inline bool
modex_build_exhausted(
    pmix_gds_shmem3_job_t *job
);

/* What the generations on a chain hold, for sizing a whole generation
 * that will hold it too: the bytes their allocators handed out, and the
 * keys their indices registered beyond the dictionary's. Server only -
 * it built them. */
static void
measure_chain(
    pmix_gds_shmem3_chain_t *chain,
    size_t *bytes,
    size_t *keys
) {
    *bytes = 0;
    *keys = 0;
    for (pmix_gds_shmem3_seg_t *seg = pmix_gds_shmem3_chain_head(chain);
         NULL != seg; seg = seg->prior) {
        const pmix_gds_shmem3_shared_modex_data_t *const sm = seg->smdata;
        if (NULL == sm || NULL == seg->shmem3) {
            continue;
        }
        *bytes += seg->used;
        if (NULL != sm->keyindex &&
            sm->keyindex->next_id > sm->keyindex->boundary) {
            *keys += sm->keyindex->next_id - sm->keyindex->boundary;
        }
    }
}

/* Is the generation about to be built on this chain to be whole? Every
 * generation that does not have to stand alone holds only what changed,
 * so the chain grows by one per fence; the one that would take it past
 * max_generations holds everything instead, and replaces it. The first
 * stands alone because there is nothing behind it, and saying so costs
 * nothing. */
static inline bool
build_whole(
    pmix_gds_shmem3_chain_t *chain
) {
    const size_t held = chain_length(chain);
    return (0 == held || held >= pmix_gds_shmem3_max_generations);
}

/**
 * Store into the whole modex generation being built everything the chain
 * it replaces answers for, oldest generation first, so a newer value
 * replaces an older one exactly as the walk would have preferred it -
 * and the contribution, stored after, replaces both.
 *
 * What a tombstone withdrew from a generation is left out of it. A
 * PMIX_UNDEF entry - a process's deletion - is carried as it is: the
 * store keeps it under its key, so it replaces the value it deleted, and
 * the read path steps over it as it always has.
 */
static pmix_status_t
modex_replay_chain(
    pmix_gds_shmem3_job_t *job
) {
    const size_t n = chain_length(&job->modex_chain);
    pmix_gds_shmem3_seg_t **segs, *seg;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t i = n;

    if (0 == n) {
        return PMIX_SUCCESS;
    }
    segs = (pmix_gds_shmem3_seg_t **)malloc(n * sizeof(*segs));
    if (PMIX_UNLIKELY(NULL == segs)) {
        return PMIX_ERR_NOMEM;
    }
    // The chain runs newest first; the replay has to run oldest first.
    for (seg = pmix_gds_shmem3_chain_head(&job->modex_chain);
         NULL != seg && 0 < i; seg = seg->prior) {
        segs[--i] = seg;
    }
    for (i = 0; i < n; i++) {
        rc = pmix_gds_shmem3_modex_replay(job, segs[i], job->smmodex->hashtab,
                                          job->smmodex->keyindex);
        if (PMIX_UNLIKELY(modex_build_exhausted(job))) {
            rc = PMIX_ERR_SILENT;
            break;
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            break;
        }
    }
    free(segs);
    return rc;
}

/**
 * Has the modex generation being built run out of room?
 */
static inline bool
modex_build_exhausted(
    pmix_gds_shmem3_job_t *job
) {
    return alloc_ctx_exhausted(job->modex_alloc);
}

/* The keys a complete blob no longer carries, stored as tombstones into
 * the generation being built - see server_store_modex_cb. What we hold is
 * the published chain plus our own hash copy, where a direct modex and
 * the values the segment cannot hold land. A rank of our own never gets
 * here: its blob is not stored at all.
 *
 * A rebuild after the segment fills (PMIX_ERR_SILENT) walks the payload
 * again, and this with it. The keys still in the chain are tombstoned
 * again, and their deletion announced again, which a client takes as a
 * no-op; the keys held only in our hash copy are gone from it by then
 * and are not stored again, which they need not be - the segment never
 * held them. */
static pmix_status_t
store_stale_tombstones(pmix_gds_shmem3_job_t *job,
                       pmix_proc_t *proc,
                       pmix_buffer_t *pbkt,
                       pmix_hash_table_t *ht)
{
    const pmix_rank_t rank = (PMIX_RANK_UNDEF == proc->rank) ? 0 : proc->rank;
    pmix_list_t held;
    pmix_cb_t cb;
    pmix_proc_t dproc;
    pmix_kval_t tomb, dkv;
    pmix_value_t undef;
    char **stale = NULL;
    pmix_status_t rc, drc;
    int n;

    PMIX_LOAD_PROCID(&dproc, proc->nspace, rank);
    PMIX_CONSTRUCT(&held, pmix_list_t);
    rc = pmix_gds_shmem3_modex_held(job, rank, &held);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_LIST_DESTRUCT(&held);
        return rc;
    }
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &dproc;
    cb.scope = PMIX_REMOTE;
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    cb.proc = NULL;
    if (PMIX_ERR_NOMEM == rc) {
        PMIX_DESTRUCT(&cb);
        PMIX_LIST_DESTRUCT(&held);
        return rc;
    }
    pmix_list_join(&held, pmix_list_get_end(&held), &cb.kvs);
    PMIX_DESTRUCT(&cb);

    rc = pmix_gds_base_modex_stale(pbkt, &held, &stale);
    PMIX_LIST_DESTRUCT(&held);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    for (n = 0; NULL != stale && NULL != stale[n]; n++) {
        PMIX_VALUE_CONSTRUCT(&undef); // PMIX_UNDEF: "gone"
        PMIX_CONSTRUCT(&tomb, pmix_kval_t);
        tomb.key = stale[n];
        tomb.value = &undef;
        rc = pmix_hash_store(ht, rank, &tomb, NULL, 0, job->smmodex->keyindex);
        tomb.key = NULL;
        tomb.value = NULL;
        PMIX_DESTRUCT(&tomb);
        if (PMIX_SUCCESS != rc || modex_build_exhausted(job)) {
            break;
        }
        /* a view of the key, so it must not be destructed */
        dkv.key = stale[n];
        dkv.value = NULL;
        PMIX_GDS_STORE_KV(drc, pmix_globals.mypeer, &dproc, PMIX_DEL_REMOTE, &dkv);
        if (PMIX_SUCCESS != drc) {
            PMIX_ERROR_LOG(drc);
        }
        pmix_server_notify_deleted(&dproc, PMIX_DEL_REMOTE, stale[n], NULL);
    }
    PMIx_Argv_free(stale);
    return rc;
}

static pmix_status_t
server_store_modex_cb(pmix_proc_t *proc,
                      pmix_buffer_t *pbkt,
                      uint8_t kind,
                      uint8_t flags)
{
    pmix_status_t rc = PMIX_SUCCESS;
    int32_t cnt;
    pmix_kval_t kv;
    pmix_gds_shmem3_job_t *job;

    /* The flag byte says whether the contributing server collected, and
     * the walker has already refused a payload whose servers disagreed
     * about that. Nothing here turns on it: every generation is kept and
     * read back through the chain, so a contribution that repeats what
     * an earlier one carried and one that does not are stored alike. */
    PMIX_HIDE_UNUSED_PARAMS(kind);

    rc = pmix_gds_shmem3_get_job_tracker(proc->nspace, false, &job);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    if (NULL == pbkt) {
        /* Every blob is stored, so this generation is whole - publish it.
         * A reader sees it here for the first time, complete. */
        pmix_gds_shmem3_set_status(
            job, PMIX_GDS_SHMEM3_MODEX_ID, PMIX_GDS_SHMEM3_READY_FOR_USE
        );
        return publish_modex_generation(job);
    }

    PMIX_GDS_SHMEM3_VOUT(
        "%s:%s for namespace=%s", __func__,
        PMIX_NAME_PRINT(&pmix_globals.myid),
        proc->nspace
    );

    /* A rank of our own (PMIX_GDS_MODEX_OWN) is not stored here at all.
     * Our own hash store holds its data, current, at every scope - our
     * modex log reads it from there - and nothing reads it from this
     * chain: a reader on our node reads that rank from the local chain,
     * and a reader on another node reads its own server's modex. Storing
     * it here made a second copy of the rank's PMIX_REMOTE data and a
     * third of its PMIX_GLOBAL data. Nor may anything here touch our hash
     * copy or tell our clients of a deletion: the blob was packed before
     * any later commit, and the rank's own commits already told them.
     * So a payload of nothing but our own ranks builds no generation. */
    if (0 != (flags & PMIX_GDS_MODEX_OWN)) {
        return PMIX_SUCCESS;
    }

    const bool attached = pmix_gds_shmem3_has_status(
        job, PMIX_GDS_SHMEM3_MODEX_ID, PMIX_GDS_SHMEM3_ATTACHED
    );
    /* An empty build slot means this blob starts a generation - either
     * the first, or a new one after the last was published.
     *
     * A finished segment has been advertised and local clients have it
     * mapped, so it must never be written again: storing into it can
     * rehash the table and reallocate the key index underneath a reader,
     * and it was sized for the data that built it, so a larger second
     * modex would overrun it. Every
     * generation therefore gets a segment of its own, and they are read
     * back through the chain - see modex_fetch() in gds_shmem3_fetch.c
     * and openpmix#4087; examples/modex_twice.c is the canary. */
    if (!attached) {
        /* A generation we finished is already on the chain - it was
         * published the moment it completed, and the build slot has been
         * empty since. Its existence is what says this is not the first
         * one, and therefore that the counter has to move: the number
         * names the next segment and dates a tombstone. */
        if (NULL != pmix_gds_shmem3_chain_head(&job->modex_chain)) {
            PMIX_GDS_SHMEM3_VOUT(
                "%s: modex generation %u complete; starting %u for namespace=%s",
                __func__, job->modex_generation, job->modex_generation + 1,
                proc->nspace
            );
            advance_modex_generation(job);
        }
        /* The name has to differ per generation or the backing paths
         * collide - they are built from the nspace, this pid and this
         * name. */
        char segname[PMIX_PATH_MAX];
        snprintf(segname, sizeof(segname), "modexdata.%u", job->modex_generation);
        /* Whole or not is settled here, before anything is sized: a
         * whole generation has room for the chain it replays. */
        job->modex_build_whole = build_whole(&job->modex_chain);
        job->modex_merge_bytes = 0;
        job->modex_merge_keys = 0;
        if (job->modex_build_whole) {
            measure_chain(&job->modex_chain, &job->modex_merge_bytes,
                          &job->modex_merge_keys);
        }
        // Get the global packed buffer size from ctx.
        pmix_gds_shmem3_modex_info_t minfo = get_modex_sizing_data(job, pbkt);
        size_t seg_size;
        rc = segment_build_size(
            job, PMIX_GDS_SHMEM3_MODEX_ID, minfo.size, minfo.likely,
            job->modex_tried, &seg_size);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        // Create and attach to the shared-memory
        // segment that will back these data.
        rc = shmem3_segment_create_and_attach(
            job, PMIX_GDS_SHMEM3_MODEX_ID, segname, seg_size);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }

        rc = modex_smdata_construct(job, minfo.num_ht_elements, minfo.nkvals);
        if (PMIX_UNLIKELY(modex_build_exhausted(job))) {
            return PMIX_ERR_SILENT;
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        /* Before the contribution, so what it carries replaces what the
         * chain held. Nothing reads this generation until it is
         * published, so the chain is still answering meanwhile. */
        if (job->modex_build_whole) {
            rc = modex_replay_chain(job);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
    }

    pmix_hash_table_t *const ht = job->smmodex->hashtab;
    /* A blob flagged complete is all of the process's data, so whatever
     * we hold for it that the blob does not carry is gone. Say so the way
     * a tombstone in the blob would - stored into this generation, so it
     * shadows the older ones, and taken out of our own hash copy and our
     * clients' caches. */
    if (0 != (flags & PMIX_GDS_MODEX_COMPLETE)) {
        rc = store_stale_tombstones(job, proc, pbkt, ht);
        if (PMIX_UNLIKELY(modex_build_exhausted(job))) {
            return PMIX_ERR_SILENT;
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }
    // This is data returned via the PMIx_Fence call when data collection was
    // requested, so it only contains REMOTE/GLOBAL data. The byte object
    // contains the rank followed by pmix_kval_ts.
    // Unpack the values until we hit the end of the buffer.
    pmix_hash_fill_begin();
    while (true) {
        // it is okay to use a static variable here and construct it
        // because we are NOT going to actually store the variable
        // anywhere - the hash_store function COPIES it into an
        // appropriately allocated object
        PMIX_CONSTRUCT(&kv, pmix_kval_t);

        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, pbkt, &kv, &cnt, PMIX_KVAL);

        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&kv);
            break;
        }

        const pmix_rank_t rank = proc->rank;
        // If the rank is undefined, then we store it on the remote table of
        // rank=0 as we know that rank must always exist.
        /* An entry whose value is PMIX_UNDEF is the contributing process
         * saying the key is gone. It is stored like anything else - this
         * component cannot take a key out of a segment its clients have
         * mapped, so the read path steps over it instead - but our own
         * local clients cached the key when they read it, and their
         * copies are in their own hash tables where nothing here reaches.
         * Tell them, exactly as gds/hash does when it applies one.
         *
         * Our own process holds a second copy as well, and it is not in
         * a segment. A direct modex - a client asking for a peer this
         * server has no fence data for - caches the answer through
         * pmix_globals.mypeer, which is pinned to "hash", so it lands in
         * that module's remote table (pmix_server_dmodex.c). Nothing
         * about storing into a shmem3 segment reaches it, and it is the
         * copy that answers the next such request: leaving it in place
         * let the server re-serve the deleted key to the very client it
         * had just told to drop it, which the client then cached again. */
        if (NULL != kv.value && PMIX_UNDEF == kv.value->type
            && PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
            pmix_proc_t dproc;
            pmix_kval_t dkv;
            pmix_status_t drc;

            PMIX_LOAD_PROCID(&dproc, proc->nspace,
                             (PMIX_RANK_UNDEF == rank) ? 0 : rank);
            /* a view of the key, so it must not be destructed */
            dkv.key = kv.key;
            dkv.value = NULL;
            PMIX_GDS_STORE_KV(drc, pmix_globals.mypeer, &dproc,
                              PMIX_DEL_REMOTE, &dkv);
            if (PMIX_SUCCESS != drc) {
                PMIX_ERROR_LOG(drc);
            }
            pmix_server_notify_deleted(&dproc, PMIX_DEL_REMOTE, kv.key, NULL);
        }
        if (PMIX_CHECK_KEY(&kv, PMIX_QUALIFIED_VALUE)) {
            rc = pmix_gds_shmem3_store_qualified(
                ht, (PMIX_RANK_UNDEF == rank) ? 0 : rank, kv.value,
                job->smmodex->keyindex
            );
        }
        else {
            // Note the keyindex: the indices this store mints have to be
            // readable by every local client that maps the segment, so
            // they come from the segment's own translation table rather
            // than from this process's global one.
            rc = pmix_hash_store(
                ht, (PMIX_RANK_UNDEF == rank) ? 0 : rank, &kv, NULL, 0,
                job->smmodex->keyindex
            );
        }
        /* A full segment is not an error to report: server_store_modex()
         * builds a larger one and starts over. Check the allocator rather
         * than rc - the store reports most of its failures, but not every
         * failed allocation beneath it comes back as one. */
        if (PMIX_UNLIKELY(modex_build_exhausted(job))) {
            PMIX_DESTRUCT(&kv);
            rc = PMIX_ERR_SILENT;
            break;
        }
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&kv);
            break;
        }
        PMIX_DESTRUCT(&kv);
    }
    pmix_hash_fill_end();

    if (PMIX_ERR_SILENT == rc) {
        return rc;
    }
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_ERROR_LOG(rc);
    }
    else {
        // Running off the end of this proc's blob is how we know we have
        // stored all of it. The base envelope walker treats any non-success
        // return as fatal for the server contribution it is walking, so
        // reporting the unpack error here made it log an error and abandon
        // every remaining proc in that contribution.
        rc = PMIX_SUCCESS;
    }
    return rc;
}

/**
 * This function is only called by the PMIx server when its host has received
 * data from some other peer. It therefore always contains data solely from
 * remote procs, and we shall store it accordingly.
 */
static pmix_status_t
server_store_modex(pmix_buffer_t *buff,
                   const char *nspace,
                   void *cbdata)
{
    pmix_gds_shmem3_job_t *job = NULL;
    pmix_status_t rc;

    PMIX_GDS_SHMEM3_VVOUT_HERE();

    PMIX_GDS_SHMEM3_VOUT(
        "%s:%s buff_size=%zd", __func__,
        PMIX_NAME_PRINT(&pmix_globals.myid), buff->bytes_used
    );
    /* Without a namespace the walk stores into every job the payload
     * names, and nothing here could say which of them to rebuild - so it
     * is walked once, as it always was. The server always names one; see
     * pmix_server_op_replies.c. */
    if (NULL == nspace ||
        PMIX_SUCCESS != pmix_gds_shmem3_get_job_tracker(nspace, false, &job)) {
        return pmix_gds_base_store_modex(buff, nspace, server_store_modex_cb,
                                         cbdata);
    }

    /* The segment this contribution goes into is sized before any of it
     * is unpacked, and the allocator behind it cannot grow - so a
     * contribution that needs more than the estimate is not stored by
     * pressing on. Nothing can have read the generation being built: it
     * reaches readers only when publish_modex_generation() runs at the end
     * of a successful walk. So give the whole of it back and walk the
     * same payload again into a segment at least twice the size, until it
     * fits or has filled the largest there may be.
     *
     * The walk is repeated from the start, so whatever it does besides
     * storing is repeated too: a deleted key's notice goes to our local
     * clients again, which they treat as the no-op it is. */
    const size_t start = (size_t)(buff->unpack_ptr - buff->base_ptr);
    const uint32_t generation =
        atomic_load_explicit(&job->modex_generation, memory_order_relaxed);
    const size_t nbytes = buff->bytes_used - start;
    job->modex_bytes = nbytes;
    job->modex_tried = 0;
    for (;;) {
        rc = pmix_gds_base_store_modex(buff, nspace, server_store_modex_cb,
                                       cbdata);
        if (PMIX_SUCCESS == rc || !modex_build_exhausted(job)) {
            break;
        }
        PMIX_GDS_SHMEM3_VOUT(
            "%s: modex generation %u for namespace=%s needs more than %zu B; "
            "building it again at twice that",
            __func__, job->modex_generation, nspace,
            job->modex_shmem3->size
        );
        job->modex_tried = segment_capacity(job->modex_shmem3);
        release_modex_build(job);
        job->modex_shmem3 = PMIX_NEW(pmix_shmem_t);
        if (NULL == job->modex_shmem3) {
            rc = PMIX_ERR_NOMEM;
            break;
        }
        /* The walk advances the counter when it starts a generation, and
         * it is about to start this one again. */
        atomic_store_explicit(&job->modex_generation, generation,
                              memory_order_relaxed);
        buff->unpack_ptr = buff->base_ptr + start;
    }
    job->modex_bytes = 0;
    job->modex_tried = 0;

    if (PMIX_SUCCESS != rc) {
        /* Whatever was left half-built must not become the start of the
         * next generation: an occupied build slot is what tells the walk
         * that a generation is already under way. */
        if (pmix_gds_shmem3_has_status(job, PMIX_GDS_SHMEM3_MODEX_ID,
                                       PMIX_GDS_SHMEM3_ATTACHED)) {
            release_modex_build(job);
        }
        if (NULL == job->modex_shmem3) {
            job->modex_shmem3 = PMIX_NEW(pmix_shmem_t);
        }
        /* nothing was published, so nothing took the number */
        atomic_store_explicit(&job->modex_generation, generation,
                              memory_order_relaxed);
        if (PMIX_ERR_SILENT == rc) {
            rc = PMIX_ERR_OUT_OF_RESOURCE;
        }
        PMIX_ERROR_LOG(rc);
    }
    return_freed_memory(nbytes);
    return rc;
}

/* ------------------------------------------------------------------
 * The local chain - see "Local data" in docs/how-things-work/shmem3.rst.
 *
 * What the server's own clients put at PMIX_LOCAL and PMIX_GLOBAL scope,
 * shared with them the way the modex is: a chain of generations, each a
 * segment written once and never again, built at a fence and carrying
 * only what was committed since the previous one. A same-node target is
 * read from here and never from the modex, whose copy of a process's
 * data is the one it posted for OTHER nodes.
 * ------------------------------------------------------------------ */

/* The key a pending entry and a stored value are matched by. A qualified
 * value is committed, stored and fetched under PMIX_QUALIFIED_VALUE with
 * its real key inside - see pmix_hash.c. */
static const char *
local_real_key(
    const pmix_kval_t *kv,
    pmix_info_t **quals,
    size_t *nquals
) {
    pmix_info_t *info;
    size_t ninfo;

    *quals = NULL;
    *nquals = 0;
    if (NULL == kv || NULL == kv->key) {
        return NULL;
    }
    if (!PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
        return kv->key;
    }
    if (!pmix_gds_base_info_array(kv->value, &info, &ninfo) || 0 == ninfo) {
        return NULL;
    }
    *quals = (1 < ninfo) ? &info[1] : NULL;
    *nquals = ninfo - 1;
    return info[0].key;
}

/* Record "rank:key" for the next local generation. The record is a set,
 * so a key committed again is noted once, and noting and looking up cost
 * the same however many keys are pending. The terminating NUL is part of
 * the stored key, so a walk of the table reads each entry as a string. */
static pmix_status_t
local_note_pending(
    pmix_gds_shmem3_job_t *job,
    pmix_rank_t rank,
    const char *key
) {
    char *entry = NULL;
    void *found;
    int rc;

    if (NULL == job->local_pending) {
        job->local_pending = PMIX_NEW(pmix_hash_table_t);
        if (NULL == job->local_pending) {
            return PMIX_ERR_NOMEM;
        }
        if (PMIX_SUCCESS != pmix_hash_table_init(job->local_pending, 64)) {
            PMIX_RELEASE(job->local_pending);
            job->local_pending = NULL;
            return PMIX_ERR_NOMEM;
        }
    }
    if (0 > pmix_asprintf(&entry, "%u:%s", (unsigned) rank, key)) {
        return PMIX_ERR_NOMEM;
    }
    rc = pmix_hash_table_get_value_ptr(job->local_pending, entry, strlen(entry) + 1, &found);
    if (PMIX_SUCCESS != rc) {
        /* the value is only a marker: the key is the record */
        rc = pmix_hash_table_set_value_ptr(job->local_pending, entry, strlen(entry) + 1, job);
    }
    free(entry);
    return (PMIX_SUCCESS == rc) ? PMIX_SUCCESS : PMIX_ERR_NOMEM;
}

/* Put back into our own store what one table of the local chain holds of
 * "rkey" for this rank - every value of it, plain and qualified - and
 * record each for the next generation. Says whether there was any.
 * Copies that key's values only, so a re-put costs about the same
 * however much else the rank has published. */
static pmix_status_t
local_restore_table(
    pmix_gds_shmem3_job_t *job,
    const pmix_proc_t *proc,
    const char *rkey,
    bool global,
    bool *restored
) {
    pmix_list_t held;
    pmix_kval_t *kv;
    pmix_info_t *quals;
    size_t nquals;
    const char *vkey;
    pmix_status_t rc = PMIX_SUCCESS;

    PMIX_CONSTRUCT(&held, pmix_list_t);
    if (PMIX_ERR_NOMEM == pmix_gds_shmem3_local_held_key(job, proc->rank, global, rkey,
                                                         &held)) {
        PMIX_LIST_DESTRUCT(&held);
        return PMIX_ERR_NOMEM;
    }
    PMIX_LIST_FOREACH (kv, &held, pmix_kval_t) {
        vkey = local_real_key(kv, &quals, &nquals);
        if (NULL == vkey || 0 != strcmp(vkey, rkey)) {
            continue;
        }
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, proc, global ? PMIX_GLOBAL : PMIX_LOCAL, kv);
        if (PMIX_SUCCESS == rc) {
            rc = local_note_pending(job, proc->rank, kv->key);
        }
        if (PMIX_SUCCESS != rc) {
            break;
        }
        *restored = true;
    }
    PMIX_LIST_DESTRUCT(&held);
    return rc;
}

/* A local client is about to change "kv" - a put at any scope, or a
 * delete - and its change has not reached our own store yet. See
 * PMIX_GDS_LOCAL_COMMITTING in gds.h.
 *
 * Once a local generation is published, our own store no longer keeps
 * the values it holds (see server_build_local()). But our store is what
 * applies a change, and how it applies one depends on what else it holds
 * of the key: a PMIX_LOCAL put over a PMIX_GLOBAL value keeps the old
 * value readable from other nodes, a PMIX_DEL_REMOTE keeps it readable on
 * this one. So whatever the chain holds of the key goes back into our
 * store first, and is recorded for the next generation, which carries
 * whatever our store then holds. A put that changes no value the chain
 * holds - a key first committed since the last fence, or a PMIX_REMOTE
 * put over a key the chain holds only at PMIX_LOCAL - leaves the chain
 * as it is.
 *
 * The chain's copy is withdrawn: a tombstone here, which dates it against
 * the generations already published so the next one is not shadowed, and
 * the notice a delete sends to every other local client, which records
 * its own tombstone and drops any copy it had cached. Their next read
 * misses and asks us, and we have the current value. A delete is
 * withdrawn by the commit path itself (PMIX_GDS_DEL_KEY), so not here.
 *
 * The committing client itself is not told: its own data is read from
 * its own store, never from a shared chain, and the notice would remove
 * the value it just put there. */
static pmix_status_t
server_local_committing(
    struct pmix_namespace_t *ns,
    struct pmix_peer_t *pr,
    const pmix_proc_t *proc,
    pmix_scope_t scope,
    const pmix_kval_t *kv
) {
    pmix_namespace_t *nptr = (pmix_namespace_t *) ns;
    pmix_gds_shmem3_job_t *job;
    pmix_info_t *quals = NULL;
    size_t nquals = 0;
    const char *rkey;
    bool restored = false, del;
    pmix_status_t rc;

    if (NULL == nptr || NULL == proc || NULL == kv || NULL == kv->key ||
        !PMIX_RANK_IS_VALID(proc->rank)) {
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != pmix_gds_shmem3_get_job_tracker(nptr->nspace, false, &job) ||
        NULL == pmix_gds_shmem3_chain_head(&job->local_chain)) {
        return PMIX_SUCCESS;
    }
    del = (PMIX_DEL_LOCAL == scope || PMIX_DEL_REMOTE == scope || PMIX_DEL_GLOBAL == scope);
    /* a delete names only the key, and its value is empty */
    rkey = del ? kv->key : local_real_key(kv, &quals, &nquals);
    if (NULL == rkey) {
        return PMIX_SUCCESS;
    }
    /* A put changes what our store holds of its own identity only - the
     * key with exactly its qualifiers - and a PMIX_REMOTE put changes only
     * a PMIX_GLOBAL value of it: a PMIX_LOCAL one stays what this node
     * reads. So unless the chain holds that, there is nothing to put back
     * or withdraw, and a lookup says so without copying the rank's data.
     * A delete takes every value of the key. */
    if (!del &&
        !pmix_gds_shmem3_local_holds(job, proc->rank, true, rkey, quals, nquals) &&
        (PMIX_REMOTE == scope ||
         !pmix_gds_shmem3_local_holds(job, proc->rank, false, rkey, quals, nquals))) {
        return PMIX_SUCCESS;
    }
    rc = local_restore_table(job, proc, rkey, false, &restored);
    if (PMIX_SUCCESS == rc) {
        rc = local_restore_table(job, proc, rkey, true, &restored);
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    if (!restored || del) {
        return PMIX_SUCCESS;
    }
    PMIX_GDS_SHMEM3_VOUT("%s: %s changes key=%s a local generation holds; withdrawing it",
                         __func__, PMIX_NAME_PRINT(proc), rkey);
    (void) del_key(proc, rkey);
    pmix_server_notify_deleted(proc, PMIX_DEL_LOCAL, rkey, (pmix_peer_t *) pr);
    return PMIX_SUCCESS;
}

/* A local client committed a value at PMIX_LOCAL or PMIX_GLOBAL scope,
 * and it is in our own store: record it for the next local generation.
 * Any copy a published generation held was withdrawn before the store -
 * see server_local_committing(). */
static pmix_status_t
server_local_committed(
    struct pmix_namespace_t *ns,
    struct pmix_peer_t *pr,
    const pmix_proc_t *proc,
    const pmix_kval_t *kv
) {
    pmix_namespace_t *nptr = (pmix_namespace_t *) ns;
    pmix_gds_shmem3_job_t *job;

    PMIX_HIDE_UNUSED_PARAMS(pr);
    if (NULL == nptr || NULL == proc || NULL == kv || NULL == kv->key) {
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != pmix_gds_shmem3_get_job_tracker(nptr->nspace, false, &job)) {
        return PMIX_SUCCESS;
    }
    return local_note_pending(job, proc->rank, kv->key);
}

/* Is "rank:key" pending? */
static bool
local_is_pending(
    pmix_hash_table_t *pending,
    pmix_rank_t rank,
    const char *key
) {
    char *entry = NULL;
    void *value;
    bool found;

    if (NULL == pending || NULL == key ||
        0 > pmix_asprintf(&entry, "%u:%s", (unsigned) rank, key)) {
        return false;
    }
    found = (PMIX_SUCCESS ==
             pmix_hash_table_get_value_ptr(pending, entry, strlen(entry) + 1, &value));
    free(entry);
    return found;
}

/* One rank's pending values, fetched from our own store: what it put at
 * PMIX_LOCAL scope, and what it put at PMIX_GLOBAL. */
typedef struct {
    pmix_list_item_t super;
    pmix_rank_t rank;
    pmix_list_t kvs;
    pmix_list_t gkvs;
} local_rank_kvs_t;
static void lrkcon(local_rank_kvs_t *p)
{
    p->rank = PMIX_RANK_INVALID;
    PMIX_CONSTRUCT(&p->kvs, pmix_list_t);
    PMIX_CONSTRUCT(&p->gkvs, pmix_list_t);
}
static void lrkdes(local_rank_kvs_t *p)
{
    PMIX_LIST_DESTRUCT(&p->kvs);
    PMIX_LIST_DESTRUCT(&p->gkvs);
}
static PMIX_CLASS_INSTANCE(local_rank_kvs_t, pmix_list_item_t, lrkcon, lrkdes);

/* The entry for a rank, added if it is not there yet. */
static local_rank_kvs_t *
local_rank_entry(
    pmix_list_t *ranks,
    pmix_rank_t rank
) {
    local_rank_kvs_t *lrk;

    PMIX_LIST_FOREACH (lrk, ranks, local_rank_kvs_t) {
        if (lrk->rank == rank) {
            return lrk;
        }
    }
    lrk = PMIX_NEW(local_rank_kvs_t);
    if (NULL != lrk) {
        lrk->rank = rank;
        pmix_list_append(ranks, &lrk->super);
    }
    return lrk;
}

/* Gather what the next local generation holds: each rank's data in our
 * store's PMIX_LOCAL and PMIX_GLOBAL tables, each read exactly, so the
 * generation keeps them apart as our store does.
 *
 * Ordinarily kept to the ranks and keys the pending record names: what
 * was committed since the last generation. A key deleted since it was
 * committed is simply not there any more.
 *
 * A whole generation holds everything instead - every rank the chain it
 * replaces has data for, as well as the pending ones, and every key
 * each holds. Our store no longer keeps what the chain published (see
 * server_build_local()), so each rank's values are what our store holds,
 * then what the chain holds that our store does not: newest value of
 * each key, in its own scope's table, a withdrawn key left out. A key
 * changed since it was published was put back into our store first (see
 * server_local_committing()), so our store's copy is the current one. */
static pmix_status_t
local_gather(
    pmix_gds_shmem3_job_t *job,
    bool whole,
    pmix_list_t *ranks,
    size_t *nkeys,
    size_t *nbytes
) {
    pmix_buffer_t sizer;
    pmix_status_t rc = PMIX_SUCCESS;
    local_rank_kvs_t *lrk;

    *nkeys = 0;
    *nbytes = 0;
    if (NULL != job->local_pending) {
        void *ekey, *value, *node;
        size_t ksize;

        for (int r = pmix_hash_table_get_first_key_ptr(job->local_pending, &ekey, &ksize,
                                                       &value, &node);
             PMIX_SUCCESS == r;
             r = pmix_hash_table_get_next_key_ptr(job->local_pending, &ekey, &ksize, &value,
                                                  node, &node)) {
            char *end = NULL;
            const unsigned long rk = strtoul((const char *) ekey, &end, 10);

            if (NULL == end || ':' != *end || rk >= PMIX_RANK_VALID) {
                continue;
            }
            if (NULL == local_rank_entry(ranks, (pmix_rank_t) rk)) {
                return PMIX_ERR_NOMEM;
            }
        }
    }
    if (whole) {
        for (pmix_gds_shmem3_seg_t *seg = pmix_gds_shmem3_chain_head(&job->local_chain);
             NULL != seg; seg = seg->prior) {
            pmix_gds_shmem3_shared_modex_data_t *const sm = seg->smdata;
            pmix_hash_table_t *tabs[2];
            uint32_t rank;
            void *pd, *node;

            if (NULL == sm) {
                continue;
            }
            tabs[0] = sm->hashtab;
            tabs[1] = sm->globaltab;
            for (size_t t = 0; t < 2; t++) {
                if (NULL == tabs[t]) {
                    continue;
                }
                for (int r = pmix_hash_table_get_first_key_uint32(tabs[t], &rank, &pd, &node);
                     PMIX_SUCCESS == r;
                     r = pmix_hash_table_get_next_key_uint32(tabs[t], &rank, &pd, node,
                                                             &node)) {
                    if (NULL == local_rank_entry(ranks, (pmix_rank_t) rank)) {
                        return PMIX_ERR_NOMEM;
                    }
                }
            }
        }
    }

    PMIX_CONSTRUCT(&sizer, pmix_buffer_t);
    PMIX_LIST_FOREACH (lrk, ranks, local_rank_kvs_t) {
        static const pmix_scope_t scopes[2] = {PMIX_LOCAL, PMIX_GLOBAL};
        pmix_proc_t proc;

        PMIX_LOAD_PROCID(&proc, job->nspace_id, lrk->rank);
        for (size_t s = 0; s < 2 && PMIX_SUCCESS == rc; s++) {
            pmix_list_t *const dest = (PMIX_LOCAL == scopes[s]) ? &lrk->kvs : &lrk->gkvs;
            pmix_cb_t cb;
            pmix_kval_t *kv;

            PMIX_CONSTRUCT(&cb, pmix_cb_t);
            cb.proc = &proc;
            cb.key = NULL;
            cb.scope = scopes[s];
            cb.scope_exact = true;
            cb.copy = true;
            PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
            rc = PMIX_SUCCESS;
            while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs))) {
                if (!whole && !local_is_pending(job->local_pending, lrk->rank, kv->key)) {
                    PMIX_RELEASE(kv);
                    continue;
                }
                PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &sizer, kv, 1, PMIX_KVAL);
                if (PMIX_SUCCESS != rc) {
                    PMIX_RELEASE(kv);
                    break;
                }
                *nkeys += 1;
                pmix_list_append(dest, &kv->super);
            }
            PMIX_DESTRUCT(&cb);
            if (whole && PMIX_SUCCESS == rc) {
                const size_t mark = pmix_list_get_size(dest);
                size_t n = 0;

                if (PMIX_ERR_NOMEM == pmix_gds_shmem3_local_held(job, lrk->rank,
                                                                PMIX_GLOBAL == scopes[s],
                                                                dest)) {
                    rc = PMIX_ERR_NOMEM;
                    break;
                }
                PMIX_LIST_FOREACH (kv, dest, pmix_kval_t) {
                    if (n++ < mark) {
                        continue;
                    }
                    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &sizer, kv, 1, PMIX_KVAL);
                    if (PMIX_SUCCESS != rc) {
                        break;
                    }
                    *nkeys += 1;
                }
            }
        }
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    *nbytes = sizer.bytes_used;
    PMIX_DESTRUCT(&sizer);
    return rc;
}

static inline bool
local_build_exhausted(
    pmix_gds_shmem3_job_t *job
) {
    return alloc_ctx_exhausted(job->local_alloc);
}

/* Write one generation from the gathered values. "tried" is the capacity
 * of the segment an earlier build of it filled, or zero. */
static pmix_status_t
local_write(
    pmix_gds_shmem3_job_t *job,
    pmix_list_t *ranks,
    size_t nkeys,
    size_t nbytes,
    size_t tried
) {
    const size_t nranks = pmix_list_get_size(ranks);
    local_rank_kvs_t *lrk;
    pmix_kval_t *kv;
    pmix_status_t rc;
    size_t seg_size;

    /* The same terms as the modex estimate, with the payload in hand
     * rather than guessed: the two tables and their per-rank structures,
     * the key index and the key strings it copies, and the values
     * themselves. */
    seg_size = sizeof(pmix_gds_shmem3_shared_modex_data_t);
    seg_size += 2 * sizeof(pmix_hash_table_t);
    seg_size += 2 * pmix_hash_table_sizeof_storage(nranks);
    seg_size += 2 * nranks * pmix_hash_sizeof_proc_storage();
    seg_size += pmix_keyindex_sizeof_storage(nkeys);
    seg_size += nkeys * (sizeof(pmix_kval_t) + sizeof(pmix_value_t)
                         + pmix_hash_sizeof_key_entry(0));
    const size_t likely = seg_size + 2 * nbytes;
    seg_size += 5 * nbytes;
    seg_size *= 4;
    seg_size *= pmix_gds_shmem3_segment_size_multiplier;
    rc = segment_build_size(
        job, PMIX_GDS_SHMEM3_LOCAL_ID, seg_size, likely, tried, &seg_size);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    char segname[PMIX_PATH_MAX];
    snprintf(segname, sizeof(segname), "localdata.%u", job->local_generation);
    rc = shmem3_segment_create_and_attach(job, PMIX_GDS_SHMEM3_LOCAL_ID, segname, seg_size);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    rc = shared_modex_construct(job->local_shmem3, &job->smlocal, &job->local_alloc, nranks, nkeys, true);
    if (local_build_exhausted(job)) {
        return PMIX_ERR_SILENT;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    pmix_hash_fill_begin();
    PMIX_LIST_FOREACH (lrk, ranks, local_rank_kvs_t) {
        for (size_t t = 0; t < 2; t++) {
            pmix_list_t *const src = (0 == t) ? &lrk->kvs : &lrk->gkvs;
            pmix_hash_table_t *const ht =
                (0 == t) ? job->smlocal->hashtab : job->smlocal->globaltab;

            PMIX_LIST_FOREACH (kv, src, pmix_kval_t) {
                if (PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
                    rc = pmix_gds_shmem3_store_qualified(ht, lrk->rank, kv->value,
                                                         job->smlocal->keyindex);
                } else {
                    rc = pmix_hash_store(ht, lrk->rank, kv, NULL, 0, job->smlocal->keyindex);
                }
                if (local_build_exhausted(job)) {
                    pmix_hash_fill_end();
                    return PMIX_ERR_SILENT;
                }
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    pmix_hash_fill_end();
                    return rc;
                }
            }
        }
    }
    pmix_hash_fill_end();
    pmix_gds_shmem3_set_status(job, PMIX_GDS_SHMEM3_LOCAL_ID, PMIX_GDS_SHMEM3_READY_FOR_USE);
    return PMIX_SUCCESS;
}

/* The generation just published holds these values, so it holds the
 * only copy anyone needs: take them out of our own store, which reads
 * them from the chain from now on (pmix_gds_base_fetch_committed()). A
 * value that cannot be dropped is merely held twice. */
static void
local_drop_published(
    pmix_gds_shmem3_job_t *job,
    pmix_list_t *ranks
) {
    local_rank_kvs_t *lrk;
    pmix_kval_t *kv;
    pmix_proc_t proc;
    pmix_status_t rc;

    PMIX_LIST_FOREACH (lrk, ranks, local_rank_kvs_t) {
        PMIX_LOAD_PROCID(&proc, job->nspace_id, lrk->rank);
        for (size_t t = 0; t < 2; t++) {
            PMIX_LIST_FOREACH (kv, (0 == t) ? &lrk->kvs : &lrk->gkvs, pmix_kval_t) {
                PMIX_GDS_DROP_PUBLISHED(rc, &proc, (0 == t) ? PMIX_LOCAL : PMIX_GLOBAL, kv);
                if (PMIX_SUCCESS != rc) {
                    PMIX_GDS_SHMEM3_VOUT("%s: %s key=%s stays in our store too: %s",
                                         __func__, PMIX_NAME_PRINT(&proc), kv->key,
                                         PMIx_Error_string(rc));
                }
            }
        }
    }
}

/* A fence over this namespace has completed. Publish what its local
 * clients committed since the last local generation, as a new one - or
 * nothing, when nothing was. See PMIX_GDS_BUILD_LOCAL in gds.h. */
static pmix_status_t
server_build_local(
    struct pmix_namespace_t *ns
) {
    pmix_namespace_t *nptr = (pmix_namespace_t *) ns;
    pmix_gds_shmem3_job_t *job;
    pmix_list_t ranks;
    size_t nkeys, nbytes, tried = 0;
    pmix_status_t rc;

    if (NULL == nptr ||
        PMIX_SUCCESS != pmix_gds_shmem3_get_job_tracker(nptr->nspace, false, &job)) {
        return PMIX_SUCCESS;
    }
    /* Not before the job segment exists: the arena it carves from is
     * reserved with it, and a client has no tracker to attach to. The
     * record is kept, and the next fence builds from it. */
    if (NULL == job->local_pending ||
        NULL == pmix_gds_shmem3_chain_head(&job->job_chain)) {
        return PMIX_SUCCESS;
    }

    /* Whole or not is settled before gathering, since a whole generation
     * gathers more - see local_gather(). */
    const bool whole = build_whole(&job->local_chain);
    PMIX_CONSTRUCT(&ranks, pmix_list_t);
    rc = local_gather(job, whole, &ranks, &nkeys, &nbytes);
    if (PMIX_SUCCESS != rc || 0 == nkeys) {
        /* every pending key has been deleted since: nothing to publish */
        PMIX_LIST_DESTRUCT(&ranks);
        if (PMIX_SUCCESS == rc) {
            PMIX_RELEASE(job->local_pending);
            job->local_pending = NULL;
        }
        return rc;
    }

    const uint32_t generation =
        atomic_load_explicit(&job->local_generation, memory_order_relaxed);
    advance_local_generation(job);
    /* Nothing can read the generation being built until it is published,
     * so running out of room is answered as the modex answers it: give
     * the segment back and build it again at twice the size. */
    for (;;) {
        rc = local_write(job, &ranks, nkeys, nbytes, tried);
        if (PMIX_ERR_SILENT != rc) {
            break;
        }
        tried = segment_capacity(job->local_shmem3);
        release_local_build(job);
        job->local_shmem3 = PMIX_NEW(pmix_shmem_t);
        if (NULL == job->local_shmem3) {
            rc = PMIX_ERR_OUT_OF_RESOURCE;
            break;
        }
        PMIX_GDS_SHMEM3_VOUT(
            "%s: local data generation %u for namespace=%s needs more than "
            "%zu B; building it again at twice that",
            __func__, (unsigned) job->local_generation, job->nspace_id, tried
        );
    }
    if (PMIX_SUCCESS == rc) {
        job->local_build_whole = whole;
        rc = publish_local_generation(job);
    }
    if (PMIX_SUCCESS == rc) {
        local_drop_published(job, &ranks);
    }
    PMIX_LIST_DESTRUCT(&ranks);
    if (PMIX_SUCCESS != rc) {
        if (pmix_gds_shmem3_has_status(job, PMIX_GDS_SHMEM3_LOCAL_ID,
                                       PMIX_GDS_SHMEM3_ATTACHED)) {
            release_local_build(job);
        }
        if (NULL == job->local_shmem3) {
            job->local_shmem3 = PMIX_NEW(pmix_shmem_t);
        }
        return_freed_memory(nbytes);
        /* nothing was published, so nothing took the number; the record
         * is kept, so a reader misses and asks us, and the next fence
         * tries again */
        atomic_store_explicit(&job->local_generation, generation, memory_order_relaxed);
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    PMIX_RELEASE(job->local_pending);
    job->local_pending = NULL;
    /* the cached job-info reply describes the chain a client attaching now
     * is given - it is out of date */
    if (NULL != job->conni) {
        PMIX_RELEASE(job->conni);
        job->conni = NULL;
    }
    return_freed_memory(nbytes);
    PMIX_GDS_SHMEM3_VOUT("%s: published %s local generation %u (%zu keys) for namespace=%s",
                         __func__, whole ? "whole" : "delta", job->local_generation,
                         nkeys, job->nspace_id);
    return PMIX_SUCCESS;
}

static pmix_status_t
server_setup_fork(
    const pmix_proc_t *peer,
    char ***env
) {
    PMIX_HIDE_UNUSED_PARAMS(peer, env);
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    // Nothing to do here.
    return PMIX_SUCCESS;
}

static pmix_status_t
server_add_nspace(
    const char *nspace,
    uint32_t nlocalprocs,
    pmix_info_t info[],
    size_t ninfo
) {
    PMIX_HIDE_UNUSED_PARAMS(nlocalprocs, info, ninfo);
    PMIX_GDS_SHMEM3_VVOUT_HERE();

    // Create a job tracker for this nspace.
    pmix_gds_shmem3_job_t *job;
    pmix_status_t rc = pmix_gds_shmem3_get_job_tracker(nspace, true, &job);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* The job's user, which says whose copy of a session it shares, is
     * not read here: it is the server's record of the job's owner, taken
     * when the job data is first built - see
     * server_register_new_job_info() */
    return rc;
}

static pmix_status_t
del_nspace(
    const char *nspace
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();

    PMIX_GDS_SHMEM3_VOUT(
        "%s: %s for namespace=%s", __func__,
        PMIX_NAME_PRINT(&pmix_globals.myid), nspace
    );

    pmix_gds_shmem3_job_t *ji, *found = NULL;
    pmix_gds_shmem3_component_t *const component = &pmix_mca_gds_shmem3_component;
    PMIX_LIST_FOREACH (ji, &component->jobs, pmix_gds_shmem3_job_t) {
        if (0 == strcmp(nspace, ji->nspace_id)) {
            found = ji;
            break;
        }
    }
    if (NULL != found) {
        /* A reader may be inside it - see drop_job_tracker() */
        drop_job_tracker(found);
    }
    return PMIX_SUCCESS;
}

static pmix_status_t
server_mark_modex_complete(
    struct pmix_peer_t *peer,
    pmix_list_t *nslist,
    pmix_buffer_t *reply
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    pmix_status_t rc = PMIX_SUCCESS;

    // Pack connection info for each ns in nslist.
    pmix_nspace_caddy_t *nsi;
    PMIX_LIST_FOREACH (nsi, nslist, pmix_nspace_caddy_t) {
        // false here because we should already know about the nspace.
        pmix_gds_shmem3_job_t *job;
        rc = pmix_gds_shmem3_get_job_tracker(
            nsi->ns->nspace, false, &job
        );
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        /* A fence can span namespaces, and describing a segment hands the
         * peer the means to read all of it - so only a peer the access
         * rule admits to this namespace is told. One that is not asks us
         * for what it needs, and the rule is applied to each request. */
        if (!pmix_server_peer_may_access((pmix_peer_t *)peer, nsi->ns)) {
            continue;
        }
        // Pack modex info, if it is ready to be shared.
        rc = pack_shmem3_seg_blob(
            job, PMIX_GDS_SHMEM3_MODEX_ID, peer, reply
        );
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
        // And the local chain, which this fence may just have added to.
        rc = pack_shmem3_seg_blob(
            job, PMIX_GDS_SHMEM3_LOCAL_ID, peer, reply
        );
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            break;
        }
    }
    return rc;
}

static pmix_status_t
client_recv_modex_complete(
    pmix_buffer_t *buff
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    return client_connect_to_shmem3_from_buffi(
        buff, PMIX_GDS_SHMEM3_ATTACH_UPDATE
    );
}

/* What does the session's chain currently answer for this key?
 *
 * Newest-first, stopping at the first segment carrying it, which is the
 * same rule a read follows - so this compares against what a client
 * would actually see rather than against any one segment. */
static pmix_kval_t *
session_current_value(
    pmix_gds_shmem3_session_t *sesh,
    const char *key
) {
    pmix_gds_shmem3_seg_t *seg;

    for (seg = pmix_gds_shmem3_chain_head(&sesh->segments);
         NULL != seg; seg = seg->prior) {
        pmix_gds_shmem3_shared_session_data_t *const sd = seg->smdata;
        pmix_kval_t *kvi;
        if (NULL == sd) {
            continue;
        }
        PMIX_LIST_FOREACH (kvi, sd->sessioninfo, pmix_kval_t) {
            if (PMIX_CHECK_KEY(kvi, key)) {
                return kvi;
            }
        }
    }
    return NULL;
}

static bool
restates_array(
    const pmix_data_array_t *held,
    const pmix_data_array_t *given
);

/* Does a value given to us say what the one we hold does? As
 * PMIx_Value_compare(), but for pointers: a segment holds a PMIX_POINTER
 * without its pointer and an array of them with no elements, so stating
 * one again changes nothing a reader could see, whatever the pointer. */
static bool
restates_value(
    const pmix_value_t *held,
    const pmix_value_t *given
) {
    if (held->type == given->type) {
        if (PMIX_POINTER == held->type) {
            return true;
        }
        if (PMIX_DATA_ARRAY == held->type) {
            return restates_array(held->data.darray, given->data.darray);
        }
    }
    return PMIX_EQUAL == PMIx_Value_compare((pmix_value_t *) held, (pmix_value_t *) given);
}

static bool
restates_array(
    const pmix_data_array_t *held,
    const pmix_data_array_t *given
) {
    if (NULL != held && NULL != given && held->type == given->type) {
        if (PMIX_POINTER == held->type) {
            return true;
        }
        /* the arrays that can hold a pointer further down */
        if ((PMIX_INFO == held->type || PMIX_VALUE == held->type ||
             PMIX_DATA_ARRAY == held->type) &&
            NULL != held->array && NULL != given->array) {
            if (held->size != given->size) {
                return false;
            }
            for (size_t n = 0; n < held->size; n++) {
                bool same;
                if (PMIX_INFO == held->type) {
                    const pmix_info_t *const h = &((const pmix_info_t *) held->array)[n];
                    const pmix_info_t *const g = &((const pmix_info_t *) given->array)[n];
                    same = PMIX_CHECK_KEY(h, g->key) && restates_value(&h->value, &g->value);
                } else if (PMIX_VALUE == held->type) {
                    same = restates_value(&((const pmix_value_t *) held->array)[n],
                                          &((const pmix_value_t *) given->array)[n]);
                } else {
                    same = restates_array(&((const pmix_data_array_t *) held->array)[n],
                                          &((const pmix_data_array_t *) given->array)[n]);
                }
                if (!same) {
                    return false;
                }
            }
            return true;
        }
    }
    pmix_value_t h = {.type = PMIX_DATA_ARRAY, .data.darray = (pmix_data_array_t *) held};
    pmix_value_t g = {.type = PMIX_DATA_ARRAY, .data.darray = (pmix_data_array_t *) given};
    return PMIX_EQUAL == PMIx_Value_compare(&h, &g);
}

/* Reduce a description to what has actually changed.
 *
 * A host describing a session mostly restates what we already hold -
 * every job registration in a session carries the same session array,
 * and a host may re-register a session without changing it. Publishing
 * a segment for that would cost one per restatement to say nothing.
 *
 * So compare each entry against what the chain answers today and keep
 * only the ones that differ or are new. Returns the number kept, with
 * *out pointing at borrowed entries of the caller's array - no copy,
 * because the segment build copies what it stores.
 *
 * A NULL-key entry, or the leading PMIX_SESSION_ID, is skipped: the id
 * identifies the session rather than describing it.
 */
static size_t
session_changed_entries(
    pmix_gds_shmem3_session_t *sesh,
    pmix_info_t info[],
    size_t ninfo,
    pmix_info_t **out
) {
    pmix_info_t *kept;
    size_t nkept = 0;

    *out = NULL;
    if (0 == ninfo || NULL == info) {
        return 0;
    }
    kept = (pmix_info_t *) pmix_calloc(ninfo, sizeof(pmix_info_t));
    if (NULL == kept) {
        return 0;
    }
    for (size_t n = 0; n < ninfo; n++) {
        if (0 == strlen(info[n].key) ||
            PMIX_CHECK_KEY(&info[n], PMIX_SESSION_ID)) {
            continue;
        }
        pmix_kval_t *const cur = session_current_value(sesh, info[n].key);
        if (NULL != cur && NULL != cur->value) {
            /* Compare a copy, not the segment's own value: a cpuset or
             * topology is stored flat there, and only a copy out of the
             * segment is the live object the host handed us. */
            pmix_value_t held;
            bool same = false;

            PMIx_Value_construct(&held);
            if (PMIX_SUCCESS == PMIx_Value_xfer(&held, cur->value)) {
                same = restates_value(&held, &info[n].value);
            }
            PMIx_Value_destruct(&held);
            if (same) {
                continue;
            }
        }
        /* Shallow: the caller owns these, and the segment build copies
         * whatever it stores into shared memory. */
        memcpy(&kept[nkept], &info[n], sizeof(pmix_info_t));
        nkept++;
    }
    if (0 == nkept) {
        free(kept);
        return 0;
    }
    *out = kept;
    return nkept;
}

/* Publish a changed session description as a NEW segment.
 *
 * A session's resources change under it - PMIX_SESSION_EXTEND grows one
 * "in terms of time or resources", PMIX_SESSION_PREEMPT takes resources
 * back, a node goes down - so PMIX_UNIV_SIZE and the session's node set
 * are values a host restates. The segment already published cannot be
 * rewritten: local clients have it mapped, and a segment a client can
 * see is never written again. So the change goes into a segment of its
 * own at the head of the chain, and a read walking newest-first sees it
 * before the value it replaces.
 *
 * Only the keys the host restated are in the new segment. Everything it
 * did not mention is still answered by the segments behind it, which is
 * what makes an update cheap: a session that gained a node ships a node
 * array, not the whole session.
 *
 * Needs a job in the session, because a segment is placed in - and named
 * after - one. A host that updates a session with nothing running in it
 * has its description held on the tracker instead, and the first job to
 * arrive builds from that.
 */
static pmix_status_t
publish_session_update(
    pmix_gds_shmem3_session_t *sesh,
    pmix_gds_shmem3_job_t *job,
    pmix_info_t info[],
    size_t ninfo
) {
    pmix_status_t rc;
    pmix_value_t sval;

    rc = pmix_gds_base_wrap_session_info(sesh->id, info, ninfo, &sval);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    /* Size it for what this update carries rather than for the session.
     * The floor is what an empty segment costs - its own header, a key
     * index sized for these keys, and the two lists - so a small update
     * is a small segment. */
    size_t seg_size = sizeof(pmix_gds_shmem3_shared_session_data_t);
    seg_size += pmix_keyindex_sizeof_storage(ninfo);
    seg_size += 2 * sizeof(pmix_list_t);
    seg_size += ninfo * (sizeof(pmix_kval_t) + sizeof(pmix_value_t)
                         + PMIX_MAX_KEYLEN + 1);
    /* node arrays are stored as whole nodeinfo objects, and a session
     * that grew ships one per node - charge for them generously rather
     * than walk the array here */
    for (size_t n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_NODE_INFO_ARRAY) &&
            PMIX_DATA_ARRAY == info[n].value.type &&
            NULL != info[n].value.data.darray) {
            const size_t nsub = info[n].value.data.darray->size;
            seg_size += sizeof(pmix_gds_shmem3_nodeinfo_t)
                        + 2 * sizeof(pmix_list_t)
                        + nsub * (sizeof(pmix_kval_t) + sizeof(pmix_value_t)
                                  + PMIX_MAX_KEYLEN + 1);
        }
    }
    /* Every term above is a per-entry constant, so it holds only while the
     * values are small. Measure what they carry, as server_add_job_data()
     * does: a value - a topology's XML, a data buffer - can be far larger
     * than its entry, and a session segment that runs out of room is
     * built again at twice the size. The store copies each value into the
     * segment once. */
    {
        pmix_buffer_t sizer;
        PMIX_CONSTRUCT(&sizer, pmix_buffer_t);
        for (size_t n = 0; n < ninfo; n++) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &sizer, &info[n], 1, PMIX_INFO);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&sizer);
                goto out;
            }
        }
        seg_size += 2 * sizer.bytes_used;
        PMIX_DESTRUCT(&sizer);
    }
    seg_size *= 4;   // the same empirical fluff the other estimates carry
    seg_size *= pmix_gds_shmem3_segment_size_multiplier;

    /* Nothing reads the segment until it is published, so one that runs
     * out of room is given back and built again at twice the size - as
     * server_store_modex() does for a modex. Any other failure gives it
     * back too, leaving the build slot empty for the next update. */
    size_t tried = 0;
    for (;;) {
        size_t build_size;
        rc = segment_build_size(
            job, PMIX_GDS_SHMEM3_SESSION_ID, seg_size, seg_size, tried,
            &build_size);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            break;
        }
        const char *name = get_shmem3_session_name(sesh->id, sesh->generation);
        if (PMIX_UNLIKELY(NULL == name)) {
            rc = PMIX_ERROR;
            break;
        }
        rc = shmem3_segment_create_and_attach(
            job, PMIX_GDS_SHMEM3_SESSION_ID, name, build_size);
        if (PMIX_SUCCESS == rc) {
            rc = session_smdata_construct(job, sesh->id);
        }
        if (PMIX_SUCCESS == rc) {
            rc = pmix_gds_shmem3_store_session_info(job, sesh, &sval);
        }
        /* The mark, not rc: not every failed allocation below
         * pmix_hash_store() comes back as an error. */
        const bool exhausted = session_build_exhausted(sesh);
        if (PMIX_SUCCESS == rc && !exhausted) {
            rc = pmix_gds_shmem3_publish_session_segment(sesh);
            if (PMIX_SUCCESS == rc) {
                break;
            }
        }
        tried = segment_capacity(sesh->shmem3);
        release_session_build(sesh);
        sesh->shmem3 = PMIX_NEW(pmix_shmem_t);
        if (PMIX_UNLIKELY(NULL == sesh->shmem3)) {
            rc = PMIX_ERR_NOMEM;
            break;
        }
        if (!exhausted) {
            break;
        }
        PMIX_GDS_SHMEM3_VOUT(
            "%s: session %u update needs more than %zu B; building it "
            "again at twice that",
            __func__, (unsigned) sesh->id, tried
        );
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    /* The cached job-info replies still describe the chain as it was,
     * and they are what the next client to attach is handed. */
    PMIX_LIST_FOREACH (job, &pmix_mca_gds_shmem3_component.jobs,
                       pmix_gds_shmem3_job_t) {
        if (job->session == sesh && NULL != job->conni) {
            PMIX_RELEASE(job->conni);
            job->conni = NULL;
        }
    }
    PMIX_GDS_SHMEM3_VOUT(
        "%s: session %u published update generation %u",
        __func__, (unsigned) sesh->id, (unsigned)(sesh->generation - 1)
    );
out:
    pmix_gds_base_release_session_info(&sval);
    return rc;
}

/* Apply a description to one copy of a session - see
 * pmix_gds_shmem3_session_describe(). full is what a copy that has
 * published nothing yet should hold: the whole description the session
 * has been given, for a named session, or just this one for a private
 * object. *published says a segment was published. */
static pmix_status_t
session_describe_copy(
    pmix_gds_shmem3_session_t *sesh,
    pmix_gds_shmem3_job_t *job,
    pmix_info_t info[],
    size_t ninfo,
    const pmix_info_t full[],
    size_t nfull,
    bool *published
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_info_t *changed = NULL;
    size_t nchanged;

    /* Nothing published yet: hold the description for the first job in
     * the session to build its segment from. Replace whatever was held,
     * so a job arriving later builds one segment carrying the current
     * description rather than replaying every step that got there. */
    if (NULL == pmix_gds_shmem3_chain_head(&sesh->segments)) {
        if (NULL != sesh->sinfo) {
            PMIX_INFO_FREE(sesh->sinfo, sesh->nsinfo);
            sesh->sinfo = NULL;
            sesh->nsinfo = 0;
        }
        if (0 == nfull) {
            return PMIX_SUCCESS;
        }
        PMIX_INFO_CREATE(sesh->sinfo, nfull);
        if (PMIX_UNLIKELY(NULL == sesh->sinfo)) {
            return PMIX_ERR_NOMEM;
        }
        sesh->nsinfo = nfull;
        for (size_t n = 0; n < nfull; n++) {
            PMIX_INFO_XFER(&sesh->sinfo[n], (pmix_info_t *) &full[n]);
        }
        return PMIX_SUCCESS;
    }

    /* Only what differs from what the chain answers today. */
    nchanged = session_changed_entries(sesh, info, ninfo, &changed);
    if (0 == nchanged) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: session %u restated nothing new; no segment published",
            __func__, (unsigned) sesh->id
        );
        return PMIX_SUCCESS;
    }

    /* A segment is placed in, and named after, a job - any job holding
     * this copy will do, since the segment belongs to the copy. */
    if (NULL == job) {
        PMIX_LIST_FOREACH (job, &pmix_mca_gds_shmem3_component.jobs,
                           pmix_gds_shmem3_job_t) {
            if (job->session == sesh) {
                break;
            }
        }
    }
    if (NULL == job || job->session != sesh) {
        /* A published copy with no job left in it. Nothing can be
         * reading it either, so there is nobody to tell. */
        free(changed);
        return PMIX_SUCCESS;
    }

    rc = publish_session_update(sesh, job, changed, nchanged);
    free(changed);
    if (PMIX_SUCCESS == rc) {
        *published = true;
    }
    return rc;
}

/* Apply a session description from either source.
 *
 * There are two, and they are NOT distinguished here:
 *
 *   - PMIx_server_register_session, the host stating the session's
 *     description directly;
 *   - a PMIX_SESSION_INFO_ARRAY inside a job registration, which is how
 *     every host described a session before that API existed and how
 *     hosts that have not adopted it still do.
 *
 * Treating the second as "a job merely naming its session" and ignoring
 * it would mean a host that never adopts the new call could never update
 * a session at all - and those hosts will be around for a long time. So
 * both go through here, and what decides whether anything happens is
 * whether the description actually differs from what we already hold.
 * A restatement of what the session already says costs nothing.
 */
pmix_status_t
pmix_gds_shmem3_session_describe(
    pmix_gds_shmem3_session_t *sesh,
    pmix_gds_shmem3_job_t *job,
    pmix_info_t info[],
    size_t ninfo
) {
    pmix_gds_shmem3_session_t *own, *copy;
    pmix_status_t rc = PMIX_SUCCESS, lrc;
    bool published = false;

    if (NULL == sesh || 0 == ninfo || NULL == info) {
        return PMIX_SUCCESS;
    }

    if (UINT32_MAX == sesh->id) {
        /* a job's private object: no one else's to tell */
        rc = session_describe_copy(sesh, job, info, ninfo, info, ninfo, &published);
    } else {
        /* A named session: the session's own record takes the whole
         * description, for copies made later, and every user's copy
         * already made is brought up to date with it - each publishing
         * only what it does not already say. */
        rc = pmix_gds_shmem3_session_record(sesh->id, info, ninfo);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        own = pmix_gds_shmem3_find_session(sesh->id, false);
        PMIX_LIST_FOREACH (copy, &pmix_mca_gds_shmem3_component.sessions,
                           pmix_gds_shmem3_session_t) {
            if (copy->id != sesh->id || (uid_t)-1 == copy->uid) {
                continue;
            }
            lrc = session_describe_copy(copy, (copy == sesh) ? job : NULL, info, ninfo,
                                        (NULL == own) ? info : own->sinfo,
                                        (NULL == own) ? ninfo : own->nsinfo,
                                        &published);
            if (PMIX_SUCCESS != lrc && PMIX_SUCCESS == rc) {
                rc = lrc;
            }
        }
    }

    if (published) {
        /* Clients already attached hold what the session said when they
         * attached, so they have to be told - otherwise a job launched
         * after this change sees the new value and one already running
         * does not.
         *
         * Every local client is told, not just those in this session: a
         * session spans namespaces, so there is no one nspace to name
         * here. The cost of telling one whose session did not change is a
         * pack it already holds and a walk that skips every segment - and
         * a session changes when an allocation grows or shrinks, not in
         * any loop. Both paths into this function end here, so a
         * description arriving through a job registration reaches attached
         * clients exactly as one from PMIx_server_register_session does. */
        pmix_server_notify_gds_update(NULL);
    }
    return rc;
}

static pmix_status_t
server_add_session(
    uint32_t sessionID,
    pmix_info_t info[],
    size_t ninfo
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();

    /* Establish the tracker even with nothing to record: a session that
     * exists and carries no attributes is still a session, and a job
     * naming it later has to find this one rather than register a second
     * beside it. */
    pmix_gds_shmem3_session_t *sesh;
    sesh = pmix_gds_shmem3_find_session(sessionID, true);
    if (PMIX_UNLIKELY(NULL == sesh)) {
        return PMIX_ERR_NOMEM;
    }
    if (0 == ninfo || NULL == info) {
        return PMIX_SUCCESS;
    }

    /* The host stating the description. Same path as a job registration
     * carrying one - see pmix_gds_shmem3_session_describe(). */
    return pmix_gds_shmem3_session_describe(sesh, NULL, info, ninfo);
}

static pmix_status_t
server_del_session(
    uint32_t sessionID
) {
    pmix_gds_shmem3_session_t *sesh, *next;

    PMIX_GDS_SHMEM3_VVOUT_HERE();

    /* The session's own record and every user's copy of it. Finding none
     * is not an error: a host deregisters a session across every daemon,
     * and this one may have had no job in it. */
    PMIX_LIST_FOREACH_SAFE (sesh, next, &pmix_mca_gds_shmem3_component.sessions,
                            pmix_gds_shmem3_session_t) {
        if (sesh->id != sessionID) {
            continue;
        }
        /* Drop the list's reference only. Jobs still registered in this
         * session hold their own, and their clients have the segment
         * mapped, so the mapping survives until the last of them is
         * deregistered - which lets a host end a session and tear its
         * jobs down in either order. */
        sesh->listed = false;
        pmix_list_remove_item(
            &pmix_mca_gds_shmem3_component.sessions, &sesh->super
        );
        PMIX_RELEASE(sesh);
    }
    return PMIX_SUCCESS;
}

/* Pack what this peer needs in order to see a session whose
 * description has changed.
 *
 * The whole session chain, oldest first - the same thing
 * register_job_info() hands a client that attaches now. It is packed
 * whole rather than as "just the new one" because that makes it
 * idempotent: the client skips every segment it already holds, so a
 * notice arriving twice, or one arriving for a peer that has already
 * caught up, costs a walk and nothing else.
 *
 * Nothing is packed when the peer's job has no session segments, which
 * is the ordinary case for a job whose host never described a session.
 */
static pmix_status_t
server_pack_update(
    struct pmix_peer_t *pr,
    pmix_buffer_t *buff
) {
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    pmix_gds_shmem3_job_t *job;
    pmix_status_t rc;

    if (NULL == peer || NULL == peer->nptr) {
        return PMIX_SUCCESS;
    }
    rc = pmix_gds_shmem3_get_job_tracker(peer->nptr->nspace, false, &job);
    if (PMIX_SUCCESS != rc) {
        /* not a job we hold - nothing to say */
        return PMIX_SUCCESS;
    }
    /* BOTH chains, because both can grow after a client has attached:
     * server_add_job_data() publishes a new job segment when a host adds
     * to a registered job, and a changed session description publishes a
     * new session segment. This is the only thing that tells a client
     * already running that either happened.
     *
     * Whole and oldest-first, the way the job-info reply sends them,
     * because that is what leaves the client's chain in our order -
     * newest at the head, which is where a read starts. A client skips
     * every segment it already holds by backing path, so this is
     * idempotent and a client that missed an earlier notice catches up
     * on the next one.
     *
     * BUT SAY NOTHING WHEN THERE IS NOTHING TO SAY. PMIX_GDS_PACK_UPDATE
     * is contracted to pack nothing when a module has nothing to add,
     * and pmix_server_notify_gds_update() is built on that: a peer whose
     * buffer comes back empty is skipped entirely, and gets no message.
     *
     * That matters well beyond wasted bytes, because a sweep is not only
     * fired by a job-data update. Registering a SESSION fires one with a
     * NULL namespace - every peer of every namespace on this server -
     * and so does a session change. Packing this chain unconditionally
     * therefore sent a message to every shmem3 client on the node every
     * time any session was described, each one carrying descriptors for
     * segments the client already had. A job being launched is exactly
     * when sessions are described and clients are still arriving, which
     * is where that lands.
     *
     * A client is handed the whole job chain as it stands in the
     * job-info reply it receives during PMIx_Init, so a chain still one
     * segment long holds nothing a client can be missing. More than one
     * means server_add_job_data() published an update, which is the case
     * this notice exists for. */
    if (1 < chain_length(&job->job_chain)) {
        rc = pack_shmem3_seg_blob(job, PMIX_GDS_SHMEM3_JOB_ID, peer, buff);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    if (NULL == job->session ||
        NULL == pmix_gds_shmem3_chain_head(&job->session->segments)) {
        return PMIX_SUCCESS;
    }
    return pack_shmem3_seg_blob(
        job, PMIX_GDS_SHMEM3_SESSION_ID, peer, buff
    );
}

/* Take delivery of the above: attach whatever we do not already hold.
 *
 * The same unpacker the job-info reply and the modex-complete use, for
 * the same reason - a seg blob is a seg blob, and the duplicate check
 * inside it is what makes an update idempotent. */
static pmix_status_t
client_accept_update(
    pmix_buffer_t *buff
) {
    PMIX_GDS_SHMEM3_VVOUT_HERE();
    return client_connect_to_shmem3_from_buffi(
        buff, PMIX_GDS_SHMEM3_ATTACH_UPDATE
    );
}

/* What does this job's chain currently answer for this job-level key?
 *
 * Newest-first, stopping at the first segment carrying it - the same
 * rule a read follows, so this compares against what a client would
 * actually see rather than against any one segment.
 *
 * The caller must PMIX_RELEASE what comes back. Its session counterpart
 * hands back a borrowed pointer because a session's entries sit on a
 * plain list; job-level values live in a hash table, and fetching one
 * copies it.
 */
static pmix_kval_t *
job_current_value(
    pmix_gds_shmem3_job_t *job,
    const char *key
) {
    pmix_gds_shmem3_seg_t *seg;

    for (seg = pmix_gds_shmem3_chain_head(&job->job_chain);
         NULL != seg; seg = seg->prior) {
        pmix_gds_shmem3_shared_job_data_t *const sd = seg->smdata;
        pmix_list_t kvs;
        pmix_kval_t *kv;

        if (NULL == sd || NULL == sd->local_hashtab) {
            continue;
        }
        PMIX_CONSTRUCT(&kvs, pmix_list_t);
        if (PMIX_SUCCESS != pmix_hash_fetch(sd->local_hashtab,
                                            PMIX_RANK_WILDCARD, key,
                                            NULL, 0, &kvs, sd->keyindex)) {
            PMIX_LIST_DESTRUCT(&kvs);
            continue;
        }
        kv = (pmix_kval_t *) pmix_list_remove_first(&kvs);
        PMIX_LIST_DESTRUCT(&kvs);
        if (NULL != kv) {
            return kv;
        }
    }
    return NULL;
}

/* Reduce an addition to what has actually changed.
 *
 * A host updating a job's data may send only what changed, or restate
 * the whole description with a few values different in it - the API
 * forbids neither, and PMIx_server_register_nspace(3) says as much. Both
 * have to cost the same, because what a restatement must not do is
 * publish a segment per unchanged key: a published segment is never
 * reclaimed (nothing is ever removed from the chain - that is what makes
 * the walk lock-free), so a host that restates its job description
 * periodically would grow this job's address-space footprint without
 * bound and lengthen every read that walks past it.
 *
 * So compare each entry against what the chain answers today and keep
 * only the ones that differ or are new. SIZE_MAX means the allocation
 * failed, which is not the same answer as zero. Returns the number kept, with
 * *out pointing at borrowed entries of the caller's array - no copy,
 * because the segment build copies what it stores.
 *
 * Exactly the rule session_changed_entries() applies to a session
 * description, for the same reason.
 */
static size_t
job_changed_entries(
    pmix_gds_shmem3_job_t *job,
    pmix_info_t info[],
    size_t ninfo,
    pmix_info_t **out
) {
    pmix_info_t *kept;
    size_t nkept = 0;

    *out = NULL;
    if (0 == ninfo || NULL == info) {
        return 0;
    }
    kept = (pmix_info_t *) pmix_calloc(ninfo, sizeof(pmix_info_t));
    if (NULL == kept) {
        /* NOT 0 - that is this function's word for "restated, nothing
         * changed", which the caller answers by publishing nothing and
         * returning success. Reporting a failed allocation that way
         * would drop the update silently while gds/hash, running in the
         * same fan-out, stored it and told the clients: the two modules
         * would then answer differently for the same namespace, which
         * is the one outcome src/mca/gds/AGENTS.md says must not be
         * reachable. */
        return SIZE_MAX;
    }
    for (size_t n = 0; n < ninfo; n++) {
        if (0 == strlen(info[n].key)) {
            continue;
        }
        /* not const: PMIX_RELEASE() nulls what it is given */
        pmix_kval_t *cur = job_current_value(job, info[n].key);
        if (NULL != cur) {
            const bool same = restates_value(cur->value, &info[n].value);
            PMIX_RELEASE(cur);
            if (same) {
                continue;
            }
        }
        /* Shallow: the caller owns these, and the segment build copies
         * whatever it stores into shared memory. */
        memcpy(&kept[nkept], &info[n], sizeof(pmix_info_t));
        nkept++;
    }
    if (0 == nkept) {
        free(kept);
        return 0;
    }
    *out = kept;
    return nkept;
}

/* Add job-level data to a namespace that is already registered.
 *
 * The segment already published cannot be rewritten - local clients have
 * it mapped - so the addition goes into a segment of its own at the head
 * of the job's chain, carrying only what is being added. A read walks
 * newest-first, so the new keys answer from here and everything else
 * still answers from the segments behind.
 *
 * Named after the job's own generation, so successive additions do not
 * collide, and the clients are told so a job already running sees it -
 * which is the whole point: without this, a host adding a resource
 * mid-run reaches only the namespaces registered afterwards.
 */
static bool
is_layout_entry(
    const pmix_info_t *info
) {
    return (PMIX_CHECK_KEY(info, PMIX_NODE_INFO_ARRAY) ||
            PMIX_CHECK_KEY(info, PMIX_APP_INFO_ARRAY) ||
            PMIX_CHECK_KEY(info, PMIX_PROC_INFO_ARRAY));
}

/* Write one revision of a job's data into a job segment of seg_size bytes,
 * and publish it - see server_add_job_data(). changed holds the job-level
 * values that differ from what the job answers now; the layout entries
 * are taken from info. */
static pmix_status_t
add_job_write(
    pmix_gds_shmem3_job_t *job,
    pmix_info_t changed[],
    size_t nchanged,
    pmix_info_t info[],
    size_t ninfo,
    size_t nranks,
    size_t nkeys,
    size_t seg_size
) {
    pmix_status_t rc;
    char segname[PMIX_PATH_MAX];

    snprintf(segname, sizeof(segname), "jobdata.%u",
             (unsigned) job->job_generation);
    rc = shmem3_segment_create_and_attach(
        job, PMIX_GDS_SHMEM3_JOB_ID, segname, seg_size);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* the job-level values hang off the PMIX_RANK_WILDCARD element, and
     * each rank a proc array describes has one of its own */
    rc = job_smdata_construct(job, 1 + nranks, nkeys);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    pmix_tma_t *const tma = &job->alloc->tma;
    for (size_t n = 0; n < nchanged; n++) {
        pmix_kval_t *kv = PMIX_NEW(pmix_kval_t, tma);
        if (PMIX_UNLIKELY(NULL == kv)) {
            return PMIX_ERR_NOMEM;
        }
        kv->key = pmix_tma_strdup(tma, changed[n].key);
        kv->value = pmix_tma_calloc(tma, 1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(NULL == kv->key || NULL == kv->value)) {
            return PMIX_ERR_NOMEM;
        }
        rc = pmix_bfrops_base_tma_value_xfer(kv->value, &changed[n].value, tma);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
            return rc;
        }
        rc = pmix_hash_store(job->smdata->local_hashtab, PMIX_RANK_WILDCARD,
                             kv, NULL, 0, job->smdata->keyindex);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
            return rc;
        }
    }

    /* and the layout, filed where the registration's build files it, so
     * the readers that walk the chain find it the same way */
    for (size_t n = 0; n < ninfo; n++) {
        pmix_kval_t lkv;

        if (!is_layout_entry(&info[n])) {
            continue;
        }
        /* borrowed: the stores copy what they keep into the segment */
        PMIX_CONSTRUCT(&lkv, pmix_kval_t);
        lkv.key = info[n].key;
        lkv.value = &info[n].value;
        rc = pmix_gds_shmem3_store_layout_entry(job, &lkv);
        lkv.key = NULL;
        lkv.value = NULL;
        PMIX_DESTRUCT(&lkv);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
            return rc;
        }
    }

    /* The mark, not rc: not every failed allocation below
     * pmix_hash_store() comes back as an error. */
    if (job_build_exhausted(job)) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    rc = pmix_gds_shmem3_publish_job_segment(job);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_GDS_SHMEM3_ERROR_LOG(rc, tma);
    }
    return rc;
}

static pmix_status_t
server_add_job_data(
    const char *nspace,
    pmix_info_t info[],
    size_t ninfo
) {
    pmix_gds_shmem3_job_t *job;
    pmix_status_t rc;
    size_t seg_size;
    pmix_info_t *changed;
    size_t nchanged, nlayout;

    if (NULL == nspace || 0 == ninfo || NULL == info) {
        return PMIX_SUCCESS;
    }
    rc = pmix_gds_shmem3_get_job_tracker(nspace, false, &job);
    if (PMIX_SUCCESS != rc) {
        /* not a job we hold */
        return PMIX_SUCCESS;
    }
    /* Nothing published yet: this job has not built its segments, so the
     * addition will be picked up from the global cache when it does -
     * hash_cache_job_info()'s gdata_added path. */
    if (NULL == pmix_gds_shmem3_chain_head(&job->job_chain)) {
        return PMIX_SUCCESS;
    }

    /* Only what actually differs from what this job already answers.
     *
     * A host is free to send just the changed values or to restate the
     * whole description, and this is what makes the two cost the same.
     * It also decides whether anything is published at all: a
     * restatement that changes nothing publishes nothing, which matters
     * because a published segment is never taken back. */
    /* The job's layout - node, app and proc arrays - is diffed by the
     * server before it gets here (pmix_server_job_layout.c), so each one
     * is a change and goes into the segment as it is. Only the
     * job-level values are compared here. */
    nlayout = 0;
    for (size_t n = 0; n < ninfo; n++) {
        if (is_layout_entry(&info[n])) {
            nlayout++;
        }
    }
    changed = NULL;
    nchanged = 0;
    if (nlayout < ninfo) {
        pmix_info_t *jobvals = info;
        size_t njobvals = ninfo;

        if (0 < nlayout) {
            jobvals = (pmix_info_t *) pmix_calloc(ninfo - nlayout, sizeof(pmix_info_t));
            if (NULL == jobvals) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                return PMIX_ERR_NOMEM;
            }
            njobvals = 0;
            for (size_t n = 0; n < ninfo; n++) {
                if (!is_layout_entry(&info[n])) {
                    /* shallow, borrowed */
                    memcpy(&jobvals[njobvals], &info[n], sizeof(pmix_info_t));
                    njobvals++;
                }
            }
        }
        nchanged = job_changed_entries(job, jobvals, njobvals, &changed);
        if (jobvals != info) {
            free(jobvals);
        }
        if (SIZE_MAX == nchanged) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return PMIX_ERR_NOMEM;
        }
    }
    if (0 == nchanged && 0 == nlayout) {
        PMIX_GDS_SHMEM3_VOUT(
            "%s: namespace=%s restated %zu job value%s, none of them "
            "changed - nothing published", __func__, nspace, ninfo,
            (1 == ninfo) ? "" : "s"
        );
        return PMIX_SUCCESS;
    }

    /* Measure the payload before sizing the segment for it.
     *
     * Every term below this is a per-entry CONSTANT, and the values are
     * copied into the segment twice - once by the value transfer and
     * again by pmix_hash_store(), which makes its own copy. So an
     * estimate built from the key count alone holds only while the
     * values are small, and a host sending one large value - a topology
     * XML, a fabric coordinate array, a regex for a big irregular
     * cluster - runs the bump allocator off the end of the segment,
     * and the whole addition is built again at twice the size.
     *
     * The registration path measures its data for exactly this reason
     * (see the note on pji->packed_size in
     * prepare_shmem3_stores_for_local_job_data), and an update has to
     * do the same or it is a smaller segment holding data of the same
     * kind. */
    size_t payload = 0;
    /* keys: the job-level values, plus every entry of every layout
     * array - each one is a key the segment's index has to hold */
    size_t nkeys = nchanged;
    /* hash-table elements: one per rank described, plus the job's */
    size_t nranks = 0;
    {
        pmix_buffer_t sizer;
        PMIX_CONSTRUCT(&sizer, pmix_buffer_t);
        for (size_t n = 0; n < nchanged; n++) {
            pmix_status_t prc;
            PMIX_BFROPS_PACK(prc, pmix_globals.mypeer, &sizer,
                             &changed[n], 1, PMIX_INFO);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != prc)) {
                PMIX_ERROR_LOG(prc);
                PMIX_DESTRUCT(&sizer);
                free(changed);
                return prc;
            }
        }
        for (size_t n = 0; n < ninfo; n++) {
            pmix_status_t prc;
            pmix_info_t *iptr;
            size_t isize;

            if (!is_layout_entry(&info[n])) {
                continue;
            }
            if (!pmix_gds_base_info_array(&info[n].value, &iptr, &isize)) {
                PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                PMIX_DESTRUCT(&sizer);
                free(changed);
                return PMIX_ERR_TYPE_MISMATCH;
            }
            nkeys += isize;
            if (PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY)) {
                nranks++;
            }
            PMIX_BFROPS_PACK(prc, pmix_globals.mypeer, &sizer,
                             &info[n], 1, PMIX_INFO);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != prc)) {
                PMIX_ERROR_LOG(prc);
                PMIX_DESTRUCT(&sizer);
                free(changed);
                return prc;
            }
        }
        payload = sizer.bytes_used;
        PMIX_DESTRUCT(&sizer);
    }

    /* Size it for what is being added rather than for the job. */
    seg_size = sizeof(pmix_gds_shmem3_shared_job_data_t);
    seg_size += pmix_keyindex_sizeof_storage(nkeys);
    seg_size += 2 * sizeof(pmix_list_t);
    seg_size += sizeof(pmix_hash_table_t);
    seg_size += pmix_hash_table_sizeof_storage(1 + nranks);
    seg_size += (1 + nranks) * pmix_hash_sizeof_proc_storage();
    /* a node or app tracker per layout array, at most */
    seg_size += nlayout * (sizeof(pmix_gds_shmem3_nodeinfo_t)
                           + sizeof(pmix_gds_shmem3_app_t)
                           + 2 * sizeof(pmix_list_t)
                           + (PMIX_MAX_KEYLEN + 1));
    seg_size += nkeys * (sizeof(pmix_kval_t) + sizeof(pmix_value_t)
                         + pmix_hash_sizeof_key_entry(0)
                         + 4 * (PMIX_MAX_KEYLEN + 1));
    /* Four copies of every key string and two of every value, on the
     * same reasoning the registration estimate spells out. */
    seg_size += 5 * payload;
    seg_size *= 4;   // the same empirical fluff the other estimates carry
    seg_size *= pmix_gds_shmem3_segment_size_multiplier;

    /* Nothing reads the segment until it is published, so one that runs
     * out of room is given back and built again at twice the size - as
     * server_store_modex() does for a modex. Any other failure gives it
     * back too, leaving the build slot empty for the next addition. */
    const size_t arena_size_before = job->arena_size;
    const size_t static_used_before = job->arena_static_used;
    size_t tried = 0;
    for (;;) {
        size_t build_size;
        rc = segment_build_size(
            job, PMIX_GDS_SHMEM3_JOB_ID, seg_size, seg_size, tried, &build_size);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            break;
        }
        rc = add_job_write(job, changed, nchanged, info, ninfo, nranks, nkeys,
                           build_size);
        if (PMIX_SUCCESS == rc) {
            break;
        }
        const bool exhausted = job_build_exhausted(job);
        tried = segment_capacity(job->shmem3);
        release_job_build(job);
        arena_rewind(job, arena_size_before, static_used_before);
        job->shmem3 = PMIX_NEW(pmix_shmem_t);
        if (PMIX_UNLIKELY(NULL == job->shmem3)) {
            rc = PMIX_ERR_NOMEM;
            break;
        }
        if (!exhausted) {
            break;
        }
        PMIX_GDS_SHMEM3_VOUT(
            "%s: job data addition for namespace=%s needs more than %zu B; "
            "building it again at twice that",
            __func__, nspace, tried
        );
    }
    free(changed);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* the cached job-info reply describes the chain as it was */
    if (NULL != job->conni) {
        PMIX_RELEASE(job->conni);
        job->conni = NULL;
    }
    PMIX_GDS_SHMEM3_VOUT(
        "%s: namespace=%s published job data generation %u",
        __func__, nspace, (unsigned)(job->job_generation - 1)
    );
    /* and tell the clients already reading it */
    pmix_server_notify_gds_update(nspace);
    return PMIX_SUCCESS;
}

pmix_gds_base_module_t pmix_shmem3_module = {
    .name = PMIX_GDS_SHMEM3_NAME,
    /* fetch() may be called from a thread other than the progress
     * thread. It holds a reference to the job tracker for the duration,
     * which keeps the segments mapped, and everything it reads from
     * them is immutable - a segment a client can see is never written
     * again. See pmix_gds_shmem3_fetch(). */
    .is_tsafe = true,
    .local_only = true,
    .init = module_init,
    .finalize = module_finalize,
    .assign_module = assign_module,
    .cache_job_info = server_cache_job_info,
    .register_job_info = server_register_job_info,
    .store_job_info = store_job_info,
    .store = NULL,
    .store_modex = server_store_modex,
    .fetch = pmix_gds_shmem3_fetch,
    .setup_fork = server_setup_fork,
    .add_nspace = server_add_nspace,
    .del_nspace = del_nspace,
    .add_session = server_add_session,
    .del_session = server_del_session,
    .pack_update = server_pack_update,
    .accept_update = client_accept_update,
    .add_job_data = server_add_job_data,
    .del_key = del_key,
    .assemb_kvs_req = NULL,
    .accept_kvs_resp = NULL,
    .mark_modex_complete = server_mark_modex_complete,
    .recv_modex_complete = client_recv_modex_complete,
    .local_committing = server_local_committing,
    .local_committed = server_local_committed,
    .build_local = server_build_local
};

/*
 * vim: ft=cpp ts=4 sts=4 sw=4 expandtab
 */
