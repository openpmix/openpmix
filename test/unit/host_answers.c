/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * What becomes of a host's answer to a request, whenever it comes.
 *
 * The host here keeps the callback and cbdata of each job_control request
 * it is given, and answers from a thread of its own:
 *
 *   in time            -> the requester's callback runs, once
 *   a second time      -> nothing but the release of its data
 *   after an error     -> the same: the request ended with that error
 *   after a finalize   -> the same
 *   after a new init   -> the same, and a request made since is not
 *                         completed by it
 *   during a finalize  -> either one, and the data released once
 *
 * However many requests are waiting, an answer costs the same, whichever
 * is answered first.
 *
 * And a PMIx_tool_init that fails while another is under way owes no
 * finalize.
 */

#include "src/include/pmix_config.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

#include "cost.h"

static int npass = 0;
static int nfail = 0;

static void report(const char *name, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) {
        ++npass;
    } else {
        ++nfail;
    }
}

/* ---- the host ---- */

typedef struct {
    pmix_info_cbfunc_t cbfunc;
    void *cbdata;
    useconds_t delay;
} request_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static request_t last;
static int nrequests = 0;
static int nreleased = 0;
static int ncompleted = 0;
static pmix_status_t completed_with = PMIX_SUCCESS;
static pmix_status_t host_returns = PMIX_SUCCESS;

static void count(int *counter)
{
    pthread_mutex_lock(&lock);
    ++*counter;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
}

/* give it a few seconds to get there */
static bool reaches(int *counter, int value)
{
    int n, now = -1;

    for (n = 0; n < 500; n++) {
        pthread_mutex_lock(&lock);
        now = *counter;
        pthread_mutex_unlock(&lock);
        if (value <= now) {
            break;
        }
        usleep(10000);
    }
    return value == now;
}

static pmix_status_t job_control(const pmix_proc_t *requestor, const pmix_proc_t targets[],
                                 size_t ntargets, const pmix_info_t directives[], size_t ndirs,
                                 pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(requestor, targets, ntargets, directives, ndirs);

    pthread_mutex_lock(&lock);
    last.cbfunc = cbfunc;
    last.cbdata = cbdata;
    last.delay = 0;
    pthread_mutex_unlock(&lock);
    count(&nrequests);
    return host_returns;
}

static pmix_server_module_t mymodule = {
    .job_control = job_control
};

static void release(void *cbdata)
{
    pmix_info_t *info = (pmix_info_t *) cbdata;

    PMIX_INFO_FREE(info, 1);
    count(&nreleased);
}

static void *answer_thread(void *arg)
{
    request_t *req = (request_t *) arg;
    pmix_info_t *info;

    PMIX_INFO_CREATE(info, 1);
    PMIX_INFO_LOAD(info, "host.answer", "yes", PMIX_STRING);
    if (0 < req->delay) {
        usleep(req->delay);
    }
    req->cbfunc(PMIX_SUCCESS, info, 1, req->cbdata, release, info);
    return NULL;
}

static void answer(request_t *req)
{
    pthread_t thread;

    pthread_create(&thread, NULL, answer_thread, req);
    pthread_join(thread, NULL);
}

/* ---- the requester ---- */

static void completed(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                      pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo, cbdata);

    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    completed_with = status;
    count(&ncompleted);
}

static pmix_info_t directive;

/* make a request and return what the host was given */
static request_t ask(void)
{
    int before = nrequests;
    request_t req;

    if (PMIX_SUCCESS != PMIx_Job_control_nb(NULL, 0, &directive, 1, completed, NULL) ||
        !reaches(&nrequests, before + 1)) {
        fprintf(stdout, "  FAIL: a request did not reach the host\n");
        exit(1);
    }
    pthread_mutex_lock(&lock);
    req = last;
    pthread_mutex_unlock(&lock);
    return req;
}

static void start(void)
{
    if (PMIX_SUCCESS != PMIx_server_init(&mymodule, NULL, 0)) {
        fprintf(stdout, "  FAIL: PMIx_server_init\n");
        exit(1);
    }
}

