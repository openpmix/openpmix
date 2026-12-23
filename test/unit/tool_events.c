/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * The events a self-started tool generated leave the server's cache with
 * the tool.
 *
 * A server keeps recent events for processes that register later. Those a
 * self-started tool generated are dropped when the tool leaves, so that a
 * process that registers afterwards is not given them. Checked here:
 *
 *   - an event a connected tool raised is cached while it stays;
 *   - it is dropped when the tool finalizes, and when its connection
 *     closes without that;
 *   - an event the server raised naming the tool as its source is kept;
 *   - one still being processed when the tool goes is not cached, but the
 *     outcome of an invitation the tool led is.
 *
 * The tools are forked before any PMIx call, so neither side inherits an
 * initialized library.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/class/pmix_hotel.h"
#include "src/event/pmix_event.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define TOOL_EVENT   (PMIX_EXTERNAL_ERR_BASE - 11)
#define SERVER_EVENT (PMIX_EXTERNAL_ERR_BASE - 12)

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    fprintf(stdout, "  %s: %s\n", passed ? "PASS" : "FAIL", name);
    fflush(stdout);
    if (passed) {
        ++npass;
    } else {
        ++nfail;
    }
}

/* each tool is given a namespace of its own, in the order they connect */
static int nconnected = 0;

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    char name[64];
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    snprintf(name, sizeof(name), "tool-events-%d", nconnected++);
    PMIX_LOAD_PROCID(&proc, name, 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected_fn
};

/* ---- the tool, in a child that has made no PMIx call yet ---- */

typedef struct {
    pid_t pid;
    int uri[2];
    int ready[2];
    int go[2];
} child_t;

static int run_tool(child_t *c, bool finalize)
{
    char uri[2048], b = 'r';
    ssize_t n;
    pmix_proc_t me;
    pmix_info_t info;
    pmix_status_t rc;

    n = read(c->uri[0], uri, sizeof(uri) - 1);
    if (0 >= n) {
        return 1;
    }
    uri[n] = '\0';
    PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
    rc = PMIx_tool_init(&me, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  tool: init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    rc = PMIx_Notify_event(TOOL_EVENT, &me, PMIX_RANGE_SESSION, NULL, 0, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(stderr, "  tool: notify failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    if (1 != write(c->ready[1], &b, 1) || 1 != read(c->go[0], &b, 1)) {
        return 1;
    }
    if (finalize) {
        PMIx_tool_finalize();
    }
    return 0;
}

static int start_tool(child_t *c, bool finalize)
{
    if (0 != pipe(c->uri) || 0 != pipe(c->ready) || 0 != pipe(c->go)) {
        return -1;
    }
    c->pid = fork();
    if (0 == c->pid) {
        close(c->uri[1]);
        close(c->ready[0]);
        close(c->go[1]);
        _exit(run_tool(c, finalize));
    }
    close(c->uri[0]);
    close(c->ready[1]);
    close(c->go[0]);
    return (0 > c->pid) ? -1 : 0;
}

/* ---- looking at the cache, on the progress thread ---- */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_proc_t source;
    pmix_status_t code;
    int count;
    bool connected;
} look_t;

static void do_look(int sd, short args, void *cbdata)
{
    look_t *lk = (look_t *) cbdata;
    pmix_notify_caddy_t *ncd;
    int i;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    lk->count = 0;
    for (i = 0; i < pmix_globals.max_events; i++) {
        pmix_hotel_knock(&pmix_globals.notifications, i, (void **) &ncd);
        if (NULL != ncd && lk->code == ncd->status &&
            PMIx_Check_procid(&lk->source, &ncd->source)) {
            ++lk->count;
        }
    }
    lk->connected = pmix_server_tool_connected(&lk->source);
    PMIX_WAKEUP_THREAD(&lk->lock);
}

static int cached(const char *nspace, pmix_status_t code, bool *connected)
{
    look_t lk;

    memset(&lk, 0, sizeof(lk));
    PMIX_CONSTRUCT_LOCK(&lk.lock);
    PMIX_LOAD_PROCID(&lk.source, nspace, 0);
    lk.code = code;
    PMIX_THREADSHIFT(&lk, do_look);
    PMIX_WAIT_THREAD(&lk.lock);
    PMIX_DESTRUCT_LOCK(&lk.lock);
    if (NULL != connected) {
        *connected = lk.connected;
    }
    return lk.count;
}

/* one tool's life: it connects and raises an event, the server raises one
 * naming it, and it leaves */
static void check_tool(child_t *c, const char *nspace, const char *uri, const char *how)
{
    char b = 'g', msg[128];
    pmix_proc_t proc;
    bool connected = true;
    int i, status;

    if ((ssize_t) strlen(uri) != write(c->uri[1], uri, strlen(uri)) ||
        1 != read(c->ready[0], &b, 1)) {
        report("the tool connected and raised its event", 0);
        return;
    }
    PMIX_LOAD_PROCID(&proc, nspace, 0);
    PMIx_Notify_event(SERVER_EVENT, &proc, PMIX_RANGE_LOCAL, NULL, 0, NULL, NULL);
    for (i = 0; i < 100 && (1 != cached(nspace, TOOL_EVENT, NULL) ||
                            1 != cached(nspace, SERVER_EVENT, NULL)); i++) {
        usleep(20000);
    }
    report("a connected tool's event is cached", 1 == cached(nspace, TOOL_EVENT, NULL));

    if (1 != write(c->go[1], &b, 1)) {
        report("the tool was told to leave", 0);
        return;
    }
    for (i = 0; i < 250 && connected; i++) {
        (void) cached(nspace, TOOL_EVENT, &connected);
        if (connected) {
            usleep(20000);
        }
    }
    snprintf(msg, sizeof(msg), "a tool that %s has left", how);
    report(msg, !connected);
    report("...and its event has left the cache", 0 == cached(nspace, TOOL_EVENT, NULL));
    report("...but not the event the server raised about it",
           1 == cached(nspace, SERVER_EVENT, NULL));
    waitpid(c->pid, &status, 0);
    report("the tool ran without error", WIFEXITED(status) && 0 == WEXITSTATUS(status));
}

/* ---- a tool that goes while its event is being processed ---- */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *peer;
    pmix_status_t code;
    pmix_status_t status;
} raise_t;

