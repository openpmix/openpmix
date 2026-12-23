/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * A default event handler registered after the last one was deregistered.
 *
 * A process tells its server about the first default handler it registers,
 * and that it has none left when the last is deregistered. The server
 * sends it no events in between. Checked here, with a tool and its server:
 *
 *   - a default handler registered after the only one was deregistered is
 *     given an event the server raises;
 *   - deregistering one of two leaves the other being given events,
 *     whether the one left is in the list of default handlers or was
 *     registered to be run first.
 *
 * The tool is forked before any PMIx call, so neither side inherits an
 * initialized library.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define EVENT(n) (PMIX_EXTERNAL_ERR_BASE - 41 - (n))
#define NSTEPS   3

static const char *steps[NSTEPS] = {
    "a default handler registered after the only one was deregistered gets an event",
    "a default handler still gets events when another is deregistered",
    "a default handler run first still gets events when the others are deregistered"
};

static volatile int got[NSTEPS];

static void handler(size_t id, pmix_status_t status, const pmix_proc_t *source,
                    pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                    pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    int n;
    PMIX_HIDE_UNUSED_PARAMS(id, source, info, ninfo, results, nresults);

    for (n = 0; n < NSTEPS; n++) {
        if (EVENT(n) == status) {
            ++got[n];
        }
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

static pmix_status_t add_default(bool first)
{
    pmix_info_t info;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info, PMIX_EVENT_HDLR_FIRST, NULL, PMIX_BOOL);
    rc = PMIx_Register_event_handler(NULL, 0, &info, first ? 1 : 0, handler, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    return rc;
}

/* the server answers a registration, so once this returns it has dealt with
 * what we sent before - a deregistration is not answered */
static bool settle(int n)
{
    pmix_status_t code = EVENT(NSTEPS + n);

    return 0 <= PMIx_Register_event_handler(&code, 1, NULL, 0, handler, NULL, NULL);
}

/* have the server raise the step's event, and wait for it. A byte each
 * way per step, the tool's saying what came of the last */
static bool raised(int n, int ready, int go)
{
    char b = 'r';
    int i;

    if (!settle(n) || 1 != write(ready, &b, 1) || 1 != read(go, &b, 1)) {
        return false;
    }
    for (i = 0; i < 150 && 0 == got[n]; i++) {
        usleep(20000);
    }
    b = (0 < got[n]) ? 'y' : 'n';
    return 1 == write(ready, &b, 1);
}

static int run_tool(int urifd, int ready, int go)
{
    char uri[2048];
    ssize_t len;
    pmix_proc_t me;
    pmix_info_t info;
    pmix_status_t rc, one, two, first;

    len = read(urifd, uri, sizeof(uri) - 1);
    if (0 >= len) {
        return 1;
    }
    uri[len] = '\0';
    alarm(60);
    PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
    rc = PMIx_tool_init(&me, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  tool: init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* the only one goes, and another comes */
    one = add_default(false);
    if (0 > one || PMIX_SUCCESS != PMIx_Deregister_event_handler((size_t) one, NULL, NULL) ||
        0 > (one = add_default(false)) || !raised(0, ready, go)) {
        return 1;
    }
    /* one of two goes */
    two = add_default(false);
    if (0 > two || PMIX_SUCCESS != PMIx_Deregister_event_handler((size_t) one, NULL, NULL) ||
        !raised(1, ready, go)) {
        return 1;
    }
    /* the last in the list goes, and the one run first is left */
    first = add_default(true);
    if (0 > first || PMIX_SUCCESS != PMIx_Deregister_event_handler((size_t) two, NULL, NULL) ||
        !raised(2, ready, go)) {
        return 1;
    }
    PMIx_tool_finalize();
    return 0;
}

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    PMIX_LOAD_PROCID(&proc, "event-default-tool", 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected_fn
};

int main(int argc, char **argv)
{
    int up[2], ready[2], go[2], n, status = 0, nfail = 0;
    pmix_info_t info;
    pmix_status_t rc;
    pid_t pid;
    char *uri, b;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== default event handlers and the server ===\n\n");
    fflush(stdout);
    signal(SIGPIPE, SIG_IGN);
    if (0 != pipe(up) || 0 != pipe(ready) || 0 != pipe(go) || 0 > (pid = fork())) {
        fprintf(stderr, "could not start the tool\n");
        return 1;
    }
    if (0 == pid) {
        close(up[1]);
        close(ready[0]);
        close(go[1]);
        _exit(run_tool(up[0], ready[1], go[0]));
    }
    close(up[0]);
    close(ready[1]);
    close(go[0]);

    PMIX_INFO_LOAD(&info, PMIX_SERVER_TOOL_SUPPORT, NULL, PMIX_BOOL);
    rc = PMIx_server_init(&mymodule, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    uri = (NULL != pmix_ptl_base.listener.uri) ? pmix_ptl_base.listener.uri
                                               : pmix_ptl_base.local_listener.uri;
    if (NULL == uri || (ssize_t) strlen(uri) != write(up[1], uri, strlen(uri))) {
        fprintf(stdout, "  FAIL: hand the tool the server's address\n");
        ++nfail;
    }
    close(up[1]);
    for (n = 0; n < NSTEPS; n++) {
        b = 'n';
        if (1 == read(ready[0], &b, 1)) {
            PMIx_Notify_event(EVENT(n), &pmix_globals.myid, PMIX_RANGE_LOCAL, NULL, 0, NULL,
                              NULL);
            if (1 != write(go[1], &b, 1) || 1 != read(ready[0], &b, 1)) {
                b = 'n';
            }
        }
        fprintf(stdout, "  %s: %s\n", ('y' == b) ? "PASS" : "FAIL", steps[n]);
        nfail += ('y' == b) ? 0 : 1;
    }
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || 0 != WEXITSTATUS(status)) {
        fprintf(stdout, "  FAIL: the tool ran without error\n");
        ++nfail;
    }
    PMIx_server_finalize();
    fprintf(stdout, "\n%d failed\n", nfail);
    return (0 == nfail) ? 0 : 1;
}
