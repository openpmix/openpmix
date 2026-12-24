/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2022-2026 Nanook Consulting.  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_GDS_SHMEM3_H
#define PMIX_GDS_SHMEM3_H

#include "pmix_config.h"

#include "include/pmix_common.h"

#include "src/include/pmix_globals.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_shmem.h"
#include "src/mca/gds/base/base.h"

#ifdef HAVE_STDINT_H
#include <stdint.h>
#endif

/**
 * The name of this module.
 */
#define PMIX_GDS_SHMEM3_NAME "shmem3"

/**
 * Identifies the in-memory layout of everything this component puts in a
 * shared segment.
 *
 * The server builds these structures inside the segment and its clients read
 * them *in place*, so both ends must lay them out identically. The name of
 * the component guards that across releases - an older client does not
 * recognize "shmem3" and falls back to hash - but it cannot guard two builds
 * that both call themselves shmem3 and still disagree. They disagree more
 * easily than one might expect:
 *
 *   - --enable-debug adds obj_magic_id to the FRONT of pmix_object_t, plus
 *     two fields at the back. A debug server and a default-build client
 *     differ by 24 bytes in the base class alone - pmix_list_t is 248 bytes
 *     against 192, and pmix_list_length sits at offset 240 against 184.
 *   - Any struct here gaining or losing a field during a development series,
 *     without the component being renamed.
 *
 * Both produce exactly the corruption the rename exists to prevent, so the
 * segment carries this ID and a mismatched peer declines it (see
 * pmix_shmem_segment_attach) and falls back.
 *
 * It is COMPUTED, deliberately. A hand-maintained version number is a number
 * someone has to remember to bump, and the history of this component is that
 * it does not get bumped. Distinct prime multipliers keep a growth in one
 * type from cancelling a shrink in another.
 *
 * Extend the list when a new type starts living in the segment. Types
 * reached only through a pointer still count - they are allocated in the
 * segment too. The trailing version term is for changes that alter meaning
 * without altering any size.
 */
/* 2: a segment's key index carries only the non-reserved keys. Reserved
 *    ids come from the dictionary and agree across processes, so they are
 *    resolved against the process-global index instead. No size changed,
 *    but a peer built before this looks for reserved keys in a table that
 *    no longer holds them. */
/* 3: every segment says whether a value was left out of it ("incomplete"),
 *    and a fourth kind of segment - the local chain - travels in the same
 *    blobs. A peer built before this would read the flag as part of
 *    whatever followed it. */
/* 4: a local generation keeps its PMIX_GLOBAL values in a second table,
 *    globaltab, apart from its PMIX_LOCAL ones. */
/* 5: every value type lives in the segment. A cpuset and a topology are
 *    stored flat (see PMIX_HWLOC_FLAT_SOURCE in src/hwloc/pmix_hwloc.h)
 *    and a data buffer's bytes are the segment's, so nothing is left out
 *    and the "incomplete" flag of version 3 is gone. A peer built before
 *    this would read a flat cpuset's string as an hwloc bitmap. */
/* 6: a segment holds no address outside the job's segments. The allocator
 *    is the server's own, an object names it by number and has no class
 *    pointer, a hash table names its key type by number, and a
 *    PMIX_POINTER value is stored without its pointer. */
/* 7: a hash table carries the random number that the hash of its string
 *    keys starts from. */
#define PMIX_GDS_SHMEM3_LAYOUT_VERSION 7u

#define PMIX_GDS_SHMEM3_LAYOUT_ID                                            \
    ((uint32_t)(                                                             \
        PMIX_GDS_SHMEM3_LAYOUT_VERSION                                       \
      +   3u * (uint32_t)sizeof(pmix_object_t)                               \
      +   5u * (uint32_t)sizeof(pmix_list_t)                                 \
      +   7u * (uint32_t)sizeof(pmix_list_item_t)                            \
      +  11u * (uint32_t)sizeof(pmix_hash_table_t)                           \
      +  17u * (uint32_t)sizeof(pmix_value_t)                                \
      +  19u * (uint32_t)sizeof(pmix_info_t)                                 \
      +  23u * (uint32_t)sizeof(pmix_kval_t)                                 \
      +  29u * (uint32_t)sizeof(pmix_gds_shmem3_shared_session_data_t)       \
      +  31u * (uint32_t)sizeof(pmix_gds_shmem3_shared_job_data_t)           \
      +  37u * (uint32_t)sizeof(pmix_gds_shmem3_shared_modex_data_t)         \
      +  41u * (uint32_t)sizeof(pmix_gds_shmem3_nodeinfo_t)                  \
      +  43u * (uint32_t)sizeof(pmix_gds_shmem3_app_t)                       \
      +  47u * (uint32_t)sizeof(pmix_gds_shmem3_host_alias_t)                \
      +  53u * (uint32_t)sizeof(pmix_keyindex_t)                             \
      +  59u * (uint32_t)sizeof(pmix_regattr_input_t)                        \
      +  61u * (uint32_t)sizeof(pmix_pointer_array_t)                        \
      +  67u * (uint32_t)sizeof(pmix_buffer_t)                               \
    ))

