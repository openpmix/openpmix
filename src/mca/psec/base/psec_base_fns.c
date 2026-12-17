/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef HAVE_GRP_H
#    include <grp.h>
#endif

#include "pmix_common.h"
#include "src/include/pmix_globals.h"

#include "src/class/pmix_list.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_output.h"

#include "src/mca/psec/base/base.h"

char *pmix_psec_base_get_available_modules(void)
{
    pmix_psec_base_active_module_t *active;
    char **tmp = NULL, *reply = NULL;

    if (!pmix_psec_globals.initialized) {
        return NULL;
    }

    PMIX_LIST_FOREACH (active, &pmix_psec_globals.actives, pmix_psec_base_active_module_t) {
        /* this list is advertised to our clients as the mechanisms they
         * may select from, so a silently truncated one would hide a
         * mechanism that is actually available */
        if (PMIX_SUCCESS
            != PMIx_Argv_append_nosize(&tmp, active->component->base.pmix_mca_component_name)) {
            PMIx_Argv_free(tmp);
            return NULL;
        }
    }
    if (NULL != tmp) {
        reply = PMIx_Argv_join(tmp, ',');
        PMIx_Argv_free(tmp);
    }
    return reply;
}

char *pmix_psec_base_legacy_modules(const char *modes)
{
    char **list;
    bool native = false;
    int n;

    if (NULL == modes) {
        return NULL;
    }
    list = PMIx_Argv_split(modes, ',');
    for (n = 0; NULL != list && NULL != list[n]; n++) {
        if (0 == strcmp(list[n], "native")) {
            native = true;
            break;
        }
    }
    PMIx_Argv_free(list);
    return strdup(native ? "native" : modes);
}

pmix_psec_module_t *pmix_psec_base_assign_module(const char *options)
{
    pmix_psec_base_active_module_t *active;
    pmix_psec_module_t *mod;
    char **tmp = NULL;

    if (!pmix_psec_globals.initialized) {
        return NULL;
    }

    if (NULL != options) {
        tmp = PMIx_Argv_split(options, ',');
    }

    PMIX_LIST_FOREACH (active, &pmix_psec_globals.actives, pmix_psec_base_active_module_t) {
        if (NULL == active->component->assign_module) {
            /* a component with no way to hand out its module cannot
             * service anyone - skip it rather than dereferencing NULL */
            continue;
        }
        if (NULL == tmp) {
            if (NULL != (mod = active->component->assign_module())) {
                return mod;
            }
        } else {
            if (0 <= PMIx_Argv_idx(tmp, active->component->base.pmix_mca_component_name)) {
                if (NULL != (mod = active->component->assign_module())) {
                    PMIx_Argv_free(tmp);
                    return mod;
                }
            }
        }
    }

    /* we only get here if nothing was found */
    if (NULL != tmp) {
        PMIx_Argv_free(tmp);
    }
    return NULL;
}

bool pmix_psec_base_check_directives(const char *name, const pmix_info_t directives[], size_t ndirs)
{
    char **types;
    size_t n;
    bool takeus;

    if (NULL == directives || 0 == ndirs) {
        /* the caller expressed no preference, so we are free to proceed */
        return true;
    }

    for (n = 0; n < ndirs; n++) {
        if (0 != strncmp(directives[n].key, PMIX_CRED_TYPE, PMIX_MAX_KEYLEN)) {
            continue;
        }
        /* the value must be a string holding the acceptable mechanisms.
         * Anything else cannot name us, and we must not hand it to the
         * argv splitter as if it were a string */
        if (PMIX_STRING != directives[n].value.type || NULL == directives[n].value.data.string) {
            return false;
        }
        types = PMIx_Argv_split(directives[n].value.data.string, ',');
        if (NULL == types) {
            /* the string held nothing but separators, so it names nobody */
            return false;
        }
        /* is it us? */
        takeus = (0 <= PMIx_Argv_idx(types, name));
        PMIx_Argv_free(types);
        if (!takeus) {
            return false;
        }
    }

    return true;
}

