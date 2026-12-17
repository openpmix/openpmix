/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * A scheduler starts itself, so one given no namespace and rank asks the
 * server for an identity, as a tool does, and is known by the one the
 * host gives it. One given a namespace and rank keeps them. One given a
 * namespace with no valid rank - PMIX_RANK_WILDCARD, PMIX_RANK_UNDEF or
 * PMIX_RANK_INVALID - keeps the namespace and is given a rank in it by
 * the server, which it reads back: rank 0, the namespace being new. So
 * does a plain tool - connecting at PMIx_tool_init, or attaching after an
 * init told not to connect, which takes the event-driven connect.
 *
 * A server of our own runs here; each scheduler connects to it by its URI
 * at PMIx_tool_init, in a child forked before any PMIx call, one after the
 * other, and reports through its exit status whether it connected under
 * the name expected. A scheduler sets up a listener of its own and writes
 * its rendezvous file; both go in a scratch directory, given as the
 * system and server tmpdirs. An alarm makes a scheduler that never
 * returns a failure, not a hung "make check".
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/mca/ptl/base/base.h"

#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SERVER_NSPACE   "sched_id.server"
#define ASSIGNED_NSPACE "sched_id.assigned"
#define OWN_NSPACE      "sched_id.own"
#define WILD_NSPACE     "sched_id.wild"
#define UNDEF_NSPACE    "sched_id.undef"
#define INVALID_NSPACE  "sched_id.invalid"
#define TOOL_NSPACE     "sched_id.tool"
#define ATTACH_NSPACE   "sched_id.attach"

/* a scheduler's exit status */
#define SCHED_AS_EXPECTED 0
#define SCHED_NO_INIT     1 // PMIx_tool_init failed
#define SCHED_WRONG_NAME  2 // connected, under another name
#define SCHED_REFUSED     3 // PMIx_tool_init failed with PMIX_ERR_BAD_PARAM

/* what connects */
#define AS_SCHEDULER 0
#define AS_TOOL      1 // a plain tool, at PMIx_tool_init
#define AS_ATTACH    2 // a plain tool, by PMIx_tool_attach_to_server after init

typedef struct {
    const char *name;
    int as;
    const char *nspace; // given a namespace of its own...
    pmix_rank_t rank;   // ...and this rank
    int expect;
    pid_t pid;
    int uri; // our end of its pipe
} sched_t;

static sched_t scheds[] = {
    {"a scheduler given no name is given the host's", AS_SCHEDULER, NULL, 0, SCHED_AS_EXPECTED,
     0, -1},
    {"a scheduler given a name keeps it", AS_SCHEDULER, OWN_NSPACE, 0, SCHED_AS_EXPECTED, 0, -1},
    {"a scheduler given a namespace and PMIX_RANK_WILDCARD keeps the namespace and is given "
     "rank 0",
     AS_SCHEDULER, WILD_NSPACE, PMIX_RANK_WILDCARD, SCHED_AS_EXPECTED, 0, -1},
    {"...and given PMIX_RANK_UNDEF", AS_SCHEDULER, UNDEF_NSPACE, PMIX_RANK_UNDEF,
     SCHED_AS_EXPECTED, 0, -1},
    {"...and given PMIX_RANK_INVALID", AS_SCHEDULER, INVALID_NSPACE, PMIX_RANK_INVALID,
     SCHED_AS_EXPECTED, 0, -1},
    {"a tool given a namespace and PMIX_RANK_INVALID keeps the namespace and is given rank 0",
     AS_TOOL, TOOL_NSPACE, PMIX_RANK_INVALID, SCHED_AS_EXPECTED, 0, -1},
    {"...and attaching after init with PMIX_RANK_WILDCARD", AS_ATTACH, ATTACH_NSPACE,
     PMIX_RANK_WILDCARD, SCHED_AS_EXPECTED, 0, -1},
};
#define NSCHEDS (sizeof(scheds) / sizeof(scheds[0]))

