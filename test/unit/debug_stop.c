/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * A process stops for a debugger the first time it initializes only.
 *
 * The job is registered with PMIX_DEBUG_STOP_IN_INIT, so its process stops
 * in PMIx_Init, reports PMIX_READY_FOR_DEBUG and waits for the release. It
 * then finalizes and initializes again. The key is still in its job data,
 * and it used to stop there a second time, with the debugger having no
 * reason to release it again. This server releases every stop it is told
 * of, so a second one is counted rather than waited for.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "src/include/pmix_globals.h"

extern char **environ;

#define DS_NSPACE "debug-stop-job"

static int nstops = 0;

/* on the server's progress thread: the release is sent by the main thread */
static pmix_status_t notify_event(pmix_status_t code, const pmix_proc_t *source,
                                  pmix_data_range_t range, pmix_info_t info[], size_t ninfo,
                                  pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(source, range, info, ninfo, cbfunc, cbdata);

    if (PMIX_READY_FOR_DEBUG == code) {
        pmix_atomic_fetch_add(&nstops, 1);
    }
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_server_module_t mymodule = {
    .notify_event = notify_event
};

static int run_client(void)
{
    pmix_proc_t me;
    pmix_status_t rc;
    int n;

    for (n = 0; n < 2; n++) {
        rc = PMIx_Init(&me, NULL, 0);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "client: init %d: %s\n", n, PMIx_Error_string(rc));
            return 1;
        }
        rc = PMIx_Finalize(NULL, 0);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "client: finalize %d: %s\n", n, PMIx_Error_string(rc));
            return 1;
        }
    }
    return 0;
}

static pmix_status_t release(const pmix_proc_t *proc)
{
    pmix_info_t info[2];
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_CUSTOM_RANGE, proc, PMIX_PROC);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_NON_DEFAULT, NULL, PMIX_BOOL);
    rc = PMIx_Notify_event(PMIX_DEBUGGER_RELEASE, NULL, PMIX_RANGE_CUSTOM, info, 2, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    return (PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc;
}

int main(int argc, char **argv)
{
    char *cargv[] = {argv[0], (char *) "client", NULL};
    char **env = NULL;
    pmix_info_t info[3];
    pmix_proc_t proc;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1;
    pid_t child, done = 0;
    int status = 1, n, nreleased = 0, stops;
    bool ok;

    if (1 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client();
    }

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    PMIX_LOAD_NSPACE(ns, DS_NSPACE);
    PMIX_LOAD_PROCID(&proc, DS_NSPACE, 0);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_LOCAL_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_DEBUG_STOP_IN_INIT, NULL, PMIX_BOOL);
    rc = PMIx_server_register_nspace(ns, 1, info, 3, NULL, NULL);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        env = PMIx_Argv_copy(environ);
        rc = PMIx_server_setup_fork(&proc, &env);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not set up the job: %s\n", PMIx_Error_string(rc));
        PMIx_Argv_free(env);
        PMIx_server_finalize();
        return 1;
    }

    /* exec rather than run in the fork: this process has an initialized
     * PMIx server in it */
    child = fork();
    if (0 == child) {
        execve(argv[0], cargv, env);
        _exit(127);
    }
    PMIx_Argv_free(env);
    if (0 > child) {
        fprintf(stderr, "fork failed\n");
        PMIx_server_finalize();
        return 1;
    }

    /* thirty seconds is far more than it takes: it only bounds a hang */
    for (n = 0; n < 3000 && 0 == done; n++) {
        if (nreleased < pmix_atomic_fetch_add(&nstops, 0)) {
            ++nreleased;
            rc = release(&proc);
            if (PMIX_SUCCESS != rc) {
                fprintf(stderr, "release failed: %s\n", PMIx_Error_string(rc));
            }
        }
        usleep(10000);
        done = waitpid(child, &status, WNOHANG);
    }
    if (0 == done) {
        fprintf(stderr, "the client did not finish\n");
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
    }

    stops = pmix_atomic_fetch_add(&nstops, 0);
    ok = (WIFEXITED(status) && 0 == WEXITSTATUS(status));
    fprintf(stdout, "  %s: the process initialized twice\n", ok ? "PASS" : "FAIL");
    fprintf(stdout, "  %s: it stopped for the debugger once (stopped %d times)\n",
            (1 == stops) ? "PASS" : "FAIL", stops);

    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIx_server_finalize();
    return (ok && 1 == stops) ? 0 : 1;
}
