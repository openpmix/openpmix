/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * The threads that do a user's work (src/common/pmix_user_worker.h), and
 * what waits for them:
 *
 *   - one user's work does not wait for another's, nor one kind of work for
 *     the other kind, while the work of one user is done in order;
 *   - a gate is let go when the work holding it is over, or at
 *     runas_timeout, or at once if there is none;
 *   - with this user's thread held, the progress thread still answers, and
 *     the callbacks of PMIx_server_deregister_nspace,
 *     PMIx_server_deregister_client and PMIx_server_setup_application, and
 *     the host's client_finalized, come at the timeout;
 *   - with it not held, they come after the cleanup has been done and the
 *     job's output files hold all of its output;
 *   - they come after it too when the client's connection closed first, and
 *     the loss is reported after it, but a client that had asked to
 *     finalize is announced when its connection closes;
 *   - PMIx_server_finalize waits the timeout once, not once per user.
 *
 * The thread is held by a piece of work of the test's own, which is what a
 * path that does not answer looks like to everything behind it.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "include/pmix_server.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "src/common/pmix_iof_writer.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_runas.h"

#include "user_work.h"

/* no work is done as these: they only name a thread */
#define USER_A ((uid_t) 4242)
#define USER_B ((uid_t) 4243)
#define USER_C ((uid_t) 4244)

static int npass = 0, nfail = 0;
static char base[512];

static void report(const char *name, bool passed)
{
    fprintf(stdout, "  %s: %s\n", passed ? "PASS" : "FAIL", name);
    if (passed) {
        ++npass;
    } else {
        ++nfail;
    }
}

static double now_s(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (double) tv.tv_sec + (double) tv.tv_usec / 1e6;
}

static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "user-work-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

/* a flag to wait for */
static bool wait_for(atomic_int *flag, int want, double secs)
{
    double t0 = now_s();

    while (want > atomic_load(flag)) {
        if (secs < now_s() - t0) {
            return false;
        }
        usleep(2000);
    }
    return true;
}

/* ---- holding a user's thread ---- */

static atomic_int holding = 0;
static atomic_int held = 0;

static void hold_work(void *arg)
{
    (void) arg;
    atomic_fetch_add(&held, 1);
    while (0 != atomic_load(&holding)) {
        usleep(2000);
    }
    atomic_fetch_sub(&held, 1);
}

static bool hold(uid_t uid, pmix_user_worker_kind_t kind)
{
    int want = atomic_load(&held) + 1;

    atomic_store(&holding, 1);
    return PMIX_SUCCESS == pmix_user_worker_submit(uid, kind, hold_work, NULL, NULL, NULL) &&
           wait_for(&held, want, 5.0);
}

static void let_go(void)
{
    atomic_store(&holding, 0);
    pmix_test_user_work_wait();
    progress_barrier();
}

/* ---- the threads ---- */

static atomic_int ndone = 0;
static atomic_int nreleased = 0;
static int order[64];
static atomic_int norder = 0;
static atomic_int off_thread = 0;
static pthread_t progress_id;
static atomic_int have_id = 0;

static void note_id(int sd, short args, void *cbdata)
{
    (void) sd;
    (void) args;
    (void) cbdata;
    progress_id = pthread_self();
    atomic_store(&have_id, 1);
}

static void note_work(void *arg)
{
    order[atomic_fetch_add(&norder, 1)] = (int) (intptr_t) arg;
}
static void note_done(void *arg)
{
    (void) arg;
    if (!pthread_equal(pthread_self(), progress_id)) {
        atomic_fetch_add(&off_thread, 1);
    }
    atomic_fetch_add(&ndone, 1);
}
static void note_release(void *arg)
{
    (void) arg;
    atomic_fetch_add(&nreleased, 1);
}

