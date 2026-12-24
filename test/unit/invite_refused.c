/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * PMIx_Group_invite and PMIx_Group_join are completed by the event that
 * announces the outcome of the construct. When there will be none they are
 * completed all the same:
 *
 *   refused          -> the server does not take the invitation (it lets
 *                       this one lead a single invitation at a time), and
 *                       the call completes with its error
 *   connection lost  -> an invitation nobody has answered, and a join whose
 *                       leader has announced nothing, both complete with
 *                       PMIX_ERR_UNREACH
 *
 * The client is a real process, connected to a server in this one.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define IR_NSPACE "invite.refused"

/* ---- the client ---- */

/* read "NAME=VALUE" lines, ended by an empty one, into the environment */
static bool read_env(int fd)
{
    char line[4096], *eq;
    size_t n = 0;
    char c;

    while (1 == read(fd, &c, 1)) {
        if ('\n' != c) {
            if (n < sizeof(line) - 1) {
                line[n++] = c;
            }
            continue;
        }
        line[n] = '\0';
        if (0 == n) {
            return true;
        }
        n = 0;
        eq = strchr(line, '=');
        if (NULL != eq) {
            *eq = '\0';
            setenv(line, eq + 1, 1);
        }
    }
    return false;
}

typedef struct {
    volatile bool done;
    volatile pmix_status_t status;
} result_t;

static void completed(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                      pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    result_t *r = (result_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    r->status = status;
    r->done = true;
}

static pmix_status_t outcome(result_t *r)
{
    int n;

    for (n = 0; n < 1000 && !r->done; n++) {
        usleep(10000);
    }
    return r->done ? r->status : PMIX_ERR_TIMEOUT;
}

static int client_main(int envfd, int resultfd)
{
    pmix_proc_t me, both[2];
    result_t inv[2] = {{false, PMIX_SUCCESS}, {false, PMIX_SUCCESS}};
    result_t join = {false, PMIX_SUCCESS};
    pmix_status_t out[3];
    int n;

    if (!read_env(envfd)) {
        return 1;
    }
    alarm(60);
    if (PMIX_SUCCESS != PMIx_Init(&me, NULL, 0)) {
        return 2;
    }
    PMIX_LOAD_PROCID(&both[0], me.nspace, 0);
    PMIX_LOAD_PROCID(&both[1], me.nspace, 1);
    /* either may reach the server first, and the other is refused */
    if (PMIX_SUCCESS != PMIx_Group_invite_nb("one", both, 2, NULL, 0, completed, &inv[0]) ||
        PMIX_SUCCESS != PMIx_Group_invite_nb("two", both, 2, NULL, 0, completed, &inv[1])) {
        return 3;
    }
    for (n = 0; n < 1000 && !inv[0].done && !inv[1].done; n++) {
        usleep(10000);
    }
    n = inv[0].done ? 0 : 1;
    out[0] = outcome(&inv[n]);
    if (PMIX_SUCCESS != PMIx_Group_join_nb("other", &both[1], PMIX_GROUP_ACCEPT, NULL, 0,
                                           completed, &join)) {
        return 4;
    }
    /* long enough for the server to have taken it */
    usleep(300000);
    if (inv[1 - n].done || join.done) {
        return 5;
    }
    /* now our connection is closed for us */
    if (sizeof(out[0]) != write(resultfd, &out[0], sizeof(out[0]))) {
        return 6;
    }
    out[1] = outcome(&inv[1 - n]);
    out[2] = outcome(&join);
    return (2 * sizeof(out[0]) == write(resultfd, &out[1], 2 * sizeof(out[0]))) ? 0 : 7;
}

/* ---- the server ---- */

static pmix_status_t notify_event(pmix_status_t code, const pmix_proc_t *source,
                                  pmix_data_range_t range, pmix_info_t info[], size_t ninfo,
                                  pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(code, source, range, info, ninfo, cbfunc, cbdata);
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_server_module_t mymodule = {
    .notify_event = notify_event
};

static int npass = 0;
static int nfail = 0;

static void report(const char *name, bool ok, pmix_status_t status)
{
    fprintf(stdout, "  %s: %s (%s)\n", ok ? "PASS" : "FAIL", name, PMIx_Error_string(status));
    if (ok) {
        ++npass;
    } else {
        ++nfail;
    }
}

int main(int argc, char **argv)
{
    int envp[2], resp[2], status = -1;
    pmix_status_t rc, out[3] = {PMIX_ERROR, PMIX_ERROR, PMIX_ERROR};
    pmix_info_t jinfo[2];
    pmix_proc_t proc;
    pmix_nspace_t ns;
    uint32_t two = 2;
    char **env = NULL;
    size_t n;
    pid_t pid;

    PMIX_HIDE_UNUSED_PARAMS(argc, argv);
    signal(SIGPIPE, SIG_IGN);

    if (0 != pipe(envp) || 0 != pipe(resp)) {
        return 1;
    }
    pid = fork();
    if (0 == pid) {
        close(envp[1]);
        close(resp[0]);
        _exit(client_main(envp[0], resp[1]));
    }
    close(envp[0]);
    close(resp[1]);

    setenv("PMIX_MCA_pmix_server_max_invites_per_peer", "1", 1);
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_LOAD_NSPACE(ns, IR_NSPACE);
    PMIX_INFO_LOAD(&jinfo[0], PMIX_JOB_SIZE, &two, PMIX_UINT32);
    PMIX_INFO_LOAD(&jinfo[1], PMIX_LOCAL_SIZE, &two, PMIX_UINT32);
    (void) PMIx_server_register_nspace(ns, 2, jinfo, 2, NULL, NULL);
    PMIX_INFO_DESTRUCT(&jinfo[0]);
    PMIX_INFO_DESTRUCT(&jinfo[1]);
    PMIX_LOAD_PROCID(&proc, IR_NSPACE, 1);
    (void) PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    proc.rank = 0;
    (void) PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    (void) PMIx_server_setup_fork(&proc, &env);
    for (n = 0; NULL != env && NULL != env[n]; n++) {
        if (0 > write(envp[1], env[n], strlen(env[n])) || 1 != write(envp[1], "\n", 1)) {
            break;
        }
    }
    (void) !write(envp[1], "\n", 1);
    close(envp[1]);
    PMIx_Argv_free(env);

    if (sizeof(out[0]) == read(resp[0], &out[0], sizeof(out[0]))) {
        PMIx_server_deregister_client(&proc, NULL, NULL);
        for (n = 1; n < 3; n++) {
            if (sizeof(out[n]) != read(resp[0], &out[n], sizeof(out[n]))) {
                out[n] = PMIX_ERROR;
            }
        }
    }
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || 0 != WEXITSTATUS(status)) {
        fprintf(stdout, "  FAIL: the client ended with status 0x%x\n", status);
        ++nfail;
    }
    report("an invitation the server refuses completes with its error",
           PMIX_ERR_OUT_OF_RESOURCE == out[0], out[0]);
    report("one still open when the connection is lost completes", PMIX_ERR_UNREACH == out[1],
           out[1]);
    report("and so does a join", PMIX_ERR_UNREACH == out[2], out[2]);

    PMIx_server_finalize();
    fprintf(stdout, "invite_refused: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
