/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit test: what becomes of a client's rank when its process execs, and
 * of the processes a client starts.
 *
 * A client's socket is close-on-exec, so its connection closes when the
 * process execs. A client of this release connects on the local socket -
 * a server of this release takes it nowhere else. The server handles the
 * close as it handles any connection that ends without a finalize: the
 * rank is lost at once, as it is for a client that dies.
 *
 * A client takes the variables that say who it is and how it reaches its
 * server out of its environment as it initializes, so nothing it starts
 * inherits them. The program it execs, and a process it forks and execs,
 * find none of them, and their PMIx_Init comes up as a singleton. A tool
 * the client starts has no identity either, finds the server by its
 * rendezvous file, and comes up under the namespace the host gives it. A
 * tool whose caller names a client's rank keeps the identity it was asked
 * for, and is refused: it has no token for that rank.
 *
 * A tool that does find a connected rank's namespace and rank in its
 * environment - one a job script starts, which inherits the script's -
 * connects again as a tool that needs an identity, and comes up under the
 * namespace the host gives it; a tool the host will not give one is told
 * its rank is taken.
 *
 * A job script that runs a client, which initializes and finalizes, and
 * then a tool, both with the script's environment: the tool is another
 * process than the one the rank's token is bound to, and comes up under
 * the namespace the host gives it. A job script that runs no client and
 * two tools, one after the other: each takes the script's rank.
 *
 * A client the host registered and prepared but started before it
 * registered the client's namespace is refused, and the host is not asked
 * about it.
 *
 * What the host is given for a tool: the uid, gid and pid its connection
 * established, once each, whatever the tool's own info says - and none of
 * the requester pid, requester or requested groups the tool named. The tool still connects.
 *
 * Each case runs in a server of its own, which execs this program as its
 * clients. They signal the server over pipes whose descriptors are in
 * their environment.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_getid.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define RI_NSPACE "reinit.job"
/* the namespace the host gives a tool that needs one */
#define RI_TOOLNS "reinit.tool"
/* the descriptors a client and the server signal each other on */
#define RI_TOSERVER   "PMIX_UT_REINIT_TOSERVER"
#define RI_FROMSERVER "PMIX_UT_REINIT_FROMSERVER"

#define CHILD_PASS  0
#define CHILD_FAIL  1
#define CHILD_SETUP 2

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed, const char *detail)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s (%s)\n", name, detail);
        ++nfail;
    }
}

/* ---- the clients ---- */

static int env_fd(const char *name)
{
    char *v = getenv(name);

    return (NULL == v) ? -1 : atoi(v);
}

/* initialize, say so, and wait for the go-ahead */
static int init_and_wait(void)
{
    pmix_proc_t me;
    pmix_status_t rc;
    char c = 'r';

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return CHILD_SETUP;
    }
    if (1 != write(env_fd(RI_TOSERVER), &c, 1) || 1 != read(env_fd(RI_FROMSERVER), &c, 1)) {
        return CHILD_SETUP;
    }
    return CHILD_PASS;
}

/* whether the environment holds none of the variables a client takes out
 * of its own - nor the security parameter its init makes of one of them */
static bool no_identity(void)
{
    static const char *const names[] = {"PMIX_NAMESPACE", "PMIX_RANK", "PMIX_SERVER_LOCAL_URI",
                                        "PMIX_CONNECT_TOKEN", "PMIX_SECURITY_MODE70",
                                        "PMIX_SECURITY_MODE", "PMIX_BFROP_BUFFER_TYPE",
                                        "PMIX_GDS_MODULE70", "PMIX_GDS_MODULE",
                                        "PMIX_VERSION", "PMIX_MCA_psec", NULL};
    bool none = true;
    int n;

    for (n = 0; NULL != names[n]; n++) {
        if (NULL != getenv(names[n])) {
            fprintf(stdout, "    %s is in the environment\n", names[n]);
            none = false;
        }
    }
    for (n = 0; NULL != environ[n]; n++) {
        if (0 == strncmp(environ[n], "PMIX_SERVER_URI", strlen("PMIX_SERVER_URI"))) {
            fprintf(stdout, "    %.*s is in the environment\n",
                    (int) strcspn(environ[n], "="), environ[n]);
            none = false;
        }
    }
    if (NULL == getenv("PMIX_SERVER_TMPDIR")) {
        fprintf(stdout, "    PMIX_SERVER_TMPDIR is not in the environment\n");
        none = false;
    }
    return none;
}