static void test_threads(void)
{
    static pmix_shift_caddy_t cd;
    bool ordered = true;
    int n;

    PMIX_THREADSHIFT(&cd, note_id);
    (void) wait_for(&have_id, 1, 5.0);

    report("fixture: a user's thread is held", hold(USER_A, PMIX_USER_WORKER_FILES));
    (void) pmix_user_worker_submit(USER_B, PMIX_USER_WORKER_FILES, note_work, note_done,
                                   note_release, (void *) (intptr_t) 100);
    report("one user's work is done while another's thread is held", wait_for(&ndone, 1, 5.0));
    (void) pmix_user_worker_submit(USER_A, PMIX_USER_WORKER_SAMPLES, note_work, note_done,
                                   note_release, (void *) (intptr_t) 101);
    report("...and so is the same user's other kind of work", wait_for(&ndone, 2, 5.0));
    for (n = 0; n < 32; n++) {
        (void) pmix_user_worker_submit(USER_A, PMIX_USER_WORKER_FILES, note_work, note_done,
                                       note_release, (void *) (intptr_t) n);
    }
    usleep(50000);
    report("the held user's own work waits its turn", 2 == atomic_load(&ndone));
    let_go();
    report("...and is all done once the thread is let go",
           wait_for(&ndone, 34, 5.0) && wait_for(&nreleased, 34, 5.0));
    for (n = 0; n < 32; n++) {
        ordered = ordered && n == order[n + 2];
    }
    report("...in the order it was given", ordered);
}

/* ---- gates, on the progress thread ---- */

static atomic_int gate_let_go = 0;

typedef struct {
    pmix_event_t ev;
    int which;
    int early; /* let go before the progress thread could know of the work */
    atomic_int over;
} gate_test_t;

static void gate_fn(void *cbdata)
{
    (void) cbdata;
    atomic_fetch_add(&gate_let_go, 1);
}
static void drop_gate(void *arg)
{
    pmix_user_gate_drop((pmix_user_gate_t *) arg);
}
static void nop(void *arg)
{
    (void) arg;
}

static void do_gate(int sd, short args, void *cbdata)
{
    gate_test_t *t = (gate_test_t *) cbdata;
    pmix_user_gate_t *gate;
    (void) sd;
    (void) args;

    gate = pmix_user_gate_open(gate_fn, NULL);
    if (1 == t->which) {
        /* two pieces of work of two users */
        pmix_user_gate_hold(gate);
        (void) pmix_user_worker_submit(USER_A, PMIX_USER_WORKER_FILES, nop, drop_gate, NULL,
                                       gate);
        pmix_user_gate_hold(gate);
        (void) pmix_user_worker_submit(USER_B, PMIX_USER_WORKER_FILES, nop, drop_gate, NULL,
                                       gate);
    } else if (3 == t->which) {
        /* what that user's thread has done, and we have yet to hear of */
        (void) pmix_user_worker_submit(USER_A, PMIX_USER_WORKER_FILES, nop, nop, NULL, NULL);
        (void) pmix_user_worker_submit(USER_A, PMIX_USER_WORKER_FILES, nop, NULL, NULL, NULL);
        /* nobody has to hear of the second, so the first is what is left */
        while (1 < pmix_user_worker_count(true)) {
            usleep(1000);
        }
        pmix_user_worker_flush(USER_A, PMIX_USER_WORKER_FILES, gate);
        t->early = atomic_load(&gate_let_go);
        pmix_user_gate_close(gate);
        t->early += atomic_load(&gate_let_go);
        atomic_store(&t->over, 1);
        return;
    } else if (2 == t->which) {
        /* whatever that user's thread is doing now */
        pmix_user_worker_flush(USER_A, PMIX_USER_WORKER_FILES, gate);
    }
    pmix_user_gate_close(gate);
    atomic_store(&t->over, 1);
}

static int gate_early;

static bool run_gate(int which)
{
    gate_test_t t;
    bool over;

    memset(&t, 0, sizeof(t));
    t.which = which;
    atomic_store(&gate_let_go, 0);
    PMIX_THREADSHIFT(&t, do_gate);
    over = wait_for(&t.over, 1, 5.0);
    gate_early = t.early;
    return over;
}

static void test_gates(void)
{
    double t0;

    (void) run_gate(0);
    report("a gate nothing holds is let go when it is closed", 1 == atomic_load(&gate_let_go));
    (void) run_gate(1);
    report("a gate is let go when the last work holding it is over",
           wait_for(&gate_let_go, 1, 5.0));
    (void) run_gate(2);
    report("a flush of a user with nothing under way holds nothing",
           1 == atomic_load(&gate_let_go));
    report("a flush waits for work that is done until that is known",
           run_gate(3) && 0 == gate_early && wait_for(&gate_let_go, 1, 5.0));

    (void) hold(USER_A, PMIX_USER_WORKER_FILES);
    t0 = now_s();
    (void) run_gate(1);
    usleep(300000);
    report("a gate waits for work that is held", 0 == atomic_load(&gate_let_go));
    report("...for runas_timeout and no longer",
           wait_for(&gate_let_go, 1, 5.0) && 0.8 <= now_s() - t0 && now_s() - t0 < 3.0);
    let_go();
    report("...and only once", 1 == atomic_load(&gate_let_go));
}

