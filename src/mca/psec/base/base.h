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
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */
#ifndef PMIX_PSEC_BASE_H_
#define PMIX_PSEC_BASE_H_

#include "src/include/pmix_config.h"

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h> /* for struct timeval */
#endif
#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#include <time.h>

#include "src/class/pmix_pointer_array.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/mca.h"

#include "src/mca/psec/psec.h"

BEGIN_C_DECLS

/*
 * MCA Framework
 */
PMIX_EXPORT extern pmix_mca_base_framework_t pmix_psec_base_framework;
/**
 * PSEC select function
 *
 * Cycle across available components and construct the list
 * of active modules
 */
PMIX_EXPORT pmix_status_t pmix_psec_base_select(void);

/**
 * Track an active component / module
 */
struct pmix_psec_base_active_module_t {
    pmix_list_item_t super;
    int pri;
    pmix_psec_module_t *module;
    pmix_psec_base_component_t *component;
};
typedef struct pmix_psec_base_active_module_t pmix_psec_base_active_module_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_psec_base_active_module_t);

/* framework globals */
struct pmix_psec_globals_t {
    pmix_list_t actives;
    bool initialized;
    bool selected;
};
typedef struct pmix_psec_globals_t pmix_psec_globals_t;

PMIX_EXPORT extern pmix_psec_globals_t pmix_psec_globals;

PMIX_EXPORT char *pmix_psec_base_get_available_modules(void);

/* A server tells each process it starts which security mechanisms it
 * accepts, in two variables. PMIX_PSEC_MODE_ENV, read by this release and
 * every later one, carries the whole list. PMIX_PSEC_LEGACY_MODE_ENV is the
 * one every release reads, and an earlier release makes its list into the
 * PMIX_MCA_psec include list - and some of them fail their init over a
 * listed component they were built without, others print an error for it.
 * So that variable carries only what any client can take: see
 * pmix_psec_base_legacy_modules. */
#define PMIX_PSEC_MODE_ENV        "PMIX_SECURITY_MODE70"
#define PMIX_PSEC_LEGACY_MODE_ENV "PMIX_SECURITY_MODE"

/* The value for PMIX_PSEC_LEGACY_MODE_ENV, given the comma-delimited list of
 * mechanisms the server accepts: "native" if the list has it - every
 * release builds native - and otherwise the whole list, since then a
 * client without one of them cannot connect anyway. The caller frees the
 * result; NULL if modes is NULL or memory runs out. */
PMIX_EXPORT char *pmix_psec_base_legacy_modules(const char *modes);
PMIX_EXPORT pmix_psec_module_t *pmix_psec_base_assign_module(const char *options);

/**
 * Determine whether the caller's directives allow the named module to
 * service the request.
 *
 * The credential APIs let a caller restrict which mechanisms may be used
 * by passing one or more PMIX_CRED_TYPE directives, each carrying a
 * comma-delimited list of acceptable mechanism names. Returns true if the
 * module named by "name" may proceed - either because no PMIX_CRED_TYPE
 * directive was given, or because every one of them named it. Returns
 * false if the caller asked for some other mechanism, in which case the
 * module must decline with PMIX_ERR_NOT_SUPPORTED.
 */
PMIX_EXPORT bool pmix_psec_base_check_directives(const char *name,
                                                 const pmix_info_t directives[],
                                                 size_t ndirs);

/**
 * Whether the user `uid` may act as the group `gid`: its primary group,
 * or a group that lists the user as a member. Root may act as any group.
 *
 * A peer names its own group, and the kernel's table of TCP connections
 * (native) records none - so a mechanism that has authenticated the
 * *user* asks this before believing the *group*. Consults the passwd and group
 * databases, so it can block on a directory service; call it only where
 * a peer's group has not been vouched for some other way. A uid with no
 * passwd entry holds no group.
 *
 * What a uid holds is looked up once - its passwd entry, and every group
 * the group database lists it in (getgrouplist) - and kept for
 * PMIX_PSEC_BASE_GID_CACHE_TTL seconds by the monotonic clock, for up to
 * PMIX_PSEC_BASE_GID_CACHE_SIZE uids; when the cache is full the least
 * recently used uid is dropped. A claim of any gid for a uid in the cache
 * is answered without a lookup, so a peer naming another group each time
 * costs one lookup per uid, not one per claim. A call that reached no
 * answer - a lookup failed, or a buffer could not be allocated - is not
 * cached. The cache is not locked: its one caller,
 * native's validate_cred, reaches it only from the connection handler,
 * which runs on the progress thread. Call it from there.
 */
PMIX_EXPORT bool pmix_psec_base_gid_held(uid_t uid, gid_t gid);

#define PMIX_PSEC_BASE_GID_CACHE_SIZE 256
#define PMIX_PSEC_BASE_GID_CACHE_TTL  60
/* the most groups read for one uid: Linux's NGROUPS_MAX */
#define PMIX_PSEC_BASE_MAX_GROUPS 65536

/* Empty the cache. The framework's close calls it */
PMIX_EXPORT void pmix_psec_base_gid_cache_flush(void);

/* The lookups and the clock pmix_psec_base_gid_held() uses: the system's
 * getpwuid_r and getgrouplist (over gid_t on every platform), and the
 * monotonic clock in seconds. The unit tests replace them to count
 * lookups and to advance time */
struct passwd;
typedef struct {
    int (*pwuid)(uid_t uid, struct passwd *pwd, char *buf, size_t len, struct passwd **result);
    int (*grouplist)(const char *name, gid_t base, gid_t *groups, int *ngroups);
    time_t (*now)(void);
} pmix_psec_base_gid_ops_t;
PMIX_EXPORT extern pmix_psec_base_gid_ops_t pmix_psec_base_gid_ops;

END_C_DECLS

#endif