/**
 * Default component/module priority.
 */
#define PMIX_GDS_SHMEM3_DEFAULT_PRIORITY 20

BEGIN_C_DECLS

extern pmix_gds_base_module_t pmix_shmem3_module;

/**
 * Stores MCA parameter value for segment_size_multiplier.
 */
PMIX_EXPORT extern double pmix_gds_shmem3_segment_size_multiplier;

/**
 * Testing-only MCA parameter. When true, a client's attempt to attach a
 * shared-memory segment at its required fixed address is forced to fail,
 * so the switch to gds/hash can be exercised in tests without depending
 * on each process's virtual-memory layout. Never set this in production.
 */
PMIX_EXPORT extern bool pmix_gds_shmem3_force_client_attach_failure;

/**
 * Address space reserved for each modex slot in a job's arena, in bytes.
 * Setting it to zero disables the arena entirely, which restores the
 * pre-arena behavior of placing every segment independently.
 */
PMIX_EXPORT extern size_t pmix_gds_shmem3_arena_slot_size;

/**
 * How many slots a job's arena holds for each of its modex and local
 * chains - that is, how many generations of each can be mapped at once
 * and still be placed in it. A chain holds up to max_generations, and
 * one more is being built while they are all still mapped, so the
 * default is max_generations + 1. The total, twice this, is capped at 32
 * by the occupancy bitmap.
 */
PMIX_EXPORT extern size_t pmix_gds_shmem3_arena_modex_slots;

/**
 * The most generations a modex or local chain holds. A read walks at
 * most this many; the generation that would be one more is built whole -
 * everything the chain answers for, plus what has just arrived - and the
 * generations behind it are given back. 1 makes every generation whole.
 */
PMIX_EXPORT extern size_t pmix_gds_shmem3_max_generations;
PMIX_EXPORT extern size_t pmix_gds_shmem3_max_segment_size;

/**
 * How many job segments a job's arena reserves room for. The job's own
 * is the first; a host adding to a registered job publishes another
 * each time, because a published segment is never rewritten. A segment
 * past the last slot is placed independently, and a client may then
 * fail to map it at the address the server chose - see openpmix#4156.
 */
PMIX_EXPORT extern size_t pmix_gds_shmem3_arena_job_slots;

/**
 * Whether to keep away from the midpoint of the biggest hole when
 * choosing an address (see VMEM_HOLE_BIGGEST_OFFSET). On by default.
 */
PMIX_EXPORT extern bool pmix_gds_shmem3_offset_placement;

/**
 * Testing-only MCA parameter. When true, a client's attach is forced to
 * fail only for the modex segment, leaving the job and session attaches
 * at PMIx_Init alone. This is the case force_client_attach_failure
 * cannot reach: that one fails every attach, so the client falls back to
 * hash during PMIx_Init and never gets as far as a fence. Never set this
 * in production.
 */
PMIX_EXPORT extern bool pmix_gds_shmem3_force_modex_attach_failure;

/**
 * Testing-only MCA parameter. When true, a client's attach is forced to
 * fail for a JOB or SESSION segment that arrives after PMIx_Init - an
 * update, rather than the job-info reply. This is the case neither of
 * the parameters above can reach: force_client_attach_failure fails the
 * init attach too, so the client leaves PMIx_Init on hash and never
 * takes delivery of an update on shmem3, and force_modex_attach_failure
 * is scoped to the modex. Never set this in production.
 */
PMIX_EXPORT extern bool pmix_gds_shmem3_force_update_attach_failure;

/**
 * IDs for pmix_shmem_ts in pmix_gds_shmem3_job_t.
 */
typedef enum {
    PMIX_GDS_SHMEM3_JOB_ID = 0,
    PMIX_GDS_SHMEM3_SESSION_ID,
    PMIX_GDS_SHMEM3_MODEX_ID,
    /* The local chain: what the server's own clients put at PMIX_LOCAL
     * and PMIX_GLOBAL scope. Same root structure as a modex generation -
     * see "Local data" in docs/how-things-work/shmem3.rst. */
    PMIX_GDS_SHMEM3_LOCAL_ID,
    PMIX_GDS_SHMEM3_INVALID_ID
} pmix_gds_shmem3_job_shmem3_id_t;

/**
 * Bitmap container for flags associated with a pmix_shmem_t structure.
 */
typedef uint8_t pmix_gds_shmem3_status_t;

