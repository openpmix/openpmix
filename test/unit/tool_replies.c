/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * The query tools read what their server answers.
 *
 * pps and pquery each ask their server a question and print the
 * answer. What comes back is whatever the host put there, so each tool
 * checks the answer's type - and a data array's element type - before
 * reading it as the type it expected, and copes with a list that splits
 * into nothing.
 *
 * This is a PMIx server whose query upcall answers with the wrong shape:
 * a namespace list of nothing but separators, and a process table that
 * is an array of bytes. Each tool is run against it with --uri, and must
 * exit rather than die on a signal.
 *
 * What a tool prints of the server's answer reaches the user's terminal,
 * so a control character in it is written out as "\xNN" rather than
 * passed through: a namespace name carrying an escape sequence must not
 * appear in pps's output as one.
 *
 * It also records what two of the tools ask of their server: the range
 * pevent sends its event with, and what plookup makes of --wait.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/mca/ptl/base/base.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TOOL_NSPACE "tool-replies-tool"
#define NBYTES      4096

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
    fflush(stdout);
}

/* what the host answers a namespace query with */
static const char *nspace_answer = ",";

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    PMIX_LOAD_PROCID(&proc, TOOL_NSPACE, 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static void release_answer(void *cbdata)
{
    pmix_info_t *info = (pmix_info_t *) cbdata;

    PMIX_INFO_FREE(info, 1);
}

/* a data array of bytes, every one 'A' - read as anything holding a
 * pointer, it is the address 0x4141414141414141 */
static void load_bytes(pmix_info_t *info, const char *key)
{
    pmix_data_array_t darray;
    unsigned char *bytes;

    PMIX_DATA_ARRAY_CONSTRUCT(&darray, NBYTES, PMIX_UINT8);
    bytes = (unsigned char *) darray.array;
    memset(bytes, 'A', NBYTES);
    PMIX_INFO_LOAD(info, key, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
}

/* the "members" of a process set: a number that depends on its name. There
 * is no set of any other name */
static pmix_status_t pset_answer(pmix_query_t *query, pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t *info;
    uint32_t members = 0;
    size_t n;

    for (n = 0; n < query->nqual; n++) {
        if (PMIX_CHECK_KEY(&query->qualifiers[n], PMIX_PSET_NAME) &&
            PMIX_STRING == query->qualifiers[n].value.type) {
            if (0 == strcmp("setA", query->qualifiers[n].value.data.string)) {
                members = 1111;
            } else if (0 == strcmp("setB", query->qualifiers[n].value.data.string)) {
                members = 2222;
            }
        }
    }
    if (0 == members) {
        return PMIX_ERR_NOT_FOUND;
    }
    PMIX_INFO_CREATE(info, 1);
    PMIX_INFO_LOAD(info, PMIX_QUERY_PSET_MEMBERSHIP, &members, PMIX_UINT32);
    cbfunc(PMIX_SUCCESS, info, 1, cbdata, release_answer, info);
    return PMIX_SUCCESS;
}

static pmix_status_t query_fn(pmix_proc_t *proct, pmix_query_t *queries, size_t nqueries,
                              pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t *info;
    const char *key;
    PMIX_HIDE_UNUSED_PARAMS(proct);

    if (0 == nqueries || NULL == queries[0].keys || NULL == queries[0].keys[0]) {
        return PMIX_ERR_BAD_PARAM;
    }
    key = queries[0].keys[0];
    if (0 == strcmp(key, PMIX_QUERY_PSET_MEMBERSHIP)) {
        return pset_answer(&queries[0], cbfunc, cbdata);
    }
    PMIX_INFO_CREATE(info, 1);

    if (0 == strcmp(key, PMIX_QUERY_NAMESPACES)) {
        PMIX_INFO_LOAD(info, key, nspace_answer, PMIX_STRING);
    } else if (0 == strcmp(key, PMIX_QUERY_PROC_TABLE)) {
        load_bytes(info, key);
    } else {
        PMIX_INFO_LOAD(info, key, ",", PMIX_STRING);
    }
    cbfunc(PMIX_SUCCESS, info, 1, cbdata, release_answer, info);
    return PMIX_SUCCESS;
}

/* what the last event was sent with */
static int event_range = -1;
/* and what the host makes of it */
static pmix_status_t event_answer = PMIX_OPERATION_SUCCEEDED;

static pmix_status_t notify_fn(pmix_status_t code, const pmix_proc_t *source,
                               pmix_data_range_t range, pmix_info_t info[], size_t ninfo,
                               pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(source, info, ninfo, cbfunc, cbdata);

    if (PMIX_EVENT_NODE_DOWN != code) {
        return PMIX_OPERATION_SUCCEEDED;
    }
    event_range = range;
    return event_answer;
}

/* what the last lookup asked for */
static char lookup_keys[256];
static bool lookup_waits = false;

static pmix_status_t lookup_fn(const pmix_proc_t *proc, char **keys, const pmix_info_t info[],
                               size_t ninfo, pmix_lookup_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;
    PMIX_HIDE_UNUSED_PARAMS(proc, cbfunc, cbdata);

    lookup_keys[0] = '\0';
    for (n = 0; NULL != keys && NULL != keys[n]; n++) {
        snprintf(lookup_keys + strlen(lookup_keys), sizeof(lookup_keys) - strlen(lookup_keys),
                 "%s ", keys[n]);
    }
    lookup_waits = false;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_WAIT)) {
            /* a count of keys, zero being all of them */
            lookup_waits = (PMIX_INT == info[n].value.type && 0 == info[n].value.data.integer);
        }
    }
    return PMIX_ERR_NOT_FOUND;
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected_fn,
    .query = query_fn,
    .lookup = lookup_fn,
    .notify_event = notify_fn
};

