/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 *
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_GDS_HASH_H
#define PMIX_GDS_HASH_H

#include "src/include/pmix_config.h"

#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_hash.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"

#include "src/mca/gds/gds.h"

BEGIN_C_DECLS

typedef struct {
    pmix_gds_base_component_t super;
    pmix_list_t mysessions;
    pmix_list_t myjobs;
} pmix_gds_hash_component_t;

/* the component must be visible data for the linker to find it */
PMIX_EXPORT extern pmix_gds_hash_component_t pmix_mca_gds_hash_component;
extern pmix_gds_base_module_t pmix_hash_module;

/* Define a bitmask to track what information may not have
 * been provided but is computable from other info */
#define PMIX_HASH_JOB_SIZE  0x00000002
#define PMIX_HASH_MAX_PROCS 0x00000004
#define PMIX_HASH_NUM_NODES 0x00000008
#define PMIX_HASH_PROC_MAP  0x00000010
#define PMIX_HASH_NODE_MAP  0x00000020

/* struct definitions */
typedef struct {
    pmix_list_item_t super;
    uint32_t session;
    pmix_list_t sessioninfo;
    pmix_list_t nodeinfo;
} pmix_session_t;
PMIX_CLASS_DECLARATION(pmix_session_t);

typedef struct {
    pmix_list_item_t super;
    char *ns;
    pmix_namespace_t *nptr;
    /* A process's put data is held once, in the table for the scope it
     * was put at: "local" (PMIX_LOCAL), "remote" (PMIX_REMOTE) or "global"
     * (PMIX_GLOBAL). A key in "global" is in neither of the others for
     * that rank - see store_scoped() in gds_hash.c - so a reader on this
     * node reads local + global, and one elsewhere remote + global, with
     * nothing to merge. "internal" holds what the host says about the job
     * and its processes, PMIX_INTERNAL puts, and (on a client) what was
     * read from the server about other processes. */
    pmix_hash_table_t internal;
    pmix_hash_table_t remote;
    pmix_hash_table_t local;
    pmix_hash_table_t global;
    bool gdata_added;
    pmix_list_t apps;
    pmix_list_t nodeinfo;
    pmix_session_t *session;
    /* Job-level values added AFTER this namespace was registered, held
     * so they can be pushed to clients that are already running.
     *
     * This is what gds/shmem3 gets for free from its segment chain: a
     * client there is told which segments to map and skips the ones it
     * holds, so the notice is a handful of descriptors however much data
     * they describe. Here the data itself has to travel, so packing the
     * whole job-level set on every notice would send the node map and
     * proc map to every local client each time a session changed. This
     * list is bounded by what a host has actually added instead.
     *
     * Cumulative and replaced by key, so it stays bounded by the number
     * of distinct keys added and a client that missed one notice catches
     * up on the next. Server-side only. */
    pmix_list_t updates;
    /* The same, for the job's layout: the PMIX_NODE_INFO_ARRAY,
     * PMIX_APP_INFO_ARRAY and PMIX_PROC_INFO_ARRAY entries an update has
     * changed (see pmix_server_job_layout.c). One entry per node, app or
     * process, merged by key as further updates arrive, so it is bounded
     * by what the updates have touched. Server-side only. */
    pmix_list_t layout_updates;
} pmix_job_t;
PMIX_CLASS_DECLARATION(pmix_job_t);

typedef struct {
    pmix_list_item_t super;
    uint32_t appnum;
    pmix_list_t appinfo;
    pmix_list_t nodeinfo;
    pmix_job_t *job;
} pmix_apptrkr_t;
PMIX_CLASS_DECLARATION(pmix_apptrkr_t);

typedef struct {
    pmix_list_item_t super;
    uint32_t nodeid;
    char *hostname;
    char **aliases;
    pmix_list_t info;
} pmix_nodeinfo_t;
PMIX_CLASS_DECLARATION(pmix_nodeinfo_t);

extern pmix_status_t pmix_gds_hash_process_node_array(pmix_value_t *val, pmix_list_t *tgt);

extern pmix_status_t pmix_gds_hash_process_app_array(pmix_value_t *val, pmix_job_t *trk);