typedef enum {
    /** Indicates that caller is shmem3 creator. */
    PMIX_GDS_SHMEM3_MINE = 0x01,
    /** Indicates that the shared-memory segment is attached to. */
    PMIX_GDS_SHMEM3_ATTACHED = 0x02,
    /** Indicates that the shared-memory segment is ready for use. */
    PMIX_GDS_SHMEM3_READY_FOR_USE = 0x04
} pmix_gds_shmem3_status_flag_t;

struct pmix_gds_shmem3_jobdir_t;

typedef struct {
    pmix_gds_base_component_t super;
    /** List of jobs that I'm supporting. Progress thread only - a reader
     *  on another thread finds a job through jobdir below. */
    pmix_list_t jobs;
    /** The jobs above, as a reader on any thread finds them.
     *
     * A job tracker owns the mappings of its segments, so a reader that
     * is not on the progress thread must not have the tracker destructed
     * under it by del_nspace(). This used to be a mutex around a search
     * of the list and a retain, taken on every PMIx_Get. Now the list is
     * republished as an immutable array whenever it changes, a reader
     * finds its job there without a lock, and what the progress thread
     * takes away - an old array, a removed job, a retired generation - is
     * given back only once every read that could still see it has
     * finished. See pmix_gds_shmem3_read_begin(). */
    _Atomic(struct pmix_gds_shmem3_jobdir_t *) jobdir;
    /** The reader registry: which epoch it is, and how many reads are in
     *  progress that began in an even and in an odd one. */
    _Atomic uint64_t epoch;
    _Atomic uint64_t readers[2];
    /** What the progress thread has taken out of readers' reach and not
     *  yet given back, oldest first. Progress thread only. */
    pmix_list_t retired;
    /** List of sessions that I'm supporting. */
    pmix_list_t sessions;
} pmix_gds_shmem3_component_t;
// The component must be visible data for the linker to find it.
PMIX_EXPORT extern
pmix_gds_shmem3_component_t pmix_mca_gds_shmem3_component;

/** What fills a segment while the server builds it.
 *
 * It is the server's own and never in the segment, which records only the
 * allocator's number (see pmix_tma_register()). It lives from the time a
 * segment's root structure is laid down until the segment is published or
 * given back; a client has none. */
typedef struct {
    pmix_object_t super;
    /** The allocator itself; its data_context points back here. */
    pmix_tma_t tma;
    /** Handle to shared-memory backing store. */
    pmix_shmem_t *shmem3;
    /** The next available address in it. */
    void *next;
    /** An allocation has failed for want of space - see
     *  tma_out_of_space(). Checked by the owner after the build, so a
     *  caller that dropped the NULL still cannot leave the segment looking
     *  complete. */
    bool exhausted;
} pmix_gds_shmem3_alloc_ctx_t;
PMIX_CLASS_DECLARATION(pmix_gds_shmem3_alloc_ctx_t);

typedef struct {
    pmix_list_item_t super;
    /** Hostname. */
    char *name;
} pmix_gds_shmem3_host_alias_t;
PMIX_CLASS_DECLARATION(pmix_gds_shmem3_host_alias_t);

typedef struct {
    pmix_list_item_t super;
    /** Node ID. */
    uint32_t nodeid;
    /** Hostname. */
    char *hostname;
    /** Node name aliases. */
    pmix_list_t *aliases;
    /** Node information. */
    pmix_list_t *info;
} pmix_gds_shmem3_nodeinfo_t;
PMIX_CLASS_DECLARATION(pmix_gds_shmem3_nodeinfo_t);

typedef struct {
    /** Session ID. */
    uint32_t id;
    /** Session information. */
    pmix_list_t *sessioninfo;
    /** Node information. */
    pmix_list_t *nodeinfo;
} pmix_gds_shmem3_shared_session_data_t;

/* One segment in a chain of them, newest first.
 *
 * A read enters at the head and follows ->prior until it finds what it
 * wants or runs out, so a newer segment shadows an older one. That is
 * how a modex generation carrying only what changed can be answered
 * alongside the generations before it, which are still the only copy of
 * what it did not repeat.
 *
 * Deliberately NOT a pmix_list_t, and the difference is the whole
 * point. A read may run on the application's thread (see is_tsafe)
 * while the progress thread publishes a new generation, and a
 * pmix_list_t cannot be extended under such a reader: it is doubly
 * linked through a sentinel and carries a length counter, so a prepend
 * is several stores and a walker can catch any of them. This chain can
 * be extended under a reader, because a node is filled in completely
 * BEFORE it is published and is never written again - so publishing is
 * one release-store of the head, and a reader that has acquire-loaded
 * the head walks nodes that cannot change beneath it. A chain is only
 * ever shortened by replacing it whole (pmix_gds_shmem3_chain_replace),
 * and the nodes it replaces are retired, not released: they are given
 * back once no read that could have entered them is still running.
 *
 * None of the list operations are wanted here. It is only ever
 * prepended to and walked in one direction, which is why this carries a
 * bare ->prior rather than deriving from pmix_list_item_t.
 */
