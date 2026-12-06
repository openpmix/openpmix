/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * A client knows its own node id and app number whichever gds module
 * holds its job data.
 *
 * The client's get path answers "this node" and "this app" from
 * pmix_globals.nodeid and pmix_globals.appnum: a node-realm key asked of
 * the wildcard rank or of a NULL proc, and an app-realm key asked of the
 * client itself. gds/hash set both while unpacking the job data; gds/shmem3
 * keeps the data in a segment it never unpacks, so a shmem3 client never
 * learned either one. PMIx_Get of PMIX_NODEID for the wildcard rank or a
 * NULL proc then failed with PMIX_ERR_NOT_FOUND, and an app-realm get by a
 * process of app 1 was answered from app 0.
 *
 * The job has two apps of one process each, on one node whose id is not
 * zero. The client is rank 1, so it is in app 1, and every answer it
 * needs differs from what an unset global would give. The whole thing
 * runs twice, once with each module offered to the client; a build or
 * host without shmem3 says SKIP for that pass rather than passing it.
 *
 * The same client then names its node by one of its two identities and
 * asks for the other: its id by its name, its name by its id. A gds
 * module keeps both as fields of the node's record, not on the node's
 * info list, which is all a keyed node-realm lookup searched - and the
 * client answered either key only from the qualifier, never looking it
 * up - so both came back PMIX_ERR_NOT_FOUND.
 *
 * Every get carries PMIX_OPTIONAL, so the answer must come from the
 * client's own datastore: the server here has no host module to ask.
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

#define COL_NSPACE "col-job"
#define COL_NODEID 7
#define COL_SKIP   77

static pmix_server_module_t mymodule = {0};

/* ------------------------------------------------------------------ */
/* the client                                                          */
/* ------------------------------------------------------------------ */

static int check(const char *name, const pmix_proc_t *proc, const char *key,
                 uint32_t expect)
{
    pmix_value_t *val = NULL;
    pmix_info_t optional;
    pmix_status_t rc;
    uint32_t got = UINT32_MAX;
    bool ok;

    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    rc = PMIx_Get(proc, key, &optional, 1, &val);
    PMIX_INFO_DESTRUCT(&optional);
    if (PMIX_SUCCESS == rc && NULL != val) {
        if (PMIX_SUCCESS != PMIx_Value_get_number(val, &got, PMIX_UINT32)) {
            got = UINT32_MAX;
        }
    }
    ok = (PMIX_SUCCESS == rc && expect == got);
    fprintf(stdout, "  %s: %s (rc=%s value=%d, expected %u)\n", ok ? "PASS" : "FAIL", name,
            PMIx_Error_string(rc), (UINT32_MAX == got) ? -1 : (int) got, expect);
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }
    return ok ? 0 : 1;
}

/* ask for the node's "key", naming the node by "qkey" = "qval" */
static int check_node(const char *name, const char *key, const char *qkey,
                      const void *qval, pmix_data_type_t qtype,
                      const void *expect, pmix_data_type_t etype)
{
    pmix_proc_t wild;
    pmix_value_t *val = NULL;
    pmix_info_t info[3];
    pmix_status_t rc;
    char *got = NULL;
    bool ok = false;
    size_t n;

    PMIX_LOAD_PROCID(&wild, COL_NSPACE, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_INFO, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], qkey, qval, qtype);
    PMIX_INFO_LOAD(&info[2], PMIX_OPTIONAL, NULL, PMIX_BOOL);
    rc = PMIx_Get(&wild, key, info, 3, &val);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS == rc && NULL != val && etype == val->type) {
        if (PMIX_STRING == etype) {
            ok = (NULL != val->data.string && 0 == strcmp(val->data.string, (const char *) expect));
        } else {
            ok = (*(const uint32_t *) expect == val->data.uint32);
        }
    }
    if (NULL != val) {
        got = PMIx_Value_string(val);
    }
    fprintf(stdout, "  %s: %s (rc=%s value=%s)\n", ok ? "PASS" : "FAIL", name,
            PMIx_Error_string(rc), (NULL == got) ? "none" : got);
    free(got);
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }
    return ok ? 0 : 1;
}

