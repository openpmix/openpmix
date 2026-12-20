/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * PMIX_SERVER_UID: a tool connects only to a server running as the uid
 * it names, or as one of the uids a list of them names.
 *
 * A server of our own runs here; tools connect to it by its URI, at
 * PMIx_tool_init and by PMIx_tool_attach_to_server. Each names a uid, or
 * a list, for the server: one naming our own, which the server runs as,
 * is connected to; one that does not is refused with
 * PMIX_ERR_INVALID_CRED - a server of our own uid is one a tool takes
 * without the attribute, so the refusal is the attribute's alone. A list
 * that names no uids is refused with PMIX_ERR_BAD_PARAM before any
 * connection is made.
 *
 * Each tool runs in a child forked before any PMIx call, one after the
 * other, and reports its connect's outcome through its exit status; an
 * alarm makes a tool that never returns a failure, not a hung "make
 * check".
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/mca/ptl/base/base.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SERVER_NSPACE "server_uid.server"

/* a tool's exit status: how its connect came out */
#define TOOL_CONNECTED   0
#define TOOL_NO_INIT     1  // PMIx_tool_init, unconnected, failed
#define TOOL_WRONG_USER  2  // PMIX_ERR_INVALID_CRED
#define TOOL_BAD_PARAM   3  // PMIX_ERR_BAD_PARAM
#define TOOL_OTHER       4  // anything else

typedef enum {
    UID_OURS,      // the uid the server runs as
    UID_OTHER,     // another
    UID_LIST_OURS, // a list naming it among others
    UID_LIST_OTHER,// a list of others
    UID_BADLIST    // a string that is no list of uids
} uid_case_t;

typedef struct {
    const char *name;
    bool attach;
    uid_case_t uid;
    int expect;
    pid_t pid;
    int uri; // our end of its pipe
} tool_t;

static tool_t tools[] = {
    {"init: a server of the uid named is connected to", false, UID_OURS, TOOL_CONNECTED, 0, -1},
    {"init: a server of another uid is refused", false, UID_OTHER, TOOL_WRONG_USER, 0, -1},
    {"init: a list naming the uid is connected to", false, UID_LIST_OURS, TOOL_CONNECTED, 0, -1},
    {"init: a list not naming it is refused", false, UID_LIST_OTHER, TOOL_WRONG_USER, 0, -1},
    {"init: a string that is no list of uids is refused", false, UID_BADLIST, TOOL_BAD_PARAM, 0,
     -1},
    {"attach: a server of the uid named is connected to", true, UID_OURS, TOOL_CONNECTED, 0, -1},
    {"attach: a server of another uid is refused", true, UID_OTHER, TOOL_WRONG_USER, 0, -1},
    {"attach: a list naming the uid is connected to", true, UID_LIST_OURS, TOOL_CONNECTED, 0, -1},
    {"attach: a list not naming it is refused", true, UID_LIST_OTHER, TOOL_WRONG_USER, 0, -1},
    {"attach: a string that is no list of uids is refused", true, UID_BADLIST, TOOL_BAD_PARAM, 0,
     -1},
};
#define NTOOLS (sizeof(tools) / sizeof(tools[0]))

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

static int ntools = 0;

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    char ns[64];
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    snprintf(ns, sizeof(ns), "server_uid.tool.%d", ntools++);
    PMIX_LOAD_PROCID(&proc, ns, 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected_fn
};

static int outcome(pmix_status_t rc)
{
    if (PMIX_SUCCESS == rc) {
        return TOOL_CONNECTED;
    }
    if (PMIX_ERR_INVALID_CRED == rc) {
        return TOOL_WRONG_USER;
    }
    if (PMIX_ERR_BAD_PARAM == rc) {
        return TOOL_BAD_PARAM;
    }
    fprintf(stderr, "  tool: connect returned %s\n", PMIx_Error_string(rc));
    return TOOL_OTHER;
}

static void load_uid(pmix_info_t *info, uid_case_t which)
{
    uint32_t u32 = (uint32_t) geteuid();
    char list[64];

    if (UID_BADLIST == which) {
        PMIX_INFO_LOAD(info, PMIX_SERVER_UID, "1,,2", PMIX_STRING);
        return;
    }
    if (UID_LIST_OURS == which || UID_LIST_OTHER == which) {
        snprintf(list, sizeof(list), "%lu,%lu", (unsigned long) u32 + 1,
                 (unsigned long) u32 + ((UID_LIST_OURS == which) ? 0 : 2));
        PMIX_INFO_LOAD(info, PMIX_SERVER_UID, list, PMIX_STRING);
        return;
    }
    if (UID_OTHER == which) {
        u32 += 1;
    }
    PMIX_INFO_LOAD(info, PMIX_SERVER_UID, &u32, PMIX_UINT32);
}