typedef struct pmix_gds_shmem3_seg_t {
    /** The segment published before this one; NULL at the end of the
     *  chain. Written once, before this node is published, and never
     *  again - which is what lets it be followed without a lock. */
    struct pmix_gds_shmem3_seg_t *prior;
    /** Which kind of data this segment holds, so a walker knows what
     *  ->smdata points at. */
    pmix_gds_shmem3_job_shmem3_id_t smid;
    pmix_gds_shmem3_status_t status;
    pmix_shmem_t *shmem3;
    /** The shared_*_data_t at the base of the segment, of the type
     *  ->smid names. */
    void *smdata;
    /** How much of the segment its allocator handed out. Server only. */
    size_t used;
    /** which generation this was, so a tombstone recorded later can be
     * told from one recorded before it - see pmix_gds_shmem3_tombstone_t */
    uint32_t generation;
    /** This generation holds everything its chain answers for, so it was
     *  published with no ->prior and the generations it replaced were
     *  retired. Modex and local chains only. */
    bool whole;
} pmix_gds_shmem3_seg_t;

/** The head of a chain.
 *
 * Atomic so that publishing is a single store and entering the chain a
 * single load. Use pmix_gds_shmem3_chain_publish() and
 * pmix_gds_shmem3_chain_head() rather than touching it directly - they
 * carry the release/acquire pairing the discipline above depends on.
 */
typedef _Atomic(pmix_gds_shmem3_seg_t *) pmix_gds_shmem3_chain_t;

typedef struct {
    pmix_list_item_t super;
    /** Session ID, or UINT32_MAX for a job that has not named one.
     *
     * Held here as well as in smdata, and this is the copy every lookup
     * reads. smdata lives inside the segment, so an id taken from there
     * cannot answer the question that has to be settled before the
     * segment exists: which session is this, and does another job
     * already hold it?
     *
     * UINT32_MAX also marks the private object job_construct() gives
     * every job. Those are never shared - two jobs that have not named a
     * session are not thereby in the same one - and never appear on
     * pmix_mca_gds_shmem3_component.sessions.
     */
    uint32_t id;
    /** Whose copy of the session this is.
     *
     * A session's segment is readable only by the user it is given to -
     * see shmem3_segment_fix_perms() - and a session holds the jobs of
     * any number of users: on a DVM serving several, every one of their
     * jobs is in its default session. So each user gets a copy of their
     * own, with its own segments, built from the session's description
     * and kept up to date with it.
     *
     * (uid_t)-1 marks the session's own record, of which there is one
     * per named session. It never has segments: it holds the whole
     * description (sinfo), so that a copy made for a user arriving later
     * starts from all of it. */
    uid_t uid;
    /** How many jobs hold this copy. A user's copy - and the segment
     *  files it owns - goes when the last of that user's jobs in the
     *  session does: nothing else of that user's can be reading it, and
     *  a user's file must not outlive the user's jobs. */
    size_t njobs;
    /** Is this on pmix_mca_gds_shmem3_component.sessions, holding the
     *  list's reference? */
    bool listed;
    /** The session's description: for the session's own record, the
     *  whole of it, always; for a user's copy, held until there is a
     *  segment to put it in.
     *
     *  A host may register a session before any job is running in it,
     *  and the segment cannot be built that early: it is placed in, and
     *  named after, a job. So the description is kept here - a deep copy,
     *  since the host is free to release its array once the registration
     *  callback returns - and written into the segment when the first job
     *  in the session builds it. NULL for a session nobody has described.
     */
    pmix_info_t *sinfo;
    size_t nsinfo;
    /** Has the session's description been written into the segment
     *  being built?
     *
     *  Distinct from PMIX_GDS_SHMEM3_READY_FOR_USE, which is only set
     *  once the whole of a job's store completes. This says "the session
     *  half is done", so the build does not write a description twice;
     *  one arriving after it goes through
     *  pmix_gds_shmem3_session_describe(), which publishes only what
     *  differs. A first job's own session array is merged into the held
     *  description before its build (merge_own_session_array()), so it
     *  is part of what is written. Cleared when a build is given back
     *  (release_registration_build()).
     */
    bool described;
    /** How many segments this session has published. Names the next
     *  one's segment, so two describing one session cannot
     *  collide. */
    uint32_t generation;
    /** The segment being BUILT, and its status. No reader touches these:
     *  a segment becomes readable by being published onto the chain
     *  below, whole. Same split as the modex - see
     *  pmix_gds_shmem3_job_t. */
    pmix_shmem_t *shmem3;
    pmix_gds_shmem3_status_t shmem3_status;
    /** Session data stored in shared-memory, while it is being built. */
    pmix_gds_shmem3_shared_session_data_t *smdata;
    /** What fills it - see pmix_gds_shmem3_alloc_ctx_t. */
    pmix_gds_shmem3_alloc_ctx_t *alloc;
    /** Every published segment describing this session, newest first.
     *
     * A session's resources change under it - PMIX_SESSION_EXTEND grows
     * one "in terms of time or resources", a node goes down - so its
     * description is not written once. A segment a client has mapped can
     * never be rewritten, so an update is a NEW segment carrying what
     * changed, published here; a read walks newest-first and stops at
     * the first segment answering for the key. */
    pmix_gds_shmem3_chain_t segments;
    /* As for a job's chain - see the note there. A session segment that
     * could not be mapped leaves the session's older values answering
     * in place of the ones that replaced them. */
    bool chain_incomplete;
} pmix_gds_shmem3_session_t;
PMIX_CLASS_DECLARATION(pmix_gds_shmem3_session_t);