/* ---- the server calls ---- */

static atomic_int called = 0;
static bool file_there_at_call;
static char watch[1024];
static off_t size_at_call;

static void note_call(void)
{
    struct stat buf;

    file_there_at_call = (0 == stat(watch, &buf));
    size_at_call = file_there_at_call ? buf.st_size : -1;
    atomic_fetch_add(&called, 1);
}

static void op_cb(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
    note_call();
}

static bool make_file(const char *path)
{
    FILE *fp = fopen(path, "w");

    if (NULL == fp) {
        return false;
    }
    fclose(fp);
    return true;
}

static pmix_status_t reg_job(const char *name, const char *dir)
{
    pmix_info_t info[4];
    uint32_t one = 1, uid = geteuid(), gid = getegid();
    pmix_status_t rc;
    pmix_nspace_t ns;
    pmix_proc_t proc;
    size_t n, ninfo = 3;

    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_GRPID, &gid, PMIX_UINT32);
    if (NULL != dir) {
        PMIX_INFO_LOAD(&info[3], PMIX_IOF_OUTPUT_TO_DIRECTORY, dir, PMIX_STRING);
        ninfo = 4;
    }
    PMIX_LOAD_NSPACE(ns, name);
    rc = PMIx_server_register_nspace(ns, 1, info, ninfo, NULL, NULL);
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_LOAD_PROCID(&proc, name, 0);
        rc = PMIx_server_register_client(&proc, uid, gid, NULL, NULL, NULL);
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            rc = PMIX_SUCCESS;
        }
    }
    return rc;
}

/* What a connected client of the job would be, with "watch" registered for
 * cleanup when it leaves; or the job's own cleanup */
typedef struct {
    pmix_event_t ev;
    const char *name;
    bool for_peer;
    pmix_peer_t *peer;
    bool lost;
    atomic_int over;
} setup_t;

static void do_setup(int sd, short args, void *cbdata)
{
    setup_t *t = (setup_t *) cbdata;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_cleanup_file_t *cf;
    (void) sd;
    (void) args;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, t->name)) {
            nptr = ns;
        }
    }
    cf = PMIX_NEW(pmix_cleanup_file_t);
    cf->path = strdup(watch);
    cf->uid = geteuid();
    cf->gid = getegid();
    if (t->for_peer) {
        memcpy(&nptr->compat, &pmix_globals.mypeer->nptr->compat, sizeof(nptr->compat));
        t->peer = PMIX_NEW(pmix_peer_t);
        PMIX_RETAIN(nptr);
        t->peer->nptr = nptr;
        t->peer->info = (pmix_rank_info_t *) pmix_list_get_first(&nptr->ranks);
        PMIX_RETAIN(t->peer->info);
        PMIX_SET_PEER_TYPE(t->peer, PMIX_PROC_CLIENT);
        t->peer->index = pmix_pointer_array_add(&pmix_server_globals.clients, t->peer);
        t->peer->info->peerid = t->peer->index;
        ++t->peer->info->proc_cnt;
        pmix_list_append(&t->peer->epilog.cleanup_files, &cf->super);
    } else {
        pmix_list_append(&nptr->epilog.cleanup_files, &cf->super);
    }
    atomic_store(&t->over, 1);
}

static bool setup(setup_t *t, const char *name, bool for_peer)
{
    memset(t, 0, sizeof(*t));
    t->name = name;
    t->for_peer = for_peer;
    snprintf(watch, sizeof(watch), "%s/%s.cleanup", base, name);
    atomic_store(&called, 0);
    if (PMIX_SUCCESS != reg_job(name, NULL) || !make_file(watch)) {
        return false;
    }
    PMIX_THREADSHIFT(t, do_setup);
    return wait_for(&t->over, 1, 5.0);
}

/* the call has been made with this user's thread held: does everything else
 * go on, and the answer come at the timeout? */
