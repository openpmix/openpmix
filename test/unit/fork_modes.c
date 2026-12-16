/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * What a server tells the processes it starts about its security
 * mechanisms and datastores.
 *
 * PMIx_server_setup_fork lists them in PMIX_SECURITY_MODE and
 * PMIX_GDS_MODULE, which every release reads - and some earlier releases
 * make each list into an MCA include list, then fail their init over a
 * component they were built without (v3.2.0 - v3.2.3), or print an error
 * for it in every process (v4.2.2 - v5.0). A v7 server's
 * lists hold components no earlier release has (shmem3) or may not have
 * been built with (munge). So those two variables carry only what any
 * client can take, and PMIX_SECURITY_MODE70 and PMIX_GDS_MODULE70 carry the
 * whole lists for a client of this release or later. This holds:
 *
 *   - the legacy lists: native alone when the server accepts it, else
 *     everything; the datastores an earlier release has, in order, else
 *     everything. Driven with lists naming munge and shmem3, so it bites
 *     on a build that has neither;
 *   - setup_fork sets all four variables, the full lists in the new ones
 *     and the legacy lists in the old;
 *   - a client of this release, started with that environment, picks its
 *     server's datastore and its security mechanism from the full lists -
 *     on a build with shmem3, that is shmem3, not the hash the legacy
 *     variable names;
 *   - a client given only the old variables, as a server of an earlier
 *     release sets them, still reads them.
 *
 * The clients are this program re-executed with the environment
 * setup_fork produced.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/psec/base/base.h"
#include "src/util/pmix_environ.h"

#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define FM_NSPACE "fork.modes"
/* the client of the old variables: a job of its own, since every client
 * of a job uses the same datastore and this one is given another list */
#define FM_NSPACE_OLD "fork.modes.old"

static int npass = 0, nfail = 0;

static void report(const char *what, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        ++npass;
    } else {
        ++nfail;
    }
}

static bool same(const char *a, const char *b)
{
    return NULL != a && NULL != b && 0 == strcmp(a, b);
}

/* whether the comma-delimited list holds the name */
static bool listed(const char *list, const char *name)
{
    char **items;
    bool found = false;
    int n;

    if (NULL == list || NULL == name) {
        return false;
    }
    items = PMIx_Argv_split(list, ',');
    for (n = 0; NULL != items && NULL != items[n]; n++) {
        if (0 == strcmp(items[n], name)) {
            found = true;
            break;
        }
    }
    PMIx_Argv_free(items);
    return found;
}

static bool legacy_psec(const char *in, const char *want)
{
    char *out = pmix_psec_base_legacy_modules(in);
    bool ok = (NULL == want) ? (NULL == out) : same(out, want);

    free(out);
    return ok;
}

static bool legacy_gds(const char *in, const char *want)
{
    char *out = pmix_gds_base_legacy_modules(in);
    bool ok = (NULL == want) ? (NULL == out) : same(out, want);

    free(out);
    return ok;
}

static void test_lists(void)
{
    report("security: native alone when the server accepts it",
           legacy_psec("munge,native", "native") && legacy_psec("native,munge", "native") &&
           legacy_psec("native", "native"));
    report("security: the whole list when native is not in it",
           legacy_psec("munge", "munge"));
    report("security: no list, no answer", legacy_psec(NULL, NULL));

    report("datastores: shmem3 is left out", legacy_gds("shmem3,hash", "hash"));
    report("datastores: those an earlier release has stay, in order",
           legacy_gds("ds21,shmem3,ds12,hash", "ds21,ds12,hash"));
    report("datastores: the whole list when it holds none of them",
           legacy_gds("shmem3", "shmem3"));
    report("datastores: no list, no answer", legacy_gds(NULL, NULL));
}

/* ---- the client ---- */

static int child_main(void)
{
    pmix_proc_t me;
    pmix_status_t rc;

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "init=%s\n", PMIx_Error_string(rc));
        fflush(stdout);
        return 1;
    }
    fprintf(stdout, "gds=%s psec=%s\n",
            pmix_client_globals.myserver->nptr->compat.gds->name,
            pmix_globals.mypeer->nptr->compat.psec->name);
    fflush(stdout);
    PMIx_Finalize(NULL, 0);
    return 0;
}

/* start this program as a client with the given environment, and return
 * the line it printed */
static char *run_client(const char *self, char **env)
{
    char *argv[] = {(char *) self, "--client", NULL};
    posix_spawn_file_actions_t fa;
    char buf[512];
    ssize_t got;
    size_t len = 0;
    int out[2], status;
    pid_t pid;

    if (0 != pipe(out)) {
        return NULL;
    }
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, out[0]);
    posix_spawn_file_actions_addclose(&fa, out[1]);
    if (0 != posix_spawn(&pid, self, &fa, NULL, argv, env)) {
        posix_spawn_file_actions_destroy(&fa);
        close(out[0]);
        close(out[1]);
        return NULL;
    }
    posix_spawn_file_actions_destroy(&fa);
    close(out[1]);
    while (len < sizeof(buf) - 1 &&
           0 < (got = read(out[0], buf + len, sizeof(buf) - 1 - len))) {
        len += (size_t) got;
    }
    close(out[0]);
    waitpid(pid, &status, 0);
    buf[len] = '\0';
    if (0 < len && '\n' == buf[len - 1]) {
        buf[len - 1] = '\0';
    }
    return strdup(buf);
}