/**
 * Shared data structures that reside in shared-memory. The server populates
 * these data and clients are only permitted to read from them.
 *
 * Note that the shared data structures in pmix_gds_shmem3_shared_*_data_t are
 * pointers since their respective locations must reside on the shared heap
 * located in shared-memory and managed by a shared-memory TMA.
 */
typedef struct {
    /** List containing this job's node information. */
    pmix_list_t *nodeinfo;
    /** List of applications in this job. */
    pmix_list_t *appinfo;
    /** Stores static local (node) job data. */
    pmix_hash_table_t *local_hashtab;
    /** Translates the NON-RESERVED key indices stored in local_hashtab.
     *
     * Same split as the modex segment's keyindex; see the note there. A
     * reserved attribute's id comes from the dictionary and is the same
     * in every process, so it is not carried here - lookup_key() sends
     * anything below PMIX_INDEX_BOUNDARY to the process-global index
     * instead. What is left is the keys a host supplied that the
     * Standard does not define, which are numbered on first encounter
     * and so genuinely cannot be agreed in advance.
     *
     * Clients map the segment read-only, so they must reach this only
     * through pmix_hash_find_key() and friends, which never register. */
    pmix_keyindex_t *keyindex;
} pmix_gds_shmem3_shared_job_data_t;

typedef struct {
    /** Stores static modex data. In a local generation, only what was
     *  put at PMIX_LOCAL scope - see globaltab. */
    pmix_hash_table_t *hashtab;
    /** A local generation only: what was put at PMIX_GLOBAL scope, kept
     *  apart from hashtab so the server can tell a value it may send to
     *  another node from one it may not. NULL in a modex generation,
     *  which holds a process's PMIX_REMOTE and PMIX_GLOBAL values
     *  together. Shares hashtab's keyindex. */
    pmix_hash_table_t *globaltab;
    /** Translates the NON-RESERVED key indices stored in hashtab and
     *  globaltab above.
     *
     * An index in that table crosses a process boundary - the server
     * writes it and every local client reads it - so the two ends have
     * to agree on what it means. They agree in two different ways, and
     * only one of them needs anything stored here:
     *
     *  - a RESERVED attribute is numbered by the dictionary, and those
     *    ids are pinned in contrib/dictionary_ids.txt precisely so that
     *    they are the same in every process and every release. Nothing
     *    has to be carried, so nothing is: lookup_key() resolves any id
     *    below PMIX_INDEX_BOUNDARY against the process-global index.
     *  - a NON-RESERVED key is numbered on first encounter, in an order
     *    that depends on what arrived and when, so no two processes can
     *    be assumed to agree. Those go here, beside the data they
     *    describe, where they only have to be consistent within this one
     *    segment - which they are, because exactly one process writes it.
     *
     * The reserved half used to be carried here too, which meant the
     * server allocated several hundred entries out of the segment, for
     * every generation, to say what the dictionary already said.
     *
     * Clients map the segment read-only, so they must reach this only
     * through pmix_hash_find_key() and friends, which never register. */
    pmix_keyindex_t *keyindex;
} pmix_gds_shmem3_shared_modex_data_t;

/* A key this job has been told to stop answering for.
 *
 * Deliberately NOT in shared memory. A segment a client can see is never
 * written again, so a tombstone cannot go into one that already holds
 * the key - it would have to be a new segment, mapped by every local
 * client, for a few bytes per deleted key. Each process keeps its own
 * record instead, built from the notification its server already sends,
 * and a client that attaches later is given the list in the job-info
 * reply.
 *
 * "generation" is the modex generation current when the removal was
 * recorded, and "local_generation" the local chain's. Job-segment data is
 * written once and never re-published, so a tombstone against it always
 * applies; modex and local data can legitimately come back, so a
 * tombstone only shadows the generations of each chain up to the one it
 * was recorded at - each chain compared against its own number. */
