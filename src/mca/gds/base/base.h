/* -*- C -*-
 *
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2012      Los Alamos National Security, Inc.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2020 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018      IBM Corporation.  All rights reserved.
 * Copyright (c) 2019      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2024 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */
#ifndef PMIX_GDS_BASE_H_
#define PMIX_GDS_BASE_H_

#include "src/include/pmix_config.h"

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h> /* for struct timeval */
#endif
#ifdef HAVE_STRING_H
#    include <string.h>
#endif

#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"   /* pmix_cb_t */
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/mca.h"

#include "src/mca/gds/gds.h"

BEGIN_C_DECLS

/*
 * MCA Framework
 */
PMIX_EXPORT extern pmix_mca_base_framework_t pmix_gds_base_framework;
/**
 * GDS select function
 *
 * Cycle across available components and construct the list
 * of active modules
 */
PMIX_EXPORT pmix_status_t pmix_gds_base_select(pmix_info_t info[], size_t ninfo);

/**
 * Track an active component / module
 */
struct pmix_gds_base_active_module_t {
    pmix_list_item_t super;
    int pri;
    pmix_gds_base_module_t *module;
    pmix_gds_base_component_t *component;
};
typedef struct pmix_gds_base_active_module_t pmix_gds_base_active_module_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_gds_base_active_module_t);

/* framework globals */
struct pmix_gds_globals_t {
    pmix_list_t actives;
    bool initialized;
    bool selected;
    char *all_mods;
};

typedef struct pmix_gds_globals_t pmix_gds_globals_t;

/* How to read one process's blob in a fence result - "flags" below.
 *
 * PMIX_GDS_MODEX_COMPLETE travels on the wire, as a byte after the
 * blob's pmix_proc_t: the blob is all of the process's data, so the
 * receiver drops whatever else it holds for that process. The sending
 * server sets it when it cannot list every key the process deleted (see
 * pmix_rank_info_t).
 *
 * PMIX_GDS_MODEX_OWN is set by the walker, never sent: the process is a
 * client of ours that has committed data to us, so our datastore already
 * holds that data at its newest, and the blob - packed before any later
 * commit - must not be stored over it. */
#define PMIX_GDS_MODEX_COMPLETE 0x01
#define PMIX_GDS_MODEX_OWN      0x80

/* Called once per contributing process with that process's blob, and
 * then once per involved nspace with a NULL buffer to signal "done".
 *
 * "kind" is the per-server flag byte the contribution carried - a
 * pmix_collect_t value, typed here as the byte it actually is because
 * that enum lives in pmix_globals.h, which includes this framework's
 * header rather than the other way round. It says whether the sending
 * server collected, which is a job-wide directive: the value is uniform
 * across one walk, and the walker refuses a payload whose servers
 * disagree about it. How much any one server had to send is its own
 * business and is not stated on the wire - a contribution carries what
 * its processes published since they last took part in a collecting
 * fence, and a datastore keeps what earlier ones left behind - unless
 * "flags" carries PMIX_GDS_MODEX_COMPLETE.
 *
 * "flags" is the blob's own PMIX_GDS_MODEX_* flags; 0 on the NULL call. */
typedef pmix_status_t (*pmix_gds_base_store_modex_cb_fn_t)(pmix_proc_t *proc,
                                                           pmix_buffer_t *pbkt,
                                                           uint8_t kind,
                                                           uint8_t flags);

PMIX_EXPORT extern pmix_gds_globals_t pmix_gds_globals;

/* get a list of available support - caller must free results
 * when done. The list is returned as a comma-delimited string
 * of available components in priority order */
PMIX_EXPORT char *pmix_gds_base_get_available_modules(void);