/* run one tool against us and say whether it exited on its own */
static void run_tool(const char *label, const char *uri, const char *tool,
                     const char *arg1, const char *arg2)
{
    char path[1024];
    pid_t pid, r;
    int status = 0, i, fd;
    char detail[128];

    snprintf(path, sizeof(path), "%s/%s/%s", PMIX_TEST_TOOLS_DIR, tool, tool);
    if (0 != access(path, X_OK)) {
        report(label, 0, "tool not built");
        return;
    }
    pid = fork();
    if (0 > pid) {
        report(label, 0, "fork failed");
        return;
    }
    if (0 == pid) {
        fd = open("/dev/null", O_RDWR);
        if (0 <= fd) {
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
        }
        execl(path, tool, "--uri", uri, arg1, arg2, (char *) NULL);
        _exit(126);
    }
    for (i = 0; i < 600; i++) {
        r = waitpid(pid, &status, WNOHANG);
        if (pid == r) {
            break;
        }
        usleep(100000);
    }
    if (600 == i) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        report(label, 0, "timed out");
        return;
    }
    if (WIFSIGNALED(status)) {
        snprintf(detail, sizeof(detail), "died on signal %d", WTERMSIG(status));
        report(label, 0, detail);
    } else if (WIFEXITED(status) && 126 == WEXITSTATUS(status)) {
        report(label, 0, "could not exec the tool");
    } else {
        report(label, 1, NULL);
    }
}

/* run one tool against the server that "how" and "where" name, keeping what
 * it writes to its standard output, and what to its standard error unless
 * told not to, in buf - and what it exits with in tool_exit */
static int tool_exit = -1;
static bool run_tool_at(const char *how, const char *where, const char *tool, bool errors,
                        const char *arg1, const char *arg2, const char *arg3, char *buf,
                        size_t size)
{
    char path[1024], out[] = "/tmp/pmix-tool-replies-XXXXXX";
    pid_t pid;
    int status = 0, i, fd;
    ssize_t got;

    snprintf(path, sizeof(path), "%s/%s/%s", PMIX_TEST_TOOLS_DIR, tool, tool);
    if (0 != access(path, X_OK) || 0 > (fd = mkstemp(out))) {
        return false;
    }
    pid = fork();
    if (0 > pid) {
        close(fd);
        unlink(out);
        return false;
    }
    if (0 == pid) {
        dup2(fd, STDOUT_FILENO);
        dup2(errors ? fd : open("/dev/null", O_WRONLY), STDERR_FILENO);
        execl(path, tool, how, where, arg1, arg2, arg3, (char *) NULL);
        _exit(126);
    }
    for (i = 0; i < 600 && pid != waitpid(pid, &status, WNOHANG); i++) {
        usleep(100000);
    }
    if (600 == i) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    tool_exit = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    got = pread(fd, buf, size - 1, 0);
    buf[(0 < got) ? got : 0] = '\0';
    close(fd);
    unlink(out);
    return (0 < got);
}

