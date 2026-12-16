/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Session-, node- and app-realm values registered inside a
 * PMIX_JOB_INFO_ARRAY.
 *
 * PMIX_UNIV_SIZE belongs to the session, and a get for it is answered
 * from the session (pmix_gds_base_request_realm()). A host may hand it
 * to PMIx_server_register_nspace at the top level of the info array or
 * among the job's values in a PMIX_JOB_INFO_ARRAY - test/simple/simptest
 * does the latter, with no PMIX_SESSION_ID. Given at the top level,
 * gds/hash filed it in the job's session; given in the job array, it
 * filed it in the job's own table, where nothing that asks for a
 * session-realm key looks. So:
 *
 *   - the server's own PMIx_Get of it answered PMIX_ERR_NOT_FOUND;
 *   - gds/shmem3 builds a job's session segment from the session values
 *     gds/hash holds, so the value went into the job segment instead and
 *     a client reading through shmem3 missed it too - and then asked the
 *     server, which missed as above. This is the PMIX_ERR_NOT_FOUND
 *     examples/client.c reports when run under simptest.
 *
 * A node-realm key (PMIX_NODE_SIZE) and an app-realm key (PMIX_WDIR) in
 * the same array went the same way, for the same reason.
 *
 * A gds/hash client did find it: the server sends it a job's data as
 * bare keys, and the client files those by realm itself. That is why the
 * client half below runs twice - once with whatever module the server
 * offers (shmem3 where it is built) and once restricted to hash - so
 * both are pinned and the test says which module each run used. Every
 * client of a job uses the same datastore, so the two runs are of two
 * jobs registered alike: sja-nested and sja-nested-hash.
 *
 * Three jobs, each answering a different question:
 *   sja-nested  UNIV_SIZE, PMIX_RM_NAME, PMIX_NODE_SIZE and PMIX_WDIR in
 *               the job array, no session id - the simptest shape
 *   sja-top     UNIV_SIZE at the top level, no session id - the shape
 *               that always worked, kept as the control
 *   sja-named   PMIX_SESSION_ID at the top level, UNIV_SIZE in the job
 *               array - the value has to reach the named session
 *
 * An update (PMIX_NSPACE_UPDATE) carrying session values in a job array
 * is read the same way, which the last cases check.
 *
 * The server half asks with the server's own datastore, which is always
 * gds/hash. The client half asks with PMIX_OPTIONAL so that what is
 * tested is the client's own datastore: without it, a miss goes to this
 * process, whose stub host module cannot answer.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/gds/gds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define SJA_NESTED  "sja-nested"
#define SJA_NESTED_HASH "sja-nested-hash"
#define SJA_TOP     "sja-top"
#define SJA_NAMED   "sja-named"
#define SJA_SESSION 4711

#define SJA_UNIV_NESTED 7
#define SJA_UNIV_TOP    9
#define SJA_UNIV_NAMED  11
#define SJA_RM_NAME     "sja-rm"
/* a node- and an app-realm value in the same job array */
#define SJA_NODE_SIZE   5
#define SJA_WDIR        "/sja/wdir"

static int npass = 0, nfail = 0;

static void report(const char *what, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        npass++;
    } else {
        nfail++;
    }
}

static pmix_server_module_t mymodule = {0};

static volatile int nregdone = 0;
static void regcbfunc(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
    ++nregdone;
}

/* Ask for a session-realm key at the job's wildcard rank and check the
 * value: a uint32 equal to *num, or a string equal to str. */
static bool get_value(const char *nspace, const char *key, bool optional,
                      const uint32_t *num, const char *str, char *why, size_t len)
{
    pmix_proc_t wild;
    pmix_info_t opt;
    pmix_value_t *val = NULL;
    pmix_status_t rc;
    bool ok;

    PMIX_LOAD_PROCID(&wild, nspace, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&opt, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    rc = PMIx_Get(&wild, key, optional ? &opt : NULL, optional ? 1 : 0, &val);
    PMIX_INFO_DESTRUCT(&opt);
    if (PMIX_SUCCESS != rc || NULL == val) {
        snprintf(why, len, "%s", PMIx_Error_string(rc));
        ok = false;
    } else if (NULL != num) {
        ok = (PMIX_UINT32 == val->type && *num == val->data.uint32);
        snprintf(why, len, "type %d value %u", (int) val->type,
                 (PMIX_UINT32 == val->type) ? (unsigned) val->data.uint32 : 0);
    } else {
        ok = (PMIX_STRING == val->type && NULL != val->data.string &&
              0 == strcmp(str, val->data.string));
        snprintf(why, len, "type %d value %s", (int) val->type,
                 (PMIX_STRING == val->type && NULL != val->data.string)
                     ? val->data.string : "-");
    }
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }
    return ok;
}