/* Read one passwd or group entry into a buffer sized for it. The _r
 * interfaces report ERANGE for a buffer that is too small rather than
 * truncating, and sysconf() may not know the size at all. */
static char *entry_buffer(int which, size_t *len)
{
    long sz = sysconf(which);

    *len = (0 < sz) ? (size_t) sz : 16384;
    return (char *) malloc(*len);
}

static int sys_pwuid(uid_t uid, struct passwd *pwd, char *buf, size_t len,
                     struct passwd **result)
{
    return getpwuid_r(uid, pwd, buf, len, result);
}

#ifdef HAVE_GRP_H
/* getgrouplist, which macOS declares over int rather than gid_t */
static int sys_grouplist(const char *name, gid_t base, gid_t *groups, int *ngroups)
{
#    if defined(__APPLE__)
    int *list, rc, i;

    if (0 >= *ngroups) {
        return -1;
    }
    list = (int *) malloc((size_t) *ngroups * sizeof(int));
    if (NULL == list) {
        return -1;
    }
    rc = getgrouplist(name, (int) base, list, ngroups);
    for (i = 0; 0 <= rc && i < *ngroups; i++) {
        groups[i] = (gid_t) list[i];
    }
    free(list);
    return rc;
#    else
    return getgrouplist(name, base, groups, ngroups);
#    endif
}
#endif

static time_t sys_now(void)
{
    struct timeval tv;

    pmix_ptl_base_monotime(&tv);
    return tv.tv_sec;
}

pmix_psec_base_gid_ops_t pmix_psec_base_gid_ops = {
    .pwuid = sys_pwuid,
#ifdef HAVE_GRP_H
    .grouplist = sys_grouplist,
#else
    .grouplist = NULL,
#endif
    .now = sys_now
};

/* The cached answers, one per uid: whether it has a passwd entry, and if
 * so its primary group and every group the group database lists it in.
 * An entry is live for PMIX_PSEC_BASE_GID_CACHE_TTL seconds from `stamp`;
 * `used` orders the entries by their last use, for dropping the least
 * recently used one, and is zero in an empty entry */
typedef struct {
    uid_t uid;
    bool known;
    gid_t primary;
    gid_t *gids;
    int ngids;
    time_t stamp;
    uint64_t used;
} gid_cache_entry_t;

static gid_cache_entry_t gid_cache[PMIX_PSEC_BASE_GID_CACHE_SIZE];
static uint64_t gid_cache_tick = 0;

static void gid_cache_clear(gid_cache_entry_t *e)
{
    free(e->gids);
    memset(e, 0, sizeof(*e));
}

void pmix_psec_base_gid_cache_flush(void)
{
    size_t n;

    for (n = 0; n < PMIX_PSEC_BASE_GID_CACHE_SIZE; n++) {
        gid_cache_clear(&gid_cache[n]);
    }
    gid_cache_tick = 0;
}

static bool gid_cache_live(const gid_cache_entry_t *e, time_t now)
{
    return 0 != e->used && now - e->stamp < PMIX_PSEC_BASE_GID_CACHE_TTL;
}

/* A lookup that failed (as opposed to one that found no entry) gives no
 * answer, so nothing is cached for it. POSIX lets "no entry" come back as
 * 0, ENOENT, ESRCH, EBADF or EPERM */
static bool lookup_answered(int rc)
{
    return 0 == rc || ENOENT == rc || ESRCH == rc || EBADF == rc || EPERM == rc;
}

/* Ask the passwd and group databases about uid, into `e`. False when no
 * whole answer was reached - a lookup failed, or a buffer could not be
 * allocated - and then it is not to be kept: `e` then holds what was
 * learned, a passwd entry's primary group with no list, for this call
 * alone, and the caller clears it */