/* A server tells each process it starts which datastores it offers, in two
 * variables. PMIX_GDS_MODULE_ENV, read by this release and every later one,
 * carries the whole list. PMIX_GDS_LEGACY_MODULE_ENV is the one every
 * release reads, and some earlier releases make its list into the
 * PMIX_MCA_gds include list and fail their init over a component they do
 * not have. So that variable carries only what an earlier release can
 * have: see pmix_gds_base_legacy_modules. */
#define PMIX_GDS_MODULE_ENV        "PMIX_GDS_MODULE70"
#define PMIX_GDS_LEGACY_MODULE_ENV "PMIX_GDS_MODULE"

/* The value for PMIX_GDS_LEGACY_MODULE_ENV, given the comma-delimited list
 * of datastores the server offers: the entries a release before v7.0 can
 * have (hash, ds12, ds21), in the order given - or the whole list if it
 * holds none of them. The caller frees the result; NULL if modules is
 * NULL or memory runs out. */
PMIX_EXPORT char *pmix_gds_base_legacy_modules(const char *modules);

/* Select a gds module based on the provided directives */
PMIX_EXPORT pmix_gds_base_module_t *pmix_gds_base_assign_module(pmix_info_t *info, size_t ninfo);

/* The same, for a peer: one not on the local socket is never given a
 * module that is local_only */
PMIX_EXPORT pmix_gds_base_module_t *pmix_gds_base_assign_module_for(pmix_info_t *info,
                                                                    size_t ninfo,
                                                                    bool local_socket);

/**
 * Add any envars to a peer's environment that the module needs
 * to communicate. The API stub will rotate across all active modules, giving
 * each a chance to contribute
 *
 * @return PMIX_SUCCESS on success.
 */
PMIX_EXPORT pmix_status_t pmix_gds_base_setup_fork(const pmix_proc_t *proc, char ***env);

/* Walk an aggregated fence result and hand each proc's blob to cb_fn,
 * then call cb_fn once per nspace with a NULL buffer to signal "done".
 *
 * nspace, if not NULL, restricts the walk to blobs belonging to that
 * nspace. Local clients of different nspaces may be assigned different
 * gds modules, and each module has to be given its own nspaces' data,
 * so the same payload is walked once per participating nspace. Pass
 * NULL to store everything in the payload. */
/* For a blob flagged PMIX_GDS_MODEX_COMPLETE: the keys in "held" - what
 * the receiver holds for the process - that the blob does not carry, as
 * a NULL-terminated argv the caller frees (NULL when there are none).
 * Those are what the receiver must drop. Only plain keys count, on both
 * sides: a qualified value is never tombstoned by the sender's log, and
 * one held here may not have come from the process's commits at all (a
 * group's construct data). An entry of "held" whose value is PMIX_UNDEF
 * is not a key held either. The blob is read from where it stands
 * and left there. */
PMIX_EXPORT pmix_status_t pmix_gds_base_modex_stale(pmix_buffer_t *pbkt, pmix_list_t *held,
                                                    char ***stale);

PMIX_EXPORT pmix_status_t pmix_gds_base_store_modex(pmix_buffer_t *buff,
                                                    const char *nspace,
                                                    pmix_gds_base_store_modex_cb_fn_t cb_fn,
                                                    void *cbdata);

/**
 * Find the process identifier carried by a process-realm info array.
 *
 * PMIX_PROC_INFO_ARRAY requires the array to identify the process it
 * describes, and allows the host to do so with either PMIX_RANK (plus
 * PMIX_NSPACE where the job would otherwise be ambiguous) or
 * PMIX_PROCID. It places no requirement on where in the array that
 * identifier appears. Scan for whichever the host used rather than
 * demanding one particular key in the first position.
 *
 * PMIX_RANK is preferred when both are present. The array position
 * that carried the identifier is returned in idpos so the caller can
 * skip it when storing the remaining values - it names the array
 * rather than being data belonging to the process.
 *
 * @param array   the array of info describing the process
 * @param size    number of elements in the array
 * @param rank    OUT - the rank the array describes
 * @param idpos   OUT - index of the element that identified it
 *
 * @return PMIX_SUCCESS, or PMIX_ERR_TYPE_MISMATCH if no usable
 *         identifier is present.
 */
