/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit test for the parts of the tool API that a single, unconnected tool
 * can exercise on its own: the identity it publishes, the state of its
 * server list before anything has been attached, and the argument
 * handling of the entry points.
 *
 * The tool comes up with PMIX_TOOL_DO_NOT_CONNECT, so it self-assigns an
 * identity of "<hostname>:<pid>" rank 0, points its "server" back at
 * itself, and needs no launcher or rendezvous - which keeps this inside
 * "make check".
 *
 * Two of the properties checked here were broken.
 *
 * PMIx_Get(NULL, PMIX_PROCID) and PMIx_Get(NULL, PMIX_RANK) are answered
 * out of pmix_globals.myidval / myrankval when the caller asks for
 * PMIX_GET_POINTER_VALUES - the library hands back a pointer to those
 * pre-built values rather than allocating. pmix_rte_init creates them
 * carrying a NULL nspace and PMIX_RANK_INVALID, and it is each role's job
 * to fill them in once its identity is settled. src/client did; src/tool
 * never did, so a tool asking for its own process ID that way got
 * garbage, silently and only on that one code path.
 *
 * PMIx_tool_set_server with PMIX_WAIT_FOR_CONNECTION is required to poll
 * for the named server "up to any specified PMIX_TIMEOUT", where a zero
 * or absent timeout means never time out. The retry budget was loaded
 * from the timeout directly, so with no timeout it started at zero, the
 * first retry decremented it below zero, and the call reported failure
 * without ever having waited - and reported it as PMIX_ERR_NOT_FOUND
 * rather than the documented PMIX_ERR_TIMEOUT.
 *
 * A peer the tool makes its server with PMIx_tool_set_server is a server
 * of its own from then on, whichever way the connection was made: a
 * launcher the tool started connects back to it as a client, and the tool
 * then makes it its server over that connection. What only a server sends
 * - events, IOF, store updates - is taken from such a peer alone, so it
 * has to be marked as one (peer->upstream).
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int npass = 0;
static int nfail = 0;

/* an empty module is enough: nothing here calls through it, and the
 * point is whether the library accepts one at all */
static pmix_server_module_t mymodule = {0};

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

/* A malformed directive must be refused, not dereferenced. This has to
 * run in a CHILD: PMIx_tool_init does not unwind, and a failed one leaves
 * the one-time-init latch set, so a process that has tried a bad init
 * cannot then do a good one. Exit codes: 0 = refused with
 * PMIX_ERR_BAD_PARAM, 1 = accepted, 2 = some other error. A crash shows
 * up as a signal, which is the case that used to happen. */
static int bad_directive_child(const char *key)
{
    pmix_proc_t myproc;
    pmix_info_t binfo;
    pmix_status_t rc;
    bool flag = true;

    /* the key names a string; hand it a bool instead */
    PMIX_INFO_LOAD(&binfo, key, &flag, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &binfo, 1);
    if (PMIX_SUCCESS == rc) {
        PMIx_tool_finalize();
        return 1;
    }
    return (PMIX_ERR_BAD_PARAM == rc) ? 0 : 2;
}

static void check_bad_directive(const char *key)
{
    pid_t child;
    int status = 0;
    char name[128];

    snprintf(name, sizeof(name), "a malformed %s is refused, not dereferenced", key);
    child = fork();
    if (0 > child) {
        report(name, 0, "fork failed");
        return;
    }
    if (0 == child) {
        _exit(bad_directive_child(key));
    }
    waitpid(child, &status, 0);
    if (!WIFEXITED(status)) {
        report(name, 0, "the tool died on a signal");
    } else if (0 != WEXITSTATUS(status)) {
        report(name, 0, (1 == WEXITSTATUS(status)) ? "init accepted it"
                                                   : "init failed with the wrong status");
    } else {
        report(name, 1, NULL);
    }
}

/* PMIX_TOOL_CONNECT_OPTIONAL covers a connection that was attempted and
 * failed. It does not cover a directive that is malformed: no connection
 * can be attempted with one, so the call itself is in error. Init used to
 * swallow that under "optional" and come up with a self-assigned identity,
 * reporting success for a call that could never have done what was asked.
 *
 * The child reports what init returned, in exit codes of its own: a
 * memory-error detector that ends the child reports one too, and 1 - its
 * usual choice - must not read as a successful init. The tmpdirs point at
 * an empty directory so a regression that fell through to discovery
 * cannot attach to some real server on this node. */