/* the tool half - runs in a child, which has made no PMIx call yet */
static int run_tool(const tool_t *t, int urifd)
{
    pmix_proc_t myproc, server;
    pmix_info_t tinfo[2], ainfo[3];
    pmix_status_t rc;
    char uri[2048];
    bool flag = true;
    ssize_t n;
    int ret;

    n = read(urifd, uri, sizeof(uri) - 1);
    if (0 >= n) {
        /* the server never started */
        return TOOL_NO_INIT;
    }
    uri[n] = '\0';
    alarm(60);

    if (t->attach) {
        PMIX_INFO_LOAD(&tinfo[0], PMIX_TOOL_DO_NOT_CONNECT, &flag, PMIX_BOOL);
        rc = PMIx_tool_init(&myproc, tinfo, 1);
        PMIX_INFO_DESTRUCT(&tinfo[0]);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "  tool: PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
            return TOOL_NO_INIT;
        }
        PMIX_INFO_LOAD(&ainfo[0], PMIX_SERVER_URI, uri, PMIX_STRING);
        PMIX_INFO_LOAD(&ainfo[1], PMIX_PRIMARY_SERVER, &flag, PMIX_BOOL);
        load_uid(&ainfo[2], t->uid);
        rc = PMIx_tool_attach_to_server(NULL, &server, ainfo, 3);
        PMIX_INFO_DESTRUCT(&ainfo[0]);
        PMIX_INFO_DESTRUCT(&ainfo[1]);
        PMIX_INFO_DESTRUCT(&ainfo[2]);
        ret = outcome(rc);
        PMIx_tool_finalize();
        return ret;
    }

    PMIX_INFO_LOAD(&tinfo[0], PMIX_SERVER_URI, uri, PMIX_STRING);
    load_uid(&tinfo[1], t->uid);
    rc = PMIx_tool_init(&myproc, tinfo, 2);
    PMIX_INFO_DESTRUCT(&tinfo[0]);
    PMIX_INFO_DESTRUCT(&tinfo[1]);
    ret = outcome(rc);
    if (PMIX_SUCCESS == rc) {
        PMIx_tool_finalize();
    }
    return ret;
}

/* fork a tool before any PMIx call, so it does not inherit an initialized
 * library. The tools started before it are not its to hold open: their
 * pipes must reach end-of-file when we close ours */
static bool start_tool(size_t n)
{
    tool_t *t = &tools[n];
    int uripipe[2];
    size_t k;

    if (0 != pipe(uripipe)) {
        return false;
    }
    fflush(stdout);
    t->pid = fork();
    if (0 > t->pid) {
        return false;
    }
    if (0 == t->pid) {
        for (k = 0; k < n; k++) {
            close(tools[k].uri);
        }
        close(uripipe[1]);
        _exit(run_tool(t, uripipe[0]));
    }
    close(uripipe[0]);
    t->uri = uripipe[1];
    return true;
}

/* hand the tool the URI and reap it. A NULL uri releases a tool whose
 * server never started */
static void run_one(tool_t *t, const char *uri)
{
    char detail[64];
    int status = 0;

    if (NULL != uri && (ssize_t) strlen(uri) != write(t->uri, uri, strlen(uri))) {
        uri = NULL;
    }
    close(t->uri);
    waitpid(t->pid, &status, 0);
    if (NULL == uri) {
        return;
    }
    if (WIFSIGNALED(status)) {
        snprintf(detail, sizeof(detail), "the tool died on signal %d", WTERMSIG(status));
    } else {
        snprintf(detail, sizeof(detail), "outcome %d, expected %d", WEXITSTATUS(status),
                 t->expect);
    }
    report(t->name, WIFEXITED(status) && t->expect == WEXITSTATUS(status), detail);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_info_t sinfo[2];
    char *uri = NULL;
    bool flag = true;
    size_t n;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== PMIX_SERVER_UID ===\n\n");

    for (n = 0; n < NTOOLS; n++) {
        if (!start_tool(n)) {
            fprintf(stderr, "could not start the tools\n");
            return 1;
        }
    }

    PMIX_INFO_LOAD(&sinfo[0], PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&sinfo[1], PMIX_SERVER_NSPACE, SERVER_NSPACE, PMIX_STRING);
    rc = PMIx_server_init(&mymodule, sinfo, 2);
    PMIX_INFO_DESTRUCT(&sinfo[0]);
    PMIX_INFO_DESTRUCT(&sinfo[1]);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        for (n = 0; n < NTOOLS; n++) {
            run_one(&tools[n], NULL);
        }
        return 1;
    }

    /* white-box: read the local socket's URI off its listener */
    uri = pmix_ptl_base.local_listener.uri;
    report("the server published its URI", NULL != uri, "the listener has no URI");
    for (n = 0; n < NTOOLS; n++) {
        run_one(&tools[n], uri);
    }

    PMIx_server_finalize();
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
