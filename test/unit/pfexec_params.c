/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Regression test: pfexec's MCA parameters must still be there once the
 * framework has been opened.
 *
 * pmix_pfexec_register() runs from pmix_register_params(), i.e. inside
 * pmix_rte_init(), because only a launcher opens pfexec and registering
 * from pmix_pfexec_base_open() left the parameters with no registrar at
 * all. But pmix_pfexec_base_open() then ran a
 * memset(&pmix_pfexec_globals, 0, ...) over the whole struct, which is
 * where those parameters live - so every value the registration had just
 * supplied was zeroed a few hundred microseconds later:
 *
 *   timeout_before_sigkill -> 0, so the SIGCONT/SIGTERM/SIGKILL sequence
 *      lost the grace period it exists to give, and a child that would
 *      have exited on the SIGTERM is SIGKILLed on the next turn of the
 *      event loop instead;
 *   poll_interval / poll_max_interval -> 0, which pfexec_poll_arm()
 *      repairs to the compile-time floor - so the reaping poll ran at a
 *      fixed 50 ms with no backoff, and both parameters were inert.
 *
 * None of that is visible in a return code, so the test asks the library
 * directly. It sets all three parameters to values that are neither the
 * built-in defaults nor zero, comes up as a LAUNCHER (which is what opens
 * pfexec), and reads them back.
 *
 * And the namespace a job it starts is given: this process's with a
 * number, passing over one that is known here or is that of a tool waiting
 * on the host. Where that would be too long for a namespace, the spawn is
 * refused.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_tool.h"
#include "src/common/pmix_pfexec.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/threads/pmix_threads.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* deliberately unlike PMIX_PFEXEC_POLL_INTERVAL / _MAX_INTERVAL and the
 * 1-second sigkill default, so a pass cannot be a coincidence */
#define TEST_SIGKILL_TIMEOUT 7
#define TEST_POLL_INTERVAL   111
#define TEST_POLL_MAX        2222

static int failures = 0;

static void report(const char *what, int ok, const char *why)
{
    if (ok) {
        fprintf(stderr, "PASS: %s\n", what);
    } else {
        fprintf(stderr, "FAIL: %s%s%s\n", what, (NULL == why) ? "" : " - ",
                (NULL == why) ? "" : why);
        ++failures;
    }
}

static void report_int(const char *what, int expected, int actual)
{
    char buf[128];

    if (expected == actual) {
        fprintf(stderr, "PASS: %s\n", what);
        return;
    }
    snprintf(buf, sizeof(buf), "expected %d, got %d", expected, actual);
    report(what, 0, buf);
}

/* hold the first two names a spawn would use: one by a namespace known
 * here, and one by a tool waiting on the host */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_namespace_t *nptr;
    pmix_pending_connection_t *pnd;
    char first[PMIX_MAX_NSLEN + 1];
    char second[PMIX_MAX_NSLEN + 1];
} hold_t;

