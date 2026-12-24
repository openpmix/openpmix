/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif

#include "pmix_common.h"
#include "src/include/pmix_globals.h"
#include "src/include/pmix_frameworks.h"

#include "src/class/pmix_list.h"
#include "src/common/pmix_user_worker.h"
#include "src/mca/base/pmix_mca_base_vari.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_runas.h"

#include "src/mca/pmdl/base/base.h"

/* Stage one value read from an MCA param file as a PMIX_SET_ENVAR
 * directive named PMIX_MCA_<var>.
 *
 * A param file line that names a variable but gives it no value ("foo ="
 * or "foo" alone at EOF) parses to a NULL mbvfv_value, and PMIX_ENVAR_LOAD
 * only writes the fields it is handed - so passing that NULL straight
 * through left kv->value->data.envar.value holding whatever the malloc
 * behind PMIX_KVAL_NEW returned.  The list this kval lands on is copied
 * (strdup) and then destructed (free) by its owner, so an indeterminate
 * pointer there is a wild read and a wild free, not a cosmetic defect.
 * An absent value is an empty one. */
static pmix_status_t add_file_value(pmix_list_t *ilist,
                                    pmix_mca_base_var_file_value_t *fv)
{
    pmix_kval_t *kv;
    char *tmp;

    PMIX_KVAL_NEW(kv, PMIX_SET_ENVAR);
    if (NULL == kv) {
        return PMIX_ERR_NOMEM;
    }
    if (NULL == kv->value) {
        PMIX_RELEASE(kv);
        return PMIX_ERR_NOMEM;
    }
    if (0 > pmix_asprintf(&tmp, "PMIX_MCA_%s", fv->mbvfv_var)) {
        PMIX_RELEASE(kv);
        return PMIX_ERR_NOMEM;
    }
    kv->value->type = PMIX_ENVAR;
    PMIX_ENVAR_LOAD(&kv->value->data.envar, tmp,
                    (NULL == fv->mbvfv_value) ? "" : fv->mbvfv_value, ':');
    free(tmp);
    pmix_list_append(ilist, &kv->super);
    return PMIX_SUCCESS;
}

#if defined(O_CLOEXEC)
#    define PMIX_PMDL_O_CLOEXEC O_CLOEXEC
#else
#    define PMIX_PMDL_O_CLOEXEC 0
#endif

/* O_NONBLOCK so that a FIFO at the name cannot hold up the open,
 * O_NOCTTY so that a terminal at the name does not become our
 * controlling terminal, and O_CLOEXEC so that a child forked while
 * it is open does not inherit it. A symlink is followed: param files
 * are commonly linked into place. */
int pmix_pmdl_base_open_file(void *arg)
{
    int fd;

    fd = open((const char *) arg, O_RDONLY | O_NONBLOCK | O_NOCTTY | PMIX_PMDL_O_CLOEXEC);
    if (0 > fd) {
        fd = open("/dev/null", O_RDONLY | PMIX_PMDL_O_CLOEXEC);
    }
    return fd;
}

/* Shared by the list below and the thread reading the file */
typedef struct user_file_t {
    struct user_file_t *next;
    atomic_int refs;
    uid_t uid;
    gid_t gid;
    gid_t *gids;
    size_t ngids;
    char *path;
    size_t max;
    struct pmix_user_gate_t *gate;
    bool read;     /* the rest is valid. Progress thread only */
    bool looked;
    char *data;
    size_t len;
} user_file_t;

/* progress thread only */
static user_file_t *user_files = NULL;

static void release_user_file(void *arg)
{
    user_file_t *f = (user_file_t *) arg;

    if (1 < atomic_fetch_sub(&f->refs, 1)) {
        return;
    }
    free(f->gids);
    free(f->path);
    free(f->data);
    free(f);
}