typedef struct pmix_gds_shmem3_tombstone_t {
    /** The record before this one in its key bucket - see
     *  pmix_gds_shmem3_tombstone_index_t - and in its rank bucket. NULL
     *  at the end of each. */
    struct pmix_gds_shmem3_tombstone_t *prior;
    struct pmix_gds_shmem3_tombstone_t *rank_prior;
    pmix_rank_t rank;
    char *key;
    uint32_t generation;
    uint32_t local_generation;
} pmix_gds_shmem3_tombstone_t;

/* A job's tombstones, found by rank and key, and by rank alone.
 *
 * Each bucket is a chain with the discipline of pmix_gds_shmem3_seg_t: a
 * record is complete before it is published onto the head of its
 * bucket, and is never written again - so a reader that has
 * acquire-loaded the index and then a bucket head walks a chain that
 * cannot change beneath it, and neither recording a deletion nor reading
 * one needs a lock. Only the progress thread writes.
 *
 * An index is never shrunk or reordered in place. When it fills, or when
 * a whole generation leaves records with nothing left to shadow (see
 * prune_tombstones() in gds_shmem3.c), a new one is built from the
 * records that remain and published in its place, and the old one is
 * retired - released once no read can still be in it. */
typedef struct {
    /** A power of two. */
    size_t nbuckets;
    /** How many records it holds. Written by the progress thread only;
     *  read anywhere, so atomic. */
    _Atomic size_t count;
    /** nbuckets heads by rank and key, then nbuckets by rank. */
    _Atomic(pmix_gds_shmem3_tombstone_t *) heads[];
} pmix_gds_shmem3_tombstone_index_t;

/** A job's tombstone index; NULL for a job nobody has deleted from. */
typedef _Atomic(pmix_gds_shmem3_tombstone_index_t *) pmix_gds_shmem3_tombstones_t;


PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_gds_shmem3_modex_seg_t);