/* a process started by an initialized client, with its environment: it
 * has none of the client's identity, and comes up as a singleton */
static int run_singleton(void)
{
    pmix_proc_t me;
    pmix_status_t rc;

    if (!no_identity()) {
        return CHILD_FAIL;
    }
    /* a singleton with no server to reach says so */
    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc && PMIX_ERR_UNREACH != rc) {
        fprintf(stdout, "    PMIx_Init returned %s\n", PMIx_Error_string(rc));
        return CHILD_FAIL;
    }
    if (0 != strncmp(me.nspace, "singleton.", strlen("singleton."))) {
        fprintf(stdout, "    it came up as %s:%u\n", me.nspace, me.rank);
        PMIx_Finalize(NULL, 0);
        return CHILD_FAIL;
    }
    PMIx_Finalize(NULL, 0);
    return CHILD_PASS;
}

/* initialize, then exec a program that initializes in turn */
static int run_execer(char *self)
{
    char *args[3];
    int rc;

    if (CHILD_PASS != (rc = init_and_wait())) {
        return rc;
    }
    args[0] = self;
    args[1] = (char *) "singleton";
    args[2] = NULL;
    execve(self, args, environ);
    return CHILD_SETUP;
}

/* initialize, then fork a process that execs a program initializing with
 * this one's environment, as `role` */
static int run_forker(char *self, const char *role)
{
    char *args[3];
    pid_t child;
    int ret, status = 0;

    if (CHILD_PASS != (ret = init_and_wait())) {
        return ret;
    }
    child = fork();
    if (0 > child) {
        return CHILD_SETUP;
    }
    if (0 == child) {
        args[0] = self;
        args[1] = (char *) role;
        args[2] = NULL;
        execve(self, args, environ);
        _exit(CHILD_SETUP);
    }
    if (child != waitpid(child, &status, 0) || !WIFEXITED(status)) {
        ret = CHILD_SETUP;
    } else {
        ret = WEXITSTATUS(status);
    }
    PMIx_Finalize(NULL, 0);
    return ret;
}

/* a tool started by the client, with its environment */
static int run_tool(void)
{
    pmix_proc_t me;
    pmix_status_t rc;

    rc = PMIx_tool_init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    the tool's PMIx_tool_init returned %s\n", PMIx_Error_string(rc));
        return CHILD_FAIL;
    }
    if (!PMIx_Check_nspace(me.nspace, RI_TOOLNS)) {
        fprintf(stdout, "    the tool came up as %s:%u\n", me.nspace, me.rank);
        PMIx_tool_finalize();
        return CHILD_FAIL;
    }
    PMIx_tool_finalize();
    return CHILD_PASS;
}

/* a tool started by an initialized client: it has none of the client's
 * identity */
static int run_clean_tool(void)
{
    if (!no_identity()) {
        return CHILD_FAIL;
    }
    return run_tool();
}

/* a tool started by a client, whose caller names the rank another client
 * holds */