static void read_user_file(void *arg)
{
    user_file_t *f = (user_file_t *) arg;
    struct stat buf;
    size_t size = 0, want;
    char *tmp;
    ssize_t n;
    int fd;

    fd = pmix_util_run_as(f->uid, f->gid, f->gids, f->ngids, true, pmix_pmdl_base_open_file,
                          f->path);
    f->looked = (0 <= fd);
    if (0 > fd) {
        return;
    }
    if (0 != fstat(fd, &buf) || !S_ISREG(buf.st_mode) || buf.st_uid != f->uid) {
        close(fd);
        return;
    }
    /* judged on what is read, since the file can grow after the fstat */
    for (;;) {
        if (f->len == size) {
            want = size + 4096;
            tmp = (char *) realloc(f->data, want);
            if (NULL == tmp) {
                goto none;
            }
            f->data = tmp;
            size = want;
        }
        n = read(fd, &f->data[f->len], size - f->len);
        if (0 > n && EINTR == errno) {
            continue;
        }
        if (0 > n) {
            goto none;
        }
        if (0 == n) {
            break;
        }
        f->len += (size_t) n;
        if (0 < f->max && f->max < f->len) {
            goto none;
        }
    }
    close(fd);
    return;

none:
    /* all of it or none of it */
    close(fd);
    free(f->data);
    f->data = NULL;
    f->len = 0;
}

static void user_file_read(void *arg)
{
    user_file_t *f = (user_file_t *) arg;

    f->read = true;
    pmix_user_gate_drop(f->gate);
}

void pmix_pmdl_base_fetch_user_file(uid_t uid, gid_t gid, const char *path, size_t max,
                                    struct pmix_user_gate_t *gate)
{
    user_file_t *f, **p;

    for (p = &user_files; NULL != (f = *p); p = &f->next) {
        if (uid != f->uid || 0 != strcmp(path, f->path)) {
            continue;
        }
        if (!f->read) {
            /* for an earlier job of the user's */
            pmix_user_worker_flush(uid, PMIX_USER_WORKER_FILES, gate);
            return;
        }
        if (f->looked) {
            return;
        }
        /* it could not be looked for then - try again */
        *p = f->next;
        release_user_file(f);
        break;
    }
    f = (user_file_t *) calloc(1, sizeof(user_file_t));
    if (NULL == f) {
        return;
    }
    atomic_init(&f->refs, 1);
    f->uid = uid;
    f->gid = gid;
    f->max = max;
    f->path = strdup(path);
    if (NULL == f->path ||
        PMIX_SUCCESS != pmix_server_user_groups(uid, gid, &f->gids, &f->ngids)) {
        release_user_file(f);
        return;
    }
    f->gate = gate;
    pmix_user_gate_hold(gate);
    atomic_fetch_add(&f->refs, 1);
    if (PMIX_SUCCESS != pmix_user_worker_submit(uid, PMIX_USER_WORKER_FILES, read_user_file,
                                                user_file_read, release_user_file, f)) {
        pmix_user_gate_drop(gate);
        release_user_file(f);
        release_user_file(f);
        return;
    }
    f->next = user_files;
    user_files = f;
}

pmix_status_t pmix_pmdl_base_take_user_file(uid_t uid, const char *path, char **data,
                                            size_t *len)
{
    user_file_t *f, **p;
    bool looked;

    *data = NULL;
    *len = 0;
    for (p = &user_files; NULL != (f = *p); p = &f->next) {
        if (uid != f->uid || 0 != strcmp(path, f->path)) {
            continue;
        }
        if (!f->read) {
            return PMIX_ERR_NOT_AVAILABLE;
        }
        *p = f->next;
        looked = f->looked;
        *data = f->data;
        *len = f->len;
        f->data = NULL;
        release_user_file(f);
        return looked ? PMIX_SUCCESS : PMIX_ERR_NOT_AVAILABLE;
    }
    return PMIX_ERR_NOT_FOUND;
}

void pmix_pmdl_base_drop_user_files(void)
{
    user_file_t *f;

    while (NULL != (f = user_files)) {
        user_files = f->next;
        release_user_file(f);
    }
}

void pmix_pmdl_base_prefetch(const pmix_info_t info[], size_t ninfo,
                             struct pmix_user_gate_t *gate)
{
    pmix_pmdl_base_active_module_t *active;