static bool uid_lookup(uid_t uid, gid_cache_entry_t *e)
{
    struct passwd pwd, *pw = NULL;
    char *pwbuf, *tmp;
    size_t pwlen;
    bool answered = false;
    int rc = 0;
#ifdef HAVE_GRP_H
    gid_t *list;
    int size, n;
#endif

    memset(e, 0, sizeof(*e));
    e->uid = uid;

    pwbuf = entry_buffer(_SC_GETPW_R_SIZE_MAX, &pwlen);
    while (NULL != pwbuf &&
           ERANGE == (rc = pmix_psec_base_gid_ops.pwuid(uid, &pwd, pwbuf, pwlen, &pw))) {
        pwlen *= 2;
        tmp = (char *) realloc(pwbuf, pwlen);
        if (NULL == tmp) {
            goto done;
        }
        pwbuf = tmp;
    }
    if (NULL == pwbuf) {
        goto done;
    }
    if (NULL == pw) {
        /* no passwd entry for this uid - it holds no group - or no answer */
        answered = lookup_answered(rc);
        goto done;
    }
    e->known = true;
    e->primary = pw->pw_gid;

#ifdef HAVE_GRP_H
    /* every group it is listed in, in one look at the group database. The
     * list is read whole or not at all: one too small for it fails, and is
     * tried again larger */
    for (size = 64; size <= PMIX_PSEC_BASE_MAX_GROUPS;) {
        list = (gid_t *) malloc((size_t) size * sizeof(gid_t));
        if (NULL == list) {
            goto done;
        }
        n = size;
        rc = pmix_psec_base_gid_ops.grouplist(pw->pw_name, pw->pw_gid, list, &n);
        if (0 <= rc && 0 <= n && n <= size) {
            e->gids = list;
            e->ngids = n;
            answered = true;
            goto done;
        }
        free(list);
        /* glibc says how many it needs; elsewhere, twice as many */
        if (n > size && n <= PMIX_PSEC_BASE_MAX_GROUPS) {
            size = n;
        } else if (size < PMIX_PSEC_BASE_MAX_GROUPS && 2 * size > PMIX_PSEC_BASE_MAX_GROUPS) {
            size = PMIX_PSEC_BASE_MAX_GROUPS;
        } else {
            size *= 2;
        }
    }
    /* more groups than any system allows: no answer */
#else
    answered = true;
#endif

done:
    free(pwbuf);
    return answered;
}

static bool entry_holds(const gid_cache_entry_t *e, gid_t gid)
{
    int n;

    if (!e->known) {
        return false;
    }
    if (e->primary == gid) {
        return true;
    }
    for (n = 0; n < e->ngids; n++) {
        if (e->gids[n] == gid) {
            return true;
        }
    }
    return false;
}

bool pmix_psec_base_gid_held(uid_t uid, gid_t gid)
{
    gid_cache_entry_t *e, *slot = NULL, fresh;
    time_t now;
    bool held;
    size_t n;

    if (0 == uid) {
        return true;
    }

    now = pmix_psec_base_gid_ops.now();
    for (n = 0; n < PMIX_PSEC_BASE_GID_CACHE_SIZE; n++) {
        e = &gid_cache[n];
        if (gid_cache_live(e, now) && uid == e->uid) {
            e->used = ++gid_cache_tick;
            return entry_holds(e, gid);
        }
        /* the place for a new answer: an empty or expired entry, or
         * else the least recently used one */
        if (NULL == slot || (gid_cache_live(slot, now) &&
                             (!gid_cache_live(e, now) || e->used < slot->used))) {
            slot = e;
        }
    }

    if (!uid_lookup(uid, &fresh)) {
        /* answered as far as it got - a primary group the passwd entry
         * names is still held - and not kept */
        held = entry_holds(&fresh, gid);
        gid_cache_clear(&fresh);
        return held;
    }
    held = entry_holds(&fresh, gid);
    gid_cache_clear(slot);
    *slot = fresh;
    /* the lookup may have taken a while */
    slot->stamp = pmix_psec_base_gid_ops.now();
    slot->used = ++gid_cache_tick;
    return held;
}