static void check_held(const char *what, double t0)
{
    char msg[256];
    double took;

    progress_barrier();
    took = now_s() - t0;
    snprintf(msg, sizeof(msg), "%s: the progress thread does not wait", what);
    report(msg, took < 0.5 && 0 == atomic_load(&called));
    snprintf(msg, sizeof(msg), "%s: the answer comes at runas_timeout", what);
    report(msg, wait_for(&called, 1, 5.0) && 0.8 <= now_s() - t0 && now_s() - t0 < 3.0);
}

static void test_deregister_nspace(void)
{
    pmix_nspace_t ns;
    setup_t t;
    double t0;

    report("deregister_nspace: fixture", setup(&t, "uw-ns1", false));
    PMIX_LOAD_NSPACE(ns, "uw-ns1");
    PMIx_server_deregister_nspace(ns, op_cb, NULL);
    report("deregister_nspace: the callback comes after the job's cleanup",
           wait_for(&called, 1, 5.0) && !file_there_at_call);

    report("deregister_nspace: fixture", setup(&t, "uw-ns2", false));
    PMIX_LOAD_NSPACE(ns, "uw-ns2");
    (void) hold(geteuid(), PMIX_USER_WORKER_FILES);
    t0 = now_s();
    PMIx_server_deregister_nspace(ns, op_cb, NULL);
    check_held("deregister_nspace", t0);
    report("deregister_nspace: the cleanup had not been done", file_there_at_call);
    let_go();
    report("deregister_nspace: ...and is done all the same", 0 != access(watch, F_OK));
    report("deregister_nspace: ...with one callback", 1 == atomic_load(&called));

    /* the form that blocks */
    report("deregister_nspace: fixture", setup(&t, "uw-ns3", false));
    PMIX_LOAD_NSPACE(ns, "uw-ns3");
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    report("deregister_nspace: without a callback it returns after the cleanup",
           0 != access(watch, F_OK));
}

static void test_deregister_client(void)
{
    pmix_proc_t proc;
    pmix_nspace_t ns;
    setup_t t;
    double t0;

    report("deregister_client: fixture", setup(&t, "uw-cl1", true));
    PMIX_LOAD_PROCID(&proc, "uw-cl1", 0);
    PMIx_server_deregister_client(&proc, op_cb, NULL);
    report("deregister_client: the callback comes after the client's cleanup",
           wait_for(&called, 1, 5.0) && !file_there_at_call);
    PMIX_LOAD_NSPACE(ns, "uw-cl1");
    PMIx_server_deregister_nspace(ns, NULL, NULL);

    report("deregister_client: fixture", setup(&t, "uw-cl2", true));
    PMIX_LOAD_PROCID(&proc, "uw-cl2", 0);
    (void) hold(geteuid(), PMIX_USER_WORKER_FILES);
    t0 = now_s();
    PMIx_server_deregister_client(&proc, op_cb, NULL);
    check_held("deregister_client", t0);
    let_go();
    report("deregister_client: the cleanup is done all the same", 0 != access(watch, F_OK));
    PMIX_LOAD_NSPACE(ns, "uw-cl2");
    PMIx_server_deregister_nspace(ns, NULL, NULL);
}

/* the host's side of PMIx_Finalize */
static pmix_status_t client_finalized(const pmix_proc_t *proc, void *server_object,
                                      pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    (void) proc;
    (void) server_object;
    (void) cbfunc;
    (void) cbdata;
    note_call();
    return PMIX_OPERATION_SUCCEEDED;
}

static void do_finalize(int sd, short args, void *cbdata)
{
    setup_t *t = (setup_t *) cbdata;
    pmix_cmd_t cmd = PMIX_FINALIZE_CMD;
    pmix_ptl_hdr_t hdr;
    pmix_buffer_t *buf;
    pmix_status_t rc;
    (void) sd;
    (void) args;

    memset(&hdr, 0, sizeof(hdr));
    hdr.tag = PMIX_PTL_TAG_DYNAMIC;
    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, t->peer, buf, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS == rc) {
        pmix_server_message_handler((struct pmix_peer_t *) t->peer, &hdr, buf, NULL);
    }
    PMIX_RELEASE(buf);
    atomic_store(&t->over, 1);
}

