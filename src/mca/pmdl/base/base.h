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
 * Copyright (c) 2021-2023 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */
#ifndef PMIX_PMDL_BASE_H_
#define PMIX_PMDL_BASE_H_

#include "src/include/pmix_config.h"

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h> /* for struct timeval */
#endif
#ifdef HAVE_STRING_H
#    include <string.h>
#endif

#include "src/class/pmix_list.h"
#include "src/class/pmix_pointer_array.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/mca.h"

#include "src/mca/pmdl/pmdl.h"

BEGIN_C_DECLS

/*
 * MCA Framework
 */
PMIX_EXPORT extern pmix_mca_base_framework_t pmix_pmdl_base_framework;
/**
 * PMDL select function
 *
 * Cycle across available components and construct the list
 * of active modules
 */
PMIX_EXPORT pmix_status_t pmix_pmdl_base_select(void);

/**
 * Track an active component / module
 */
struct pmix_pmdl_base_active_module_t {
    pmix_list_item_t super;
    int pri;
    pmix_pmdl_module_t *module;
    pmix_pmdl_base_component_t *component;
};
typedef struct pmix_pmdl_base_active_module_t pmix_pmdl_base_active_module_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_pmdl_base_active_module_t);

/* framework globals */
struct pmix_pmdl_globals_t {
    pmix_lock_t lock;
    pmix_list_t actives;
    bool initialized;
    bool selected;
};
typedef struct pmix_pmdl_globals_t pmix_pmdl_globals_t;

PMIX_EXPORT extern pmix_pmdl_globals_t pmix_pmdl_globals;

PMIX_EXPORT pmix_status_t pmix_pmdl_base_harvest_envars(char *nspace, const pmix_info_t info[],
                                                        size_t ninfo, pmix_list_t *ilist);
PMIX_EXPORT void pmix_pmdl_base_prefetch(const pmix_info_t info[], size_t ninfo,
                                         struct pmix_user_gate_t *gate);

/* A user's own file, read as that user on the user's own thread
 * (src/common/pmix_user_worker.h) and kept until it is taken. It is here,
 * not in the component that wants it, because the thread may be held by a
 * file system for longer than a component stays loaded.
 *
 * fetch starts the reading, unless that has been done already, and holds
 * the gate until it is over. The groups are those the host registered for
 * the user. The file must be a regular one belonging to the user, of no
 * more than "max" bytes if max is not 0.
 *
 * take returns PMIX_ERR_NOT_FOUND if nobody fetched the file;
 * PMIX_ERR_NOT_AVAILABLE if it has not been read yet, or the user could
 * not be become to look for it; else PMIX_SUCCESS, with *data the caller's
 * to free, or NULL if there is no such file or it did not pass. Progress
 * thread only */
PMIX_EXPORT void pmix_pmdl_base_fetch_user_file(uid_t uid, gid_t gid, const char *path,
                                                size_t max, struct pmix_user_gate_t *gate);
PMIX_EXPORT pmix_status_t pmix_pmdl_base_take_user_file(uid_t uid, const char *path,
                                                        char **data, size_t *len);
PMIX_EXPORT void pmix_pmdl_base_drop_user_files(void);

/* The open half of that, for pmix_util_run_as(): arg is the path. Where
 * there is no such file, or it may not be read, the answer is the null
 * device: we looked, and -1 is left to mean that we could not */
PMIX_EXPORT int pmix_pmdl_base_open_file(void *arg);
PMIX_EXPORT void pmix_pmdl_base_parse_file_envars(pmix_list_t *ilist);
PMIX_EXPORT bool pmix_pmdl_base_check_prte_param(char *param);
PMIX_EXPORT bool pmix_pmdl_base_check_pmix_param(char *param);
PMIX_EXPORT pmix_status_t pmix_pmdl_base_setup_nspace(pmix_namespace_t *nptr, pmix_info_t *info);
PMIX_EXPORT pmix_status_t pmix_pmdl_base_setup_nspace_kv(pmix_namespace_t *nptr, pmix_kval_t *kv);
PMIX_EXPORT pmix_status_t pmix_pmdl_base_register_nspace(pmix_namespace_t *nptr);
PMIX_EXPORT pmix_status_t pmix_pmdl_base_setup_client(pmix_namespace_t *nptr, pmix_rank_t rank,
                                                      uint32_t appnum);
PMIX_EXPORT pmix_status_t pmix_pmdl_base_setup_fork(const pmix_proc_t *peer, char ***env);
PMIX_EXPORT void pmix_pmdl_base_deregister_nspace(const char *nptr);

END_C_DECLS

#endif