static int run_named_tool(void)
{
    pmix_info_t info[2];
    pmix_proc_t me;
    pmix_rank_t rank = 0;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info[0], PMIX_TOOL_NSPACE, RI_NSPACE, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_TOOL_RANK, &rank, PMIX_PROC_RANK);
    rc = PMIx_tool_init(&me, info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    /* it has no token for the rank - its caller's was not passed on - and
     * nothing of its caller's environment says how the rank's job formats
     * its messages: it is refused for the one or the other, as the build's
     * default format happens to differ from the server's or not */
    if (PMIX_ERR_INVALID_CRED != rc && PMIX_ERR_NOT_SUPPORTED != rc) {
        fprintf(stdout, "    the tool's PMIx_tool_init returned %s%s%s:%u\n",
                PMIx_Error_string(rc), (PMIX_SUCCESS == rc) ? " as " : "",
                (PMIX_SUCCESS == rc) ? me.nspace : "", (PMIX_SUCCESS == rc) ? me.rank : 0);
        if (PMIX_SUCCESS == rc) {
            PMIx_tool_finalize();
        }
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a tool started by a client, which the host will not give a namespace of
 * its own */
static int run_refused_tool(void)
{
    pmix_proc_t me;
    pmix_status_t rc;

    rc = PMIx_tool_init(&me, NULL, 0);
    if (PMIX_ERR_EXISTS != rc) {
        fprintf(stdout, "    the tool's PMIx_tool_init returned %s\n", PMIx_Error_string(rc));
        if (PMIX_SUCCESS == rc) {
            PMIx_tool_finalize();
        }
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* initialize and finalize */
static int run_quick(void)
{
    pmix_proc_t me;
    pmix_status_t rc;

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return CHILD_SETUP;
    }
    PMIx_Finalize(NULL, 0);
    return CHILD_PASS;
}

/* a client whose namespace the host never registered: its init fails */
static int run_unregistered(void)
{
    pmix_proc_t me;
    pmix_status_t rc;

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_SUCCESS == rc) {
        fprintf(stdout, "    PMIx_Init succeeded\n");
        PMIx_Finalize(NULL, 0);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a tool with the environment of a rank no process holds: it takes the
 * rank */
static int run_rank_tool(void)
{
    pmix_proc_t me;
    pmix_status_t rc;

    rc = PMIx_tool_init(&me, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    the tool's PMIx_tool_init returned %s\n", PMIx_Error_string(rc));
        return CHILD_FAIL;
    }
    if (!PMIx_Check_nspace(me.nspace, RI_NSPACE) || 0 != me.rank) {
        fprintf(stdout, "    the tool came up as %s:%u\n", me.nspace, me.rank);
        PMIx_tool_finalize();
        return CHILD_FAIL;
    }
    PMIx_tool_finalize();
    return CHILD_PASS;
}

/* a job script: no PMIx of its own, it runs each of `roles` in turn, with
 * its environment, and stops at the first that does not pass */
static int run_script(char *self, const char *const *roles)
{
    char *args[3];
    pid_t child;
    int n, status;

    for (n = 0; NULL != roles[n]; n++) {
        child = fork();
        if (0 > child) {
            return CHILD_SETUP;
        }
        if (0 == child) {
            args[0] = self;
            args[1] = (char *) roles[n];
            args[2] = NULL;
            execve(self, args, environ);
            _exit(CHILD_SETUP);
        }
        status = 0;
        if (child != waitpid(child, &status, 0) || !WIFEXITED(status)) {
            return CHILD_SETUP;
        }
        if (CHILD_PASS != WEXITSTATUS(status)) {
            fprintf(stdout, "    the script's %s did not pass\n", roles[n]);
            return WEXITSTATUS(status);
        }
    }
    return CHILD_PASS;
}

/* initialize, then exec a program that never initializes and waits a
 * while: the process lives on without a connection */
static int run_idler(char *self)
{
    char *args[3];
    int rc;

    if (CHILD_PASS != (rc = init_and_wait())) {
        return rc;
    }
    args[0] = self;
    args[1] = (char *) "idle";
    args[2] = NULL;
    execve(self, args, environ);
    return CHILD_SETUP;
}

/* initialize, then die without finalizing */
static int run_dier(void)
{
    int rc;

    if (CHILD_PASS != (rc = init_and_wait())) {
        return rc;
    }
    _exit(CHILD_PASS);
}

/* initialize, wait for the go-ahead, and finalize */
static int run_holder(void)
{
    int ret;

    if (CHILD_PASS != (ret = init_and_wait())) {
        return ret;
    }
    PMIx_Finalize(NULL, 0);
    return CHILD_PASS;
}

/* a group name no system has */
#define RI_NO_GROUP "ptl-exec-no-such-group"

/* a tool whose own info names a requester pid, a requester, two groups to
 * be charged to (one no system has): it connects, and none of them reaches
 * the host */
static int run_id_tool(void)
{
    pmix_info_t info[4];
    pmix_proc_t me, other;
    pid_t toolpid = 1;
    uint32_t gid = (uint32_t) getegid();
    pmix_status_t rc;
    size_t n;

    PMIX_LOAD_PROCID(&other, "other.job", 3);
    PMIX_INFO_LOAD(&info[0], PMIX_REQUESTOR_PID, &toolpid, PMIX_PID);
    PMIX_INFO_LOAD(&info[1], PMIX_REQUESTOR, &other, PMIX_PROC);
    PMIX_INFO_LOAD(&info[2], PMIX_REQUESTED_GRPID, &gid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_REQUESTED_GRPID, RI_NO_GROUP, PMIX_STRING);
    rc = PMIx_tool_init(&me, info, 4);
    for (n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    the tool's PMIx_tool_init returned %s\n", PMIx_Error_string(rc));
        return CHILD_FAIL;
    }
    PMIx_tool_finalize();
    return CHILD_PASS;
}

/* ---- the server ---- */

static volatile int nconnected = 0;
static volatile int ntools = 0;
static volatile int nfinalized = 0;
static volatile int nlost = 0;

static pmix_status_t client_connected2(const pmix_proc_t *proc, void *server_object,
                                       pmix_info_t info[], size_t ninfo,
                                       pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object, info, ninfo, cbfunc, cbdata);

    ++nconnected;
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_status_t client_finalized(const pmix_proc_t *proc, void *server_object,
                                      pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object, cbfunc, cbdata);

    ++nfinalized;
    return PMIX_OPERATION_SUCCEEDED;
}

static void lost_handler(size_t evhdlr_registration_id, pmix_status_t status,
                         const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                         pmix_info_t results[], size_t nresults,
                         pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, info, ninfo, results,
                            nresults);
    ++nlost;
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* a tool that brings no identity is given RI_TOOLNS - unless the host is
 * to refuse such tools */
static bool refuse_new_tools = false;

/* what the host was given for the last tool: how many of each identity key,
 * and the value of the last uid, gid and requester pid */
static struct {
    int nuid, ngid, npid, nrequestor, nreqgrp;
    uint32_t uid, gid;
    pid_t pid;
} toolid;

static void record_tool_id(const pmix_info_t *info)
{
    if (PMIx_Check_key(info->key, PMIX_USERID)) {
        ++toolid.nuid;
        toolid.uid = info->value.data.uint32;
    } else if (PMIx_Check_key(info->key, PMIX_GRPID)) {
        ++toolid.ngid;
        toolid.gid = info->value.data.uint32;
    } else if (PMIx_Check_key(info->key, PMIX_REQUESTOR_PID)) {
        ++toolid.npid;
        toolid.pid = info->value.data.pid;
    } else if (PMIx_Check_key(info->key, PMIX_REQUESTOR)) {
        ++toolid.nrequestor;
    } else if (PMIx_Check_key(info->key, PMIX_REQUESTED_GRPID)) {
        ++toolid.nreqgrp;
    }
}

static pmix_status_t tool_connected2(pmix_info_t *info, size_t ninfo,
                                     pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    bool named = false;
    size_t n;

    ++ntools;
    memset(&toolid, 0, sizeof(toolid));
    PMIX_LOAD_PROCID(&proc, RI_TOOLNS, 0);
    for (n = 0; n < ninfo; n++) {
        record_tool_id(&info[n]);
        if (PMIx_Check_key(info[n].key, PMIX_NSPACE)) {
            PMIX_LOAD_NSPACE(proc.nspace, info[n].value.data.string);
            named = true;
        } else if (PMIx_Check_key(info[n].key, PMIX_RANK)) {
            proc.rank = info[n].value.data.rank;
        }
    }
    if (refuse_new_tools && !named) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
    return PMIX_SUCCESS;
}

static pmix_server_module_t mymodule = {
    .client_connected2 = client_connected2,
    .client_finalized = client_finalized,
    .tool_connected2 = tool_connected2
};

/* start_server registers the job's clients but not the job itself */
static bool ri_no_nspace = false;

static pmix_status_t start_server(pmix_rank_t nprocs)
{
    pmix_status_t rc, code = PMIX_ERR_LOST_CONNECTION;
    pmix_proc_t proc;
    pmix_nspace_t ns;
    pmix_rank_t r;
    pmix_info_t jsinfo;
    uint32_t jsize = (uint32_t) nprocs;

    {
        /* tools connect here, which a server takes only with tool support -
         * and a tool told no server finds a session-level one, so this is
         * that, of a session of its own */
        pmix_info_t tsinfo[3];
        bool tsflag = true;
        uint32_t sessid = 4242;

        PMIX_INFO_LOAD(&tsinfo[0], PMIX_SERVER_TOOL_SUPPORT, &tsflag, PMIX_BOOL);
        PMIX_INFO_LOAD(&tsinfo[1], PMIX_SERVER_SESSION_SUPPORT, &tsflag, PMIX_BOOL);
        PMIX_INFO_LOAD(&tsinfo[2], PMIX_SESSION_RNDZ_ID, &sessid, PMIX_UINT32);
        rc = PMIx_server_init(&mymodule, tsinfo, 3);
        PMIX_INFO_DESTRUCT(&tsinfo[0]);
        PMIX_INFO_DESTRUCT(&tsinfo[1]);
        PMIX_INFO_DESTRUCT(&tsinfo[2]);
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
    PMIX_LOAD_NSPACE(ns, RI_NSPACE);
    if (!ri_no_nspace) {
        PMIX_INFO_LOAD(&jsinfo, PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
        rc = PMIx_server_register_nspace(ns, (int) nprocs, &jsinfo, 1, NULL, NULL);
        PMIX_INFO_DESTRUCT(&jsinfo);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            return rc;
        }
    }
    for (r = 0; r < nprocs; r++) {
        PMIX_LOAD_PROCID(&proc, RI_NSPACE, r);
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

typedef struct {
    pid_t pid;
    int to;   // the server reads what the client says here
    int from; // and writes the go-ahead here
} client_t;

/* start this program as `rank`, in `role` */
static bool start_client(char *self, pmix_rank_t rank, const char *role, client_t *cl)
{
    pmix_proc_t proc;
    char **env, *args[3], num[16];
    int to[2], from[2];

    if (0 != pipe(to) || 0 != pipe(from)) {
        return false;
    }
    /* our own environment first - it carries the library search path the
     * libtool wrapper set - then the client's PMIx variables */
    env = PMIx_Argv_copy(environ);
    PMIX_LOAD_PROCID(&proc, RI_NSPACE, rank);
    if (PMIX_SUCCESS != PMIx_server_setup_fork(&proc, &env)) {
        return false;
    }
    snprintf(num, sizeof(num), "%d", to[1]);
    PMIx_Setenv(RI_TOSERVER, num, true, &env);
    snprintf(num, sizeof(num), "%d", from[0]);
    PMIx_Setenv(RI_FROMSERVER, num, true, &env);
    cl->pid = fork();
    if (0 > cl->pid) {
        return false;
    }
    if (0 == cl->pid) {
        args[0] = self;
        args[1] = (char *) role;
        args[2] = NULL;
        execve(self, args, env);
        _exit(CHILD_SETUP);
    }
    PMIx_Argv_free(env);
    close(to[1]);
    close(from[0]);
    cl->to = to[0];
    cl->from = from[1];
    return true;
}

static bool hear(client_t *cl)
{
    char c;

    return 1 == read(cl->to, &c, 1);
}

static bool go(client_t *cl)
{
    char c = 'g';

    return 1 == write(cl->from, &c, 1);
}

static int finish(client_t *cl)
{
    int status = 0;

    if (cl->pid != waitpid(cl->pid, &status, 0) || !WIFEXITED(status)) {
        fprintf(stdout, "    a client did not exit normally\n");
        return CHILD_FAIL;
    }
    return WEXITSTATUS(status);
}

/* what the server counted, against what it should have */
static int expect(int connected, int finalized, size_t nlocal)
{
    pmix_namespace_t *ns, *found = NULL;

    /* past the window a lost-connection event is gathered in */
    sleep(2);
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIx_Check_nspace(ns->nspace, RI_NSPACE)) {
            found = ns;
        }
    }
    if (connected != nconnected || finalized != nfinalized || 0 != nlost ||
        NULL == found || nlocal != found->nlocalprocs) {
        fprintf(stdout, "    the host was asked about %d connections (want %d), told of %d "
                        "finalizes (want %d); %d lost-connection "
                        "events; the job counts %zu local processes (want %zu)\n",
                nconnected, connected, nfinalized, finalized, nlost,
                (NULL == found) ? 0 : found->nlocalprocs, nlocal);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* The seconds after the go-ahead in which the server raised its one
 * lost-connection event, or -1 if it raised none within `limit` */
static double lost_after(double limit)
{
    struct timespec t0, t1;
    double secs = 0.0;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (0 == nlost && secs < limit) {
        usleep(50000);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        secs = (double) (t1.tv_sec - t0.tv_sec) + (double) (t1.tv_nsec - t0.tv_nsec) / 1.0e9;
    }
    return (0 == nlost) ? -1.0 : secs;
}

/* a process the client forked and exec'd has none of its identity */
static int run_forked_child(char *self)
{
    client_t cl;
    int rc;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "forker", &cl)) {
        return CHILD_SETUP;
    }
    if (!hear(&cl) || !go(&cl)) {
        return CHILD_SETUP;
    }
    if (CHILD_PASS != (rc = finish(&cl))) {
        return rc;
    }
    return expect(1, 1, 1);
}

/* a tool a client started has none of its identity, and is given one */
static int run_child_tool(char *self)
{
    client_t cl;
    int rc;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "toolparent", &cl)) {
        return CHILD_SETUP;
    }
    if (!hear(&cl) || !go(&cl)) {
        return CHILD_SETUP;
    }
    if (CHILD_PASS != (rc = finish(&cl))) {
        return rc;
    }
    if (1 != ntools) {
        fprintf(stdout, "    the host was asked about %d tools\n", ntools);
        return CHILD_FAIL;
    }
    /* the tool's finalize is told to the host as well */
    return expect(1, 2, 1);
}

/* rank 1 starts a tool whose caller names rank 0, which is connected */
static int run_named_child_tool(char *self)
{
    client_t cl0, cl1;
    int rc0, rc1;

    if (PMIX_SUCCESS != start_server(2) || !start_client(self, 0, "holder", &cl0) ||
        !start_client(self, 1, "namedtoolparent", &cl1)) {
        return CHILD_SETUP;
    }
    if (!hear(&cl0) || !hear(&cl1) || !go(&cl1)) {
        return CHILD_SETUP;
    }
    rc1 = finish(&cl1);
    if (!go(&cl0)) {
        return CHILD_SETUP;
    }
    rc0 = finish(&cl0);
    if (CHILD_PASS != rc0 || CHILD_PASS != rc1) {
        return (CHILD_SETUP == rc0 || CHILD_SETUP == rc1) ? CHILD_SETUP : CHILD_FAIL;
    }
    if (0 != ntools) {
        fprintf(stdout, "    the host was asked about %d tools\n", ntools);
        return CHILD_FAIL;
    }
    return expect(2, 2, 2);
}

/* rank 0 is connected; a tool is started with rank 0's environment, as a
 * job script would start one. `refuse`: the host gives it no namespace */
static int case_script_tool(char *self, bool refuse)
{
    client_t cl0, cl1;
    int rc0, rc1;

    refuse_new_tools = refuse;
    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "holder", &cl0) ||
        !hear(&cl0)) {
        return CHILD_SETUP;
    }
    if (!start_client(self, 0, refuse ? "refusedtool" : "tool", &cl1)) {
        return CHILD_SETUP;
    }
    rc1 = finish(&cl1);
    if (!go(&cl0)) {
        return CHILD_SETUP;
    }
    rc0 = finish(&cl0);
    if (CHILD_PASS != rc0 || CHILD_PASS != rc1) {
        return (CHILD_SETUP == rc0 || CHILD_SETUP == rc1) ? CHILD_SETUP : CHILD_FAIL;
    }
    if (1 != ntools) {
        fprintf(stdout, "    the host was asked about %d tools\n", ntools);
        return CHILD_FAIL;
    }
    return expect(1, refuse ? 1 : 2, 1);
}
static int run_script_tool(char *self)
{
    return case_script_tool(self, false);
}
static int run_refused_script_tool(char *self)
{
    return case_script_tool(self, true);
}