static void test_client_finalize(void)
{
    pmix_proc_t proc;
    pmix_nspace_t ns;
    setup_t t;
    double t0;

    report("finalize: fixture", setup(&t, "uw-fin1", true));
    atomic_store(&t.over, 0);
    PMIX_THREADSHIFT(&t, do_finalize);
    report("finalize: the host is told after the client's cleanup",
           wait_for(&called, 1, 5.0) && !file_there_at_call);
    progress_barrier();
    PMIX_LOAD_NSPACE(ns, "uw-fin1");
    PMIx_server_deregister_nspace(ns, NULL, NULL);

    report("finalize: fixture", setup(&t, "uw-fin2", true));
    (void) hold(geteuid(), PMIX_USER_WORKER_FILES);
    atomic_store(&t.over, 0);
    t0 = now_s();
    PMIX_THREADSHIFT(&t, do_finalize);
    check_held("finalize", t0);
    let_go();
    PMIX_LOAD_NSPACE(ns, "uw-fin2");
    PMIx_server_deregister_nspace(ns, NULL, NULL);

    /* the host takes the rank back while its cleanup is under way */
    report("finalize: fixture", setup(&t, "uw-fin3", true));
    (void) hold(geteuid(), PMIX_USER_WORKER_FILES);
    atomic_store(&t.over, 0);
    PMIX_THREADSHIFT(&t, do_finalize);
    progress_barrier();
    PMIX_LOAD_PROCID(&proc, "uw-fin3", 0);
    PMIx_server_deregister_client(&proc, NULL, NULL);
    let_go();
    progress_barrier();
    report("finalize: a host that has deregistered the client is not told it finalized",
           0 == atomic_load(&called));
    PMIX_LOAD_NSPACE(ns, "uw-fin3");
    PMIx_server_deregister_nspace(ns, NULL, NULL);
}

/* the peer's connection closes, with nothing said */
static void do_lose(int sd, short args, void *cbdata)
{
    setup_t *t = (setup_t *) cbdata;
    int sv[2];
    (void) sd;
    (void) args;

    if (0 == socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        close(sv[1]);
        (void) fcntl(sv[0], F_SETFL, O_NONBLOCK);
        t->peer->sd = sv[0];
        t->lost = pmix_ptl_base_reap_if_closed(t->peer);
    }
    atomic_store(&t->over, 1);
}

static bool lose(setup_t *t)
{
    atomic_store(&t->over, 0);
    PMIX_THREADSHIFT(t, do_lose);
    return wait_for(&t->over, 1, 5.0) && t->lost;
}

static atomic_int nlost = 0;
static bool file_there_at_loss;

static void loss_hdlr(size_t id, pmix_status_t status, const pmix_proc_t *source,
                      pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(id, status, source, info, ninfo, results, nresults);
    file_there_at_loss = (0 == access(watch, F_OK));
    atomic_fetch_add(&nlost, 1);
    cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
}

/* A client's connection closes, and its cleanup takes a while. Whoever is
 * told that the client is gone is told after the cleanup */
