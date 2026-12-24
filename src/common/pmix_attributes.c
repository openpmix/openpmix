/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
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
 */
#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "pmix_common.h"
#include "include/pmix_server.h"

#include "src/client/pmix_client_ops.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_hash.h"

#include "src/common/pmix_attributes.h"
#include "src/include/pmix_dictionary.h"

static bool initialized = false;
static pmix_list_t client_attrs;
static pmix_list_t server_attrs;
static pmix_list_t host_attrs;
static pmix_list_t tool_attrs;

typedef struct {
    char *function;
    char **attrs;
} pmix_attr_init_t;

typedef struct {
    pmix_list_item_t super;
    char *function;
    char **attrs;
    /* the last request answered with this - see pmix_attrs_query_start */
    uint64_t answered;
} pmix_attribute_trk_t;

static void atrkcon(pmix_attribute_trk_t *p)
{
    p->function = NULL;
    p->attrs = NULL;
    p->answered = 0;
}
static void atrkdes(pmix_attribute_trk_t *p)
{
    if (NULL != p->function) {
        free(p->function);
    }
    PMIx_Argv_free(p->attrs);
}
static PMIX_CLASS_INSTANCE(pmix_attribute_trk_t, pmix_list_item_t, atrkcon, atrkdes);

PMIX_EXPORT void pmix_init_registered_attrs(void)
{
    size_t n;
    pmix_regattr_input_t *p;

    if (!initialized) {
        PMIX_CONSTRUCT(&client_attrs, pmix_list_t);
        PMIX_CONSTRUCT(&server_attrs, pmix_list_t);
        PMIX_CONSTRUCT(&host_attrs, pmix_list_t);
        PMIX_CONSTRUCT(&tool_attrs, pmix_list_t);

        /* Cycle across the dictionary and load a hash table with
         * translations of key -> index.
         *
         * Two different numbers here, and they are not interchangeable.
         * The table is *indexed* by attribute id, so size it by the id
         * boundary; the array is *iterated* by position, so walk it by
         * the entry count. Attribute ids are append-only and a retired
         * one leaves a gap, so the boundary runs ahead of the count as
         * soon as any attribute is removed - walking to the boundary
         * would read off the end of the array. */
        pmix_pointer_array_set_size(pmix_globals.keyindex.table, PMIX_INDEX_BOUNDARY);  // minimize realloc's
        for (n=0; n < PMIX_DICTIONARY_SIZE; n++) {
            /* Two entries can legitimately share an id: an attribute
             * and its deprecated alias are one attribute as far as the
             * datastore is concerned, because both define the same
             * string and the string is what a lookup keys on. The
             * second one has nothing to add - and pmix_hash_register_key()
             * would drop it on the floor, leaking everything allocated
             * for it - so recognize that here instead. */
            if (NULL != pmix_pointer_array_get_item(pmix_globals.keyindex.table,
                                                    pmix_dictionary[n].index)) {
                continue;
            }
            p = (pmix_regattr_input_t*)pmix_malloc(sizeof(pmix_regattr_input_t));
            p->index = pmix_dictionary[n].index;
            p->name = strdup(pmix_dictionary[n].name);
            p->string = strdup(pmix_dictionary[n].string);
            p->type = pmix_dictionary[n].type;
            p->description = PMIx_Argv_copy(pmix_dictionary[n].description);
            pmix_hash_register_key(p->index, p, &pmix_globals.keyindex);
        }
        pmix_globals.keyindex.next_id = PMIX_INDEX_BOUNDARY;

        /* Publish an immutable view of what was just built.
         *
         * Everything above runs before the progress thread starts (see
         * pmix_rte_init), and the reserved half of the index is never
         * written again after this point - a key registered later is
         * non-reserved and is numbered from the boundary up. So this
         * snapshot can be read with no synchronization at all, which is
         * what a gds module that reports is_tsafe needs: it answers a
         * keyed get on the APPLICATION'S thread, and resolving a
         * reserved key there must not touch a structure the progress
         * thread still grows and frees.
         *
         * The entries are BORROWED - pmix_globals.keyindex owns them
         * and its destructor frees them. */
        pmix_globals.dict_by_id = PMIX_NEW(pmix_pointer_array_t);
        pmix_globals.dict_by_name = PMIX_NEW(pmix_hash_table_t);
        if (NULL != pmix_globals.dict_by_id && NULL != pmix_globals.dict_by_name &&
            PMIX_SUCCESS == pmix_pointer_array_init(pmix_globals.dict_by_id,
                                                    PMIX_INDEX_BOUNDARY,
                                                    INT_MAX, 256) &&
            PMIX_SUCCESS == pmix_hash_table_init(pmix_globals.dict_by_name,
                                                 PMIX_INDEX_BOUNDARY)) {
            pmix_pointer_array_set_size(pmix_globals.dict_by_id, PMIX_INDEX_BOUNDARY);
            for (n = 0; n < (size_t) PMIX_INDEX_BOUNDARY; n++) {
                p = (pmix_regattr_input_t *)
                    pmix_pointer_array_get_item(pmix_globals.keyindex.table, (int) n);
                if (NULL == p) {
                    continue;
                }
                pmix_pointer_array_set_item(pmix_globals.dict_by_id, (int) n, p);
                if (NULL != p->string) {
                    pmix_hash_table_set_value_ptr(pmix_globals.dict_by_name, p->string,
                                                  strlen(p->string), p);
                }
            }
        } else {
            /* without it the reserved half is simply not resolved from
             * the lock-free path - a miss, which the caller handles -
             * rather than resolved unsafely */
            if (NULL != pmix_globals.dict_by_id) {
                PMIX_RELEASE(pmix_globals.dict_by_id);
                pmix_globals.dict_by_id = NULL;
            }
            if (NULL != pmix_globals.dict_by_name) {
                PMIX_RELEASE(pmix_globals.dict_by_name);
                pmix_globals.dict_by_name = NULL;
            }
        }
        initialized = true;
    }
}

static void process_reg(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *scd = (pmix_setup_caddy_t*)cbdata;
    char *level = (char*)scd->cbdata;
    char *function = scd->nspace;
    char **attrs = scd->keys;
    pmix_attribute_trk_t *fnptr;
    pmix_list_t *lst;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* select the list this will appear on */
    if (0 == strcmp(level, PMIX_CLIENT_ATTRIBUTES)) {
        lst = &client_attrs;
    } else if (0 == strcmp(level, PMIX_SERVER_ATTRIBUTES)) {
        lst = &server_attrs;
    } else if (0 == strcmp(level, PMIX_HOST_ATTRIBUTES)) {
        lst = &host_attrs;
    } else if (0 == strcmp(level, PMIX_TOOL_ATTRIBUTES)) {
        lst = &tool_attrs;
    } else {
        scd->status = PMIX_ERR_BAD_PARAM;
        PMIX_WAKEUP_THREAD(&scd->lock);
        return;
    }

    /* see if we already have this function */
    PMIX_LIST_FOREACH (fnptr, lst, pmix_attribute_trk_t) {
        if (0 == strcmp(function, fnptr->function)) {
            /* we already have this function at this level
             * so we must return an error */
            scd->status = PMIX_ERR_REPEAT_ATTR_REGISTRATION;
            PMIX_WAKEUP_THREAD(&scd->lock);
            return;
        }
    }

    fnptr = PMIX_NEW(pmix_attribute_trk_t);
    pmix_list_append(lst, &fnptr->super);
    fnptr->function = strdup(function);
    if (NULL != attrs) {
        fnptr->attrs = PMIx_Argv_copy(attrs);
    }
    scd->status = PMIX_SUCCESS;
    if (scd->copied) {
        PMIX_WAKEUP_THREAD(&scd->lock);
    }
}