/* the environment setup_fork gives a rank, on top of ours */
static char **fork_env(const char *nspace, pmix_rank_t rank)
{
    pmix_proc_t proc;
    char **env = PMIx_Argv_copy(environ);

    PMIX_LOAD_PROCID(&proc, nspace, rank);
    if (PMIX_SUCCESS != PMIx_server_setup_fork(&proc, &env)) {
        PMIx_Argv_free(env);
        return NULL;
    }
    return env;
}

static pmix_server_module_t mymodule = {0};

static void test_fork(const char *self)
{
    char **env;
    char *psec_full, *gds_full, *psec_old, *gds_old, *line, *first, want[256];
    const char *v;

    psec_full = pmix_psec_base_get_available_modules();
    gds_full = pmix_gds_base_get_available_modules();
    psec_old = pmix_psec_base_legacy_modules(psec_full);
    gds_old = pmix_gds_base_legacy_modules(gds_full);
    fprintf(stdout, "  (this server: security %s, datastores %s)\n", psec_full, gds_full);

    env = fork_env(FM_NSPACE, 0);
    if (NULL == env) {
        report("setup_fork answers", false);
        goto done;
    }
    report("PMIX_SECURITY_MODE70 carries every mechanism",
           same(pmix_getenv(PMIX_PSEC_MODE_ENV, env), psec_full));
    report("PMIX_SECURITY_MODE carries the legacy list",
           same(pmix_getenv(PMIX_PSEC_LEGACY_MODE_ENV, env), psec_old));
    report("PMIX_GDS_MODULE70 carries every datastore",
           same(pmix_getenv(PMIX_GDS_MODULE_ENV, env), gds_full));
    v = pmix_getenv(PMIX_GDS_LEGACY_MODULE_ENV, env);
    report("PMIX_GDS_MODULE carries the legacy list, without shmem3",
           same(v, gds_old) && !listed(v, "shmem3"));

    /* a client of this release takes the full lists: its server's
     * datastore is the first the server offers - shmem3 where it is
     * built - and its mechanism one the server accepts */
    first = strdup(gds_full);
    if (NULL != strchr(first, ',')) {
        *strchr(first, ',') = '\0';
    }
    line = run_client(self, env);
    PMIx_Argv_free(env);
    fprintf(stdout, "  (client of the new variables: %s)\n", NULL == line ? "(none)" : line);
    snprintf(want, sizeof(want), "gds=%s psec=", first);
    report("a client of this release uses the first datastore of the full list",
           NULL != line && 0 == strncmp(line, want, strlen(want)) &&
           listed(psec_full, line + strlen(want)));
    free(line);

    /* given only the old variables, as a server of an earlier release
     * sets them, it reads those */
    env = fork_env(FM_NSPACE_OLD, 0);
    if (NULL == env) {
        report("setup_fork answers for the second job", false);
        free(first);
        goto done;
    }
    pmix_unsetenv(PMIX_PSEC_MODE_ENV, &env);
    pmix_unsetenv(PMIX_GDS_MODULE_ENV, &env);
    line = run_client(self, env);
    PMIx_Argv_free(env);
    fprintf(stdout, "  (client of the old variables: %s)\n", NULL == line ? "(none)" : line);
    first = strcpy(first, gds_old);
    if (NULL != strchr(first, ',')) {
        *strchr(first, ',') = '\0';
    }
    snprintf(want, sizeof(want), "gds=%s psec=", first);
    report("a client given only the old variables reads them",
           NULL != line && 0 == strncmp(line, want, strlen(want)) &&
           listed(psec_old, line + strlen(want)));
    free(line);
    free(first);

done:
    free(psec_full);
    free(gds_full);
    free(psec_old);
    free(gds_old);
}

int main(int argc, char **argv)
{
    pmix_info_t jinfo[2];
    pmix_proc_t proc;
    pmix_nspace_t ns;
    uint32_t two = 2;
    pmix_rank_t r;
    pmix_status_t rc;

    if (1 < argc && 0 == strcmp(argv[1], "--client")) {
        return child_main();
    }

    fprintf(stdout, "what setup_fork tells a process about security and datastores\n");
    test_lists();

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_LOAD_NSPACE(ns, FM_NSPACE);
    PMIX_INFO_LOAD(&jinfo[0], PMIX_JOB_SIZE, &two, PMIX_UINT32);
    PMIX_INFO_LOAD(&jinfo[1], PMIX_LOCAL_SIZE, &two, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, 2, jinfo, 2, NULL, NULL);
    for (r = 0; r < 2 && (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc); r++) {
        PMIX_LOAD_PROCID(&proc, FM_NSPACE, r);
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        PMIX_LOAD_NSPACE(ns, FM_NSPACE_OLD);
        rc = PMIx_server_register_nspace(ns, 2, jinfo, 2, NULL, NULL);
    }
    for (r = 0; r < 2 && (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc); r++) {
        PMIX_LOAD_PROCID(&proc, FM_NSPACE_OLD, r);
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    PMIX_INFO_DESTRUCT(&jinfo[0]);
    PMIX_INFO_DESTRUCT(&jinfo[1]);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(stderr, "registration failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }

    test_fork(argv[0]);

    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIX_LOAD_NSPACE(ns, FM_NSPACE);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIx_server_finalize();

    fprintf(stdout, "%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? EXIT_SUCCESS : EXIT_FAILURE;
}