/* one rank of a job is a client, and connected. Another, which has never
 * connected, runs a tool with its environment. The tool comes up - as that
 * rank where the job uses the datastore tools do, and otherwise under an
 * identity the host gives it */
static int run_other_rank_tool(char *self)
{
    client_t cl0, cl1;
    int rc0, rc1;

    refuse_new_tools = false;
    if (PMIX_SUCCESS != start_server(2) || !start_client(self, 0, "holder", &cl0) ||
        !hear(&cl0) || !start_client(self, 1, "idtool", &cl1)) {
        return CHILD_SETUP;
    }
    rc1 = finish(&cl1);
    if (!go(&cl0)) {
        return CHILD_SETUP;
    }
    rc0 = finish(&cl0);
    if (CHILD_PASS != rc0 || CHILD_PASS != rc1) {
        return (CHILD_SETUP == rc0 || CHILD_SETUP == rc1) ? CHILD_SETUP : CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a job script runs a client, which initializes and finalizes, then a
 * tool, both with the script's environment */
static int run_script_client_tool(char *self)
{
    client_t cl;
    int rc;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "clientthentool", &cl)) {
        return CHILD_SETUP;
    }
    if (CHILD_PASS != (rc = finish(&cl))) {
        return rc;
    }
    if (1 != ntools) {
        fprintf(stdout, "    the host was asked about %d tools\n", ntools);
        return CHILD_FAIL;
    }
    return expect(1, 2, 1);
}