PMIX_EXPORT pmix_status_t pmix_gds_base_proc_array_id(const pmix_info_t *array, size_t size,
                                                      pmix_rank_t *rank, size_t *idpos);

/**
 * Expand a PMIX_NODE_MAP or PMIX_PROC_MAP value into its argv form.
 *
 * A host may give either map as a PMIX_REGEX (the classic "pmix[...]"
 * string carried in a byte object), a PMIX_REGEX2 (decoded through
 * pmix_preg first), or a plain PMIX_STRING. The node map yields one host
 * name per element; the proc map yields, per node and in the same order,
 * a comma-delimited list of the ranks on that node.
 *
 * Shared by every reader of the maps - the datastore that derives a
 * job's per-node and per-rank data from them at registration, and the
 * server that works out what an update to them changed - so the two
 * cannot read the same map differently.
 *
 * @param val     the map's value
 * @param result  OUT - an argv array the caller frees with PMIx_Argv_free
 *
 * @return PMIX_SUCCESS, PMIX_ERR_BAD_PARAM for a value with no content,
 *         PMIX_ERR_TYPE_MISMATCH for any other type, or the parser's
 *         own error.
 */
PMIX_EXPORT pmix_status_t pmix_gds_base_parse_nodemap(const pmix_value_t *val, char ***result);
PMIX_EXPORT pmix_status_t pmix_gds_base_parse_procmap(const pmix_value_t *val, char ***result);

/**
 * Take the pmix_info_t array out of a value that is meant to carry one.
 *
 * Every *_INFO_ARRAY key - session, job, app, node, proc, the
 * qualified-value wrapper and the job update - is a PMIX_DATA_ARRAY of
 * PMIX_INFO, but nothing makes it one. The value may name
 * PMIX_DATA_ARRAY and carry no array at all, and the element type
 * comes off the wire with the array, which is allocated at that type's
 * width. So check the shape here, once, rather than at each site.
 *
 * What this checks is what the array DECLARES, not what its memory
 * holds. Off the wire the two agree by construction - the unpacker
 * decoded elements of the declared type into a block it sized for them -
 * so this is the whole check. An array a host built in-process is the
 * host's word on both counts: one that says PMIX_INFO over memory that
 * is not, or names more elements than it allocated, is not detectable
 * here or anywhere else.
 *
 * @param val    the value to examine
 * @param array  OUT - the info array, set only on success
 * @param size   OUT - its number of elements, set only on success
 *
 * @return true if val is a PMIX_DATA_ARRAY of PMIX_INFO with an array
 *         present. An empty array is not refused here; a caller that
 *         needs a first element checks size itself.
 */
static inline bool pmix_gds_base_info_array(const pmix_value_t *val,
                                            pmix_info_t **array, size_t *size)
{
    if (NULL == val ||
        PMIX_DATA_ARRAY != val->type ||
        NULL == val->data.darray ||
        PMIX_INFO != val->data.darray->type ||
        NULL == val->data.darray->array) {
        return false;
    }
    *array = (pmix_info_t *) val->data.darray->array;
    *size = val->data.darray->size;
    return true;
}

/**
 * Fetch from a peer's datastore from a thread that may not be the
 * progress thread.
 *
 * ``PMIX_GDS_FETCH_KV`` reads a store that the progress thread writes,
 * so a module is only safe to call from another thread if it says so -
 * that is what ``is_tsafe`` on the module means, and what
 * ``PMIX_GDS_FETCH_IS_TSAFE`` reports.  ``gds/hash``, which is what a
 * client normally has, says no: ``pmix_hash_store()`` may grow the very
 * table a reader is walking.
 *
 * Use this wherever the calling thread is not known to be the progress
 * thread.  It runs the fetch inline when that is safe - the module
 * permits it, we already are the progress thread, or there is no
 * progress thread to hand the work to - and otherwise posts it there
 * and waits.
 *
 * **The wait is real, so the caller must be able to afford one.**  Do
 * not call this holding a lock the progress thread may want; copy what
 * you need and release it first (see the ``grouplock`` rules in
 * ``src/client/AGENTS.md``).
 *
 * @param peer  the peer whose datastore is to be read
 * @param cb    the request, filled in exactly as for PMIX_GDS_FETCH_KV
 *
 * @return whatever the module's fetch returned
 */