#define OPT_BAD_PARAM 40
#define OPT_SUCCESS   41
#define OPT_OTHER     42
#define OPT_SETUP     43

static int optional_child(const char *key, const char *strval, const int *ival)
{
    pmix_proc_t myproc;
    pmix_info_t info[4];
    pmix_status_t rc;
    bool flag = true;
    char tmpl[] = "/tmp/pmix-toolapi-XXXXXX";
    char *dir;

    dir = mkdtemp(tmpl);
    if (NULL == dir) {
        return OPT_SETUP;
    }
    if (NULL != ival) {
        PMIX_INFO_LOAD(&info[0], key, ival, PMIX_INT);
    } else if (NULL == strval) {
        /* the key names a string or a number; hand it a bool */
        PMIX_INFO_LOAD(&info[0], key, &flag, PMIX_BOOL);
    } else {
        PMIX_INFO_LOAD(&info[0], key, strval, PMIX_STRING);
    }
    PMIX_INFO_LOAD(&info[1], PMIX_TOOL_CONNECT_OPTIONAL, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_SYSTEM_TMPDIR, dir, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_SERVER_TMPDIR, dir, PMIX_STRING);
    rc = PMIx_tool_init(&myproc, info, 4);
    rmdir(dir);
    if (PMIX_SUCCESS == rc) {
        PMIx_tool_finalize();
        return OPT_SUCCESS;
    }
    return (PMIX_ERR_BAD_PARAM == rc) ? OPT_BAD_PARAM : OPT_OTHER;
}

static void run_optional(const char *name, const char *key, const char *strval,
                         const int *ival, int expect)
{
    static const char *outcome[] = {"PMIX_ERR_BAD_PARAM", "PMIX_SUCCESS",
                                    "some other error", "the child could not set up"};
    pid_t child;
    int status = 0;
    char detail[128];

    child = fork();
    if (0 > child) {
        report(name, 0, "fork failed");
        return;
    }
    if (0 == child) {
        _exit(optional_child(key, strval, ival));
    }
    waitpid(child, &status, 0);
    if (!WIFEXITED(status)) {
        report(name, 0, "the tool died on a signal");
    } else if (OPT_BAD_PARAM + expect != WEXITSTATUS(status)) {
        if (OPT_BAD_PARAM <= WEXITSTATUS(status) && OPT_SETUP >= WEXITSTATUS(status)) {
            snprintf(detail, sizeof(detail), "init returned %s",
                     outcome[WEXITSTATUS(status) - OPT_BAD_PARAM]);
        } else {
            snprintf(detail, sizeof(detail), "the tool exited %d without reporting",
                     WEXITSTATUS(status));
        }
        report(name, 0, detail);
    } else {
        report(name, 1, NULL);
    }
}

static void check_optional(const char *name, const char *key, const char *strval,
                           int expect)
{
    run_optional(name, key, strval, NULL, expect);
}

static void check_optional_int(const char *name, const char *key, int ival, int expect)
{
    run_optional(name, key, NULL, &ival, expect);
}

/* A tool that goes on without a server keeps the namespace and rank its
 * caller gave it (PMIX_TOOL_NSPACE, PMIX_TOOL_RANK), and self-assigns
 * "<hostname>:<pid>" rank 0 only when it was given none. Both ways of
 * going on without one - asked not to connect, and an optional connection
 * that found no server - have to agree. The failed optional connection
 * used to self-assign over a given name, so a tool that asked to be
 * "name" was told it was "<hostname>:<pid>" instead. Same child
 * arrangement as above, and for the same reason; the child reports in
 * exit codes of its own. */
#define NAME_KEPT   50
#define NAME_WRONG  51
#define NAME_FAILED 52
#define NAME_SETUP  53
#define GIVEN_NSPACE "tool-api-given"
#define GIVEN_RANK   3