static void hold_names(int sd, short args, void *cbdata)
{
    hold_t *h = (hold_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    h->nptr = PMIX_NEW(pmix_namespace_t);
    h->nptr->nspace = strdup(h->first);
    pmix_list_append(&pmix_globals.nspaces, &h->nptr->super);
    h->pnd = PMIX_NEW(pmix_pending_connection_t);
    h->pnd->flag = PMIX_TOOL_GIVEN_ID;
    PMIX_LOAD_PROCID(&h->pnd->proc, h->second, 0);
    pmix_list_append(&pmix_ptl_base.tool_queue, &h->pnd->super);
    PMIX_WAKEUP_THREAD(&h->lock);
}

static void drop_names(int sd, short args, void *cbdata)
{
    hold_t *h = (hold_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    pmix_list_remove_item(&pmix_globals.nspaces, &h->nptr->super);
    PMIX_RELEASE(h->nptr);
    pmix_list_remove_item(&pmix_ptl_base.tool_queue, &h->pnd->super);
    PMIX_RELEASE(h->pnd);
    PMIX_WAKEUP_THREAD(&h->lock);
}

static pmix_status_t spawn_true(pmix_nspace_t nspace)
{
    pmix_app_t app;
    pmix_status_t rc;

    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup("/bin/sh");
    PMIx_Argv_append_nosize(&app.argv, "/bin/sh");
    PMIx_Argv_append_nosize(&app.argv, "-c");
    PMIx_Argv_append_nosize(&app.argv, "exit 0");
    app.maxprocs = 1;
    rc = PMIx_Spawn(NULL, 0, &app, 1, nspace);
    PMIX_APP_DESTRUCT(&app);
    return rc;
}

static void test_taken_names(const pmix_proc_t *me)
{
    static hold_t h;
    pmix_nspace_t nspace;
    char want[PMIX_MAX_NSLEN + 1];
    size_t next = pmix_pfexec_globals.nextid;
    pmix_status_t rc;

    memset(&h, 0, sizeof(h));
    snprintf(h.first, sizeof(h.first), "%.200s:%lu", me->nspace, (unsigned long) next);
    snprintf(h.second, sizeof(h.second), "%.200s:%lu", me->nspace, (unsigned long) next + 1);
    snprintf(want, sizeof(want), "%.200s:%lu", me->nspace, (unsigned long) next + 2);
    PMIX_CONSTRUCT_LOCK(&h.lock);
    PMIX_THREADSHIFT(&h, hold_names);
    PMIX_WAIT_THREAD(&h.lock);
    PMIX_DESTRUCT_LOCK(&h.lock);

    PMIX_LOAD_NSPACE(nspace, NULL);
    rc = spawn_true(nspace);
    report("a job is started past two names that are taken", PMIX_SUCCESS == rc,
           PMIx_Error_string(rc));
    report("...and is given the next one", 0 == strcmp(nspace, want), nspace);

    PMIX_CONSTRUCT_LOCK(&h.lock);
    PMIX_THREADSHIFT(&h, drop_names);
    PMIX_WAIT_THREAD(&h.lock);
    PMIX_DESTRUCT_LOCK(&h.lock);
}

/* in a child, as it takes the longest namespace there is for its own */
/* a child that has been reaped stays listed until its output ends, and its
 * pid may be another process's by then */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_pfexec_child_t *child;
} list_t;

static void list_child(int sd, short args, void *cbdata)
{
    list_t *l = (list_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_RETAIN(l->child);
    pmix_list_append(&pmix_pfexec_globals.children, &l->child->super);
    l->child->onlist = true;
    PMIX_WAKEUP_THREAD(&l->lock);
}

static void unlist_child(int sd, short args, void *cbdata)
{
    list_t *l = (list_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    /* a kill takes it off the list itself */
    if (l->child->onlist) {
        pmix_list_remove_item(&pmix_pfexec_globals.children, &l->child->super);
        l->child->onlist = false;
        PMIX_RELEASE(l->child);
    }
    PMIX_WAKEUP_THREAD(&l->lock);
}

static void test_reaped_child(const pmix_proc_t *me)
{
    pmix_pfexec_signal_caddy_t *sig;
    list_t l;
    pmix_lock_t lock;
    pmix_status_t rc[2];
    int status = 0;
    pid_t pid, gone;

    pid = fork();
    if (0 == pid) {
        /* the process that has the pid now */
        sleep(30);
        _exit(0);
    }
    memset(&l, 0, sizeof(l));
    l.child = PMIX_NEW(pmix_pfexec_child_t);
    PMIX_LOAD_PROCID(&l.child->proc, me->nspace, 77);
    l.child->pid = pid;
    l.child->completed = true;
    PMIX_CONSTRUCT_LOCK(&l.lock);
    PMIX_THREADSHIFT(&l, list_child);
    PMIX_WAIT_THREAD(&l.lock);
    PMIX_DESTRUCT_LOCK(&l.lock);

    PMIX_CONSTRUCT_LOCK(&lock);
    PMIX_PFEXEC_SIGNAL(sig, &l.child->proc, SIGTERM, pmix_pfexec_base_signal_proc, &lock);
    PMIX_WAIT_THREAD(&lock);
    rc[0] = lock.status;
    PMIX_DESTRUCT_LOCK(&lock);
    PMIX_CONSTRUCT_LOCK(&lock);
    PMIX_PFEXEC_KILL(&l.child->proc, &lock);
    PMIX_WAIT_THREAD(&lock);
    rc[1] = lock.status;
    PMIX_DESTRUCT_LOCK(&lock);
    usleep(100000);
    gone = waitpid(pid, &status, WNOHANG);
    report("a reaped child is not signaled",
           PMIX_SUCCESS == rc[0] && PMIX_SUCCESS == rc[1] && 0 == gone,
           "the process that has its pid was");
    if (0 == gone) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }

    PMIX_CONSTRUCT_LOCK(&l.lock);
    PMIX_THREADSHIFT(&l, unlist_child);
    PMIX_WAIT_THREAD(&l.lock);
    PMIX_DESTRUCT_LOCK(&l.lock);
    PMIX_RELEASE(l.child);
}

static int long_name(void)
{
    char name[PMIX_MAX_NSLEN + 1];
    pmix_proc_t me;
    pmix_info_t info[4];
    pmix_nspace_t nspace;
    pmix_rank_t rank = 0;
    pmix_status_t rc;

    memset(name, 'n', PMIX_MAX_NSLEN);
    name[PMIX_MAX_NSLEN] = '\0';
    PMIX_INFO_LOAD(&info[0], PMIX_LAUNCHER, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_TOOL_NSPACE, name, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_TOOL_RANK, &rank, PMIX_PROC_RANK);
    rc = PMIx_tool_init(&me, info, 4);
    if (PMIX_SUCCESS != rc || PMIX_MAX_NSLEN != strlen(me.nspace)) {
        fprintf(stderr, "init: %s, namespace of %d\n", PMIx_Error_string(rc),
                (int) strlen(me.nspace));
        return 2;
    }
    PMIX_LOAD_NSPACE(nspace, NULL);
    rc = spawn_true(nspace);
    if (PMIX_ERR_BAD_PARAM != rc) {
        fprintf(stderr, "spawn: %s, a namespace of %d\n", PMIx_Error_string(rc),
                (int) strlen(nspace));
    }
    PMIx_tool_finalize();
    return (PMIX_ERR_BAD_PARAM == rc) ? 0 : 1;
}

static void test_long_name(void)
{
    int status = 0;
    pid_t pid;

    pid = fork();
    if (0 == pid) {
        _exit(long_name());
    }
    if (0 > pid || pid != waitpid(pid, &status, 0) || !WIFEXITED(status) ||
        2 == WEXITSTATUS(status)) {
        report("a launcher with the longest namespace starts", 0, "see above");
        return;
    }
    report("a job whose namespace would not fit is refused", 0 == WEXITSTATUS(status),
           "see above");
}

int main(int argc, char **argv)
{
    pmix_proc_t myproc;
    pmix_info_t tinfo[2];
    pmix_status_t rc;
    char val[32];

    (void) argc;
    (void) argv;

    snprintf(val, sizeof(val), "%d", TEST_SIGKILL_TIMEOUT);
    setenv("PMIX_MCA_pfexec_base_sigkill_timeout", val, 1);
    snprintf(val, sizeof(val), "%d", TEST_POLL_INTERVAL);
    setenv("PMIX_MCA_pfexec_base_poll_interval", val, 1);
    snprintf(val, sizeof(val), "%d", TEST_POLL_MAX);
    setenv("PMIX_MCA_pfexec_base_poll_max_interval", val, 1);

    test_long_name();

    /* a LAUNCHER opens pfexec; DO_NOT_CONNECT keeps the test from
     * needing a server anywhere */
    PMIX_INFO_LOAD(&tinfo[0], PMIX_LAUNCHER, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&tinfo[1], PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, tinfo, 2);
    PMIX_INFO_DESTRUCT(&tinfo[0]);
    PMIX_INFO_DESTRUCT(&tinfo[1]);
    if (PMIX_SUCCESS != rc) {
        report("launcher initialized", 0, PMIx_Error_string(rc));
        return 1;
    }
    report("launcher initialized", 1, NULL);

    /* without this the rest of the test is vacuous: the values would
     * trivially still be whatever the registration left, because nothing
     * had run that could disturb them */
    report("pfexec framework was opened", pmix_pfexec_globals.initialized,
           "a LAUNCHER should have opened pfexec");

    report_int("sigkill timeout survived pfexec_base_open",
               TEST_SIGKILL_TIMEOUT, pmix_pfexec_globals.timeout_before_sigkill);
    report_int("poll interval survived pfexec_base_open",
               TEST_POLL_INTERVAL, pmix_pfexec_globals.poll_interval);
    report_int("poll max interval survived pfexec_base_open",
               TEST_POLL_MAX, pmix_pfexec_globals.poll_max_interval);

    test_taken_names(&myproc);
    test_reaped_child(&myproc);

    rc = PMIx_tool_finalize();
    report("launcher finalized", PMIX_SUCCESS == rc, PMIx_Error_string(rc));

    fprintf(stderr, "%s: %d failure(s)\n", (0 == failures) ? "SUCCESS" : "FAILURE",
            failures);
    return (0 == failures) ? 0 : 1;
}