/**
 * Wrap a host's (sessionID, info[], ninfo) into the
 * PMIX_SESSION_INFO_ARRAY-shaped value both components already know how
 * to process - element zero is the session id, the rest is the host's
 * array. Lets add_session reuse the session-array parsing that job
 * registration has always gone through, rather than growing a second
 * one beside it.
 *
 * The host's entries are shallow copies: the caller owns them, and the
 * parsing this feeds copies whatever it keeps. So release the wrapper
 * with pmix_gds_base_release_session_info() and NEVER with
 * PMIX_DATA_ARRAY_FREE, which would free the caller's values.
 */
PMIX_EXPORT pmix_status_t pmix_gds_base_wrap_session_info(uint32_t sessionID,
                                                          pmix_info_t info[], size_t ninfo,
                                                          pmix_value_t *val);

/** Release a wrapper built by pmix_gds_base_wrap_session_info(). */
PMIX_EXPORT void pmix_gds_base_release_session_info(pmix_value_t *val);

PMIX_EXPORT pmix_status_t pmix_gds_base_fetch_kv_tsafe(struct pmix_peer_t *peer, pmix_cb_t *cb);

/* A server's read of what a process posted: our own store, then the
 * module of the process's namespace when that is another one.
 *
 * Our own store is not the whole of it. For a namespace served by
 * gds/shmem3, the PMIX_LOCAL and PMIX_GLOBAL values its local clients
 * committed are kept only in the local chain once a fence has published
 * them, and a modex it collected is kept only in that module's segments.
 * So the namespace's module is read too, with the same request:
 *
 *  - a keyed read our store answers is answered;
 *  - one our store misses, or says exists only at another scope, is
 *    answered by the namespace's module if it can, else the more
 *    telling of the two misses (PMIX_ERR_EXISTS_OUTSIDE_SCOPE over
 *    PMIX_ERR_NOT_FOUND);
 *  - a NULL-key read is the two merged, our store's copy winning where
 *    both hold the same key, so a key never comes back twice;
 *  - a read that applies no visibility rule (the host's own) answers as
 *    our store alone did before a fence moved anything: with no scope, a
 *    key's PMIX_LOCAL view before its PMIX_REMOTE one, and a NULL-key or
 *    PMIX_GLOBAL read returns each copy of a key put at two scopes.
 *
 * "ns" is the process's namespace, or NULL to look it up. The fetch is
 * made into cb exactly as PMIX_GDS_FETCH_KV would make it. Server,
 * progress thread. */
PMIX_EXPORT pmix_status_t pmix_gds_base_fetch_committed(struct pmix_namespace_t *ns,
                                                        pmix_cb_t *cb);

/* Does this process read what a process posted through
 * pmix_gds_base_fetch_committed()? A server does - including a launcher,
 * which is a tool as well - unless it is connected to a server of its
 * own whose datastore module differs from ours, in which case it reads
 * that one's, as a client would. */
PMIX_EXPORT bool pmix_gds_base_reads_committed(void);

/* Answer a node-realm request for the node's own PMIX_HOSTNAME or
 * PMIX_NODEID. A module keeps those two as fields of its node record
 * rather than on the node's info list, so a lookup that scans only the
 * list never finds them. Appends the value to "kvs" and returns
 * PMIX_SUCCESS when "key" is one of the two and the node has it;
 * returns PMIX_ERR_NOT_FOUND otherwise, leaving "kvs" alone. */