static int name_child(bool optional, bool given)
{
    pmix_proc_t myproc, want;
    pmix_info_t info[5];
    pmix_status_t rc;
    pmix_rank_t rank = GIVEN_RANK;
    bool flag = true;
    size_t n = 0;
    char tmpl[] = "/tmp/pmix-toolapi-XXXXXX";
    char *dir = NULL;
    int ret;

    if (optional) {
        dir = mkdtemp(tmpl);
        if (NULL == dir) {
            return NAME_SETUP;
        }
        PMIX_INFO_LOAD(&info[n++], PMIX_TOOL_CONNECT_OPTIONAL, &flag, PMIX_BOOL);
        PMIX_INFO_LOAD(&info[n++], PMIX_SYSTEM_TMPDIR, dir, PMIX_STRING);
        PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_TMPDIR, dir, PMIX_STRING);
    } else {
        PMIX_INFO_LOAD(&info[n++], PMIX_TOOL_DO_NOT_CONNECT, &flag, PMIX_BOOL);
    }
    if (given) {
        PMIX_INFO_LOAD(&info[n++], PMIX_TOOL_NSPACE, GIVEN_NSPACE, PMIX_STRING);
        PMIX_INFO_LOAD(&info[n++], PMIX_TOOL_RANK, &rank, PMIX_PROC_RANK);
    }
    rc = PMIx_tool_init(&myproc, info, n);
    if (NULL != dir) {
        rmdir(dir);
    }
    if (PMIX_SUCCESS != rc) {
        return NAME_FAILED;
    }
    if (given) {
        PMIX_LOAD_PROCID(&want, GIVEN_NSPACE, GIVEN_RANK);
    } else {
        char ns[PMIX_MAX_NSLEN + 1];

        snprintf(ns, sizeof(ns), "%s:%lu", pmix_globals.hostname, (unsigned long) getpid());
        PMIX_LOAD_PROCID(&want, ns, 0);
    }
    /* what init returned, and who the library thinks it is */
    ret = (PMIX_CHECK_PROCID(&myproc, &want) && myproc.rank == want.rank &&
           PMIX_CHECK_PROCID(&pmix_globals.myid, &want) && pmix_globals.myid.rank == want.rank)
              ? NAME_KEPT
              : NAME_WRONG;
    if (NAME_WRONG == ret) {
        fprintf(stderr, "  tool: wanted %s:%u, init returned %s:%u, the library holds %s:%u\n",
                want.nspace, want.rank, myproc.nspace, myproc.rank, pmix_globals.myid.nspace,
                pmix_globals.myid.rank);
    }
    PMIx_tool_finalize();
    return ret;
}

static void check_name(const char *name, bool optional, bool given)
{
    static const char *outcome[] = {"it was named as expected", "it took the wrong name",
                                    "init failed", "the child could not set up"};
    pid_t child;
    int status = 0;
    char detail[128];

    child = fork();
    if (0 > child) {
        report(name, 0, "fork failed");
        return;
    }
    if (0 == child) {
        _exit(name_child(optional, given));
    }
    waitpid(child, &status, 0);
    if (!WIFEXITED(status)) {
        report(name, 0, "the tool died on a signal");
    } else if (NAME_KEPT <= WEXITSTATUS(status) && NAME_SETUP >= WEXITSTATUS(status)) {
        snprintf(detail, sizeof(detail), "%s", outcome[WEXITSTATUS(status) - NAME_KEPT]);
        report(name, NAME_KEPT == WEXITSTATUS(status), detail);
    } else {
        snprintf(detail, sizeof(detail), "the tool exited %d without reporting",
                 WEXITSTATUS(status));
        report(name, 0, detail);
    }
}

/* An empty PMIX_CONNECTION_ORDER names no preference - it must not take
 * the tool down. The list is split on ',', and PMIx_Argv_split hands back
 * NULL for "" or ",", which connect_to_peer then indexed. Same child
 * arrangement as above, and for the same reason; here the only failure is
 * a signal, since with nothing to connect to the init may legitimately
 * report an error. The tmpdirs point at an empty directory so the search
 * that follows cannot find, and attach to, some real server on this node. */
static int empty_order_child(const char *order)
{
    pmix_proc_t myproc;
    pmix_info_t info[4];
    pmix_status_t rc;
    bool flag = true;
    char tmpl[] = "/tmp/pmix-toolapi-XXXXXX";
    char *dir;

    dir = mkdtemp(tmpl);
    if (NULL == dir) {
        return 2;
    }
    PMIX_INFO_LOAD(&info[0], PMIX_CONNECTION_ORDER, order, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_TOOL_CONNECT_OPTIONAL, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_SYSTEM_TMPDIR, dir, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_SERVER_TMPDIR, dir, PMIX_STRING);
    rc = PMIx_tool_init(&myproc, info, 4);
    if (PMIX_SUCCESS == rc) {
        PMIx_tool_finalize();
    }
    rmdir(dir);
    return 0;
}