static void test_lost_connection(void)
{
    pmix_status_t code = PMIX_ERR_LOST_CONNECTION, hdlr;
    int saved = pmix_util_runas_timeout;
    pmix_proc_t proc;
    pmix_nspace_t ns;
    char msg[256];
    const char *name;
    setup_t t;
    int k;

    /* nothing here is to be let go by the timeout */
    pmix_util_runas_timeout = 60;
    hdlr = PMIx_Register_event_handler(&code, 1, NULL, 0, loss_hdlr, NULL, NULL);

    for (k = 0; k < 2; k++) {
        name = (0 == k) ? "uw-lost1" : "uw-lost2";
        report("lost connection: fixture", setup(&t, name, true) &&
               hold(geteuid(), PMIX_USER_WORKER_FILES) && lose(&t));
        PMIX_LOAD_PROCID(&proc, name, 0);
        PMIX_LOAD_NSPACE(ns, name);
        if (0 == k) {
            PMIx_server_deregister_client(&proc, op_cb, NULL);
        } else {
            PMIx_server_deregister_nspace(ns, op_cb, NULL);
        }
        progress_barrier();
        snprintf(msg, sizeof(msg), "lost connection: deregistering the %s waits for its cleanup",
                 (0 == k) ? "client" : "job");
        report(msg, 0 == atomic_load(&called));
        let_go();
        report("lost connection: ...and is over after it",
               wait_for(&called, 1, 20.0) && !file_there_at_call);
        if (0 == k) {
            PMIx_server_deregister_nspace(ns, NULL, NULL);
        }
    }
    progress_barrier();
    report("lost connection: a host that has deregistered the client is not told of it",
           0 == atomic_load(&nlost));

    report("lost connection: fixture", setup(&t, "uw-lost3", true) &&
           hold(geteuid(), PMIX_USER_WORKER_FILES) && lose(&t) && 0 <= hdlr);
    /* longer than a loss waits for others to be reported with it */
    usleep(1000000 * (unsigned) (pmix_globals.event_window.tv_sec + 1));
    report("lost connection: it is not reported during the cleanup", 0 == atomic_load(&nlost));
    let_go();
    report("lost connection: ...but after it",
           wait_for(&nlost, 1, 20.0) && !file_there_at_loss);
    PMIX_LOAD_NSPACE(ns, "uw-lost3");
    PMIx_server_deregister_nspace(ns, NULL, NULL);

    /* it had asked to finalize */
    report("finalize: fixture", setup(&t, "uw-fin4", true) &&
           hold(geteuid(), PMIX_USER_WORKER_FILES));
    PMIX_THREADSHIFT(&t, do_finalize);
    progress_barrier();
    PMIX_THREADSHIFT(&t, do_finalize);
    progress_barrier();
    report("finalize: a client that asked twice waits for its cleanup",
           0 == atomic_load(&called));
    report("finalize: its connection closes", lose(&t));
    progress_barrier();
    report("finalize: ...and the host is told at once, one time", 1 == atomic_load(&called));
    let_go();
    pmix_test_user_work_wait();
    progress_barrier();
    report("finalize: ...and not again after the cleanup",
           1 == atomic_load(&called) && 0 != access(watch, F_OK));
    report("finalize: a client that finalized is not reported lost", 1 == atomic_load(&nlost));
    PMIX_LOAD_NSPACE(ns, "uw-fin4");
    PMIx_server_deregister_nspace(ns, NULL, NULL);

    if (0 <= hdlr) {
        PMIx_Deregister_event_handler((size_t) hdlr, NULL, NULL);
    }
    pmix_util_runas_timeout = saved;
}

#define NLINES 2000

static void test_output(void)
{
    char dir[600], line[] = "0123456789abcde\n";
    pmix_byte_object_t bo;
    pmix_proc_t src;
    pmix_nspace_t ns;
    size_t backlog = pmix_iof_writer_backlog;
    double t0, first = 0.0;
    int n;

    snprintf(dir, sizeof(dir), "%s/out", base);
    snprintf(watch, sizeof(watch), "%s/uw-out/rank.0/stdout", dir);
    atomic_store(&called, 0);
    report("output: fixture", PMIX_SUCCESS == reg_job("uw-out", dir));
    PMIX_LOAD_PROCID(&src, "uw-out", 0);
    bo.bytes = line;
    bo.size = 16;
    (void) hold(geteuid(), PMIX_USER_WORKER_FILES);
    /* the limit for other users' files: it does not apply to our own */
    pmix_iof_writer_backlog = 100;
    t0 = now_s();
    for (n = 0; n < NLINES; n++) {
        (void) PMIx_server_IOF_deliver(&src, PMIX_FWD_STDOUT_CHANNEL, &bo, NULL, 0, NULL, NULL);
        if (0 == n) {
            progress_barrier();
            first = now_s() - t0;
        }
    }
    progress_barrier();
    report("output: a file that cannot be opened yet does not hold the progress thread",
           first < 0.5 && 0 != access(watch, F_OK));
    atomic_store(&holding, 0);
    PMIX_LOAD_NSPACE(ns, "uw-out");
    PMIx_server_deregister_nspace(ns, op_cb, NULL);
    report("output: the job is over once its file holds all it wrote, and nothing was dropped",
           wait_for(&called, 1, 5.0) && NLINES * 16 == size_at_call);
    pmix_iof_writer_backlog = backlog;
}

/* PMIx_server_setup_application and the user's own Open MPI parameter file */
static atomic_int nparams = 0;