static char scratch[256];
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

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    PMIX_LOAD_PROCID(&proc, ASSIGNED_NSPACE, 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected_fn
};

/* the scheduler half - runs in a child, which has made no PMIx call yet */
static int run_sched(const sched_t *s, int urifd)
{
    pmix_proc_t myproc;
    pmix_info_t info[6];
    pmix_rank_t rank = s->rank;
    pmix_status_t rc;
    char uri[2048];
    bool flag = true;
    size_t ninfo = 4, k;
    ssize_t n;
    int ret;

    n = read(urifd, uri, sizeof(uri) - 1);
    if (0 >= n) {
        /* the server never started */
        return SCHED_NO_INIT;
    }
    uri[n] = '\0';
    alarm(60);

    if (AS_ATTACH == s->as) {
        PMIX_INFO_LOAD(&info[0], PMIX_TOOL_DO_NOT_CONNECT, &flag, PMIX_BOOL);
    } else {
        PMIX_INFO_LOAD(&info[0], PMIX_SERVER_URI, uri, PMIX_STRING);
    }
    flag = (AS_SCHEDULER == s->as);
    PMIX_INFO_LOAD(&info[1], PMIX_SERVER_SCHEDULER, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_SYSTEM_TMPDIR, scratch, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_SERVER_TMPDIR, scratch, PMIX_STRING);
    if (NULL != s->nspace) {
        PMIX_INFO_LOAD(&info[4], PMIX_TOOL_NSPACE, s->nspace, PMIX_STRING);
        PMIX_INFO_LOAD(&info[5], PMIX_TOOL_RANK, &rank, PMIX_PROC_RANK);
        ninfo = 6;
    }
    rc = PMIx_tool_init(&myproc, info, ninfo);
    for (k = 0; k < ninfo; k++) {
        PMIX_INFO_DESTRUCT(&info[k]);
    }
    if (PMIX_ERR_BAD_PARAM == rc) {
        return SCHED_REFUSED;
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  scheduler: PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return SCHED_NO_INIT;
    }
    if (AS_ATTACH == s->as) {
        PMIX_INFO_LOAD(&info[0], PMIX_SERVER_URI, uri, PMIX_STRING);
        rc = PMIx_tool_attach_to_server(&myproc, NULL, info, 1);
        PMIX_INFO_DESTRUCT(&info[0]);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "  tool: PMIx_tool_attach_to_server failed: %s\n",
                    PMIx_Error_string(rc));
            PMIx_tool_finalize();
            return SCHED_NO_INIT;
        }
        /* the rank it was given is the one PMIx_Get reports for it too:
         * its PMIX_PROCID, and the PMIX_RANK of its namespace */
        {
            pmix_info_t ptr;
            pmix_value_t *idval = NULL, *rkval = NULL;
            pmix_proc_t mine;
            pmix_status_t rc2;

            PMIX_INFO_LOAD(&ptr, PMIX_GET_POINTER_VALUES, NULL, PMIX_BOOL);
            rc = PMIx_Get(NULL, PMIX_PROCID, &ptr, 1, &idval);
            PMIX_LOAD_PROCID(&mine, myproc.nspace, PMIX_RANK_INVALID);
            rc2 = PMIx_Get(&mine, PMIX_RANK, &ptr, 1, &rkval);
            PMIX_INFO_DESTRUCT(&ptr);
            if (PMIX_SUCCESS != rc || PMIX_SUCCESS != rc2 || NULL == idval || NULL == rkval ||
                myproc.rank != idval->data.proc->rank || myproc.rank != rkval->data.rank) {
                fprintf(stderr, "  tool: PMIx_Get gave %s and %s\n", PMIx_Error_string(rc),
                        PMIx_Error_string(rc2));
                PMIx_tool_finalize();
                return SCHED_WRONG_NAME;
            }
        }
    }
    if (PMIx_Check_nspace(myproc.nspace, (NULL != s->nspace) ? s->nspace : ASSIGNED_NSPACE) &&
        0 == myproc.rank) {
        ret = SCHED_AS_EXPECTED;
    } else {
        fprintf(stderr, "  scheduler: connected as %s.%u\n", myproc.nspace, myproc.rank);
        ret = SCHED_WRONG_NAME;
    }
    PMIx_tool_finalize();
    return ret;
}