    if (!pmix_pmdl_globals.initialized) {
        return;
    }
    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->prefetch) {
            active->module->prefetch(info, ninfo, gate);
        }
    }
}

pmix_status_t pmix_pmdl_base_harvest_envars(char *nspace, const pmix_info_t info[], size_t ninfo,
                                            pmix_list_t *ilist)
{
    pmix_pmdl_base_active_module_t *active;
    pmix_status_t rc;
    pmix_namespace_t *nptr = NULL, *ns;
    /* Trailing '*': this is a prefix, not the name of a variable. An
     * include entry without one is an exact name (so "PATH" does not also
     * take "PATHFINDER"), and spelled bare this matched only a variable
     * literally called "PMIX_MCA_" - which is to say nothing at all, so
     * none of the local MCA params reached the child. */
    char *params[2] = {"PMIX_MCA_*", NULL};
    char **priors = NULL;
    pmix_kval_t *kv;
    pmix_mca_base_var_file_value_t *fv;

    if (!pmix_pmdl_globals.initialized) {
        return PMIX_ERR_INIT;
    }

    pmix_output_verbose(2, pmix_pmdl_base_framework.framework_output,
                        "pmdl:harvest envars called");

    /* protect against bozo inputs */
    if (NULL == ilist) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* start by adding in the vars found in the default param
     * files, if any - this will allow the model-specific
     * components to override those values, if necessary */
    PMIX_LIST_FOREACH(fv, &pmix_mca_base_var_file_values, pmix_mca_base_var_file_value_t) {
        rc = add_file_value(ilist, fv);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    PMIX_LIST_FOREACH(fv, &pmix_mca_base_var_override_values, pmix_mca_base_var_file_value_t) {
        rc = add_file_value(ilist, fv);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (NULL != nspace && 0 < strlen(nspace)) {
        /* find this nspace - note that it may not have
         * been registered yet */
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(ns->nspace, nspace)) {
                nptr = ns;
                break;
            }
        }
        if (NULL == nptr) {
            /* add it */
            nptr = PMIX_NEW(pmix_namespace_t);
            if (NULL == nptr) {
                return PMIX_ERR_NOMEM;
            }
            nptr->nspace = strdup(nspace);
            if (NULL == nptr->nspace) {
                PMIX_RELEASE(nptr);
                return PMIX_ERR_NOMEM;
            }
            pmix_list_append(&pmix_globals.nspaces, &nptr->super);
        }
    }

    /* process the request */
    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->harvest_envars) {
            rc = active->module->harvest_envars(nptr, info, ninfo, ilist, &priors);
            if (PMIX_SUCCESS != rc && PMIX_ERR_TAKE_NEXT_OPTION != rc) {
                /* true error */
                PMIx_Argv_free(priors);
                return rc;
            }
        }
    }
    PMIx_Argv_free(priors);

    /* add any local PMIx MCA params */
    rc = pmix_util_harvest_envars(params, NULL, ilist);
    if (PMIX_SUCCESS != rc) {
        /* the child would come up missing the very params this call
         * exists to forward, so say so rather than reporting success */
        return rc;
    }
    // mark that we are passing the PMIx envars
    PMIX_KVAL_NEW(kv, PMIX_SET_ENVAR);
    if (NULL == kv) {
        return PMIX_ERR_NOMEM;
    }
    if (NULL == kv->value) {
        PMIX_RELEASE(kv);
        return PMIX_ERR_NOMEM;
    }
    kv->value->type = PMIX_ENVAR;
    PMIX_ENVAR_LOAD(&kv->value->data.envar, "PMIX_PARAM_FILE_PASSED", "1", ':');
    pmix_list_append(ilist, &kv->super);

    return PMIX_SUCCESS;
}