typedef struct {
    pmix_list_item_t super;
    /** The job's user: whose copy of the session it reads */
    uid_t uid;
    /** Namespace identifier (name). */
    char *nspace_id;
    /** Pointer to the namespace. */
    pmix_namespace_t *nspace;
    /** Pointer to this job's session information. */
    pmix_gds_shmem3_session_t *session;
    /** Stores status for shmem3. */
    pmix_gds_shmem3_status_t shmem3_status;
    /** Shared-memory object that maintains backing store for smdata data. */
    pmix_shmem_t *shmem3;
    /** Stores status for modex_shmem3. */
    pmix_gds_shmem3_status_t modex_shmem3_status;
    /** Which modex this job is on.
     *
     * Each modex gets its own segment rather than being written into the
     * one before it, because clients have that one mapped and a segment
     * a client can see must never be written again. The counter names
     * the segment, so successive generations do not collide; the
     * client tells them apart by that path, which is already in the seg
     * blob, so nothing on the wire changes.
     *
     * Only the server's counter names anything - a client is told the
     * path - but BOTH ends have to advance it, because it is also what
     * dates a tombstone (see pmix_gds_shmem3_tombstone_t). A client that
     * left it at zero stamped every tombstone with generation zero, and
     * "generation <= t->generation" then held for every generation it
     * ever mapped: a key deleted and re-published in a later fence stayed
     * invisible to that client for the rest of the run. The two counters
     * are never compared with each other, so they do not have to agree -
     * each only has to advance whenever ITS process takes on a new
     * generation.
     */
    pmix_atomic_uint32_t modex_generation;
    /** Server only: bytes in the contribution store_modex() is walking.
     *  The modex segment is sized from this, not from any one proc's
     *  blob, because every proc of the namespace lands in that segment. */
    size_t modex_bytes;
    /** Server only: the capacity of the modex segment that has just run
     *  out of room, or zero for a first build - see
     *  server_store_modex(). */
    size_t modex_tried;
    /** Shared-memory object that maintains backing store for smmodex data. */
    pmix_shmem_t *modex_shmem3;
    /** Points to shared job data located in a shared-memory segment. */
    pmix_gds_shmem3_shared_job_data_t *smdata;
    /** What fills the segment smdata is in, while it is being built. */
    pmix_gds_shmem3_alloc_ctx_t *alloc;
    /** Points to shared modex data located in a shared-memory segment. */
    pmix_gds_shmem3_shared_modex_data_t *smmodex;
    /** As alloc, for smmodex. */
    pmix_gds_shmem3_alloc_ctx_t *modex_alloc;
    /* There is no lock here, and that is the design rather than an
     * omission.
     *
     * This module is is_tsafe, so pmix_gds_shmem3_fetch() runs on the
     * APPLICATION's thread (see try_local_fetch() in
     * src/client/pmix_client_get.c, which is on by default) while the
     * progress thread publishes new data. Everything such a read walks
     * is therefore either immutable or a chain:
     *
     *   - what is IN a segment is written once, before any client can
     *     see it, and never again;
     *   - a segment, a chain node and the tracker itself are given back
     *     only once every read that could reach them has finished (see
     *     pmix_gds_shmem3_read_begin()), so nothing is taken away
     *     mid-read;
     *   - modex generations are chains whose nodes are complete before
     *     they are published and never rewritten - so entering one is a
     *     single acquire-load and the rest of the walk needs nothing. A
     *     chain is shortened only by publishing a whole generation with
     *     no ->prior, which leaves the nodes behind it intact for any
     *     read already among them;
     *   - tombstones are an index of such chains: one acquire-load for
     *     the index, one for the bucket, and a record is complete before
     *     it is published onto a bucket. The index is replaced whole,
     *     never changed in place except by a record added to a bucket,
     *     and the one it replaces is retired like a segment.
     *
     * A lock used to stand here because none of those three were true.
     * If you add state that a read consults, make it one of the three
     * rather than reaching for a mutex: a lock on this path is paid by
     * every PMIx_Get, which is what this component exists to make fast.
     */
    /** Keys this job has been told to stop answering for. Process-local;
     * see pmix_gds_shmem3_tombstone_t. */
    pmix_gds_shmem3_tombstones_t tombstones;
    /** Modex generations older than the current one, newest first.
     *
     * Non-empty only when a delta contribution has been stored: such a
     * generation holds just what changed, so what came before it is
     * still the only copy of everything it did not repeat. A read walks
     * this after the current generation. */
    /** Every published segment describing this job's own data, newest
     *  first.
     *
     * Job data used to be one segment written once, which meant a host
     * adding to it after the job was registered - PMIx_server_register_
     * resources, say - could not reach the namespaces already running.
     * A published segment can never be rewritten, so an addition is a
     * new segment carrying only what is new, and a read walks
     * newest-first.
     *
     * The fields above are the segment being BUILT, which no reader
     * touches; publishing is what makes one readable. */
    /* A segment of this realm was DELIVERED and could not be mapped.
     *
     * Set on a client when an update's fixed-address attach fails, and
     * it makes every local read of this realm decline. That looks
     * heavy-handed and is the only correct answer: an update publishes
     * a segment carrying the values that CHANGED, a read walks the
     * chain newest-first and stops at the first segment holding the
     * key, so a client missing the newest segment does not miss - it
     * answers, with the value that segment was published to replace,
     * and goes on doing so for the life of the job while every peer
     * that mapped it reads the new one. Declining turns that silent
     * wrong answer back into a miss, which the server then answers
     * correctly.
     *
     * Cleared when a delivery completes with nothing refused: the
     * server sends the whole chain on every notice and the client skips
     * what it already holds, so a clean delivery means the client is
     * once again holding everything the server has. */
    bool chain_incomplete;
    pmix_gds_shmem3_chain_t job_chain;
    /** How many job segments this job has published. Names the next
     *  one's segment, so two cannot collide. */
    uint32_t job_generation;
    /** Every published modex generation, newest first - see
     *  pmix_gds_shmem3_seg_t. The head is the current one.
     *
     * A generation is published here the moment it is complete, and a
     * read consults NOTHING else: the fields above are the generation
     * being BUILT, which no reader may see. That is what removes the
     * last mapping-related use of the lock - there is no window in which
     * a reader could catch a generation half-built or half-retired,
     * because a reader cannot see it until it is whole.
     *
     * It holds at most pmix_gds_shmem3_max_generations: the generation
     * that would be one more is built whole and replaces the chain - see
     * modex_build_whole. */
    pmix_gds_shmem3_chain_t modex_chain;
    /** The generation in the build slot holds everything the modex chain
     *  answers for, and replaces it when published. The server decides it
     *  when the build starts; a client is told it in the seg blob. */
    bool modex_build_whole;
    /** Server only: what the generations a whole build replays hold - the
     *  bytes their allocators handed out and the keys their indices
     *  registered - so the build's segment is sized for them too. */
    size_t modex_merge_bytes;
    size_t modex_merge_keys;
    /** Client only: the modex chain does not hold the whole history. A
     *  generation was missed - it could not be mapped, or there was no
     *  room to map it - so the chain was given back, and what is on it
     *  now is only what arrived since. That still answers a keyed read
     *  rightly (what it lacks misses and goes to the server); a NULL-key
     *  read declines. Cleared when a whole generation is attached. Set
     *  and cleared on the progress thread, read on any. */
    _Atomic bool modex_incomplete;
    /** The local chain - what the server's own clients put at PMIX_LOCAL
     *  and PMIX_GLOBAL scope - and its build slot. Same discipline as the
     *  modex fields above; see "Local data" in shmem3.rst. A same-node
     *  target is read from this chain, never from the modex. */
    pmix_gds_shmem3_status_t local_shmem3_status;
    pmix_shmem_t *local_shmem3;
    pmix_gds_shmem3_shared_modex_data_t *smlocal;
    /** As alloc, for smlocal. */
    pmix_gds_shmem3_alloc_ctx_t *local_alloc;
    /** Dates tombstones and names segments, as modex_generation
     *  does for the modex - both ends advance it. */
    pmix_atomic_uint32_t local_generation;
    pmix_gds_shmem3_chain_t local_chain;
    /** As modex_build_whole, for the local chain. It has no counterpart
     *  to modex_incomplete: a local generation a client misses costs it
     *  only speed, since a key one replaced was tombstoned when it was
     *  committed (see server_local_committed()), so the older generations
     *  never answer wrongly. */
    bool local_build_whole;
    /** Server only: the ranks with PMIX_LOCAL or PMIX_GLOBAL data
     *  committed since the last local generation was built, and the keys
     *  each committed: a set of "rank:key" strings, NULL when empty. The
     *  next fence's generation carries exactly these, so a fence with
     *  nothing new adds none. Progress-thread state; no reader touches it. */
    pmix_hash_table_t *local_pending;
    /** Base of this job's reserved address-space arena, or 0 if it has
     *  none. See "The address-space arena" in AGENTS.md.
     *
     * Every process that takes part in this job - the server and each of
     * its local clients - holds the SAME range, in its own address space,
     * from the moment it learns of the job. Segments are then mapped over
     * that reservation rather than into whatever happens to be free,
     * which is what makes a fixed-address attach reliable at a point in
     * the run when the process is no longer empty.
     */
    uintptr_t arena_base;
    /** Size of the reservation above. Zero means there is none. */
    size_t arena_size;
    /** Bytes of the arena handed out to segments that live for as long as
     *  the job does (the job segment). Server-side only: a client maps
     *  wherever the server tells it to, so it has no carving to do. */
    size_t arena_static_used;
    /** Size of each modex slot at the top of the arena.
     *
     * A modex generation gets a slot of its own and holds it for as long
     * as it is readable, which is NOT just until the next one arrives: a
     * delta generation carries only what changed, so the generations
     * before it stay mapped and answerable on job->modex_chain. The
     * slots therefore have to be allocated and freed, not alternated
     * between - see arena_alloc_modex(), which reads the occupancy off
     * the live segments rather than keeping a tally that could drift.
     * Server-side only, like arena_static_used. */
    size_t arena_slot_bytes;
    /** How many modex slots the arena was reserved with. A generation
     *  that arrives when they are all taken places itself outside the
     *  arena, the way everything did before there was one. */
    size_t arena_slots;
    /** Packed connection information to this segment. */
    pmix_buffer_t *conni;
} pmix_gds_shmem3_job_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_gds_shmem3_job_t);