/* ---- many requests ---- */

static size_t nanswered = 0;

static void answered(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
    ++nanswered;
}

/* n requests, answered in the order they were made */
static void oldest_first(size_t n, void *arg)
{
    void **reqs = (void **) arg;
    size_t k;

    for (k = 0; k < n; k++) {
        reqs[k] = pmix_host_request_op(answered, NULL);
    }
    for (k = 0; k < n; k++) {
        pmix_host_answer_op(PMIX_SUCCESS, reqs[k]);
    }
}

/* ---- a tool ---- */

static int failed_tool_init(void)
{
    pmix_info_t info;
    pmix_proc_t me;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    if (PMIX_SUCCESS != PMIx_tool_init(&me, &info, 1)) {
        return 2;
    }
    /* as it is while the first init is still at work */
    pmix_atomic_unset_bool(&pmix_globals.initialized);
    rc = PMIx_tool_init(&me, &info, 1);
    pmix_atomic_set_bool(&pmix_globals.initialized);
    if (PMIX_ERR_INIT != rc) {
        return 3;
    }
    if (PMIX_SUCCESS != PMIx_tool_finalize()) {
        return 4;
    }
    return pmix_atomic_check_bool(&pmix_globals.initialized) ? 5 : 0;
}

int main(int argc, char **argv)
{
    request_t req, old;
    pthread_t thread;
    int n, status = -1;
    bool ok;
    pid_t pid;
    void **reqs;

    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fflush(NULL);
    pid = fork();
    if (0 == pid) {
        _exit(failed_tool_init());
    }
    ok = (0 < pid && pid == waitpid(pid, &status, 0) && WIFEXITED(status) &&
          0 == WEXITSTATUS(status));
    report("a PMIx_tool_init that failed owes no finalize", ok);

    PMIX_INFO_LOAD(&directive, PMIX_JOB_CTRL_ID, "request", PMIX_STRING);
    start();

    req = ask();
    answer(&req);
    report("an answer in time completes the request",
           reaches(&ncompleted, 1) && PMIX_SUCCESS == completed_with && reaches(&nreleased, 1));

    answer(&req);
    report("a second answer gives back its data", reaches(&nreleased, 2));
    usleep(100000);
    report("and completes nothing", reaches(&ncompleted, 1));

    host_returns = PMIX_ERR_NO_PERMISSIONS;
    req = ask();
    host_returns = PMIX_SUCCESS;
    report("an error from the host ends the request",
           reaches(&ncompleted, 2) && PMIX_ERR_NO_PERMISSIONS == completed_with);
    answer(&req);
    usleep(100000);
    report("and an answer after it completes nothing",
           reaches(&nreleased, 3) && reaches(&ncompleted, 2));

    old = ask();
    PMIx_server_finalize();
    answer(&old);
    report("an answer after a finalize completes nothing",
           reaches(&nreleased, 4) && reaches(&ncompleted, 2));

    start();
    req = ask();
    answer(&old);
    usleep(100000);
    report("nor does one after a new init", reaches(&nreleased, 5) && reaches(&ncompleted, 2));
    answer(&req);
    report("whose own request completes with its own answer",
           reaches(&ncompleted, 3) && reaches(&nreleased, 6));

    reqs = (void **) calloc(COST_FACTOR * 1024, sizeof(void *));
    ok = cost_follows_input("requests answered oldest first", oldest_first, 1024, reqs);
    report("the cost of an answer does not grow with the requests waiting", ok);
    report("and each was answered", 2 * 3 * COST_FACTOR * 1024 == nanswered);
    free(reqs);
    PMIx_server_finalize();

    ok = true;
    for (n = 0; n < 20; n++) {
        start();
        req = ask();
        req.delay = 500 * n;
        pthread_create(&thread, NULL, answer_thread, &req);
        PMIx_server_finalize();
        pthread_join(thread, NULL);
        ok = ok && reaches(&nreleased, 7 + n);
    }
    report("an answer during a finalize gives back its data", ok);

    PMIX_INFO_DESTRUCT(&directive);
    fprintf(stdout, "host_answers: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