/* The first segments of the MCA parameters PRRTE registers, as of the
 * PRRTE 5.0 development series.  This is not the same thing as PRRTE's
 * list of frameworks: grpcomm, rml and routed are no longer frameworks
 * but still name live parameters (rml_base_radix, grpcomm_base_verbose,
 * routed_radix), and oob and hwloc survive as the prefixes of synonyms
 * (oob_tcp_if_include, hwloc_default_binding_policy).  "reachable"
 * names nothing by itself - PRRTE rewrites it to its prtereachable
 * framework.  "if" is deliberately absent: PRRTE has no such framework,
 * and the generic name belongs to PMIx's pif (and Open MPI's if).
 *
 * PRRTE publishes its own list in PRTE_MCA_PREFIXES, which replaces this
 * one; this table is what a process without that variable falls back on. */
static char *prte_frameworks_static_5_0_0[] = {
    "errmgr",
    "ess",
    "filem",
    "grpcomm",
    "hwloc",
    "iof",
    "odls",
    "oob",
    "plm",
    "prtebacktrace",
    "prteinstalldirs",
    "prtereachable",
    "ras",
    "reachable",
    "rmaps",
    "rml",
    "routed",
    "schizo",
    "state",
    NULL,
};

static char **prte_frameworks = prte_frameworks_static_5_0_0;
static bool prte_frameworks_setup = false;

static void setup_prte_frameworks(void)
{
    if (prte_frameworks_setup) {
        return;
    }
    prte_frameworks_setup = true;

    char *env = getenv("PRTE_MCA_PREFIXES");
    if (NULL == env) {
        return;
    }

    // If we found the env variable, it will be a comma-delimited list
    // of values.  Split it into an argv-style array.
    char **tmp = PMIx_Argv_split(env, ',');
    if (NULL != tmp) {
        prte_frameworks = tmp;
    }
}

/* Does the first segment of "param" - everything ahead of the first '_' -
 * name "word" exactly?  strncmp alone answers yes for any segment that is
 * merely a *prefix* of the word, which is why the framework loops below
 * test the lengths first: without that, "pm_foo" reads as a pmix param and
 * "pr_foo" as a PRRTE one, and an Open MPI value gets forwarded to the
 * wrong library under the wrong prefix. */
static bool segment_is(const char *param, size_t len, const char *word)
{
    return (len == strlen(word) && 0 == strncmp(param, word, len));
}

/* length of the param name ahead of its first '_' */
static size_t segment_len(const char *param)
{
    const char *p = strchr(param, '_');

    return (NULL == p) ? strlen(param) : (size_t)(p - param);
}

bool pmix_pmdl_base_check_prte_param(char *param)
{
    size_t n, len;

    setup_prte_frameworks();

    len = segment_len(param);

    if (segment_is(param, len, "prte")) {
        return true;
    }
    for (n=0; NULL != prte_frameworks[n]; n++) {
        if (segment_is(param, len, prte_frameworks[n])) {
            return true;
        }
    }
    return false;
}


bool pmix_pmdl_base_check_pmix_param(char *param)
{
    size_t n, len;

    len = segment_len(param);

    if (segment_is(param, len, "pmix")) {
        return true;
    }
    for (n=0; NULL != pmix_framework_names[n]; n++) {
        if (segment_is(param, len, pmix_framework_names[n])) {
            return true;
        }
    }
    return false;
}

void pmix_pmdl_base_parse_file_envars(pmix_list_t *ilist)
{
    pmix_pmdl_base_active_module_t *active;

    /* process the request */
    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->parse_file_envars) {
            active->module->parse_file_envars(ilist);
        }
    }
}

pmix_status_t pmix_pmdl_base_setup_nspace(pmix_namespace_t *nptr, pmix_info_t *info)
{
    pmix_pmdl_base_active_module_t *active;
    pmix_status_t rc;

    if (!pmix_pmdl_globals.initialized) {
        return PMIX_ERR_INIT;
    }

    pmix_output_verbose(2, pmix_pmdl_base_framework.framework_output, "pmdl:setup_nspace called");

    /* process the request */
    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->setup_nspace) {
            rc = active->module->setup_nspace(nptr, info);
            if (PMIX_SUCCESS != rc && PMIX_ERR_TAKE_NEXT_OPTION != rc) {
                /* true error */
                return rc;
            }
        }
    }

    return PMIX_SUCCESS;
}