typedef struct {
    pmix_list_item_t super;
    /** Application number. */
    uint32_t appnum;
    /** Application info. */
    pmix_list_t *appinfo;
    /** Node information. */
    pmix_list_t *nodeinfo;
} pmix_gds_shmem3_app_t;
PMIX_CLASS_DECLARATION(pmix_gds_shmem3_app_t);

/** The jobs a reader can find - see pmix_mca_gds_shmem3_component.jobdir.
 *  Immutable once published. */
typedef struct pmix_gds_shmem3_jobdir_t {
    size_t njobs;
    pmix_gds_shmem3_job_t *jobs[];
} pmix_gds_shmem3_jobdir_t;

/**
 * Find the job tracker for an nspace from any thread.
 *
 * Only inside a read - between pmix_gds_shmem3_read_begin() and
 * pmix_gds_shmem3_read_end() - and the answer is good only until the
 * read ends. No reference is taken: the tracker cannot be destructed
 * while the read is in progress, because a removed tracker is released
 * only once every read that could have found it has finished.
 *
 * Never creates. NULL if there is no such tracker, which for a reader
 * simply means "nothing to read here".
 */
PMIX_EXPORT pmix_gds_shmem3_job_t *
pmix_gds_shmem3_find_job_reading(
    const pmix_nspace_t nspace
);

END_C_DECLS

#endif

/*
 * vim: ft=cpp ts=4 sts=4 sw=4 expandtab
 */