PMIX_EXPORT pmix_status_t pmix_gds_base_node_identity(const char *key, const char *hostname,
                                                      uint32_t nodeid, pmix_list_t *kvs);

/* no hash computed yet: see pmix_gds_base_job_data_changed() */
void pmix_gds_base_job_data_reset(void);

/* Which realm answers this request. The ONLY place that decides it -
 * see the note on the definition. Callers cache the answer (on a
 * pmix_cb_t, or in pmix_get_logic_t) so it is computed once per fetch. */
PMIX_EXPORT pmix_realm_t pmix_gds_base_request_realm(const char *key,
                                                     const pmix_info_t info[],
                                                     size_t ninfo);

/* Where a PMIx_Get's target is, relative to the reader. See "Who is on
 * my node" in docs/how-things-work/data_scope.rst.
 *
 * Each datastore answers it from the job data it holds: the target rank's
 * PMIX_HOSTNAME, stated by the host or derived from the node and proc
 * maps, compared with this process's own hostname and its aliases. A
 * hostname means the same node in every job; a node ID need not - the
 * ones a datastore derives are indices into one job's node map, and a
 * host may number its nodes however it likes.
 *
 * UNKNOWN means the datastore holds no hostname for the target, and the
 * visibility rule is then not applied: every copy is searched, as before
 * the rule existed. */
typedef enum {
    PMIX_GDS_LOC_UNKNOWN = 0,
    PMIX_GDS_LOC_LOCAL,
    PMIX_GDS_LOC_REMOTE
} pmix_gds_base_locality_t;

static inline pmix_gds_base_locality_t pmix_gds_base_host_locality(const char *hostname)
{
    if (NULL == hostname) {
        return PMIX_GDS_LOC_UNKNOWN;
    }
    return pmix_check_local(hostname) ? PMIX_GDS_LOC_LOCAL : PMIX_GDS_LOC_REMOTE;
}

/* Where to take the target to be. When the datastore cannot tell, a
 * PMIX_LOCAL or PMIX_REMOTE scope on the get is the reader saying where
 * the target is, and that is the best word there is. With neither, the
 * location stays unknown and every copy is searched, local first. */
static inline pmix_gds_base_locality_t
pmix_gds_base_locality_or_scope(pmix_gds_base_locality_t loc, pmix_scope_t scope)
{
    if (PMIX_GDS_LOC_UNKNOWN == loc) {
        if (PMIX_LOCAL == scope) {
            return PMIX_GDS_LOC_LOCAL;
        }
        if (PMIX_REMOTE == scope) {
            return PMIX_GDS_LOC_REMOTE;
        }
    }
    return loc;
}

/* Does a PMIX_DATA_SCOPE on a get contradict where the target is? A
 * scope of PMIX_LOCAL names "a target on this node" and PMIX_REMOTE "a
 * target on another node", so asking a target with the other one finds
 * nothing - whatever the target put. See PMIx_Get(3). A target whose
 * location is unknown contradicts nothing. */
static inline bool pmix_gds_base_scope_contradicts(pmix_scope_t scope,
                                                   pmix_gds_base_locality_t loc)
{
    return (PMIX_GDS_LOC_LOCAL == loc && PMIX_REMOTE == scope) ||
           (PMIX_GDS_LOC_REMOTE == loc && PMIX_LOCAL == scope);
}

/* Is the target this process itself? Compared exactly: PMIX_CHECK_PROCID
 * reads an empty namespace as a wildcard. Under the visibility rule a
 * process is on its own node. */
static inline bool pmix_gds_base_is_me(const pmix_proc_t *proc)
{
    return proc->rank == pmix_globals.myid.rank &&
           0 == strncmp(proc->nspace, pmix_globals.myid.nspace, PMIX_MAX_NSLEN);
}

END_C_DECLS

#endif