/* a job script runs two tools, one after the other, and no client */
static int run_script_two_tools(char *self)
{
    client_t cl;
    int rc;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "twotools", &cl)) {
        return CHILD_SETUP;
    }
    if (CHILD_PASS != (rc = finish(&cl))) {
        return rc;
    }
    if (2 != ntools + nconnected) {
        fprintf(stdout, "    the host was asked about %d tools and %d clients\n", ntools,
                nconnected);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a client execs a program that initializes: the client is lost, and the
 * program comes up as a singleton */
static int run_exec_singleton(char *self)
{
    client_t cl;
    double secs;
    int rc;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "execer", &cl)) {
        return CHILD_SETUP;
    }
    if (!hear(&cl) || !go(&cl)) {
        return CHILD_SETUP;
    }
    secs = lost_after(10.0);
    if (CHILD_PASS != (rc = finish(&cl))) {
        return rc;
    }
    if (0 > secs || 1 != nlost || 1 != nconnected || 0 != nfinalized) {
        fprintf(stdout, "    %d lost-connection events; the host was asked about %d "
                        "connections and told of %d finalizes\n",
                nlost, nconnected, nfinalized);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a client execs a program that never connects: its connection closed in
 * the exec, it is lost at once */
static int run_exec_lost(char *self)
{
    client_t cl;
    double secs;
    int rc;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "idler", &cl)) {
        return CHILD_SETUP;
    }
    if (!hear(&cl) || !go(&cl)) {
        return CHILD_SETUP;
    }
    secs = lost_after(10.0);
    if (CHILD_PASS != (rc = finish(&cl))) {
        return rc;
    }
    /* the program it exec'd waits five seconds: the loss comes before */
    if (0 > secs || 3.0 < secs || 1 != nlost) {
        fprintf(stdout, "    %d lost-connection events, the first %.1f seconds after the "
                        "exec\n",
                nlost, secs);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}