PMIX_EXPORT pmix_status_t PMIx_Register_attributes(char *function, char *attrs[])
{
    pmix_setup_caddy_t *scd;

    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    /* the function name is compared against, and then duplicated, on
     * the progress thread - neither survives being handed a NULL */
    if (NULL == function) {
        return PMIX_ERR_BAD_PARAM;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Register_attributes"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    scd = PMIX_NEW(pmix_setup_caddy_t);
    scd->nspace = function;
    scd->keys = attrs;
    scd->cbdata = PMIX_HOST_ATTRIBUTES;
    scd->copied = true;
    PMIX_THREADSHIFT(scd, process_reg);
    PMIX_WAIT_THREAD(&scd->lock);
    rc = scd->status;
    PMIX_RELEASE(scd);
    return rc;
}

PMIX_EXPORT void pmix_release_registered_attrs(void)
{
    if (initialized) {
        PMIX_LIST_DESTRUCT(&client_attrs);
        PMIX_LIST_DESTRUCT(&server_attrs);
        PMIX_LIST_DESTRUCT(&host_attrs);
        PMIX_LIST_DESTRUCT(&tool_attrs);
   }
    initialized = false;
}

/* sadly, we cannot dynamically register our supported attributes
 * as that would require the user to first call the function whose
 * attributes they want to know about - which somewhat defeats the
 * purpose. Until someone comes up with a better solution, we will
 * manually maintain the list */
static pmix_attr_init_t client_fns[] = {
    {.function = "PMIx_Init",
     .attrs = (char *[]){"PMIX_TCP_URI",
                         "PMIX_TCP_REPORT_URI",
                         "PMIX_TCP_IF_INCLUDE",
                         "PMIX_TCP_IF_EXCLUDE",
                         "PMIX_TCP_IPV4_PORT",
                         "PMIX_TCP_IPV6_PORT",
                         "PMIX_TCP_DISABLE_IPV4",
                         "PMIX_TCP_DISABLE_IPV6",
                         "PMIX_USOCK_DISABLE",
                         "PMIX_SOCKET_MODE",
                         "PMIX_SINGLE_LISTENER",
                         "PMIX_GDS_MODULE",
                         "PMIX_EVENT_BASE",
                         "PMIX_EXTERNAL_PROGRESS",
                         "PMIX_BIND_PROGRESS_THREAD",
                         "PMIX_BIND_REQUIRED",
                         "PMIX_EXTERNAL_AUX_EVENT_BASE",
                         "PMIX_PROGRAMMING_MODEL",
                         "PMIX_MODEL_LIBRARY_NAME",
                         "PMIX_MODEL_LIBRARY_VERSION",
                         "PMIX_THREADING_MODEL",
                         "PMIX_MODEL_NUM_THREADS",
                         "PMIX_MODEL_NUM_CPUS",
                         "PMIX_MODEL_CPU_TYPE",
                         "PMIX_MODEL_AFFINITY_POLICY",
                         "PMIX_MODEL_PHASE_NAME",
                         "PMIX_MODEL_PHASE_TYPE",
                         "PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         "PMIX_NODE_INFO_ARRAY",
                         "PMIX_HOSTNAME_KEEP_FQDN",
                         "PMIX_TOPOLOGY2",
                         "PMIX_SERVER_URI",
                         "PMIX_DEBUG_STOP_IN_INIT",
                         "PMIX_IOF_TAG_OUTPUT",
                         "PMIX_TAG_OUTPUT",
                         "PMIX_IOF_RANK_OUTPUT",
                         "PMIX_IOF_TIMESTAMP_OUTPUT",
                         "PMIX_TIMESTAMP_OUTPUT",
                         "PMIX_IOF_XML_OUTPUT",
                         "PMIX_IOF_OUTPUT_TO_FILE",
                         "PMIX_OUTPUT_TO_FILE",
                         "PMIX_IOF_OUTPUT_TO_DIRECTORY",
                         "PMIX_OUTPUT_TO_DIRECTORY",
                         "PMIX_IOF_FILE_ONLY",
                         "PMIX_OUTPUT_NOCOPY",
                         "PMIX_IOF_MERGE_STDERR_STDOUT",
                         "PMIX_MERGE_STDERR_STDOUT",
                         "PMIX_IOF_LOCAL_OUTPUT",
                         "PMIX_IOF_FILE_PATTERN",
                         NULL}},
    {.function = "PMIx_Finalize", .attrs = (char *[]){"PMIX_EMBED_BARRIER", NULL}},
    {.function = "PMIx_Initialized", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Abort", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Store_internal", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Put", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Commit", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Fence",
     .attrs = (char *[]){"PMIX_COLLECT_DATA",
                         "PMIX_COLLECT_GENERATED_JOB_INFO",
                         "PMIX_ALL_CLONES_PARTICIPATE",
                         "PMIX_TIMEOUT",
                         "PMIX_COLLECTIVE_ALGO",
                         "PMIX_COLLECTIVE_ALGO_REQD",
                         NULL}},
    {.function = "PMIx_Fence_nb",
     .attrs = (char *[]){"PMIX_COLLECT_DATA",
                         "PMIX_COLLECT_GENERATED_JOB_INFO",
                         "PMIX_ALL_CLONES_PARTICIPATE",
                         "PMIX_TIMEOUT",
                         "PMIX_COLLECTIVE_ALGO",
                         "PMIX_COLLECTIVE_ALGO_REQD",
                         NULL}},
    {.function = "PMIx_Get",
     .attrs = (char *[]){"PMIX_TIMEOUT",
                         "PMIX_OPTIONAL",
                         "PMIX_IMMEDIATE",
                         "PMIX_GET_REFRESH_CACHE",
                         "PMIX_DATA_SCOPE",
                         "PMIX_GET_POINTER_VALUES",
                         "PMIX_GET_STATIC_VALUES",
                         "PMIX_SESSION_INFO",
                         "PMIX_JOB_INFO",
                         "PMIX_APP_INFO",
                         "PMIX_NODE_INFO",
                         "PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         "PMIX_APPNUM",
                         NULL}},
    {.function = "PMIx_Get_nb",
     .attrs = (char *[]){"PMIX_TIMEOUT",
                         "PMIX_OPTIONAL",
                         "PMIX_IMMEDIATE",
                         "PMIX_GET_REFRESH_CACHE",
                         "PMIX_DATA_SCOPE",
                         "PMIX_GET_POINTER_VALUES",
                         "PMIX_GET_STATIC_VALUES",
                         "PMIX_SESSION_INFO",
                         "PMIX_JOB_INFO",
                         "PMIX_APP_INFO",
                         "PMIX_NODE_INFO",
                         "PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         "PMIX_APPNUM",
                         NULL}},
    {.function = "PMIx_Publish",
     .attrs = (char *[]){"PMIX_RANGE",
                         "PMIX_PERSISTENCE",
                         "PMIX_ACCESS_PERMISSIONS",
                         "PMIX_ACCESS_USERIDS",
                         "PMIX_ACCESS_GRPIDS",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Publish_nb",
     .attrs = (char *[]){"PMIX_RANGE",
                         "PMIX_PERSISTENCE",
                         "PMIX_ACCESS_PERMISSIONS",
                         "PMIX_ACCESS_USERIDS",
                         "PMIX_ACCESS_GRPIDS",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Lookup",
     .attrs = (char *[]){"PMIX_RANGE",
                         "PMIX_WAIT",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Lookup_nb",
     .attrs = (char *[]){"PMIX_RANGE",
                         "PMIX_WAIT",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Unpublish",
     .attrs = (char *[]){"PMIX_RANGE",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Unpublish_nb",
     .attrs = (char *[]){"PMIX_RANGE",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Spawn",
     .attrs = (char *[]){"PMIX_WDIR",
                         "PMIX_SET_SESSION_CWD",
                         "PMIX_PREFIX",
                         "PMIX_HOST",
                         "PMIX_HOSTFILE",
                         "PMIX_ADD_HOST",
                         "PMIX_ADD_HOSTFILE",
                         "PMIX_PRELOAD_BIN",
                         "PMIX_PRELOAD_FILES",
                         "PMIX_PERSONALITY",
                         "PMIX_MAPBY",
                         "PMIX_RANKBY",
                         "PMIX_BINDTO",
                         "PMIX_MEMBIND",
                         "PMIX_PPR",
                         "PMIX_CPUS_PER_PROC",
                         "PMIX_CPU_LIST",
                         "PMIX_NO_PROCS_ON_HEAD",
                         "PMIX_NO_OVERSUBSCRIBE",
                         "PMIX_COLOCATE_PROCS",
                         "PMIX_COLOCATE_NPERPROC",
                         "PMIX_COLOCATE_NPERNODE",
                         "PMIX_SPAWN_TARGET",
                         "PMIX_ALLOC_ID",
                         "PMIX_APP_ARGV",
                         "PMIX_INDEX_ARGV",
                         "PMIX_WDIR_USER_SPECIFIED",
                         "PMIX_DISPLAY_MAP",
                         "PMIX_DISPLAY_MAP_DETAILED",
                         "PMIX_STDIN_TGT",
                         "PMIX_DISPLAY_ALLOCATION",
                         "PMIX_DISPLAY_TOPOLOGY",
                         "PMIX_DISPLAY_PROCESSORS",
                         "PMIX_DISPLAY_PARSEABLE_OUTPUT",
                         "PMIX_REPORT_BINDINGS",
                         "PMIX_REPORT_PHYSICAL_CPUS",
                         "PMIX_SHOW_LAUNCH_PROGRESS",
                         "PMIX_DO_NOT_LAUNCH",
                         "PMIX_AGGREGATE_HELP",
                         "PMIX_SET_ENVAR",
                         "PMIX_ADD_ENVAR",
                         "PMIX_PREPEND_ENVAR",
                         "PMIX_APPEND_ENVAR",
                         "PMIX_FIRST_ENVAR",
                         "PMIX_UNSET_ENVAR",
                         "PMIX_ENVARS_HARVESTED",
                         "PMIX_FWD_ENVIRONMENT",
                         "PMIX_SETUP_APP_ENVARS",
                         "PMIX_JOB_RECOVERABLE",
                         "PMIX_MAX_RESTARTS",
                         "PMIX_COSPAWN_APP",
                         "PMIX_JOB_CONTINUOUS",
                         "PMIX_ABORT_NON_ZERO_TERM",
                         "PMIX_SPAWN_CHILD_SEP",
                         "PMIX_REPORT_CHILD_SEP",
                         "PMIX_RUNTIME_OPTIONS",
                         "PMIX_FORKEXEC_AGENT",
                         "PMIX_SPAWN_TOOL",
                         "PMIX_SPAWN_RLIMITS",
                         "PMIX_CMD_LINE",
                         "PMIX_DEBUG_STOP_ON_EXEC",
                         "PMIX_DEBUG_STOP_IN_INIT",
                         "PMIX_DEBUG_STOP_IN_APP",
                         "PMIX_DEBUG_TARGET",
                         "PMIX_DEBUG_DAEMONS_PER_PROC",
                         "PMIX_DEBUG_DAEMONS_PER_NODE",
                         "PMIX_DEBUGGER_DAEMONS",
                         "PMIX_BREAKPOINT",
                         "PMIX_TIMEOUT",
                         "PMIX_JOB_TIMEOUT",
                         "PMIX_SPAWN_TIMEOUT",
                         "PMIX_TIMEOUT_STACKTRACES",
                         "PMIX_TIMEOUT_REPORT_STATE",
                         "PMIX_NOTIFY_COMPLETION",
                         "PMIX_NOTIFY_PROC_TERMINATION",
                         "PMIX_NOTIFY_PROC_ABNORMAL_TERMINATION",
                         "PMIX_NOTIFY_JOB_EVENTS",
                         "PMIX_EVENT_TIMESTAMP",
                         "PMIX_EVENT_SILENT_TERMINATION",
                         "PMIX_FWD_STDIN",
                         "PMIX_FWD_STDOUT",
                         "PMIX_FWD_STDERR",
                         "PMIX_FWD_STDDIAG",
                         "PMIX_IOF_TAG_OUTPUT",
                         "PMIX_IOF_TAG_DETAILED_OUTPUT",
                         "PMIX_IOF_TAG_FULLNAME_OUTPUT",
                         "PMIX_IOF_RANK_OUTPUT",
                         "PMIX_IOF_TIMESTAMP_OUTPUT",
                         "PMIX_IOF_MERGE_STDERR_STDOUT",
                         "PMIX_IOF_XML_OUTPUT",
                         "PMIX_IOF_OUTPUT_RAW",
                         "PMIX_IOF_LOCAL_OUTPUT",
                         "PMIX_IOF_OUTPUT_TO_FILE",
                         "PMIX_IOF_OUTPUT_TO_DIRECTORY",
                         "PMIX_IOF_FILE_PATTERN",
                         "PMIX_IOF_FILE_ONLY",
                         "PMIX_TAG_OUTPUT",
                         "PMIX_TIMESTAMP_OUTPUT",
                         "PMIX_MERGE_STDERR_STDOUT",
                         "PMIX_OUTPUT_TO_FILE",
                         "PMIX_OUTPUT_TO_DIRECTORY",
                         "PMIX_NON_PMI",
                         "PMIX_SPAWN_PTY",
                         "PMIX_PTY_TERMIO",
                         "PMIX_PTY_WSIZE",
                         NULL}},
    {.function = "PMIx_Spawn_nb",
     .attrs = (char *[]){"PMIX_WDIR",
                         "PMIX_SET_SESSION_CWD",
                         "PMIX_PREFIX",
                         "PMIX_HOST",
                         "PMIX_HOSTFILE",
                         "PMIX_ADD_HOST",
                         "PMIX_ADD_HOSTFILE",
                         "PMIX_PRELOAD_BIN",
                         "PMIX_PRELOAD_FILES",
                         "PMIX_PERSONALITY",
                         "PMIX_MAPBY",
                         "PMIX_RANKBY",
                         "PMIX_BINDTO",
                         "PMIX_MEMBIND",
                         "PMIX_PPR",
                         "PMIX_CPUS_PER_PROC",
                         "PMIX_CPU_LIST",
                         "PMIX_NO_PROCS_ON_HEAD",
                         "PMIX_NO_OVERSUBSCRIBE",
                         "PMIX_COLOCATE_PROCS",
                         "PMIX_COLOCATE_NPERPROC",
                         "PMIX_COLOCATE_NPERNODE",
                         "PMIX_SPAWN_TARGET",
                         "PMIX_ALLOC_ID",
                         "PMIX_APP_ARGV",
                         "PMIX_INDEX_ARGV",
                         "PMIX_WDIR_USER_SPECIFIED",
                         "PMIX_DISPLAY_MAP",
                         "PMIX_DISPLAY_MAP_DETAILED",
                         "PMIX_STDIN_TGT",
                         "PMIX_DISPLAY_ALLOCATION",
                         "PMIX_DISPLAY_TOPOLOGY",
                         "PMIX_DISPLAY_PROCESSORS",
                         "PMIX_DISPLAY_PARSEABLE_OUTPUT",
                         "PMIX_REPORT_BINDINGS",
                         "PMIX_REPORT_PHYSICAL_CPUS",
                         "PMIX_SHOW_LAUNCH_PROGRESS",
                         "PMIX_DO_NOT_LAUNCH",
                         "PMIX_AGGREGATE_HELP",
                         "PMIX_SET_ENVAR",
                         "PMIX_ADD_ENVAR",
                         "PMIX_PREPEND_ENVAR",
                         "PMIX_APPEND_ENVAR",
                         "PMIX_FIRST_ENVAR",
                         "PMIX_UNSET_ENVAR",
                         "PMIX_ENVARS_HARVESTED",
                         "PMIX_FWD_ENVIRONMENT",
                         "PMIX_SETUP_APP_ENVARS",
                         "PMIX_JOB_RECOVERABLE",
                         "PMIX_MAX_RESTARTS",
                         "PMIX_COSPAWN_APP",
                         "PMIX_JOB_CONTINUOUS",
                         "PMIX_ABORT_NON_ZERO_TERM",
                         "PMIX_SPAWN_CHILD_SEP",
                         "PMIX_REPORT_CHILD_SEP",
                         "PMIX_RUNTIME_OPTIONS",
                         "PMIX_FORKEXEC_AGENT",
                         "PMIX_SPAWN_TOOL",
                         "PMIX_SPAWN_RLIMITS",
                         "PMIX_CMD_LINE",
                         "PMIX_DEBUG_STOP_ON_EXEC",
                         "PMIX_DEBUG_STOP_IN_INIT",
                         "PMIX_DEBUG_STOP_IN_APP",
                         "PMIX_DEBUG_TARGET",
                         "PMIX_DEBUG_DAEMONS_PER_PROC",
                         "PMIX_DEBUG_DAEMONS_PER_NODE",
                         "PMIX_DEBUGGER_DAEMONS",
                         "PMIX_BREAKPOINT",
                         "PMIX_TIMEOUT",
                         "PMIX_JOB_TIMEOUT",
                         "PMIX_SPAWN_TIMEOUT",
                         "PMIX_TIMEOUT_STACKTRACES",
                         "PMIX_TIMEOUT_REPORT_STATE",
                         "PMIX_NOTIFY_COMPLETION",
                         "PMIX_NOTIFY_PROC_TERMINATION",
                         "PMIX_NOTIFY_PROC_ABNORMAL_TERMINATION",
                         "PMIX_NOTIFY_JOB_EVENTS",
                         "PMIX_EVENT_TIMESTAMP",
                         "PMIX_EVENT_SILENT_TERMINATION",
                         "PMIX_FWD_STDIN",
                         "PMIX_FWD_STDOUT",
                         "PMIX_FWD_STDERR",
                         "PMIX_FWD_STDDIAG",
                         "PMIX_IOF_TAG_OUTPUT",
                         "PMIX_IOF_TAG_DETAILED_OUTPUT",
                         "PMIX_IOF_TAG_FULLNAME_OUTPUT",
                         "PMIX_IOF_RANK_OUTPUT",
                         "PMIX_IOF_TIMESTAMP_OUTPUT",
                         "PMIX_IOF_MERGE_STDERR_STDOUT",
                         "PMIX_IOF_XML_OUTPUT",
                         "PMIX_IOF_OUTPUT_RAW",
                         "PMIX_IOF_LOCAL_OUTPUT",
                         "PMIX_IOF_OUTPUT_TO_FILE",
                         "PMIX_IOF_OUTPUT_TO_DIRECTORY",
                         "PMIX_IOF_FILE_PATTERN",
                         "PMIX_IOF_FILE_ONLY",
                         "PMIX_TAG_OUTPUT",
                         "PMIX_TIMESTAMP_OUTPUT",
                         "PMIX_MERGE_STDERR_STDOUT",
                         "PMIX_OUTPUT_TO_FILE",
                         "PMIX_OUTPUT_TO_DIRECTORY",
                         "PMIX_NON_PMI",
                         "PMIX_SPAWN_PTY",
                         "PMIX_PTY_TERMIO",
                         "PMIX_PTY_WSIZE",
                         NULL}},
    {.function = "PMIx_Connect",
     .attrs = (char *[]){"PMIX_ALL_CLONES_PARTICIPATE",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Connect_nb",
     .attrs = (char *[]){"PMIX_ALL_CLONES_PARTICIPATE",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Disconnect",
     .attrs = (char *[]){"PMIX_ALL_CLONES_PARTICIPATE",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Disconnect_nb",
     .attrs = (char *[]){"PMIX_ALL_CLONES_PARTICIPATE",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Resolve_peers", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Resolve_nodes", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Query_info",
     .attrs = (char *[]){"PMIX_QUERY_NAMESPACES",
                         "PMIX_QUERY_JOB_STATUS",
                         "PMIX_QUERY_QUEUE_LIST",
                         "PMIX_QUERY_PROC_TABLE",
                         "PMIX_QUERY_LOCAL_PROC_TABLE",
                         "PMIX_QUERY_SPAWN_SUPPORT",
                         "PMIX_QUERY_MEMORY_USAGE",
                         "PMIX_QUERY_ATTRIBUTE_SUPPORT",
                         "PMIX_QUERY_NUM_PSETS",
                         "PMIX_QUERY_PSET_NAMES",
                         "PMIX_GROUP_NAMES",
                         "PMIX_PROCID",
                         "PMIX_NSPACE",
                         "PMIX_RANK",
                         "PMIX_QUERY_AVAIL_SERVERS",
                         "PMIX_SERVER_INFO_ARRAY",
                         "PMIX_SERVER_START_TIME",
                         "PMIX_QUERY_STABLE_ABI_VERSION",
                         "PMIX_QUERY_PROVISIONAL_ABI_VERSION",
                         "PMIX_QUERY_SUPPORTED_KEYS",
                         "PMIX_QUERY_DEBUG_SUPPORT",
                         "PMIX_QUERY_AUTHORIZATIONS",
                         "PMIX_QUERY_NAMESPACE_INFO",
                         "PMIX_QUERY_RESOLVE_PEERS",
                         "PMIX_QUERY_RESOLVE_NODE",
                         "PMIX_QUERY_QUEUE_STATUS",
                         "PMIX_ALLOC_QUEUE",
                         "PMIX_QUERY_ALLOC_STATUS",
                         "PMIX_QUERY_ALLOCATION",
                         "PMIX_ALLOC_ID",
                         "PMIX_QUERY_ALLOC_IDS",
                         "PMIX_QUERY_ALLOC_PROPERTIES",
                         "PMIX_ALLOC_PROPERTY",
                         "PMIX_QUERY_MIN_ALLOC_UNIT",
                         "PMIX_QUERY_DEFAULT_ALLOC_TIME",
                         "PMIX_QUERY_RES_BLOCKS",
                         "PMIX_QUERY_RES_BLOCK_DEF",
                         "PMIX_QUERY_AVAILABLE_SLOTS",
                         "PMIX_SESSION_ID",
                         "PMIX_TIME_REMAINING",
                         "PMIX_QUERY_PSET_MEMBERSHIP",
                         "PMIX_QUERY_NUM_GROUPS",
                         "PMIX_RANGE",
                         "PMIX_QUERY_GROUP_NAMES",
                         "PMIX_QUERY_GROUP_MEMBERSHIP",
                         "PMIX_GROUP_ID",
                         "PMIX_QUERY_PROC_RESOURCE_USAGE",
                         "PMIX_NODEID",
                         "PMIX_HOSTNAME",
                         "PMIX_QUERY_NODE_RESOURCE_USAGE",
                         "PMIX_JOBID",
                         "PMIX_DAEMON_MEMORY",
                         "PMIX_CLIENT_AVG_MEMORY",
                         "PMIX_QUERY_DEVICES",
                         "PMIX_DEVICE_TYPE",
                         "PMIX_QUERY_STORAGE_LIST",
                         "PMIX_STORAGE_ID",
                         "PMIX_STORAGE_PATH",
                         "PMIX_STORAGE_VERSION",
                         "PMIX_STORAGE_MEDIUM",
                         "PMIX_STORAGE_ACCESSIBILITY",
                         "PMIX_STORAGE_PERSISTENCE",
                         "PMIX_STORAGE_CAPACITY_LIMIT",
                         "PMIX_STORAGE_CAPACITY_USED",
                         "PMIX_STORAGE_OBJECT_LIMIT",
                         "PMIX_STORAGE_OBJECTS_USED",
                         "PMIX_STORAGE_BW_CUR",
                         "PMIX_STORAGE_BW_MAX",
                         "PMIX_STORAGE_IOPS_CUR",
                         "PMIX_STORAGE_IOPS_MAX",
                         "PMIX_STORAGE_MINIMAL_XFER_SIZE",
                         "PMIX_STORAGE_SUGGESTED_XFER_SIZE",
                         "PMIX_STORAGE_ACCESS_TYPE",
                         "PMIX_QUERY_REFRESH_CACHE",
                         "PMIX_SESSION_INFO",
                         "PMIX_JOB_INFO",
                         "PMIX_APP_INFO",
                         "PMIX_NODE_INFO",
                         "PMIX_CLIENT_ATTRIBUTES",
                         "PMIX_SERVER_ATTRIBUTES",
                         "PMIX_HOST_ATTRIBUTES",
                         "PMIX_TOOL_ATTRIBUTES",
                         "PMIX_CLIENT_FUNCTIONS",
                         "PMIX_SERVER_FUNCTIONS",
                         "PMIX_TOOL_FUNCTIONS",
                         "PMIX_HOST_FUNCTIONS",
                         "PMIX_QUERY_LOCAL_ONLY",
                         "PMIX_QUERY_REPORT_AVG",
                         "PMIX_QUERY_REPORT_MINMAX",
                         "PMIX_QUERY_SUPPORTED_QUALIFIERS",
                         "PMIX_STORAGE_TYPE",
                         NULL}},
    {.function = "PMIx_Query_info_nb",
     .attrs = (char *[]){"PMIX_QUERY_NAMESPACES",
                         "PMIX_QUERY_JOB_STATUS",
                         "PMIX_QUERY_QUEUE_LIST",
                         "PMIX_QUERY_PROC_TABLE",
                         "PMIX_QUERY_LOCAL_PROC_TABLE",
                         "PMIX_QUERY_SPAWN_SUPPORT",
                         "PMIX_QUERY_MEMORY_USAGE",
                         "PMIX_QUERY_ATTRIBUTE_SUPPORT",
                         "PMIX_QUERY_NUM_PSETS",
                         "PMIX_QUERY_PSET_NAMES",
                         "PMIX_GROUP_NAMES",
                         "PMIX_PROCID",
                         "PMIX_NSPACE",
                         "PMIX_RANK",
                         "PMIX_QUERY_AVAIL_SERVERS",
                         "PMIX_SERVER_INFO_ARRAY",
                         "PMIX_SERVER_START_TIME",
                         "PMIX_QUERY_STABLE_ABI_VERSION",
                         "PMIX_QUERY_PROVISIONAL_ABI_VERSION",
                         "PMIX_QUERY_SUPPORTED_KEYS",
                         "PMIX_QUERY_DEBUG_SUPPORT",
                         "PMIX_QUERY_AUTHORIZATIONS",
                         "PMIX_QUERY_NAMESPACE_INFO",
                         "PMIX_QUERY_RESOLVE_PEERS",
                         "PMIX_QUERY_RESOLVE_NODE",
                         "PMIX_QUERY_QUEUE_STATUS",
                         "PMIX_ALLOC_QUEUE",
                         "PMIX_QUERY_ALLOC_STATUS",
                         "PMIX_QUERY_ALLOCATION",
                         "PMIX_ALLOC_ID",
                         "PMIX_QUERY_ALLOC_IDS",
                         "PMIX_QUERY_ALLOC_PROPERTIES",
                         "PMIX_ALLOC_PROPERTY",
                         "PMIX_QUERY_MIN_ALLOC_UNIT",
                         "PMIX_QUERY_DEFAULT_ALLOC_TIME",
                         "PMIX_QUERY_RES_BLOCKS",
                         "PMIX_QUERY_RES_BLOCK_DEF",
                         "PMIX_QUERY_AVAILABLE_SLOTS",
                         "PMIX_SESSION_ID",
                         "PMIX_TIME_REMAINING",
                         "PMIX_QUERY_PSET_MEMBERSHIP",
                         "PMIX_QUERY_NUM_GROUPS",
                         "PMIX_RANGE",
                         "PMIX_QUERY_GROUP_NAMES",
                         "PMIX_QUERY_GROUP_MEMBERSHIP",
                         "PMIX_GROUP_ID",
                         "PMIX_QUERY_PROC_RESOURCE_USAGE",
                         "PMIX_NODEID",
                         "PMIX_HOSTNAME",
                         "PMIX_QUERY_NODE_RESOURCE_USAGE",
                         "PMIX_JOBID",
                         "PMIX_DAEMON_MEMORY",
                         "PMIX_CLIENT_AVG_MEMORY",
                         "PMIX_QUERY_DEVICES",
                         "PMIX_DEVICE_TYPE",
                         "PMIX_QUERY_STORAGE_LIST",
                         "PMIX_STORAGE_ID",
                         "PMIX_STORAGE_PATH",
                         "PMIX_STORAGE_VERSION",
                         "PMIX_STORAGE_MEDIUM",
                         "PMIX_STORAGE_ACCESSIBILITY",
                         "PMIX_STORAGE_PERSISTENCE",
                         "PMIX_STORAGE_CAPACITY_LIMIT",
                         "PMIX_STORAGE_CAPACITY_USED",
                         "PMIX_STORAGE_OBJECT_LIMIT",
                         "PMIX_STORAGE_OBJECTS_USED",
                         "PMIX_STORAGE_BW_CUR",
                         "PMIX_STORAGE_BW_MAX",
                         "PMIX_STORAGE_IOPS_CUR",
                         "PMIX_STORAGE_IOPS_MAX",
                         "PMIX_STORAGE_MINIMAL_XFER_SIZE",
                         "PMIX_STORAGE_SUGGESTED_XFER_SIZE",
                         "PMIX_STORAGE_ACCESS_TYPE",
                         "PMIX_QUERY_REFRESH_CACHE",
                         "PMIX_SESSION_INFO",
                         "PMIX_JOB_INFO",
                         "PMIX_APP_INFO",
                         "PMIX_NODE_INFO",
                         "PMIX_CLIENT_ATTRIBUTES",
                         "PMIX_SERVER_ATTRIBUTES",
                         "PMIX_HOST_ATTRIBUTES",
                         "PMIX_TOOL_ATTRIBUTES",
                         "PMIX_CLIENT_FUNCTIONS",
                         "PMIX_SERVER_FUNCTIONS",
                         "PMIX_TOOL_FUNCTIONS",
                         "PMIX_HOST_FUNCTIONS",
                         "PMIX_QUERY_LOCAL_ONLY",
                         "PMIX_QUERY_REPORT_AVG",
                         "PMIX_QUERY_REPORT_MINMAX",
                         "PMIX_QUERY_SUPPORTED_QUALIFIERS",
                         "PMIX_STORAGE_TYPE",
                         NULL}},
    {.function = "PMIx_Log",
     .attrs = (char *[]){"PMIX_LOG_GENERATE_TIMESTAMP",
                         "PMIX_LOG_SOURCE",
                         NULL}},
    {.function = "PMIx_Log_nb",
     .attrs = (char *[]){"PMIX_LOG_GENERATE_TIMESTAMP",
                         "PMIX_LOG_SOURCE",
                         NULL}},
    {.function = "PMIx_Allocation_request", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_Allocation_request_nb", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_Job_control",
     .attrs = (char *[]){"PMIX_JOB_CTRL_ID",
                         "PMIX_JOB_CTRL_PAUSE",
                         "PMIX_JOB_CTRL_RESUME",
                         "PMIX_JOB_CTRL_KILL",
                         "PMIX_JOB_CTRL_TERMINATE",
                         "PMIX_JOB_CTRL_SIGNAL",
                         "PMIX_REGISTER_CLEANUP",
                         "PMIX_REGISTER_CLEANUP_DIR",
                         "PMIX_CLEANUP_RECURSIVE",
                         "PMIX_CLEANUP_EMPTY",
                         "PMIX_CLEANUP_IGNORE",
                         "PMIX_CLEANUP_LEAVE_TOPDIR",
                         "PMIX_JOB_CTRL_CANCEL",
                         "PMIX_JOB_CTRL_RESTART",
                         "PMIX_JOB_CTRL_CHECKPOINT",
                         "PMIX_JOB_CTRL_CHECKPOINT_EVENT",
                         "PMIX_JOB_CTRL_CHECKPOINT_SIGNAL",
                         "PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT",
                         "PMIX_JOB_CTRL_CHECKPOINT_METHOD",
                         "PMIX_JOB_CTRL_PROVISION",
                         "PMIX_JOB_CTRL_PROVISION_IMAGE",
                         "PMIX_JOB_CTRL_PREEMPTIBLE",
                         "PMIX_JOB_CTRL_DEFINE_PSET",
                         "PMIX_JOB_CTRL_DELETE_PSET",
                         "PMIX_JOB_CTRL_SEP",
                         "PMIX_REQUESTOR",
                         "PMIX_GROUP_ASSIGN_CONTEXT_ID",
                         "PMIX_GROUP_ID",
                         NULL}},
    {.function = "PMIx_Job_control_nb",
     .attrs = (char *[]){"PMIX_JOB_CTRL_ID",
                         "PMIX_JOB_CTRL_PAUSE",
                         "PMIX_JOB_CTRL_RESUME",
                         "PMIX_JOB_CTRL_KILL",
                         "PMIX_JOB_CTRL_TERMINATE",
                         "PMIX_JOB_CTRL_SIGNAL",
                         "PMIX_REGISTER_CLEANUP",
                         "PMIX_REGISTER_CLEANUP_DIR",
                         "PMIX_CLEANUP_RECURSIVE",
                         "PMIX_CLEANUP_EMPTY",
                         "PMIX_CLEANUP_IGNORE",
                         "PMIX_CLEANUP_LEAVE_TOPDIR",
                         "PMIX_JOB_CTRL_CANCEL",
                         "PMIX_JOB_CTRL_RESTART",
                         "PMIX_JOB_CTRL_CHECKPOINT",
                         "PMIX_JOB_CTRL_CHECKPOINT_EVENT",
                         "PMIX_JOB_CTRL_CHECKPOINT_SIGNAL",
                         "PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT",
                         "PMIX_JOB_CTRL_CHECKPOINT_METHOD",
                         "PMIX_JOB_CTRL_PROVISION",
                         "PMIX_JOB_CTRL_PROVISION_IMAGE",
                         "PMIX_JOB_CTRL_PREEMPTIBLE",
                         "PMIX_JOB_CTRL_DEFINE_PSET",
                         "PMIX_JOB_CTRL_DELETE_PSET",
                         "PMIX_JOB_CTRL_SEP",
                         "PMIX_REQUESTOR",
                         "PMIX_GROUP_ASSIGN_CONTEXT_ID",
                         "PMIX_GROUP_ID",
                         NULL}},
    {.function = "PMIx_Process_monitor",
     .attrs = (char *[]){"PMIX_MONITOR_HEARTBEAT",
                         "PMIX_SEND_HEARTBEAT",
                         "PMIX_MONITOR_FILE",
                         "PMIX_MONITOR_PROC_RESOURCE_USAGE",
                         "PMIX_MONITOR_NODE_RESOURCE_USAGE",
                         "PMIX_MONITOR_DISK_RESOURCE_USAGE",
                         "PMIX_MONITOR_NET_RESOURCE_USAGE",
                         "PMIX_MONITOR_CANCEL",
                         "PMIX_MONITOR_ID",
                         "PMIX_MONITOR_HEARTBEAT_TIME",
                         "PMIX_MONITOR_HEARTBEAT_DROPS",
                         "PMIX_MONITOR_FILE_SIZE",
                         "PMIX_MONITOR_FILE_ACCESS",
                         "PMIX_MONITOR_FILE_MODIFY",
                         "PMIX_MONITOR_FILE_CHECK_TIME",
                         "PMIX_MONITOR_FILE_DROPS",
                         "PMIX_MONITOR_RESOURCE_RATE",
                         "PMIX_MONITOR_TARGET_PROCS",
                         "PMIX_MONITOR_TARGET_PIDS",
                         "PMIX_MONITOR_TARGET_NODES",
                         "PMIX_MONITOR_TARGET_NODEIDS",
                         "PMIX_MONITOR_TARGET_DISKS",
                         "PMIX_MONITOR_TARGET_NETS",
                         "PMIX_MONITOR_APP_CONTROL",
                         "PMIX_MONITOR_LOCAL_ONLY",
                         "PMIX_MONITOR_PROXY",
                         "PMIX_RANGE",
                         "PMIX_USERID",
                         "PMIX_GRPID",
                         NULL}},
    {.function = "PMIx_Process_monitor_nb",
     .attrs = (char *[]){"PMIX_MONITOR_HEARTBEAT",
                         "PMIX_SEND_HEARTBEAT",
                         "PMIX_MONITOR_FILE",
                         "PMIX_MONITOR_PROC_RESOURCE_USAGE",
                         "PMIX_MONITOR_NODE_RESOURCE_USAGE",
                         "PMIX_MONITOR_DISK_RESOURCE_USAGE",
                         "PMIX_MONITOR_NET_RESOURCE_USAGE",
                         "PMIX_MONITOR_CANCEL",
                         "PMIX_MONITOR_ID",
                         "PMIX_MONITOR_HEARTBEAT_TIME",
                         "PMIX_MONITOR_HEARTBEAT_DROPS",
                         "PMIX_MONITOR_FILE_SIZE",
                         "PMIX_MONITOR_FILE_ACCESS",
                         "PMIX_MONITOR_FILE_MODIFY",
                         "PMIX_MONITOR_FILE_CHECK_TIME",
                         "PMIX_MONITOR_FILE_DROPS",
                         "PMIX_MONITOR_RESOURCE_RATE",
                         "PMIX_MONITOR_TARGET_PROCS",
                         "PMIX_MONITOR_TARGET_PIDS",
                         "PMIX_MONITOR_TARGET_NODES",
                         "PMIX_MONITOR_TARGET_NODEIDS",
                         "PMIX_MONITOR_TARGET_DISKS",
                         "PMIX_MONITOR_TARGET_NETS",
                         "PMIX_MONITOR_APP_CONTROL",
                         "PMIX_MONITOR_LOCAL_ONLY",
                         "PMIX_MONITOR_PROXY",
                         "PMIX_RANGE",
                         "PMIX_USERID",
                         "PMIX_GRPID",
                         NULL}},
    {.function = "PMIx_Get_credential",
     .attrs = (char *[]){"PMIX_CRED_TYPE",
                         "PMIX_TIMEOUT",
                         "PMIX_USERID",
                         "PMIX_GRPID",
                         NULL}},
    {.function = "PMIx_Get_credential_nb",
     .attrs = (char *[]){"PMIX_CRED_TYPE",
                         "PMIX_TIMEOUT",
                         "PMIX_USERID",
                         "PMIX_GRPID",
                         NULL}},
    {.function = "PMIx_Validate_credential",
     .attrs = (char *[]){"PMIX_USERID",
                         "PMIX_GRPID",
                         "PMIX_TIMEOUT",
                         "PMIX_CRED_TYPE",
                         NULL}},
    {.function = "PMIx_Validate_credential_nb",
     .attrs = (char *[]){"PMIX_USERID",
                         "PMIX_GRPID",
                         "PMIX_TIMEOUT",
                         "PMIX_CRED_TYPE",
                         NULL}},
    {.function = "PMIx_Group_construct",
     .attrs = (char *[]){"PMIX_GROUP_ID",
                         "PMIX_GROUP_LEADER",
                         "PMIX_GROUP_OPTIONAL",
                         "PMIX_GROUP_NOTIFY_TERMINATION",
                         "PMIX_GROUP_ASSIGN_CONTEXT_ID",
                         "PMIX_GROUP_BOOTSTRAP",
                         "PMIX_GROUP_ADD_MEMBERS",
                         "PMIX_GROUP_FT_COLLECTIVE",
                         "PMIX_GROUP_INFO",
                         "PMIX_PROCID",
                         "PMIX_GROUP_LOCAL_CID",
                         "PMIX_GROUP_LOCAL_ONLY",
                         "PMIX_TIMEOUT",
                         "PMIX_GROUP_CONTEXT_ID",
                         "PMIX_GROUP_MEMBERSHIP",
                         NULL}},
    {.function = "PMIx_Group_construct_nb",
     .attrs = (char *[]){"PMIX_GROUP_ID",
                         "PMIX_GROUP_LEADER",
                         "PMIX_GROUP_OPTIONAL",
                         "PMIX_GROUP_NOTIFY_TERMINATION",
                         "PMIX_GROUP_ASSIGN_CONTEXT_ID",
                         "PMIX_GROUP_BOOTSTRAP",
                         "PMIX_GROUP_ADD_MEMBERS",
                         "PMIX_GROUP_FT_COLLECTIVE",
                         "PMIX_GROUP_INFO",
                         "PMIX_PROCID",
                         "PMIX_GROUP_LOCAL_CID",
                         "PMIX_GROUP_LOCAL_ONLY",
                         "PMIX_TIMEOUT",
                         "PMIX_GROUP_CONTEXT_ID",
                         "PMIX_GROUP_MEMBERSHIP",
                         NULL}},
    {.function = "PMIx_Group_invite",
     .attrs = (char *[]){"PMIX_GROUP_OPTIONAL",
                         "PMIX_GROUP_ASSIGN_CONTEXT_ID",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Group_invite_nb",
     .attrs = (char *[]){"PMIX_GROUP_OPTIONAL",
                         "PMIX_GROUP_ASSIGN_CONTEXT_ID",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Group_join", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_Group_join_nb", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_Group_leave", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_Group_leave_nb", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_Group_destruct",
     .attrs = (char *[]){"PMIX_GROUP_NOTIFY_TERMINATION",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Group_destruct_nb",
     .attrs = (char *[]){"PMIX_GROUP_NOTIFY_TERMINATION",
                         "PMIX_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Register_event_handler",
     .attrs = (char *[]){"PMIX_EVENT_HDLR_NAME",
                         "PMIX_EVENT_HDLR_BEFORE",
                         "PMIX_EVENT_HDLR_AFTER",
                         "PMIX_EVENT_HDLR_FIRST",
                         "PMIX_EVENT_HDLR_LAST",
                         "PMIX_EVENT_HDLR_FIRST_IN_CATEGORY",
                         "PMIX_EVENT_HDLR_LAST_IN_CATEGORY",
                         "PMIX_EVENT_HDLR_PREPEND",
                         "PMIX_EVENT_HDLR_APPEND",
                         "PMIX_EVENT_CUSTOM_RANGE",
                         "PMIX_RANGE",
                         "PMIX_EVENT_RETURN_OBJECT",
                         "PMIX_EVENT_ONESHOT",
                         "PMIX_EVENT_AFFECTED_PROC",
                         "PMIX_EVENT_AFFECTED_PROCS",
                         NULL}},
    {.function = "PMIx_Deregister_event_handler", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Notify_event",
     .attrs = (char *[]){"PMIX_EVENT_NON_DEFAULT",
                         "PMIX_EVENT_CUSTOM_RANGE",
                         "PMIX_EVENT_DO_NOT_CACHE",
                         "PMIX_EVENT_PROXY",
                         "PMIX_EVENT_TEXT_MESSAGE",
                         "PMIX_EVENT_TIMESTAMP",
                         "PMIX_EVENT_STAYS_LOCAL",
                         "PMIX_EVENT_SILENT_TERMINATION",
                         "PMIX_EVENT_AFFECTED_PROC",
                         "PMIX_EVENT_AFFECTED_PROCS",
                         "PMIX_EVENT_TERMINATE_SESSION",
                         "PMIX_EVENT_TERMINATE_JOB",
                         "PMIX_EVENT_TERMINATE_NODE",
                         "PMIX_EVENT_TERMINATE_PROC",
                         "PMIX_EVENT_ACTION_TIMEOUT",
                         NULL}},
    {.function = "PMIx_Error_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Proc_state_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Scope_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Persistence_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Data_range_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Info_directives_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Data_type_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Alloc_directive_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_IOF_channel_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Job_state_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Get_attribute_string", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Get_attribute_name", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Get_version", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Data_pack", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Data_unpack", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Data_copy", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Data_print", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_Data_copy_payload", .attrs = (char *[]){"N/A", NULL}},
    {.function = ""}};

/*****    REGISTER CLIENT ATTRS    *****/
static bool client_attrs_regd = false;

/* this is executed by "pmix_init" prior to an event base
 * being available, so we cannot threadshift it */
PMIX_EXPORT pmix_status_t pmix_register_client_attrs(void)
{
    pmix_setup_caddy_t cd;
    size_t n;
    pmix_status_t rc = PMIX_SUCCESS;

    if (client_attrs_regd) {
        return PMIX_SUCCESS;
    }
    client_attrs_regd = true;

    PMIX_CONSTRUCT(&cd, pmix_setup_caddy_t);
    cd.cbdata = PMIX_CLIENT_ATTRIBUTES;
    for (n = 0; 0 != strlen(client_fns[n].function); n++) {
        cd.nspace = client_fns[n].function;
        cd.keys = client_fns[n].attrs;
        process_reg(0, 0, &cd);
        rc = cd.status;
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    PMIX_DESTRUCT(&cd);
    return rc;
}

static pmix_attr_init_t server_fns[] = {
    {.function = "PMIx_server_init",
     .attrs = (char *[]){"PMIX_SERVER_NSPACE",
                         "PMIX_SERVER_RANK",
                         "PMIX_SERVER_TMPDIR",
                         "PMIX_SYSTEM_TMPDIR",
                         "PMIX_SERVER_TOOL_SUPPORT",
                         "PMIX_SERVER_SYSTEM_SUPPORT",
                         "PMIX_SERVER_SESSION_SUPPORT",
                         "PMIX_SESSION_RNDZ_ID",
                         "PMIX_SERVER_RNDZ_DEFER",
                         "PMIX_SERVER_GATEWAY",
                         "PMIX_SERVER_SCHEDULER",
                         "PMIX_SERVER_SYS_CONTROLLER",
                         "PMIX_SERVER_LEGACY_PEERS",
                         "PMIX_SERVER_ALLOW_FOREIGN_TOOLS",
                         "PMIX_TOPOLOGY2",
                         "PMIX_SERVER_SHARE_TOPOLOGY",
                         "PMIX_HOMOGENEOUS_SYSTEM",
                         "PMIX_SERVER_ENABLE_MONITORING",
                         "PMIX_EXTERNAL_PROGRESS",
                         "PMIX_SINGLETON",
                         "PMIX_IOF_LOCAL_OUTPUT",
                         "PMIX_BIND_PROGRESS_THREAD",
                         "PMIX_BIND_REQUIRED",
                         "PMIX_EXTERNAL_AUX_EVENT_BASE",
                         "PMIX_TOPOLOGY",
                         "PMIX_GDS_MODULE",
                         "PMIX_EVENT_BASE",
                         "PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         "PMIX_TCP_IF_INCLUDE",
                         "PMIX_TCP_IF_EXCLUDE",
                         "PMIX_TCP_IPV4_PORT",
                         "PMIX_TCP_IPV6_PORT",
                         "PMIX_TCP_DISABLE_IPV4",
                         "PMIX_TCP_DISABLE_IPV6",
                         "PMIX_TCP_REPORT_URI",
                         "PMIX_LAUNCHER_RENDEZVOUS_FILE",
                         "PMIX_IOF_TAG_OUTPUT",
                         "PMIX_TAG_OUTPUT",
                         "PMIX_IOF_RANK_OUTPUT",
                         "PMIX_IOF_TIMESTAMP_OUTPUT",
                         "PMIX_TIMESTAMP_OUTPUT",
                         "PMIX_IOF_XML_OUTPUT",
                         "PMIX_IOF_OUTPUT_TO_FILE",
                         "PMIX_OUTPUT_TO_FILE",
                         "PMIX_IOF_OUTPUT_TO_DIRECTORY",
                         "PMIX_OUTPUT_TO_DIRECTORY",
                         "PMIX_IOF_FILE_ONLY",
                         "PMIX_OUTPUT_NOCOPY",
                         "PMIX_IOF_MERGE_STDERR_STDOUT",
                         "PMIX_MERGE_STDERR_STDOUT",
                         "PMIX_IOF_FILE_PATTERN",
                         NULL}},
    {.function = "PMIx_server_finalize", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_generate_regex", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_generate_regex2", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_generate_ppn", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_register_nspace",
     .attrs = (char *[]){"PMIX_REGISTER_NODATA",
                         "PMIX_NSPACE_UPDATE",
                         "PMIX_SESSION_INFO_ARRAY",
                         "PMIX_JOB_INFO_ARRAY",
                         "PMIX_APP_INFO_ARRAY",
                         "PMIX_PROC_INFO_ARRAY",
                         "PMIX_NODE_INFO_ARRAY",
                         "PMIX_UNIV_SIZE",
                         "PMIX_MAX_PROCS",
                         "PMIX_SESSION_ID",
                         "PMIX_NSPACE",
                         "PMIX_JOBID",
                         "PMIX_JOB_SIZE",
                         "PMIX_NODE_MAP",
                         "PMIX_PROC_MAP",
                         "PMIX_NODE_MAP_RAW",
                         "PMIX_PROC_MAP_RAW",
                         "PMIX_ANL_MAP",
                         "PMIX_APP_MAP_TYPE",
                         "PMIX_APP_MAP_REGEX",
                         "PMIX_JOB_NUM_APPS",
                         "PMIX_SERVER_NSPACE",
                         "PMIX_SERVER_RANK",
                         NULL}},
    {.function = "PMIx_server_deregister_nspace", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_register_client", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_deregister_client", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_setup_fork", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_dmodex_request", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_setup_application",
     .attrs = (char *[]){"PMIX_SETUP_APP_ENVARS",
                         "PMIX_SETUP_APP_NONENVARS",
                         "PMIX_SETUP_APP_ALL",
                         "PMIX_ALLOC_FABRIC",
                         "PMIX_ALLOC_FABRIC_ID",
                         "PMIX_ALLOC_FABRIC_SEC_KEY",
                         "PMIX_ALLOC_FABRIC_TYPE",
                         "PMIX_ALLOC_FABRIC_PLANE",
                         "PMIX_ALLOC_FABRIC_ENDPTS",
                         "PMIX_ALLOC_FABRIC_ENDPTS_NODE",
                         "PMIX_PROC_MAP",
                         "PMIX_NODE_MAP",
                         "PMIX_ALLOC_BANDWIDTH",
                         "PMIX_ALLOC_FABRIC_QOS",
                         "PMIX_SESSION_INFO",
                         "PMIX_PROGRAMMING_MODEL",
                         "PMIX_MODEL_LIBRARY_NAME",
                         "PMIX_MODEL_LIBRARY_VERSION",
                         NULL}},
    {.function = "PMIx_server_setup_local_support", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_server_IOF_deliver",
     .attrs = (char *[]){"PMIX_IOF_COMPLETE",
                         "PMIX_IOF_TAG_OUTPUT",
                         "PMIX_IOF_RANK_OUTPUT",
                         "PMIX_IOF_XML_OUTPUT",
                         "PMIX_IOF_OUTPUT_RAW",
                         NULL}},
    {.function = "PMIx_server_collect_inventory",
     .attrs = (char *[]){"PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         NULL}},
    {.function = "PMIx_server_deliver_inventory",
     .attrs = (char *[]){"PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         NULL}},
    {.function = "PMIx_Register_attributes", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_register_fabric",
     .attrs = (char *[]){"PMIX_FABRIC_PLANE",
                         "PMIX_FABRIC_IDENTIFIER",
                         "PMIX_FABRIC_VENDOR",
                         NULL}},
    {.function = "PMIx_server_update_fabric", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_deregister_fabric", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_get_vertex_info", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_server_get_index",
     .attrs = (char *[]){"PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         "PMIX_FABRIC_DEVICE_NAME",
                         "PMIX_FABRIC_DEVICE_VENDOR",
                         "PMIX_FABRIC_DEVICE_BUS_TYPE",
                         "PMIX_FABRIC_DEVICE_PCI_DEVID",
                         NULL}},
    {.function = ""}};

/*****    REGISTER SERVER ATTRS    *****/
static bool server_attrs_regd = false;

/* this is executed by "server_init" prior to an event base
 * being available, so we cannot threadshift it */
PMIX_EXPORT pmix_status_t pmix_register_server_attrs(void)
{
    pmix_setup_caddy_t cd;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;

    if (server_attrs_regd) {
        return PMIX_SUCCESS;
    }
    server_attrs_regd = true;

    PMIX_CONSTRUCT(&cd, pmix_setup_caddy_t);
    cd.cbdata = PMIX_SERVER_ATTRIBUTES;
    for (n = 0; 0 != strlen(server_fns[n].function); n++) {
        cd.nspace = server_fns[n].function;
        cd.keys = server_fns[n].attrs;
        process_reg(0, 0, &cd);
        rc = cd.status;
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }

    PMIX_DESTRUCT(&cd);
    return rc;
}

static pmix_attr_init_t tool_fns[]
    = {
    {.function = "PMIx_tool_init",
     .attrs = (char *[]){"PMIX_TOOL_NSPACE",
                         "PMIX_TOOL_RANK",
                         "PMIX_LAUNCHER",
                         "PMIX_SERVER_SCHEDULER",
                         "PMIX_TOOL_DO_NOT_CONNECT",
                         "PMIX_TOOL_CONNECT_OPTIONAL",
                         "PMIX_CONNECT_TO_SYSTEM",
                         "PMIX_CONNECT_SYSTEM_FIRST",
                         "PMIX_SERVER_URI",
                         "PMIX_SERVER_NSPACE",
                         "PMIX_SERVER_PIDINFO",
                         "PMIX_SERVER_UID",
                         "PMIX_SESSION_RNDZ_ID",
                         "PMIX_TCP_URI",
                         "PMIX_TOOL_ATTACHMENT_FILE",
                         "PMIX_CONNECT_TO_SCHEDULER",
                         "PMIX_CONNECT_TO_SYS_CONTROLLER",
                         "PMIX_SERVER_HOSTNAME",
                         "PMIX_MYSERVER_URI",
                         "PMIX_CONNECTION_ORDER",
                         "PMIX_CONNECT_MAX_RETRIES",
                         "PMIX_CONNECT_RETRY_DELAY",
                         "PMIX_PRIMARY_SERVER",
                         "PMIX_LAUNCHER_RENDEZVOUS_FILE",
                         "PMIX_LAUNCHER_DAEMON",
                         "PMIX_EXEC_AGENT",
                         "PMIX_LAUNCH_DIRECTIVES",
                         "PMIX_FWD_STDIN",
                         "PMIX_NOHUP",
                         "PMIX_IOF_LOCAL_OUTPUT",
                         "PMIX_SERVER_TMPDIR",
                         "PMIX_SYSTEM_TMPDIR",
                         "PMIX_BIND_PROGRESS_THREAD",
                         "PMIX_BIND_REQUIRED",
                         "PMIX_EXTERNAL_AUX_EVENT_BASE",
                         "PMIX_GDS_MODULE",
                         "PMIX_EVENT_BASE",
                         "PMIX_HOSTNAME",
                         "PMIX_NODEID",
                         "PMIX_DEBUG_STOP_IN_INIT",
                         "PMIX_RECONNECT_SERVER",
                         "PMIX_TCP_IF_INCLUDE",
                         "PMIX_TCP_IF_EXCLUDE",
                         "PMIX_TCP_IPV4_PORT",
                         "PMIX_TCP_IPV6_PORT",
                         "PMIX_TCP_DISABLE_IPV4",
                         "PMIX_TCP_DISABLE_IPV6",
                         "PMIX_IOF_TAG_OUTPUT",
                         "PMIX_TAG_OUTPUT",
                         "PMIX_IOF_RANK_OUTPUT",
                         "PMIX_IOF_TIMESTAMP_OUTPUT",
                         "PMIX_TIMESTAMP_OUTPUT",
                         "PMIX_IOF_XML_OUTPUT",
                         "PMIX_IOF_OUTPUT_TO_FILE",
                         "PMIX_OUTPUT_TO_FILE",
                         "PMIX_IOF_OUTPUT_TO_DIRECTORY",
                         "PMIX_OUTPUT_TO_DIRECTORY",
                         "PMIX_IOF_FILE_ONLY",
                         "PMIX_OUTPUT_NOCOPY",
                         "PMIX_IOF_MERGE_STDERR_STDOUT",
                         "PMIX_MERGE_STDERR_STDOUT",
                         "PMIX_IOF_FILE_PATTERN",
                         NULL}},
    {.function = "PMIx_tool_finalize", .attrs = (char *[]){"N/A", NULL}},
    {.function = "PMIx_tool_connect_to_server",
     .attrs = (char *[]){"PMIX_CONNECT_TO_SYSTEM",
                         "PMIX_CONNECT_SYSTEM_FIRST",
                         "PMIX_SERVER_PIDINFO",
                         "PMIX_SESSION_RNDZ_ID",
                         "PMIX_SERVER_NSPACE",
                         "PMIX_SERVER_URI",
                         "PMIX_SERVER_UID",
                         "PMIX_CONNECT_RETRY_DELAY",
                         "PMIX_CONNECT_MAX_RETRIES",
                         "PMIX_RECONNECT_SERVER",
                         "PMIX_TOOL_ATTACHMENT_FILE",
                         NULL}},
    {.function = "PMIx_IOF_pull",
     .attrs = (char *[]){"PMIX_IOF_CACHE_SIZE",
                         "PMIX_IOF_DROP_OLDEST",
                         "PMIX_IOF_DROP_NEWEST",
                         "PMIX_IOF_BUFFERING_SIZE",
                         "PMIX_IOF_BUFFERING_TIME",
                         "PMIX_IOF_TAG_OUTPUT",
                         "PMIX_IOF_TIMESTAMP_OUTPUT",
                         "PMIX_IOF_XML_OUTPUT",
                         "PMIX_IOF_COPY",
                         "PMIX_IOF_REDIRECT",
                         NULL}},
    {.function = "PMIx_IOF_deregister", .attrs = (char *[]){"NONE", NULL}},
    {.function = "PMIx_IOF_push",
     .attrs = (char *[]){"PMIX_IOF_CACHE_SIZE",
                         "PMIX_IOF_DROP_OLDEST",
                         "PMIX_IOF_DROP_NEWEST",
                         "PMIX_IOF_BUFFERING_SIZE",
                         "PMIX_IOF_BUFFERING_TIME",
                         "PMIX_IOF_PUSH_STDIN",
                         "PMIX_IOF_COMPLETE",
                         NULL}},
    {.function = ""}};

/*****    REGISTER TOOL ATTRS    *****/
static bool tool_attrs_regd = false;

/* this is executed by "tool_init" prior to an event base
 * being available, so we cannot threadshift it */
PMIX_EXPORT pmix_status_t pmix_register_tool_attrs(void)
{
    pmix_setup_caddy_t cd;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;

    if (tool_attrs_regd) {
        return PMIX_SUCCESS;
    }
    tool_attrs_regd = true;

    PMIX_CONSTRUCT(&cd, pmix_setup_caddy_t);
    cd.cbdata = PMIX_TOOL_ATTRIBUTES;
    for (n = 0; 0 != strlen(tool_fns[n].function); n++) {
        cd.nspace = tool_fns[n].function;
        cd.keys = tool_fns[n].attrs;
        process_reg(0, 0, &cd);
        rc = cd.status;
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    PMIX_DESTRUCT(&cd);
    return rc;
}

/*****   PROCESS QUERY ATTRS    *****/

/* A request is answered once with the attributes of a function, and once
 * with the names of the functions at a level, however many of its queries,
 * keys and qualifiers ask for them. These run on the progress thread, and
 * a request is worked through without a break, so its number is enough to
 * tell what it has had. */
static uint64_t request = 0;
static uint64_t asked_client = 0;
static uint64_t asked_server = 0;
static uint64_t asked_host = 0;
static uint64_t asked_tool = 0;

PMIX_EXPORT void pmix_attrs_query_start(void)
{
    ++request;
}

static void _get_attrs(pmix_list_t *lst, pmix_info_t *info, pmix_list_t *attrs)
{
    pmix_attribute_trk_t *trk, *tptr;
    pmix_infolist_t *ip;
    pmix_data_array_t *darray;
    pmix_regattr_t *regarray;
    size_t m, nattr;
    char **fns = NULL;
    const pmix_regattr_input_t *dptr;

    /* The comma-delimited list of functions whose attributes are being
     * requested rides in the info's VALUE - the key is the level
     * (PMIX_HOST_ATTRIBUTES and friends), which names no function and so
     * matched nothing here.  Every remote query for a level's attributes
     * came back empty because of it, which is the only way a caller can
     * ever see the host's registrations: a tool answers the client,
     * server and tool levels out of its own library and asks the server
     * only about the host. */
    if (NULL != info && PMIX_STRING == info->value.type &&
        NULL != info->value.data.string) {
        fns = PMIx_Argv_split(info->value.data.string, ',');
    }

    /* search the list for these functions */
    PMIX_LIST_FOREACH (tptr, attrs, pmix_attribute_trk_t) {
        if (request == tptr->answered) {
            continue;
        }
        if (NULL == fns) {
            // want them all - ignore if no attrs
            if (NULL == tptr->attrs) {
                continue;
            }
        } else {
            trk = NULL;
            if (0 <= PMIx_Argv_idx(fns, tptr->function) ||
                0 <= PMIx_Argv_idx(fns, "all")) {
                trk = tptr;
            }
            if (NULL == trk || NULL == trk->attrs) {
                /* function wasn't found - no attrs
                 * registered for it */
                continue;
            }
        }
        /* add the found attrs to the results */
        tptr->answered = request;
        ip = PMIX_NEW(pmix_infolist_t);
        PMIX_LOAD_KEY(ip->info.key, tptr->function);
        /* create the data array to hold the results */
        nattr = PMIx_Argv_count(tptr->attrs);
        if (0 == nattr || (1 == nattr &&
                           (0 == strcmp("N/A", tptr->attrs[0]) ||
                            0 == strcmp("NONE", tptr->attrs[0])))) {
            nattr = 1;
            PMIX_DATA_ARRAY_CREATE(darray, nattr, PMIX_REGATTR);
            ip->info.value.type = PMIX_DATA_ARRAY;
            ip->info.value.data.darray = darray;
            regarray = (pmix_regattr_t *) darray->array;
            regarray[0].name = strdup("NONE");
        } else {
            PMIX_DATA_ARRAY_CREATE(darray, nattr, PMIX_REGATTR);
            ip->info.value.type = PMIX_DATA_ARRAY;
            ip->info.value.data.darray = darray;
            regarray = (pmix_regattr_t *) darray->array;
            for (m = 0; m < nattr; m++) {
                regarray[m].name = strdup(tptr->attrs[m]);
                dptr = pmix_attributes_lookup_term(tptr->attrs[m]);
                if (NULL == dptr) {
                    /* A name the dictionary does not know - a typo in a
                     * registration, or an attribute private to whoever made
                     * it.  Report the name and nothing else: an entry whose
                     * string field is empty is already how a name-only
                     * attribute is rendered, and the constructor left the
                     * type at PMIX_UNDEF and the description NULL for us.
                     *
                     * What must not happen is what used to: abandoning the
                     * entry and returning discarded this function AND every
                     * function after it in the level, so one bad name
                     * silently truncated the answer - and gave the caller
                     * nothing to say why the rest had gone missing. */
                    continue;
                }
                PMIX_LOAD_KEY(regarray[m].string, pmix_attributes_lookup(tptr->attrs[m]));
                regarray[m].type = dptr->type;
                regarray[m].description = PMIx_Argv_copy(dptr->description);
            }
        }
        pmix_list_append(lst, &ip->super);
    }
    PMIx_Argv_free(fns);
}

static void _get_fns(pmix_list_t *lst, char *key, pmix_list_t *attrs, uint64_t *answered)
{
    pmix_attribute_trk_t *tptr;
    pmix_infolist_t *ip;
    char **fns = NULL, *tmp;

    if (request == *answered) {
        return;
    }
    *answered = request;

    /* search the list for these functions */
    PMIX_LIST_FOREACH (tptr, attrs, pmix_attribute_trk_t) {
        PMIx_Argv_append_nosize(&fns, tptr->function);
    }
    if (0 < PMIx_Argv_count(fns)) {
        ip = PMIX_NEW(pmix_infolist_t);
        tmp = PMIx_Argv_join(fns, ',');
        PMIX_INFO_LOAD(&ip->info, key, tmp, PMIX_STRING);
        /* the info took its own copy of the joined string */
        if (NULL != tmp) {
            free(tmp);
        }
        pmix_list_append(lst, &ip->super);
    }
    PMIx_Argv_free(fns);
}

/* Note a qualifier the server must answer. One the caller gave is passed
 * on as it was: the attribute levels carry, in their value, the functions
 * whose attributes are wanted, and a server handed only the key answers
 * for every function. With no qualifier, all at that level are wanted. */
static void forward_qual(pmix_list_t *fwd, const char *key, const pmix_info_t *qual)
{
    pmix_infolist_t *ip;

    ip = PMIX_NEW(pmix_infolist_t);
    if (NULL != qual) {
        PMIX_INFO_XFER(&ip->info, qual);
    } else {
        PMIX_INFO_LOAD(&ip->info, key, NULL, PMIX_BOOL);
    }
    pmix_list_append(fwd, &ip->super);
}

// called from within an event
PMIX_EXPORT void pmix_attrs_query_support(pmix_query_caddy_t *cd,
                                          pmix_query_t *query,
                                          pmix_list_t *unresolved)
{
    pmix_querylist_t *qry;
    pmix_list_t kyresults;
    pmix_infolist_t *info;
    size_t n, m, p;
    pmix_info_t *iptr;
    pmix_data_array_t *darray;
    pmix_status_t rc;
    pmix_kval_t *kv;
    pmix_list_t fwd;

    // this is called from within an event, so no need to lock

    /* what only our server can answer */
    PMIX_CONSTRUCT(&fwd, pmix_list_t);

    // if the qualifiers are NULL, then they want it all
    if (NULL == query->qualifiers) {
        PMIX_CONSTRUCT(&kyresults, pmix_list_t);
        /* everyone has access to the client attrs */
        _get_attrs(&kyresults, NULL, &client_attrs);
        /* everyone has access to the client functions */
        _get_fns(&kyresults, PMIX_CLIENT_FUNCTIONS, &client_attrs, &asked_client);
       /* if I am a server... */
        if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
            // add in my attrs and fns
            _get_attrs(&kyresults, NULL, &server_attrs);
            _get_fns(&kyresults, PMIX_SERVER_FUNCTIONS, &server_attrs, &asked_server);
            // and add in my hosts
            _get_attrs(&kyresults, NULL, &host_attrs);
            _get_fns(&kyresults, PMIX_HOST_FUNCTIONS, &host_attrs, &asked_host);
        } else {
            forward_qual(&fwd, PMIX_SERVER_ATTRIBUTES, NULL);
            forward_qual(&fwd, PMIX_SERVER_FUNCTIONS, NULL);
            forward_qual(&fwd, PMIX_HOST_ATTRIBUTES, NULL);
            forward_qual(&fwd, PMIX_HOST_FUNCTIONS, NULL);
        }
        // if I am a tool...
        if (PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {
            // add in my attrs and fns
            _get_attrs(&kyresults, NULL, &tool_attrs);
            _get_fns(&kyresults, PMIX_TOOL_FUNCTIONS, &tool_attrs, &asked_tool);
        }
        // collect the results
        if (0 < (p = pmix_list_get_size(&kyresults))) {
            PMIX_KVAL_NEW(kv, PMIX_QUERY_ATTRIBUTE_SUPPORT);
            kv->value->type = PMIX_DATA_ARRAY;
            /* create the data array to hold the results */
            PMIX_DATA_ARRAY_CREATE(darray, p, PMIX_INFO);
            kv->value->data.darray = darray;
            iptr = (pmix_info_t *) darray->array;
            p = 0;
            PMIX_LIST_FOREACH (info, &kyresults, pmix_infolist_t) {
                PMIX_INFO_XFER(&iptr[p], &info->info);
                ++p;
            }
            pmix_list_append(&cd->results, &kv->super);
        }
        PMIX_LIST_DESTRUCT(&kyresults);
        goto request;
    }

    // otherwise, search for the ones they want
    for (m = 0; m < query->nqual; m++) {
        PMIX_CONSTRUCT(&kyresults, pmix_list_t);
        if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_CLIENT_ATTRIBUTES)) {
            /* everyone has access to the client attrs */
            _get_attrs(&kyresults, &query->qualifiers[m], &client_attrs);

        } else if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_CLIENT_FUNCTIONS)) {
            /* everyone has access to the client functions */
            _get_fns(&kyresults, PMIX_CLIENT_FUNCTIONS, &client_attrs, &asked_client);

        } else if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_SERVER_ATTRIBUTES)) {
            /* if I am a server, add in my attrs */
            if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
                _get_attrs(&kyresults, &query->qualifiers[m], &server_attrs);
            } else {
                forward_qual(&fwd, PMIX_SERVER_ATTRIBUTES, &query->qualifiers[m]);
            }

        } else if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_SERVER_FUNCTIONS)) {
            /* if I am a server, add in my fns */
            if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
                _get_fns(&kyresults, PMIX_SERVER_FUNCTIONS, &server_attrs, &asked_server);
            } else {
                forward_qual(&fwd, PMIX_SERVER_FUNCTIONS, &query->qualifiers[m]);
            }

        } else if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_TOOL_ATTRIBUTES)) {
            if (PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {
                _get_attrs(&kyresults, &query->qualifiers[m], &tool_attrs);
            }

        } else if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_TOOL_FUNCTIONS)) {
            if (PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {
                _get_fns(&kyresults, PMIX_TOOL_FUNCTIONS, &tool_attrs, &asked_tool);
            }

        } else if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_HOST_ATTRIBUTES)) {
            /* if I am a server, add in the host's */
            if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
                _get_attrs(&kyresults, &query->qualifiers[m], &host_attrs);
            } else {
                forward_qual(&fwd, PMIX_HOST_ATTRIBUTES, &query->qualifiers[m]);
            }

        } else if (PMIX_CHECK_KEY(&query->qualifiers[m], PMIX_HOST_FUNCTIONS)) {
            /* if I am a server, add in the host's */
            if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
                _get_fns(&kyresults, PMIX_HOST_FUNCTIONS, &host_attrs, &asked_host);
            } else {
                forward_qual(&fwd, PMIX_HOST_FUNCTIONS, &query->qualifiers[m]);
            }
        }

        if (0 < (p = pmix_list_get_size(&kyresults))) {
            PMIX_KVAL_NEW(kv, PMIX_QUERY_ATTRIBUTE_SUPPORT);
            kv->value->type = PMIX_DATA_ARRAY;
            /* create the data array to hold the results */
            PMIX_DATA_ARRAY_CREATE(darray, p, PMIX_INFO);
            kv->value->data.darray = darray;
            iptr = (pmix_info_t *) darray->array;
            p = 0;
            PMIX_LIST_FOREACH (info, &kyresults, pmix_infolist_t) {
                PMIX_INFO_XFER(&iptr[p], &info->info);
                ++p;
            }
            pmix_list_append(&cd->results, &kv->super);
        }
        PMIX_LIST_DESTRUCT(&kyresults);
    }

request:
    // if we don't need help then we are done
    if (0 == pmix_list_get_size(&fwd)) {
        PMIX_LIST_DESTRUCT(&fwd);
        return;
    }

    qry = PMIX_NEW(pmix_querylist_t);
    PMIX_ARGV_APPEND(rc, qry->query.keys, PMIX_QUERY_ATTRIBUTE_SUPPORT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(qry);
        PMIX_LIST_DESTRUCT(&fwd);
        return;
    }
    qry->query.nqual = pmix_list_get_size(&fwd);
    PMIX_INFO_CREATE(qry->query.qualifiers, qry->query.nqual);
    n = 0;
    PMIX_LIST_FOREACH (info, &fwd, pmix_infolist_t) {
        PMIX_INFO_XFER(&qry->query.qualifiers[n], &info->info);
        ++n;
    }
    PMIX_LIST_DESTRUCT(&fwd);
    pmix_list_append(unresolved, &qry->super);

    return;
}

/*****   LOCATE A GIVEN ATTRIBUTE    *****/

/* These are reached from PMIx_Get_attribute_string and
 * PMIx_Get_attribute_name, on whatever thread calls them, so they read
 * the IMMUTABLE view of the reserved attributes (dict_by_id), never
 * pmix_globals.keyindex - the progress thread grows that table, and
 * reallocates it as it does. Only reserved attributes have a name that
 * differs from their string, so nothing is lost: any other key is its
 * own name. An id with no attribute (a retired one) is passed over. */
static const pmix_regattr_input_t *find_reserved(const char *name, const char *string)
{
    pmix_pointer_array_t *const dict = pmix_globals.dict_by_id;
    pmix_regattr_input_t *ra;

    if (NULL == dict) {
        return NULL;
    }
    for (int i = 0; i < dict->size; ++i) {
        ra = (pmix_regattr_input_t *) pmix_pointer_array_get_item(dict, i);
        if (NULL == ra) {
            continue;
        }
        if (NULL != name && NULL != ra->name && 0 == strcasecmp(ra->name, name)) {
            return ra;
        }
        if (NULL != string && NULL != ra->string && 0 == strcasecmp(ra->string, string)) {
            return ra;
        }
    }
    return NULL;
}

PMIX_EXPORT const char *pmix_attributes_lookup(const char *attr)
{
    const pmix_regattr_input_t *ra;

    /* reached from the public PMIx_Get_attribute_string, so the name
     * is whatever the caller passed */
    if (NULL == attr) {
        return NULL;
    }
    ra = find_reserved(attr, NULL);
    return (NULL == ra) ? attr : ra->string;
}

PMIX_EXPORT const char *pmix_attributes_reverse_lookup(const char *attrstring)
{
    const pmix_regattr_input_t *ra;

    /* reached from the public PMIx_Get_attribute_name */
    if (NULL == attrstring) {
        return NULL;
    }
    ra = find_reserved(NULL, attrstring);
    return (NULL == ra) ? attrstring : ra->name;
}

PMIX_EXPORT const pmix_regattr_input_t *pmix_attributes_lookup_term(char *attr)
{
    if (NULL == attr) {
        return NULL;
    }
    return find_reserved(attr, NULL);
}

/*****   PRINT QUERY FUNCTIONS RESULTS   *****/
PMIX_EXPORT char **pmix_attributes_print_functions(char *level)
{
    char *title1 = "CLIENT SUPPORTED FUNCTIONS: ";
    char *title2 = "SERVER SUPPORTED FUNCTIONS: ";
    char *title3 = "HOST SUPPORTED FUNCTIONS: ";
    char *title4 = "TOOL SUPPORTED FUNCTIONS: ";
    char **ans = NULL;
    pmix_list_t *lst;
    pmix_attribute_trk_t *fnptr;

    /* select title */
    if (0 == strcmp(level, PMIX_CLIENT_FUNCTIONS)) {
        PMIx_Argv_append_nosize(&ans, title1);
        lst = &client_attrs;
    } else if (0 == strcmp(level, PMIX_SERVER_FUNCTIONS)) {
        PMIx_Argv_append_nosize(&ans, title2);
        lst = &server_attrs;
    } else if (0 == strcmp(level, PMIX_HOST_FUNCTIONS)) {
        PMIx_Argv_append_nosize(&ans, title3);
        lst = &host_attrs;
    } else if (0 == strcmp(level, PMIX_TOOL_FUNCTIONS)) {
        PMIx_Argv_append_nosize(&ans, title4);
        lst = &tool_attrs;
    } else {
        return NULL;
    }

    PMIX_LIST_FOREACH (fnptr, lst, pmix_attribute_trk_t) {
        PMIx_Argv_append_nosize(&ans, fnptr->function);
    }
    return ans;
}

/*****   PRINT QUERY ATTRS RESULTS   *****/

#define PMIX_PRINT_NAME_COLUMN_WIDTH   35
#define PMIX_PRINT_STRING_COLUMN_WIDTH 25
#define PMIX_PRINT_TYPE_COLUMN_WIDTH   20
#define PMIX_PRINT_ATTR_COLUMN_WIDTH   141

void pmix_attributes_print_attrs(char ***ans, char *function,
                                 pmix_regattr_t *attrs, size_t nattrs)
{
    char line[PMIX_PRINT_ATTR_COLUMN_WIDTH], *tmp;
    size_t n, m, len;

    /* Print the function. The name was supplied by whoever registered
     * it, so it can be longer than the line - truncate rather than run
     * off the end of the buffer. Two slots are held back for the ':'
     * and the terminator. */
    memset(line, ' ', PMIX_PRINT_ATTR_COLUMN_WIDTH);
    len = strlen(function);
    if ((PMIX_PRINT_ATTR_COLUMN_WIDTH - 2) < len) {
        len = PMIX_PRINT_ATTR_COLUMN_WIDTH - 2;
    }
    m = 0;
    for (n = 0; n < len; n++) {
        line[m] = function[n];
        ++m;
    }
    line[m++] = ':';
    line[m] = '\0';
    PMIx_Argv_append_nosize(ans, line);

    for (n = 0; n < nattrs; n++) {
        memset(line, ' ', PMIX_PRINT_ATTR_COLUMN_WIDTH);
        line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0';
        /* a registration may carry no name - leave the column blank */
        if (NULL != attrs[n].name) {
            len = strlen(attrs[n].name);
            if (PMIX_PRINT_NAME_COLUMN_WIDTH < len) {
                len = PMIX_PRINT_NAME_COLUMN_WIDTH;
            }
            memcpy(line, attrs[n].name, len);
        }

        if (0 == strlen(attrs[n].string)) {
            line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0'; // ensure NULL termination
            PMIx_Argv_append_nosize(ans, line);
            continue;
        }

        len = strlen(attrs[n].string);
        if (PMIX_PRINT_STRING_COLUMN_WIDTH < len) {
            len = PMIX_PRINT_STRING_COLUMN_WIDTH;
        }
        memcpy(&line[PMIX_PRINT_NAME_COLUMN_WIDTH + 2], attrs[n].string, len);

        tmp = (char *) PMIx_Data_type_string(attrs[n].type);
        len = strlen(tmp);
        if (PMIX_PRINT_STRING_COLUMN_WIDTH < len) {
            len = PMIX_PRINT_STRING_COLUMN_WIDTH;
        }
        memcpy(&line[PMIX_PRINT_NAME_COLUMN_WIDTH + PMIX_PRINT_STRING_COLUMN_WIDTH + 4], tmp, len);

        if (NULL == attrs[n].description) {
            /* the string is known but the description is not - print the
             * line we have rather than walking a NULL array.  The regattr
             * constructor leaves this NULL, so any regattr assembled by
             * hand arrives here that way */
            line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0';
            PMIx_Argv_append_nosize(ans, line);
            continue;
        }

        for (m = 0; NULL != attrs[n].description[m]; m++) {
            len = strlen(attrs[n].description[m]);
            if ((PMIX_PRINT_ATTR_COLUMN_WIDTH - 1
                 - (PMIX_PRINT_NAME_COLUMN_WIDTH + PMIX_PRINT_STRING_COLUMN_WIDTH
                    + PMIX_PRINT_TYPE_COLUMN_WIDTH + 6)) < len) {
                len = PMIX_PRINT_ATTR_COLUMN_WIDTH - 1
                      - (PMIX_PRINT_NAME_COLUMN_WIDTH + PMIX_PRINT_STRING_COLUMN_WIDTH
                         + PMIX_PRINT_TYPE_COLUMN_WIDTH + 6);
            }
            memcpy(&line[PMIX_PRINT_NAME_COLUMN_WIDTH + PMIX_PRINT_STRING_COLUMN_WIDTH
                         + PMIX_PRINT_TYPE_COLUMN_WIDTH + 6],
                   attrs[n].description[m], len);
            line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0'; // ensure NULL termination
            PMIx_Argv_append_nosize(ans, line);
            memset(line, ' ', PMIX_PRINT_ATTR_COLUMN_WIDTH);
            line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0';
        }
    }
}

void pmix_attributes_print_headers(char ***ans, char *level)
{
    size_t n, m, left;
    char *title1 = "CLIENT SUPPORTED ATTRIBUTES: ";
    char *title2 = "SERVER SUPPORTED ATTRIBUTES: ";
    char *title3 = "HOST SUPPORTED ATTRIBUTES: ";
    char *title4 = "TOOL SUPPORTED ATTRIBUTES: ";
    char line[PMIX_PRINT_ATTR_COLUMN_WIDTH];

    /* select title */
    if (0 == strcmp(level, PMIX_CLIENT_ATTRIBUTES)) {
        PMIx_Argv_append_nosize(ans, title1);
    } else if (0 == strcmp(level, PMIX_SERVER_ATTRIBUTES)) {
        PMIx_Argv_append_nosize(ans, title2);
    } else if (0 == strcmp(level, PMIX_HOST_ATTRIBUTES)) {
        PMIx_Argv_append_nosize(ans, title3);
    } else if (0 == strcmp(level, PMIX_TOOL_ATTRIBUTES)) {
        PMIx_Argv_append_nosize(ans, title4);
    } else {
        return;
    }

    /* print the column headers */
    memset(line, ' ', PMIX_PRINT_ATTR_COLUMN_WIDTH);
    line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0';
    left = PMIX_PRINT_NAME_COLUMN_WIDTH / 2 - 1;
    memcpy(&line[left], "NAME", 4);

    left = 3 + PMIX_PRINT_NAME_COLUMN_WIDTH + (PMIX_PRINT_STRING_COLUMN_WIDTH / 2) - 2;
    memcpy(&line[left], "STRING", 6);

    left = 3 + PMIX_PRINT_NAME_COLUMN_WIDTH + PMIX_PRINT_STRING_COLUMN_WIDTH
           + (PMIX_PRINT_TYPE_COLUMN_WIDTH / 2) - 2;
    memcpy(&line[left], "TYPE", 4);

    left = PMIX_PRINT_NAME_COLUMN_WIDTH + PMIX_PRINT_STRING_COLUMN_WIDTH
           + PMIX_PRINT_TYPE_COLUMN_WIDTH
           + ((PMIX_PRINT_ATTR_COLUMN_WIDTH - PMIX_PRINT_NAME_COLUMN_WIDTH
               - PMIX_PRINT_STRING_COLUMN_WIDTH - PMIX_PRINT_TYPE_COLUMN_WIDTH)
              / 2)
           - 3 - strlen("DESCRIPTION") / 2;
    memcpy(&line[left], "DESCRIPTION", strlen("DESCRIPTION"));
    left += strlen("DESCRIPTION") + 1;
    line[left] = '\0';
    PMIx_Argv_append_nosize(ans, line);

    /* print the dashes under the column headers */
    memset(line, ' ', PMIX_PRINT_ATTR_COLUMN_WIDTH);
    line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0';
    m = 0;
    for (n = 0; n < PMIX_PRINT_NAME_COLUMN_WIDTH; n++) {
        line[m] = '-';
        ++m;
    }
    m += 2; // leave gap
    for (n = 0; n < PMIX_PRINT_STRING_COLUMN_WIDTH; n++) {
        line[m] = '-';
        ++m;
    }
    m += 2; // leave gap
    for (n = 0; n < PMIX_PRINT_TYPE_COLUMN_WIDTH; n++) {
        line[m] = '-';
        ++m;
    }
    m += 2; // leave gap
    while (m < PMIX_PRINT_ATTR_COLUMN_WIDTH - 1) {
        line[m] = '-';
        ++m;
    }
    PMIx_Argv_append_nosize(ans, line);
}

PMIX_EXPORT char **pmix_attributes_print_attr(char *level, char *function)
{
    size_t n, m, nattr;
    char **tmp, **ans = NULL;
    pmix_list_t *lst;
    pmix_attribute_trk_t *fnptr;
    char line[PMIX_PRINT_ATTR_COLUMN_WIDTH];
    pmix_regattr_t *rptr;
    const pmix_regattr_input_t *dptr;

    /* select title */
    if (0 == strcmp(level, PMIX_CLIENT_ATTRIBUTES)) {
        lst = &client_attrs;
    } else if (0 == strcmp(level, PMIX_SERVER_ATTRIBUTES)) {
        lst = &server_attrs;
    } else if (0 == strcmp(level, PMIX_HOST_ATTRIBUTES)) {
        lst = &host_attrs;
    } else if (0 == strcmp(level, PMIX_TOOL_ATTRIBUTES)) {
        lst = &tool_attrs;
    } else {
        return NULL;
    }

    /* print the column headers */
    pmix_attributes_print_headers(&ans, level);

    memset(line, '=', PMIX_PRINT_ATTR_COLUMN_WIDTH);
    line[PMIX_PRINT_ATTR_COLUMN_WIDTH - 1] = '\0';

    /* can be comma-delimited list of functions - an empty one splits to
     * nothing at all, which is not something the walk below survives */
    if (NULL == function) {
        return ans;
    }
    tmp = PMIx_Argv_split(function, ',');
    if (NULL == tmp) {
        return ans;
    }
    for (n = 0; NULL != tmp[n]; n++) {
        PMIX_LIST_FOREACH (fnptr, lst, pmix_attribute_trk_t) {
            if (0 == strcmp(tmp[n], "all") || 0 == strcmp(tmp[n], fnptr->function)) {
                /* create an array of pmix_regattr_t for this function's attributes */
                nattr = PMIx_Argv_count(fnptr->attrs);
                if (0 == nattr || (1 == nattr &&
                                   (0 == strcmp("N/A", fnptr->attrs[0]) ||
                                    0 == strcmp("NONE", fnptr->attrs[0])))) {
                    nattr = 1;
                    PMIX_REGATTR_CREATE(rptr, nattr);
                    rptr[0].name = strdup("NONE");
                } else {
                    PMIX_REGATTR_CREATE(rptr, nattr);
                    for (m = 0; m < nattr; m++) {
                        rptr[m].name = strdup(fnptr->attrs[m]);
                        PMIX_LOAD_KEY(rptr[m].string, pmix_attributes_lookup(fnptr->attrs[m]));
                        dptr = pmix_attributes_lookup_term(fnptr->attrs[m]);
                        if (NULL == dptr) {
                            PMIx_Argv_free(tmp);
                            PMIx_Argv_free(ans);
                            PMIX_REGATTR_FREE(rptr, nattr);
                            return NULL;
                        }
                        rptr[m].type = dptr->type;
                        rptr[m].description = PMIx_Argv_copy(dptr->description);
                    }
                }
                pmix_attributes_print_attrs(&ans, fnptr->function, rptr, nattr);
                PMIX_REGATTR_FREE(rptr, nattr);
                if (0 == strcmp(tmp[n], fnptr->function)) {
                    break;
                }
                /* add a spacer between functions */
                PMIx_Argv_append_nosize(&ans, "   ");
                PMIx_Argv_append_nosize(&ans, line);
                PMIx_Argv_append_nosize(&ans, "   ");
            }
        }
    }
    PMIx_Argv_free(tmp);

    return ans;
}