static void do_raise(int sd, short args, void *cbdata)
{
    raise_t *r = (raise_t *) cbdata;
    pmix_info_t *info = NULL;
    size_t ninfo = 0;
    pmix_proc_t source;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_LOAD_PROCID(&source, r->peer->info->pname.nspace, r->peer->info->pname.rank);
    r->status = pmix_server_add_requester_id(r->peer, &info, &ninfo);
    if (PMIX_SUCCESS == r->status) {
        r->status = pmix_server_notify_event_for_peer(r->peer, r->code, &source,
                                                      PMIX_RANGE_LOCAL, info, ninfo, NULL,
                                                      NULL);
    }
    PMIX_INFO_FREE(info, ninfo);
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t raise_as(pmix_peer_t *peer, pmix_status_t code)
{
    raise_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.peer = peer;
    r.code = code;
    PMIX_THREADSHIFT(&r, do_raise);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
    return r.status;
}

static void check_gone(void)
{
    static const char gone[] = "tool-events-gone";
    pmix_peer_t *peer;

    /* the server's list of connections does not hold this one */
    peer = PMIX_NEW(pmix_peer_t);
    peer->nptr = PMIX_NEW(pmix_namespace_t);
    peer->nptr->nspace = strdup(gone);
    peer->nptr->self_started = true;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->pname.nspace = strdup(gone);
    peer->info->pname.rank = 0;
    peer->info->uid = geteuid();
    peer->info->gid = getegid();

    report("an event is raised for a tool that has gone",
           PMIX_SUCCESS == raise_as(peer, TOOL_EVENT) &&
           PMIX_SUCCESS == raise_as(peer, PMIX_GROUP_CONSTRUCT_ABORT));
    /* both are ahead of this look on the progress thread */
    report("...and is not cached", 0 == cached(gone, TOOL_EVENT, NULL));
    report("...but the outcome of an invitation it led is",
           1 == cached(gone, PMIX_GROUP_CONSTRUCT_ABORT, NULL));
    PMIX_RELEASE(peer);
}

int main(int argc, char **argv)
{
    child_t leaves, drops;
    pmix_info_t info;
    pmix_status_t rc;
    char *uri;
    bool flag = true;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== a departed tool's events ===\n\n");
    if (0 != start_tool(&leaves, true) || 0 != start_tool(&drops, false)) {
        fprintf(stderr, "could not start the tools\n");
        return 1;
    }
    PMIX_INFO_LOAD(&info, PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    rc = PMIx_server_init(&mymodule, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* the TCP listener's address when there is one, else the local
     * socket's */
    uri = (NULL != pmix_ptl_base.listener.uri) ? pmix_ptl_base.listener.uri
                                               : pmix_ptl_base.local_listener.uri;
    if (NULL == uri) {
        report("the server has an address", 0);
    } else {
        check_tool(&leaves, "tool-events-0", uri, "finalized");
        check_tool(&drops, "tool-events-1", uri, "closed its connection");
    }
    check_gone();
    PMIx_server_finalize();

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