extern pmix_status_t pmix_gds_hash_process_job_array(pmix_info_t *info, pmix_job_t *trk,
                                                     uint32_t *flags, char ***procs, char ***nodes);

extern pmix_status_t pmix_gds_hash_process_session_array(pmix_value_t *val, pmix_job_t *trk);

/* File a lone key that names a realm - session, node or app - where that
 * realm keeps its values, so the fetch that asks for it there finds it.
 * sid is the session the description named, UINT32_MAX for "the job's
 * own". Returns PMIX_ERR_TAKE_NEXT_OPTION for a key with no realm of its
 * own, which the caller stores as job-level data. Used by every path that
 * takes such a key: registration (at the top level or inside a
 * PMIX_JOB_INFO_ARRAY), the reply to a keyed get, and an update. */
extern pmix_status_t pmix_gds_hash_store_lone_realm_key(pmix_job_t *trk, uint32_t sid,
                                                       const char *key,
                                                       pmix_value_t *value);

extern pmix_job_t *pmix_gds_hash_get_tracker(const pmix_nspace_t nspace, bool create);

extern pmix_session_t* pmix_gds_hash_check_session(pmix_job_t *trk,
                                                   uint32_t sid,
                                                   bool create);
extern pmix_status_t pmix_gds_hash_xfer_sessioninfo(pmix_peer_t *peer,
                                                    pmix_session_t *sptr,
                                                    const char *key,
                                                    pmix_list_t *kvs);

/* Decode a PMIX_NODE_MAP / PMIX_PROC_MAP value into an argv array. The
 * value may be a PMIX_REGEX byte object, a PMIX_REGEX2, or a plain
 * PMIX_STRING; anything else is PMIX_ERR_TYPE_MISMATCH. */
extern pmix_status_t pmix_gds_hash_parse_nodemap(const pmix_value_t *val, char ***nodes);

extern pmix_status_t pmix_gds_hash_parse_procmap(const pmix_value_t *val, char ***procs);

extern bool pmix_gds_hash_check_hostname(char *h1, char *h2);

extern bool pmix_gds_hash_check_node(pmix_nodeinfo_t *n1, pmix_nodeinfo_t *n2);

extern pmix_nodeinfo_t* pmix_gds_hash_check_nodename(pmix_list_t *nodes, char *hostname);

extern pmix_status_t pmix_gds_hash_store_map(pmix_job_t *trk, char **nodes, char **ppn,
                                             uint32_t flags);

extern pmix_status_t pmix_gds_hash_fetch(struct pmix_peer_t *peer,
                                         const pmix_proc_t *proc, pmix_scope_t scope, bool copy,
                                         const char *key, pmix_info_t qualifiers[], size_t nqual,
                                         pmix_realm_t realm, bool visibility, bool exact,
                                         pmix_list_t *kvs);

extern pmix_status_t pmix_gds_hash_fetch_sessioninfo(pmix_peer_t *peer,
                                                     const char *key,
                                                     pmix_job_t *trk,
                                                     pmix_info_t *info, size_t ninfo,
                                                     pmix_list_t *kvs);

extern pmix_status_t pmix_gds_hash_fetch_nodeinfo(pmix_peer_t *peer,
                                                  const char *key,
                                                  pmix_list_t *tgt, pmix_info_t *info, size_t ninfo,
                                                  pmix_list_t *kvs);

extern pmix_status_t pmix_gds_hash_fetch_appinfo(pmix_peer_t *peer,
                                                 const char *key,  pmix_list_t *tgt,
                                                 pmix_info_t *info, size_t ninfo, pmix_list_t *kvs);

extern pmix_status_t pmix_gds_hash_store(const pmix_proc_t *proc, pmix_scope_t scope,
                                         pmix_kval_t *kv);

extern pmix_status_t pmix_gds_hash_store_qualified(pmix_hash_table_t *ht,
                                                   pmix_rank_t rank,
                                                   pmix_value_t *value);

extern pmix_status_t pmix_gds_hash_fetch_arrays(struct pmix_peer_t *pr, pmix_buffer_t *reply);

END_C_DECLS

#endif