static void setup_cb(pmix_status_t status, pmix_info_t info[], size_t ninfo, void *cbdata,
                     pmix_op_cbfunc_t cbfunc, void *cbdata2)
{
    size_t n;
    (void) cbdata;

    for (n = 0; PMIX_SUCCESS == status && n < ninfo; n++) {
        if (PMIX_ENVAR == info[n].value.type &&
            0 == strcmp(info[n].value.data.envar.envar, "OMPI_MCA_user_work_ut")) {
            atomic_fetch_add(&nparams, 1);
        }
    }
    note_call();
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, cbdata2);
    }
}

static void test_setup_application(void)
{
    static pmix_info_t info[2];
    char path[1024];
    pmix_nspace_t ns;
    double t0;
    FILE *fp;

    setenv("HOME", base, 1);
    snprintf(path, sizeof(path), "%s/.openmpi", base);
    (void) mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/.openmpi/mca-params.conf", base);
    fp = fopen(path, "w");
    if (NULL == fp) {
        report("setup_application: fixture", false);
        return;
    }
    fprintf(fp, "user_work_ut = 1\n");
    fclose(fp);
    PMIX_INFO_LOAD(&info[0], PMIX_PROGRAMMING_MODEL, "ompi", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_SETUP_APP_ENVARS, NULL, PMIX_BOOL);

    PMIX_LOAD_NSPACE(ns, "uw-app");
    atomic_store(&called, 0);
    (void) hold(geteuid(), PMIX_USER_WORKER_FILES);
    t0 = now_s();
    (void) PMIx_server_setup_application(ns, info, 2, setup_cb, NULL);
    check_held("setup_application", t0);
    report("setup_application: ...without the file, which was not read",
           0 == atomic_load(&nparams));
    let_go();

    atomic_store(&called, 0);
    (void) PMIx_server_setup_application(ns, info, 2, setup_cb, NULL);
    report("setup_application: the user's next job has what the file sets",
           wait_for(&called, 1, 5.0) && 1 == atomic_load(&nparams));
    atomic_store(&called, 0);
    (void) PMIx_server_setup_application(ns, info, 2, setup_cb, NULL);
    report("setup_application: ...and so has the one after",
           wait_for(&called, 1, 5.0) && 2 == atomic_load(&nparams));
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
}

static void test_idle(void)
{
    double t0 = now_s();

    pmix_test_user_work_wait();
    while (0 < pmix_user_worker_count(false) && now_s() - t0 < 15.0) {
        usleep(50000);
    }
    report("a thread with nothing to do ends", 0 == pmix_user_worker_count(false));
}

int main(void)
{
    static pmix_server_module_t mymodule = {0};
    const char *tmp = getenv("TMPDIR");
    char cmd[600];
    pmix_status_t rc;
    double t0, took;
    int before;

    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stdout, "user_work: one user's work and everybody else\n");
    snprintf(base, sizeof(base), "%s/userwork.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }
    mymodule.client_finalized = client_finalized;
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    pmix_util_runas_timeout = 1;

    test_threads();
    test_gates();
    test_deregister_nspace();
    test_deregister_client();
    test_client_finalize();
    test_lost_connection();
    test_output();
    test_setup_application();
    test_idle();

    /* three users' threads held, with more behind each */
    (void) hold(USER_A, PMIX_USER_WORKER_FILES);
    (void) hold(USER_B, PMIX_USER_WORKER_FILES);
    (void) hold(USER_C, PMIX_USER_WORKER_SAMPLES);
    atomic_store(&ndone, 0);
    before = atomic_load(&nreleased);
    (void) pmix_user_worker_submit(USER_A, PMIX_USER_WORKER_FILES, note_work, note_done,
                                   note_release, NULL);
    (void) pmix_user_worker_submit(USER_B, PMIX_USER_WORKER_FILES, note_work, note_done,
                                   note_release, NULL);
    t0 = now_s();
    rc = PMIx_server_finalize();
    took = now_s() - t0;
    report("server finalize waits runas_timeout once, not once per user",
           PMIX_SUCCESS == rc && 0.8 <= took && took < 1.9);
    report("...and lets go of what it did not wait for",
           0 == atomic_load(&ndone) && before + 2 == atomic_load(&nreleased));
    report("no work was reported done off the progress thread", 0 == atomic_load(&off_thread));
    atomic_store(&holding, 0);

    snprintf(cmd, sizeof(cmd), "rm -rf %s", base);
    if (0 != system(cmd)) {
        fprintf(stderr, "could not remove %s\n", base);
    }
    fprintf(stdout, "user_work: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