pmix_status_t pmix_pmdl_base_setup_nspace_kv(pmix_namespace_t *nptr, pmix_kval_t *kv)
{
    pmix_pmdl_base_active_module_t *active;
    pmix_status_t rc;

    if (!pmix_pmdl_globals.initialized) {
        return PMIX_ERR_INIT;
    }

    pmix_output_verbose(2, pmix_pmdl_base_framework.framework_output, "pmdl:setup_nspace called");

    /* process the request */
    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->setup_nspace_kv) {
            rc = active->module->setup_nspace_kv(nptr, kv);
            if (PMIX_SUCCESS != rc && PMIX_ERR_TAKE_NEXT_OPTION != rc) {
                /* true error */
                return rc;
            }
        }
    }

    return PMIX_SUCCESS;
}

pmix_status_t pmix_pmdl_base_register_nspace(pmix_namespace_t *nptr)
{
    pmix_pmdl_base_active_module_t *active;
    pmix_status_t rc;

    if (!pmix_pmdl_globals.initialized) {
        return PMIX_ERR_INIT;
    }

    pmix_output_verbose(2, pmix_pmdl_base_framework.framework_output,
                        "pmdl:register_nspace called");

    /* process the request */
    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->register_nspace) {
            rc = active->module->register_nspace(nptr);
            if (PMIX_SUCCESS != rc && PMIX_ERR_TAKE_NEXT_OPTION != rc) {
                /* true error */
                return rc;
            }
        }
    }

    return PMIX_SUCCESS;
}

/* can only be called by a server */
pmix_status_t pmix_pmdl_base_setup_client(pmix_namespace_t *nptr, pmix_rank_t rank, uint32_t appnum)
{
    pmix_pmdl_base_active_module_t *active;
    pmix_status_t rc;

    if (!pmix_pmdl_globals.initialized) {
        return PMIX_ERR_INIT;
    }

    pmix_output_verbose(2, pmix_pmdl_base_framework.framework_output, "pmdl: setup_client called");

    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->setup_client) {
            rc = active->module->setup_client(nptr, rank, appnum);
            if (PMIX_SUCCESS != rc && PMIX_ERR_TAKE_NEXT_OPTION != rc) {
                /* true error */
                return rc;
            }
        }
    }

    return PMIX_SUCCESS;
}

/* can only be called by a server */
pmix_status_t pmix_pmdl_base_setup_fork(const pmix_proc_t *proc, char ***env)
{
    pmix_pmdl_base_active_module_t *active;
    pmix_status_t rc;
    char **priors = NULL;

    if (!pmix_pmdl_globals.initialized) {
        return PMIX_ERR_INIT;
    }
    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->setup_fork) {
            rc = active->module->setup_fork(proc, env, &priors);
            if (PMIX_SUCCESS != rc && PMIX_ERR_TAKE_NEXT_OPTION != rc) {
                /* true error */
                PMIx_Argv_free(priors);
                return rc;
            }
        }
    }
    PMIx_Argv_free(priors);

    return PMIX_SUCCESS;
}

void pmix_pmdl_base_deregister_nspace(const char *ns)
{
    pmix_pmdl_base_active_module_t *active;
    pmix_namespace_t *nptr, *n2;

    if (!pmix_pmdl_globals.initialized) {
        return;
    }

    /* search for the namespace */
    nptr = NULL;
    PMIX_LIST_FOREACH (n2, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strncmp(ns, n2->nspace, PMIX_MAX_NSLEN)) {
            nptr = n2;
            break;
        }
    }
    if (NULL == nptr) {
        return;
    }

    PMIX_LIST_FOREACH (active, &pmix_pmdl_globals.actives, pmix_pmdl_base_active_module_t) {
        if (NULL != active->module->deregister_nspace) {
            active->module->deregister_nspace(nptr);
        }
    }
}