static void check_empty_order(const char *order)
{
    pid_t child;
    int status = 0;
    char name[128];

    snprintf(name, sizeof(name), "PMIX_CONNECTION_ORDER=\"%s\" does not crash init", order);
    child = fork();
    if (0 > child) {
        report(name, 0, "fork failed");
        return;
    }
    if (0 == child) {
        _exit(empty_order_child(order));
    }
    waitpid(child, &status, 0);
    if (!WIFEXITED(status)) {
        report(name, 0, "the tool died on a signal");
    } else {
        report(name, 0 == WEXITSTATUS(status), "the child could not set up");
    }
}

/* PMIx_tool_attach_to_server runs the connection on the progress thread,
 * and the wait for a connection file that does not exist yet used to
 * park that thread on a lock only its own event loop could release - a
 * deadlock that took the caller with it. The attach must come back (with
 * an error: there is nothing to attach to), and it must not need the
 * alarm to do it. Child arrangement as above, for the same reason. */
static void attach_alarm(int sig)
{
    (void) sig;
    _exit(3);
}

static int missing_attach_child(void)
{
    pmix_proc_t myproc, server;
    pmix_info_t tinfo, ainfo[2];
    pmix_status_t rc;
    bool optional = false;

    PMIX_INFO_LOAD(&tinfo, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    if (PMIX_SUCCESS != rc) {
        return 2;
    }
    PMIX_INFO_LOAD(&ainfo[0], PMIX_TOOL_ATTACHMENT_FILE,
                   "/nonexistent/pmix-tool-api-attach", PMIX_STRING);
    PMIX_INFO_LOAD(&ainfo[1], PMIX_TOOL_CONNECT_OPTIONAL, &optional, PMIX_BOOL);
    signal(SIGALRM, attach_alarm);
    alarm(8);
    (void) PMIx_tool_attach_to_server(NULL, &server, ainfo, 2);
    alarm(0);
    PMIx_tool_finalize();
    return 0;
}

static void check_missing_attach(void)
{
    const char *name = "attach to a missing, required attachment file returns";
    pid_t child;
    int status = 0;

    child = fork();
    if (0 > child) {
        report(name, 0, "fork failed");
        return;
    }
    if (0 == child) {
        _exit(missing_attach_child());
    }
    waitpid(child, &status, 0);
    if (!WIFEXITED(status)) {
        report(name, 0, "the tool died on a signal");
    } else if (3 == WEXITSTATUS(status)) {
        report(name, 0, "the attach never returned - the progress thread deadlocked");
    } else {
        report(name, 0 == WEXITSTATUS(status), "the child could not set up");
    }
}

/* elapsed seconds between two gettimeofday samples */
static double elapsed(struct timeval *start, struct timeval *end)
{
    return (double) (end->tv_sec - start->tv_sec)
           + ((double) (end->tv_usec - start->tv_usec) / 1000000.0);
}

int main(int argc, char **argv)
{
    pmix_proc_t myproc, bogus;
    pmix_proc_t *servers = NULL;
    size_t nservers = 0;
    pmix_info_t tinfo, dirs[2];
    pmix_value_t *val = NULL;
    pmix_status_t rc;
    struct timeval start, end;
    double secs;
    int itmo = 1;
    (void) argc;
    (void) argv;

    fprintf(stdout, "\n=== tool API unit test ===\n\n");

    /* keep the run hermetic no matter what the caller's environment
     * points at - with DO_NOT_CONNECT we will not dial out, but a
     * half-set identity pair in the environment is a hard error in init */
    unsetenv("PMIX_NAMESPACE");
    unsetenv("PMIX_RANK");
    unsetenv("PMIX_SERVER_URI");
    unsetenv("PMIX_SERVER_URI2");
    unsetenv("PMIX_SERVER_URI3");
    unsetenv("PMIX_SERVER_URI21");
    unsetenv("PMIX_SERVER_URI41");
    unsetenv("PMIX_SERVER_URI51");
    unsetenv("PMIX_LAUNCHER_RNDZ_URI");

    /* the entry points must refuse to run before init rather than
     * dereference the state init would have built */
    rc = PMIx_tool_set_server_module(NULL);
    report("set_server_module before init returns PMIX_ERR_INIT", PMIX_ERR_INIT == rc,
           PMIx_Error_string(rc));
    rc = PMIx_tool_get_servers(&servers, &nservers);
    report("get_servers before init returns PMIX_ERR_INIT", PMIX_ERR_INIT == rc,
           PMIx_Error_string(rc));

    /* these fork, so they must run before we bring the library up */
    check_bad_directive(PMIX_TOOL_NSPACE);
    check_bad_directive(PMIX_SERVER_TMPDIR);
    check_bad_directive(PMIX_SYSTEM_TMPDIR);
    /* these reach pmix_ptl_base_connect_to_peer, which read each one out
     * of the union as a string pointer whatever its type */
    check_bad_directive(PMIX_SERVER_URI);
    check_bad_directive(PMIX_TCP_URI);
    check_bad_directive(PMIX_TOOL_ATTACHMENT_FILE);
    check_bad_directive(PMIX_SERVER_NSPACE);
    check_bad_directive(PMIX_CONNECTION_ORDER);
    check_empty_order("");
    check_empty_order(",");
    check_missing_attach();
    /* a malformed directive fails init even when connecting is optional */
    check_optional("optional init refuses a malformed PMIX_SERVER_URI",
                   PMIX_SERVER_URI, NULL, 0);
    check_optional("optional init refuses a malformed PMIX_TCP_URI",
                   PMIX_TCP_URI, NULL, 0);
    check_optional("optional init refuses a malformed PMIX_TOOL_ATTACHMENT_FILE",
                   PMIX_TOOL_ATTACHMENT_FILE, NULL, 0);
    check_optional("optional init refuses a malformed PMIX_SERVER_NSPACE",
                   PMIX_SERVER_NSPACE, NULL, 0);
    check_optional("optional init refuses a malformed PMIX_CONNECTION_ORDER",
                   PMIX_CONNECTION_ORDER, NULL, 0);
    check_optional("optional init refuses a malformed PMIX_SERVER_PIDINFO",
                   PMIX_SERVER_PIDINFO, NULL, 0);
    check_optional("optional init refuses a PMIX_TIMEOUT that is not a number",
                   PMIX_TIMEOUT, "ten", 0);
    check_optional_int("optional init refuses a negative PMIX_TIMEOUT", PMIX_TIMEOUT, -1, 0);
    check_optional_int("optional init takes a PMIX_TIMEOUT of one second", PMIX_TIMEOUT, 1, 1);
    check_optional("optional init refuses a URI that does not parse",
                   PMIX_SERVER_URI, "not-a-uri", 0);
#if PMIX_ENABLE_LEGACY_SUPPORT
    check_optional("optional init refuses a URI whose address does not parse",
                   PMIX_SERVER_URI, "probe.0;tcp4://not.an.address:1", 0);
#endif
    check_optional("optional init refuses a local URI whose path is not absolute",
                   PMIX_SERVER_URI, "probe.0;usock://not/absolute", 0);
    check_optional("optional init refuses an unknown PMIX_CONNECTION_ORDER entry",
                   PMIX_CONNECTION_ORDER, "PMIX_NOT_AN_ATTRIBUTE", 0);
    check_optional("optional init refuses an order entry that is not a target",
                   PMIX_CONNECTION_ORDER, "PMIX_SERVER_URI", 0);
    check_optional("optional init refuses an order entry with a stray space",
                   PMIX_CONNECTION_ORDER, "PMIX_CONNECT_TO_SCHEDULER, PMIX_CONNECT_TO_SYSTEM", 0);
    /* a valid order is accepted, by attribute name or by string value */
    check_optional("optional init accepts a valid order by attribute name",
                   PMIX_CONNECTION_ORDER, "PMIX_CONNECT_TO_SCHEDULER,PMIX_CONNECT_TO_SYSTEM", 1);
    check_optional("optional init accepts a valid order by string value",
                   PMIX_CONNECTION_ORDER, PMIX_CONNECT_TO_SYSTEM, 1);
    /* ...but a well-formed one that fails to connect is still optional */
    check_name("a tool told not to connect keeps the name it was given", false, true);
    check_name("a tool told not to connect, and given no name, self-assigns one", false, false);
    check_name("a failed optional connection keeps the name the tool was given", true, true);
    check_name("a failed optional connection, given no name, self-assigns one", true, false);
    check_optional("optional init survives a well-formed URI nobody answers",
                   PMIX_SERVER_URI, "probe.0;tcp4://127.0.0.1:1", 1);

    PMIX_INFO_LOAD(&tinfo, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    report("tool init self-assigned an identity", 0 < strlen(myproc.nspace), "empty nspace");

    /* a do-not-connect tool points its server at itself and is not
     * "connected" in the sense the library reports */
    report("do-not-connect tool reports itself as not connected", !PMIx_tool_is_connected(),
           "reported as connected");

    /* ---------------------------------------------------------------
     * identity as reported through the pointer-value fast path
     * --------------------------------------------------------------- */
    PMIX_INFO_LOAD(&dirs[0], PMIX_GET_POINTER_VALUES, NULL, PMIX_BOOL);
    rc = PMIx_Get(NULL, PMIX_PROCID, dirs, 1, &val);
    if (PMIX_SUCCESS != rc || NULL == val) {
        report("PMIx_Get(PMIX_PROCID) with pointer values succeeds", 0,
               PMIx_Error_string(rc));
    } else {
        report("PMIx_Get(PMIX_PROCID) with pointer values succeeds", 1, NULL);
        report("that PROCID carries our own nspace and rank",
               PMIX_PROC == val->type && NULL != val->data.proc
                   && PMIX_CHECK_PROCID(val->data.proc, &myproc),
               "the pre-built value was never filled in by the tool");
        /* the library owns this one - it handed back a pointer to its
         * own static value, so there is nothing to release */
        val = NULL;
    }

    rc = PMIx_Get(NULL, PMIX_RANK, dirs, 1, &val);
    if (PMIX_SUCCESS != rc || NULL == val) {
        report("PMIx_Get(PMIX_RANK) with pointer values succeeds", 0, PMIx_Error_string(rc));
    } else {
        report("PMIx_Get(PMIX_RANK) with pointer values succeeds", 1, NULL);
        report("that RANK is our own rank",
               PMIX_PROC_RANK == val->type && val->data.rank == myproc.rank,
               "the pre-built value was never filled in by the tool");
        val = NULL;
    }
    PMIX_INFO_DESTRUCT(&dirs[0]);

    /* the same two queries taken the ordinary (allocating) way have
     * always worked - check them so a regression in one is told apart
     * from a regression in both */
    rc = PMIx_Get(NULL, PMIX_PROCID, NULL, 0, &val);
    report("PMIx_Get(PMIX_PROCID) without pointer values agrees",
           PMIX_SUCCESS == rc && NULL != val && PMIX_PROC == val->type
               && NULL != val->data.proc && PMIX_CHECK_PROCID(val->data.proc, &myproc),
           PMIx_Error_string(rc));
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
        val = NULL;
    }

    /* ---------------------------------------------------------------
     * the server list of a tool that has not attached to anything
     * --------------------------------------------------------------- */
    rc = PMIx_tool_get_servers(NULL, &nservers);
    report("get_servers with a NULL array pointer is rejected", PMIX_ERR_BAD_PARAM == rc,
           PMIx_Error_string(rc));

    rc = PMIx_tool_get_servers(&servers, &nservers);
    report("get_servers on an unconnected tool reports no servers",
           PMIX_ERR_UNREACH == rc && 0 == nservers, PMIx_Error_string(rc));
    if (NULL != servers) {
        PMIX_PROC_FREE(servers, nservers);
        servers = NULL;
    }

    /* ---------------------------------------------------------------
     * set_server argument handling and wait semantics
     * --------------------------------------------------------------- */
    rc = PMIx_tool_set_server(NULL, NULL, 0);
    report("set_server(NULL) is rejected", PMIX_ERR_BAD_PARAM == rc, PMIx_Error_string(rc));

    /* switching to ourselves is always legal and needs no directives */
    rc = PMIx_tool_set_server(&myproc, NULL, 0);
    report("set_server(self) succeeds", PMIX_SUCCESS == rc, PMIx_Error_string(rc));

    /* a peer that connected to us - a launcher we started, connecting
     * back - made our server */
    {
        pmix_peer_t *lpeer = PMIX_NEW(pmix_peer_t);
        pmix_proc_t lproc;
        int lidx;

        lpeer->info = PMIX_NEW(pmix_rank_info_t);
        lpeer->info->pname.nspace = strdup("tool-api-launcher");
        lpeer->info->pname.rank = 0;
        /* of our own user, as the kernel reported when it connected */
        lpeer->info->uid = geteuid();
        lpeer->info->gid = getegid();
        lpeer->upstream = false;
        lidx = pmix_pointer_array_add(&pmix_server_globals.clients, lpeer);
        PMIX_LOAD_PROCID(&lproc, "tool-api-launcher", 0);
        rc = PMIx_tool_set_server(&lproc, NULL, 0);
        report("set_server to a peer that connected to us succeeds", PMIX_SUCCESS == rc,
               PMIx_Error_string(rc));
        report("...and the peer is a server of ours from then on", lpeer->upstream,
               "not marked upstream - what only a server sends would be dropped");
        rc = PMIx_tool_set_server(&myproc, NULL, 0);
        report("...and set_server(self) switches back from it", PMIX_SUCCESS == rc,
               PMIx_Error_string(rc));
        pmix_pointer_array_set_item(&pmix_server_globals.clients, lidx, NULL);
        PMIX_RELEASE(lpeer);
    }

    /* a server we have never heard of, with no wait requested, fails
     * immediately */
    PMIX_LOAD_PROCID(&bogus, "no-such-server", 0);
    gettimeofday(&start, NULL);
    rc = PMIx_tool_set_server(&bogus, NULL, 0);
    gettimeofday(&end, NULL);
    secs = elapsed(&start, &end);
    report("set_server on an unknown server without a wait fails at once",
           PMIX_ERR_UNREACH == rc && 0.5 > secs, PMIx_Error_string(rc));

    /* asking to wait must actually wait, and must report the expiry as
     * PMIX_ERR_TIMEOUT. One second of budget is consumed in 0.25sec
     * retries, so allow generous slack on the upper bound and require
     * only that it did not return immediately */
    PMIX_INFO_LOAD(&dirs[0], PMIX_WAIT_FOR_CONNECTION, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&dirs[1], PMIX_TIMEOUT, &itmo, PMIX_INT);
    gettimeofday(&start, NULL);
    rc = PMIx_tool_set_server(&bogus, dirs, 2);
    gettimeofday(&end, NULL);
    PMIX_INFO_DESTRUCT(&dirs[0]);
    PMIX_INFO_DESTRUCT(&dirs[1]);
    secs = elapsed(&start, &end);
    report("set_server with PMIX_WAIT_FOR_CONNECTION reports PMIX_ERR_TIMEOUT",
           PMIX_ERR_TIMEOUT == rc, PMIx_Error_string(rc));
    report("...and it waited for the timeout rather than failing at once", 0.5 <= secs,
           "returned immediately - the retry budget was never loaded");

    /* ---------------------------------------------------------------
     * disconnect of something we are not connected to
     * --------------------------------------------------------------- */
    rc = PMIx_tool_disconnect(&bogus);
    report("disconnect from an unknown server reports PMIX_ERR_NOT_FOUND",
           PMIX_ERR_NOT_FOUND == rc, PMIx_Error_string(rc));

    /* an unnamed server is a wildcard to PMIX_CHECK_NSPACE, so it would
     * otherwise drop whichever server the array held first */
    PMIX_LOAD_PROCID(&bogus, NULL, 0);
    rc = PMIx_tool_disconnect(&bogus);
    report("disconnect from an unnamed server is rejected", PMIX_ERR_BAD_PARAM == rc,
           PMIx_Error_string(rc));

    /* a tool may be handed a server module after the fact */
    rc = PMIx_tool_set_server_module(&mymodule);
    report("set_server_module accepted after init", PMIX_SUCCESS == rc, PMIx_Error_string(rc));

    rc = PMIx_tool_finalize();
    report("tool finalized cleanly", PMIX_SUCCESS == rc, PMIx_Error_string(rc));

    /* and the entry points refuse again once the library is down */
    rc = PMIx_tool_get_servers(&servers, &nservers);
    report("get_servers after finalize returns PMIX_ERR_INIT", PMIX_ERR_INIT == rc,
           PMIx_Error_string(rc));

    /* ---------------------------------------------------------------
     * a second cycle has to be able to do everything the first did.
     * The "module has been set" latch is a global that no finalize
     * resets, so a tool that cycles used to be refused its module on
     * every init after the first - while init had already zeroed the
     * table it would be called through.
     * --------------------------------------------------------------- */
    PMIX_INFO_LOAD(&tinfo, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    report("second tool init succeeds", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_tool_set_server_module(&mymodule);
        report("set_server_module accepted again on the second cycle", PMIX_SUCCESS == rc,
               PMIx_Error_string(rc));
        rc = PMIx_tool_finalize();
        report("second tool finalize succeeds", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    }

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