/* a client dies without finalizing: it is lost at once */
/* the host registered the client and prepared it, and started it before
 * registering its namespace */
static int run_nspace_unregistered(char *self)
{
    client_t cl;
    int rc;

    ri_no_nspace = true;
    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "unregistered", &cl)) {
        return CHILD_SETUP;
    }
    rc = finish(&cl);
    if (CHILD_PASS != rc) {
        return CHILD_FAIL;
    }
    if (0 != nconnected) {
        fprintf(stdout, "    the host was told of %d connections\n", nconnected);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

static int run_died(char *self)
{
    client_t cl;
    double secs;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "dier", &cl)) {
        return CHILD_SETUP;
    }
    if (!hear(&cl) || !go(&cl)) {
        return CHILD_SETUP;
    }
    (void) finish(&cl);
    secs = lost_after(10.0);
    if (0 > secs || 3.0 < secs || 1 != nlost) {
        fprintf(stdout, "    %d lost-connection events, the first %.1f seconds after the "
                        "client died\n",
                nlost, secs);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a tool naming its own requester pid, requester and requested groups:
 * the host is given the uid, gid and pid of its connection
 * once each, and none of what the tool named */
static int run_tool_identity(char *self)
{
    client_t cl;
    int rc;

    if (PMIX_SUCCESS != start_server(1) || !start_client(self, 0, "idtool", &cl)) {
        return CHILD_SETUP;
    }
    if (CHILD_PASS != (rc = finish(&cl))) {
        return rc;
    }
    if (1 != ntools) {
        fprintf(stdout, "    the host was asked about %d tools\n", ntools);
        return CHILD_FAIL;
    }
    if (1 != toolid.nuid || (uint32_t) geteuid() != toolid.uid || 1 != toolid.ngid ||
        (uint32_t) getegid() != toolid.gid || 1 != toolid.npid || cl.pid != toolid.pid ||
        0 != toolid.nrequestor || 0 != toolid.nreqgrp) {
        fprintf(stdout,
                "    the host was given %d uid (%u), %d gid (%u), %d requester pid (%ld, the "
                "tool is %ld), %d requester, %d requested group\n",
                toolid.nuid, toolid.uid, toolid.ngid, toolid.gid, toolid.npid, (long) toolid.pid,
                (long) cl.pid, toolid.nrequestor, toolid.nreqgrp);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

typedef int (*case_fn_t)(char *self);

static void run_case(const char *name, case_fn_t fn, char *self)
{
    pid_t pid;
    int status, rc;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (0 == pid) {
        alarm(30);
        rc = fn(self);
        fflush(stdout);
        PMIx_server_finalize();
        _exit(rc);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        report(name, 0, "fork/wait failed");
    } else if (WIFSIGNALED(status)) {
        report(name, 0, "the server died on a signal");
    } else if (CHILD_SETUP == WEXITSTATUS(status)) {
        report(name, 0, "test setup failed");
    } else {
        report(name, CHILD_PASS == WEXITSTATUS(status), "see above");
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    if (1 < argc) {
        if (0 == strcmp(argv[1], "execer")) {
            return run_execer(argv[0]);
        }
        if (0 == strcmp(argv[1], "singleton")) {
            return run_singleton();
        }
        if (0 == strcmp(argv[1], "forker")) {
            return run_forker(argv[0], "singleton");
        }
        if (0 == strcmp(argv[1], "toolparent")) {
            return run_forker(argv[0], "cleantool");
        }
        if (0 == strcmp(argv[1], "cleantool")) {
            return run_clean_tool();
        }
        if (0 == strcmp(argv[1], "tool")) {
            return run_tool();
        }
        if (0 == strcmp(argv[1], "idler")) {
            return run_idler(argv[0]);
        }
        if (0 == strcmp(argv[1], "idle")) {
            sleep(5);
            return CHILD_PASS;
        }
        if (0 == strcmp(argv[1], "dier")) {
            return run_dier();
        }
        if (0 == strcmp(argv[1], "holder")) {
            return run_holder();
        }
        if (0 == strcmp(argv[1], "namedtoolparent")) {
            return run_forker(argv[0], "namedtool");
        }
        if (0 == strcmp(argv[1], "namedtool")) {
            return run_named_tool();
        }
        if (0 == strcmp(argv[1], "refusedtool")) {
            return run_refused_tool();
        }
        if (0 == strcmp(argv[1], "quick")) {
            return run_quick();
        }
        if (0 == strcmp(argv[1], "unregistered")) {
            return run_unregistered();
        }
        if (0 == strcmp(argv[1], "ranktool")) {
            return run_rank_tool();
        }
        if (0 == strcmp(argv[1], "idtool")) {
            return run_id_tool();
        }
        if (0 == strcmp(argv[1], "clientthentool")) {
            static const char *const roles[] = {"quick", "tool", NULL};
            return run_script(argv[0], roles);
        }
        if (0 == strcmp(argv[1], "twotools")) {
            static const char *const roles[] = {"ranktool", "ranktool", NULL};
            return run_script(argv[0], roles);
        }
        return CHILD_SETUP;
    }

    fprintf(stdout, "\n=== a client that execs, and the processes a client starts ===\n\n");
    run_case("a client whose process execs is lost at once", run_exec_lost, argv[0]);
    run_case("a program a client execs has none of its identity, and is a singleton",
             run_exec_singleton, argv[0]);
    run_case("a process a client forks and execs has none of its identity, and is a singleton",
             run_forked_child, argv[0]);
    run_case("a tool a client starts has none of its identity, and is given one by the host",
             run_child_tool, argv[0]);
    run_case("a tool whose caller names another rank keeps that identity and is refused",
             run_named_child_tool, argv[0]);
    run_case("a tool with a connected rank's identity comes up under one the host gives it",
             run_script_tool, argv[0]);
    run_case("a tool with a connected rank's identity the host gives none is told it is taken",
             run_refused_script_tool, argv[0]);
    run_case("a tool started as a rank of a job whose other rank is a client comes up",
             run_other_rank_tool, argv[0]);
    run_case("a tool a job script runs after its client finalized is given an identity",
             run_script_client_tool, argv[0]);
    run_case("two tools a job script runs in turn, and no client, each take its rank",
             run_script_two_tools, argv[0]);
    run_case("a client that dies without finalizing is lost at once", run_died, argv[0]);
    run_case("a client whose namespace the host has not registered is refused, and the host "
             "is not asked about it", run_nspace_unregistered, argv[0]);
    run_case("the host is given a tool's identity as its connection established it, and "
             "none the tool named", run_tool_identity, argv[0]);

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