static bool run_tool_capture(const char *uri, const char *tool, bool errors, const char *arg1,
                             const char *arg2, const char *arg3, char *buf, size_t size)
{
    return run_tool_at("--uri", uri, tool, errors, arg1, arg2, arg3, buf, size);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_info_t sinfo[2];
    char *uri;
    bool flag = true;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== tools against malformed query answers ===\n\n");

    PMIX_INFO_LOAD(&sinfo[0], PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&sinfo[1], PMIX_SERVER_NSPACE, "tool-replies-server", PMIX_STRING);
    rc = PMIx_server_init(&mymodule, sinfo, 2);
    PMIX_INFO_DESTRUCT(&sinfo[0]);
    PMIX_INFO_DESTRUCT(&sinfo[1]);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* the address the server reports: its TCP listener's when it has
     * one, else its local socket's */
    uri = ((NULL != pmix_ptl_base.listener.uri) ? pmix_ptl_base.listener.uri : pmix_ptl_base.local_listener.uri);
    if (NULL == uri) {
        report("server published its URI", 0, "listener has no URI");
        PMIx_server_finalize();
        return 1;
    }

    nspace_answer = ",";
    run_tool("pquery survives a list that splits into nothing", uri, "pquery",
             PMIX_QUERY_NAMESPACES, NULL);
    run_tool("pps survives a namespace list that splits into nothing", uri, "pps",
             NULL, NULL);

    nspace_answer = "tool-replies-job";
    run_tool("pps survives a process table that is not one", uri, "pps", NULL, NULL);

    {
        static char outbuf[16384];

        nspace_answer = "tool-replies\x1b[2Jjob";
        if (run_tool_capture(uri, "pps", true, NULL, NULL, NULL, outbuf, sizeof(outbuf))) {
            report("pps shows a namespace name's escape character as text",
                   NULL == strchr(outbuf, '\x1b') && NULL != strstr(outbuf, "\\x1b[2Jjob"),
                   "raw escape character in the output");
        } else {
            report("pps shows a namespace name's escape character as text", 0,
                   "could not run pps");
        }
    }

    /* the same key for two sets, and for one that does not exist: each
     * value is printed below its own set's name, with the values that were
     * found printed although one was not */
    {
        static char outbuf[16384];
        const char *a, *b;

        if (!run_tool_capture(uri, "pquery", false, PMIX_QUERY_PSET_MEMBERSHIP "[pmix.pset.nm=setA]",
                              PMIX_QUERY_PSET_MEMBERSHIP "[pmix.pset.nm=none]",
                              PMIX_QUERY_PSET_MEMBERSHIP "[pmix.pset.nm=setB]", outbuf,
                              sizeof(outbuf))) {
            report("pquery prints a repeated key with its qualifiers", 0, "could not run pquery");
        } else {
            a = strstr(outbuf, "PMIX_QUERY_PSET_MEMBERSHIP[PMIX_PSET_NAME=setA]:");
            b = strstr(outbuf, "PMIX_QUERY_PSET_MEMBERSHIP[PMIX_PSET_NAME=setB]:");
            report("pquery prints a repeated key with its qualifiers", NULL != a && NULL != b,
                   outbuf);
            report("pquery prints each value to standard output, below its key",
                   NULL != a && NULL != b && NULL != strstr(a, "1111") &&
                       strstr(a, "1111") < b && NULL != strstr(b, "2222"),
                   outbuf);
        }
    }

    {
        static char outbuf[16384];
        char me[32];

        (void) run_tool_capture(uri, "pevent", true, "PMIX_EVENT_NODE_DOWN", NULL, NULL, outbuf,
                                sizeof(outbuf));
        report("pevent without --range sends to everyone", PMIX_RANGE_GLOBAL == event_range,
               outbuf);
        event_range = -1;
        (void) run_tool_capture(uri, "pevent", true, "--range", "4", "PMIX_EVENT_NODE_DOWN",
                                outbuf, sizeof(outbuf));
        report("pevent sends with the range it is given", PMIX_RANGE_SESSION == event_range,
               outbuf);
        report("pevent exits with zero when the event was sent", 0 == tool_exit, outbuf);
        event_answer = PMIX_ERR_NO_PERMISSIONS;
        (void) run_tool_capture(uri, "pevent", true, "PMIX_EVENT_NODE_DOWN", NULL, NULL, outbuf,
                                sizeof(outbuf));
        report("pevent does not when it was not", 0 < tool_exit, outbuf);
        event_answer = PMIX_OPERATION_SUCCEEDED;

        /* plookup finds its server by pid */
        snprintf(me, sizeof(me), "%lu", (unsigned long) getpid());
        (void) run_tool_at("--pid", me, "plookup", true, "--wait", "key1", "key2", outbuf,
                           sizeof(outbuf));
        report("plookup --wait looks up every key it is given",
               0 == strcmp("key1 key2 ", lookup_keys), lookup_keys);
        report("plookup --wait asks to wait for all of them", lookup_waits, outbuf);
        (void) run_tool_at("--pid", me, "plookup", true, "key1", NULL, NULL, outbuf,
                           sizeof(outbuf));
        report("plookup without --wait does not ask to",
               0 == strcmp("key1 ", lookup_keys) && !lookup_waits, outbuf);
    }

    PMIx_server_finalize();

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