static int run_client(const char *want)
{
    pmix_proc_t me, wild;
    pmix_status_t rc;
    const char *have;
    int bad = 0;

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "client PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* the module offered may have been declined, e.g. a shmem3 segment
     * that cannot be attached at its address here - then this pass would
     * only repeat the other one */
    have = PMIX_GDS_PEER_MODULE(pmix_client_globals.myserver)->name;
    if (0 != strcmp(have, want)) {
        fprintf(stdout, "  SKIP: the client was given gds/%s, not gds/%s\n", have, want);
        PMIx_Finalize(NULL, 0);
        return COL_SKIP;
    }
    PMIX_LOAD_PROCID(&wild, me.nspace, PMIX_RANK_WILDCARD);

    bad += check("own node id by wildcard rank", &wild, PMIX_NODEID, COL_NODEID);
    bad += check("own node id with a NULL proc", NULL, PMIX_NODEID, COL_NODEID);
    bad += check("own node id by own rank", &me, PMIX_NODEID, COL_NODEID);
    bad += check("own app number by own rank", &me, PMIX_APPNUM, 1);
    bad += check("own app number by wildcard rank", &wild, PMIX_APPNUM, 1);
    bad += check("own app number with a NULL proc", NULL, PMIX_APPNUM, 1);
    bad += check("own app's leader with a NULL proc", NULL, PMIX_APPLDR, 1);
    bad += check("own app's leader by own rank", &me, PMIX_APPLDR, 1);
    bad += check("own app's size by own rank", &me, PMIX_APP_SIZE, 1);
    {
        uint32_t nid = COL_NODEID;
        bad += check_node("node id by the node's name", PMIX_NODEID, PMIX_HOSTNAME,
                          pmix_globals.hostname, PMIX_STRING, &nid, PMIX_UINT32);
        bad += check_node("node name by the node's id", PMIX_HOSTNAME, PMIX_NODEID,
                          &nid, PMIX_UINT32, pmix_globals.hostname, PMIX_STRING);
    }

    rc = PMIx_Finalize(NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "client PMIx_Finalize failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    return (0 == bad) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* the server                                                          */
/* ------------------------------------------------------------------ */

static volatile bool regdone = false;

static void regcbfunc(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
    regdone = true;
}

/* an info array value, built from a list of n entries */
static void load_array(pmix_info_t *dst, const char *key, pmix_info_t *src, size_t n)
{
    pmix_data_array_t da;

    da.type = PMIX_INFO;
    da.size = n;
    da.array = src;
    PMIX_INFO_LOAD(dst, key, &da, PMIX_DATA_ARRAY);
}

static pmix_status_t register_job(void)
{
    pmix_info_t info[9], sub[4];
    pmix_nspace_t ns;
    pmix_proc_t p1;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t u, jsize = 2, napps = 2, nodeid = COL_NODEID, one = 1;
    pmix_rank_t r;
    size_t n, ninfo = 0;
    int i;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0,1", &ppnregex);
    PMIX_INFO_LOAD(&info[ninfo++], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[ninfo++], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    free(noderegex);
    free(ppnregex);
    PMIX_INFO_LOAD(&info[ninfo++], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[ninfo++], PMIX_JOB_NUM_APPS, &napps, PMIX_UINT32);

    /* the node, which is not node 0 */
    PMIX_INFO_LOAD(&sub[0], PMIX_HOSTNAME, pmix_globals.hostname, PMIX_STRING);
    PMIX_INFO_LOAD(&sub[1], PMIX_NODEID, &nodeid, PMIX_UINT32);
    load_array(&info[ninfo++], PMIX_NODE_INFO_ARRAY, sub, 2);
    PMIX_INFO_DESTRUCT(&sub[0]);
    PMIX_INFO_DESTRUCT(&sub[1]);

    /* app u holds rank u alone */
    for (u = 0; u < napps; u++) {
        r = u;
        PMIX_INFO_LOAD(&sub[0], PMIX_APPNUM, &u, PMIX_UINT32);
        PMIX_INFO_LOAD(&sub[1], PMIX_APPLDR, &r, PMIX_PROC_RANK);
        PMIX_INFO_LOAD(&sub[2], PMIX_APP_SIZE, &one, PMIX_UINT32);
        load_array(&info[ninfo++], PMIX_APP_INFO_ARRAY, sub, 3);
        for (n = 0; n < 3; n++) {
            PMIX_INFO_DESTRUCT(&sub[n]);
        }
    }

    /* each rank, on that node, in its own app */
    for (u = 0; u < jsize; u++) {
        r = u;
        PMIX_INFO_LOAD(&sub[0], PMIX_RANK, &r, PMIX_PROC_RANK);
        PMIX_INFO_LOAD(&sub[1], PMIX_NODEID, &nodeid, PMIX_UINT32);
        PMIX_INFO_LOAD(&sub[2], PMIX_APPNUM, &u, PMIX_UINT32);
        PMIX_INFO_LOAD(&sub[3], PMIX_HOSTNAME, pmix_globals.hostname, PMIX_STRING);
        load_array(&info[ninfo++], PMIX_PROC_INFO_ARRAY, sub, 4);
        for (n = 0; n < 4; n++) {
            PMIX_INFO_DESTRUCT(&sub[n]);
        }
    }

    PMIX_LOAD_NSPACE(ns, COL_NSPACE);
    rc = PMIx_server_register_nspace(ns, 2, info, ninfo, NULL, NULL);
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    PMIX_LOAD_PROCID(&p1, COL_NSPACE, 1);
    rc = PMIx_server_register_client(&p1, geteuid(), getegid(), NULL, regcbfunc, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* do not fork the client before it is registered */
    for (i = 0; i < 400 && !regdone; i++) {
        usleep(50000);
    }
    return regdone ? PMIX_SUCCESS : PMIX_ERR_TIMEOUT;
}

/* serve one client of rank 1, offering it gds/"module" first */
static int run_server(const char *self, const char *module)
{
    pmix_status_t rc;
    char **env = NULL;
    char *cargv[4];
    pmix_proc_t p1;
    pid_t child;
    int status = 1;

    /* what the server offers its clients is its own selection list; the
     * server keeps its own data in hash, so shmem3 is offered ahead of it
     * rather than instead of it */
    if (0 == strcmp(module, "hash")) {
        setenv("PMIX_MCA_gds", "hash", 1);
    } else {
        setenv("PMIX_MCA_gds", "shmem3,hash", 1);
    }
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    rc = register_job();
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "registering the job failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }

    /* exec rather than run in the fork: this process has an initialized
     * PMIx server in it. Seed the environment with our own first, so the
     * client runs against the library under test. */
    PMIX_LOAD_PROCID(&p1, COL_NSPACE, 1);
    env = PMIx_Argv_copy(environ);
    rc = PMIx_server_setup_fork(&p1, &env);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_setup_fork failed: %s\n", PMIx_Error_string(rc));
    } else {
        child = fork();
        if (0 == child) {
            cargv[0] = (char *) self;
            cargv[1] = (char *) "client";
            cargv[2] = (char *) module;
            cargv[3] = NULL;
            execve(self, cargv, env);
            _exit(127);
        }
        if (0 > child) {
            fprintf(stderr, "fork() failed\n");
        } else {
            waitpid(child, &status, 0);
            status = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        }
    }
    PMIx_Argv_free(env);
    PMIx_server_finalize();
    return status;
}

int main(int argc, char **argv)
{
    static const char *const modules[] = {"hash", "shmem3"};
    int n, rc, nfail = 0;
    pid_t pid;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (2 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client(argv[2]);
    }
    if (2 < argc && 0 == strcmp(argv[1], "server")) {
        return run_server(argv[0], argv[2]);
    }

    /* one server per module, each in a process of its own - a server
     * initializes once per process */
    for (n = 0; n < 2; n++) {
        fprintf(stdout, "client of a server offering gds/%s:\n", modules[n]);
        pid = fork();
        if (0 == pid) {
            char *sargv[4];
            sargv[0] = argv[0];
            sargv[1] = (char *) "server";
            sargv[2] = (char *) modules[n];
            sargv[3] = NULL;
            execve(argv[0], sargv, environ);
            _exit(127);
        }
        rc = 1;
        if (0 < pid) {
            waitpid(pid, &rc, 0);
            rc = WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
        }
        if (COL_SKIP != rc && 0 != rc) {
            fprintf(stdout, "  FAIL: gds/%s pass (exit %d)\n", modules[n], rc);
            nfail++;
        }
    }
    fprintf(stdout, "\n%s\n", (0 == nfail) ? "PASS" : "FAIL");
    return (0 == nfail) ? 0 : 1;
}