static void check(const char *what, const char *nspace, const char *key, bool optional,
                  const uint32_t *num, const char *str)
{
    char why[128], label[256];
    bool ok;

    ok = get_value(nspace, key, optional, num, str, why, sizeof(why));
    snprintf(label, sizeof(label), "%s (%s)", what, why);
    report(label, ok);
}

/* ------------------------------------------------------------------ */
/* the client half                                                    */
/* ------------------------------------------------------------------ */

static int run_client(void)
{
    pmix_proc_t me;
    pmix_status_t rc;
    const uint32_t univ = SJA_UNIV_NESTED, nodesize = SJA_NODE_SIZE;
    char label[160];
    const char *mod;

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "client PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    mod = PMIX_GDS_PEER_MODULE(pmix_client_globals.myserver)->name;
    fprintf(stdout, "  client rank %u reads through gds/%s\n", (unsigned) me.rank, mod);

    snprintf(label, sizeof(label), "client (gds/%s): job-array PMIX_UNIV_SIZE", mod);
    check(label, me.nspace, PMIX_UNIV_SIZE, true, &univ, NULL);
    snprintf(label, sizeof(label), "client (gds/%s): job-array PMIX_RM_NAME", mod);
    check(label, me.nspace, PMIX_RM_NAME, true, NULL, SJA_RM_NAME);
    snprintf(label, sizeof(label), "client (gds/%s): job-array PMIX_NODE_SIZE", mod);
    check(label, me.nspace, PMIX_NODE_SIZE, true, &nodesize, NULL);
    snprintf(label, sizeof(label), "client (gds/%s): job-array PMIX_WDIR", mod);
    check(label, me.nspace, PMIX_WDIR, true, NULL, SJA_WDIR);

    rc = PMIx_Finalize(NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "client PMIx_Finalize failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    return (0 == nfail) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* the server half                                                    */
/* ------------------------------------------------------------------ */

/* Register a two-process job on this node. The job array carries the
 * job size and, when nested, the session, node and app values; otherwise
 * the session values go at the top level. sid names a session at the top
 * level, or none when UINT32_MAX. */
static pmix_status_t register_job(const char *nspace, bool nested, uint32_t univ,
                                  uint32_t sid)
{
    pmix_info_t *info, *ja;
    pmix_data_array_t *da;
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = 2, nodesize = SJA_NODE_SIZE;
    size_t ninfo, nja, n = 0, m = 0;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0,1", &ppnregex);

    nja = nested ? 5 : 1;
    ninfo = 3 + (nested ? 0 : 2) + ((UINT32_MAX == sid) ? 0 : 1);

    PMIX_DATA_ARRAY_CREATE(da, nja, PMIX_INFO);
    ja = (pmix_info_t *) da->array;
    PMIX_INFO_LOAD(&ja[m++], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    if (nested) {
        PMIX_INFO_LOAD(&ja[m++], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
        PMIX_INFO_LOAD(&ja[m++], PMIX_RM_NAME, SJA_RM_NAME, PMIX_STRING);
        PMIX_INFO_LOAD(&ja[m++], PMIX_NODE_SIZE, &nodesize, PMIX_UINT32);
        PMIX_INFO_LOAD(&ja[m++], PMIX_WDIR, SJA_WDIR, PMIX_STRING);
    }

    PMIX_INFO_CREATE(info, ninfo);
    if (UINT32_MAX != sid) {
        PMIX_INFO_LOAD(&info[n++], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    }
    PMIX_INFO_LOAD(&info[n++], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[n++], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    if (!nested) {
        PMIX_INFO_LOAD(&info[n++], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
        PMIX_INFO_LOAD(&info[n++], PMIX_RM_NAME, SJA_RM_NAME, PMIX_STRING);
    }
    PMIX_LOAD_KEY(info[n].key, PMIX_JOB_INFO_ARRAY);
    info[n].value.type = PMIX_DATA_ARRAY;
    info[n].value.data.darray = da;
    ++n;

    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, 2, info, n, NULL, NULL);
    PMIX_INFO_FREE(info, ninfo);
    free(noderegex);
    free(ppnregex);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

static pmix_status_t register_clients(void)
{
    pmix_proc_t p;
    pmix_status_t rc;
    pmix_rank_t r;
    int want = 0, n;

    for (r = 0; r < 2; r++) {
        /* rank 0 of each of the two nested jobs */
        PMIX_LOAD_PROCID(&p, (0 == r) ? SJA_NESTED : SJA_NESTED_HASH, 0);
        rc = PMIx_server_register_client(&p, geteuid(), getegid(), NULL, regcbfunc, NULL);
        if (PMIX_SUCCESS == rc) {
            ++want;
        } else if (PMIX_OPERATION_SUCCEEDED != rc) {
            return rc;
        }
    }
    /* do not fork a client before it is registered */
    for (n = 0; n < 400 && nregdone < want; n++) {
        usleep(50000);
    }
    return PMIX_SUCCESS;
}

/* Fork and exec ourselves as rank "rank" of nested job "nspace", with
 * PMIX_MCA_gds set to "gds" in its environment when given. exec rather
 * than run in the fork: this process has an initialized PMIx server in
 * it. The child's environment starts as a copy of ours so that it keeps
 * the library search path libtool's wrapper set. */
static void run_child(const char *argv0, const char *nspace, pmix_rank_t rank,
                      const char *gds)
{
    pmix_proc_t p;
    char **env;
    char *cargv[3];
    pmix_status_t rc;
    pid_t child;
    int status = 0;
    char label[128];

    snprintf(label, sizeof(label), "client %s:%u (%s) completes its checks", nspace,
             (unsigned) rank, (NULL == gds) ? "module the server offers" : gds);
    PMIX_LOAD_PROCID(&p, nspace, rank);
    env = PMIx_Argv_copy(environ);
    if (NULL != gds) {
        PMIx_Setenv("PMIX_MCA_gds", gds, true, &env);
    }
    rc = PMIx_server_setup_fork(&p, &env);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_setup_fork failed: %s\n", PMIx_Error_string(rc));
        report(label, false);
        PMIx_Argv_free(env);
        return;
    }
    child = fork();
    if (0 > child) {
        fprintf(stderr, "fork() failed\n");
        report(label, false);
    } else if (0 == child) {
        cargv[0] = (char *) argv0;
        cargv[1] = (char *) "client";
        cargv[2] = NULL;
        execve(argv0, cargv, env);
        fprintf(stderr, "exec of %s failed\n", argv0);
        _exit(127);
    } else {
        waitpid(child, &status, 0);
        if (WIFEXITED(status)) {
            status = WEXITSTATUS(status);
        } else {
            fprintf(stderr, "the client died on a signal\n");
            status = 1;
        }
        /* the client prints its own PASS/FAIL lines; count the run */
        report(label, 0 == status);
    }
    PMIx_Argv_free(env);
}

/* Update a job with PMIX_NSPACE_UPDATE and a job array carrying
 * PMIX_UNIV_SIZE = univ, restating the job's other values as they were
 * registered when restate is set. The local count is left alone. */
static pmix_status_t update_job(const char *nspace, uint32_t univ, bool restate)
{
    pmix_info_t info[2], *ja;
    pmix_data_array_t *da;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t nprocs = 2;
    size_t nja = restate ? 3 : 1, m = 0;

    PMIX_DATA_ARRAY_CREATE(da, nja, PMIX_INFO);
    ja = (pmix_info_t *) da->array;
    if (restate) {
        PMIX_INFO_LOAD(&ja[m++], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
        PMIX_INFO_LOAD(&ja[m++], PMIX_RM_NAME, SJA_RM_NAME, PMIX_STRING);
    }
    PMIX_INFO_LOAD(&ja[m++], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[0], PMIX_NSPACE_UPDATE, NULL, PMIX_BOOL);
    PMIX_INFO_CONSTRUCT(&info[1]);
    PMIX_LOAD_KEY(info[1].key, PMIX_JOB_INFO_ARRAY);
    info[1].value.type = PMIX_DATA_ARRAY;
    info[1].value.data.darray = da;

    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, -1, info, 2, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    const uint32_t nested = SJA_UNIV_NESTED, top = SJA_UNIV_TOP, named = SJA_UNIV_NAMED;
    const uint32_t grown = SJA_UNIV_NAMED + 2, nodesize = SJA_NODE_SIZE;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (1 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client();
    }

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    rc = register_job(SJA_NESTED, true, SJA_UNIV_NESTED, UINT32_MAX);
    report("a job with session values in its job array registers", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        rc = register_job(SJA_NESTED_HASH, true, SJA_UNIV_NESTED, UINT32_MAX);
        report("...and a second like it, for a client on gds/hash", PMIX_SUCCESS == rc);
    }
    if (PMIX_SUCCESS == rc) {
        rc = register_job(SJA_TOP, false, SJA_UNIV_TOP, UINT32_MAX);
        report("a job with session values at the top level registers", PMIX_SUCCESS == rc);
    }
    if (PMIX_SUCCESS == rc) {
        rc = register_job(SJA_NAMED, true, SJA_UNIV_NAMED, SJA_SESSION);
        report("a job in a named session, its session values in its job array, registers",
               PMIX_SUCCESS == rc);
    }
    if (PMIX_SUCCESS != rc) {
        goto done;
    }

    fprintf(stdout, "server:\n");
    check("job-array PMIX_UNIV_SIZE, no session", SJA_NESTED, PMIX_UNIV_SIZE, false, &nested,
          NULL);
    check("job-array PMIX_RM_NAME, no session", SJA_NESTED, PMIX_RM_NAME, false, NULL,
          SJA_RM_NAME);
    check("job-array PMIX_NODE_SIZE", SJA_NESTED, PMIX_NODE_SIZE, false, &nodesize, NULL);
    check("job-array PMIX_WDIR", SJA_NESTED, PMIX_WDIR, false, NULL, SJA_WDIR);
    check("top-level PMIX_UNIV_SIZE, no session", SJA_TOP, PMIX_UNIV_SIZE, false, &top, NULL);
    check("job-array PMIX_UNIV_SIZE, named session", SJA_NAMED, PMIX_UNIV_SIZE, false, &named,
          NULL);
    /* each job of no session holds its own: the nested job's value did
     * not land somewhere the top-level job also reads */
    check("...and the two jobs of no session keep their own", SJA_NESTED, PMIX_UNIV_SIZE,
          false, &nested, NULL);

    fprintf(stdout, "client:\n");
    rc = register_clients();
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "register_client failed: %s\n", PMIx_Error_string(rc));
        report("clients register", false);
        goto done;
    }
    run_child(argv[0], SJA_NESTED, 0, NULL);
    run_child(argv[0], SJA_NESTED_HASH, 0, "hash");

    /* An update in the same shape - session values in a job array - is
     * read as the registration was: as the session's, so it revises the
     * session a job named, is refused for a job that named none (its
     * session values are its own, and an update cannot revise them), and
     * restated unchanged costs nothing. See PMIx_server_register_nspace(3),
     * "Session data". */
    fprintf(stdout, "update:\n");
    rc = update_job(SJA_NAMED, grown, false);
    report("an update's job-array PMIX_UNIV_SIZE for a job in a named session is accepted",
           PMIX_SUCCESS == rc);
    check("...and revises its session", SJA_NAMED, PMIX_UNIV_SIZE, false, &grown, NULL);
    rc = update_job(SJA_NESTED, SJA_UNIV_NESTED, true);
    report("a job of no session restating its job array unchanged is accepted",
           PMIX_SUCCESS == rc);
    rc = update_job(SJA_NESTED, SJA_UNIV_NESTED + 1, false);
    report("a job of no session changing a job-array session value is refused",
           PMIX_ERR_BAD_PARAM == rc);
    check("...and keeps its value", SJA_NESTED, PMIX_UNIV_SIZE, false, &nested, NULL);

done:
    PMIx_server_finalize();
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