/* fork a scheduler before any PMIx call, so it does not inherit an
 * initialized library. The ones started before it are not its to hold
 * open: their pipes must reach end-of-file when we close ours */
static bool start_sched(size_t n)
{
    sched_t *s = &scheds[n];
    int uripipe[2];
    size_t k;

    if (0 != pipe(uripipe)) {
        return false;
    }
    fflush(stdout);
    s->pid = fork();
    if (0 > s->pid) {
        return false;
    }
    if (0 == s->pid) {
        for (k = 0; k < n; k++) {
            close(scheds[k].uri);
        }
        close(uripipe[1]);
        _exit(run_sched(s, uripipe[0]));
    }
    close(uripipe[0]);
    s->uri = uripipe[1];
    return true;
}

/* hand the scheduler the URI and reap it. A NULL uri releases one whose
 * server never started */
static void run_one(sched_t *s, const char *uri)
{
    char detail[64];
    int status = 0;

    if (NULL != uri && (ssize_t) strlen(uri) != write(s->uri, uri, strlen(uri))) {
        uri = NULL;
    }
    close(s->uri);
    waitpid(s->pid, &status, 0);
    if (NULL == uri) {
        return;
    }
    if (WIFSIGNALED(status)) {
        snprintf(detail, sizeof(detail), "the scheduler died on signal %d", WTERMSIG(status));
    } else {
        snprintf(detail, sizeof(detail), "outcome %d, expected %d", WEXITSTATUS(status),
                 s->expect);
    }
    report(s->name, WIFEXITED(status) && s->expect == WEXITSTATUS(status), detail);
}

static int scratch_rm(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    PMIX_HIDE_UNUSED_PARAMS(st, flag, ftw);
    return remove(path);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_info_t sinfo[4];
    char *uri = NULL;
    const char *tmp;
    bool flag = true;
    size_t n;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== a scheduler's or tool's identity ===\n\n");

    tmp = getenv("TMPDIR");
    snprintf(scratch, sizeof(scratch), "%s/sched_id.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(scratch)) {
        fprintf(stderr, "could not make a scratch directory\n");
        return 1;
    }
    for (n = 0; n < NSCHEDS; n++) {
        if (!start_sched(n)) {
            fprintf(stderr, "could not start the schedulers\n");
            return 1;
        }
    }

    PMIX_INFO_LOAD(&sinfo[0], PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&sinfo[1], PMIX_SERVER_NSPACE, SERVER_NSPACE, PMIX_STRING);
    PMIX_INFO_LOAD(&sinfo[2], PMIX_SYSTEM_TMPDIR, scratch, PMIX_STRING);
    PMIX_INFO_LOAD(&sinfo[3], PMIX_SERVER_TMPDIR, scratch, PMIX_STRING);
    rc = PMIx_server_init(&mymodule, sinfo, 4);
    for (n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&sinfo[n]);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        for (n = 0; n < NSCHEDS; n++) {
            run_one(&scheds[n], NULL);
        }
        (void) nftw(scratch, scratch_rm, 16, FTW_DEPTH | FTW_PHYS);
        return 1;
    }

    /* white-box: read the local socket's URI off its listener */
    uri = pmix_ptl_base.local_listener.uri;
    report("the server published its URI", NULL != uri, "the listener has no URI");
    for (n = 0; n < NSCHEDS; n++) {
        run_one(&scheds[n], uri);
    }

    PMIx_server_finalize();
    (void) nftw(scratch, scratch_rm, 16, FTW_DEPTH | FTW_PHYS);
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
