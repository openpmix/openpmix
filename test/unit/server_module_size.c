/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * How much of a host's pmix_server_module_t the library reads.
 *
 * The structure grows by appending members, so a host built against an
 * earlier release has a smaller one than the library's. The library
 * used to copy it by its own size, reading whatever followed the host's
 * structure as the newer members. Now PMIx_server_init and
 * PMIx_tool_set_server_module are macros that pass the size of the
 * host's structure to PMIx_server_init2 and PMIx_tool_set_server_module2,
 * and the original symbols - which a host built against an earlier
 * release's headers calls - read through client_connected2, which every
 * such host has, and say once which members that leaves out.
 *
 * A smaller module is placed so that it ends at a page that cannot be
 * read: a library that reads past it dies with SIGSEGV, which the parent
 * reports. Each case runs in a child forked before any PMIx call, since
 * the module is taken once per init.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHILD_PASS 0
#define CHILD_FAIL 1

static int npass = 0;
static int nfail = 0;
static char tmpdir[1024];

static pmix_status_t connected2(const pmix_proc_t *proc, void *server_object,
                                pmix_info_t info[], size_t ninfo,
                                pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object, info, ninfo, cbfunc, cbdata);
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_status_t sessctl(const pmix_proc_t *requestor, uint32_t sessionID,
                             const pmix_info_t directives[], size_t ndirs,
                             pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(requestor, sessionID, directives, ndirs, cbfunc, cbdata);
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_status_t resblock(const pmix_proc_t *requestor,
                              pmix_resource_block_directive_t directive, const char *block,
                              const pmix_resource_unit_t *units, size_t nunit,
                              const pmix_info_t *info, size_t ninfo,
                              pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(requestor, directive, block, units, nunit, info, ninfo,
                            cbfunc, cbdata);
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_status_t toolconn2(pmix_info_t *info, size_t ninfo,
                               pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo, cbfunc, cbdata);
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_status_t hostlog2(const pmix_proc_t *client, const pmix_info_t data[], size_t ndata,
                          const pmix_info_t directives[], size_t ndirs,
                          pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(client, data, ndata, directives, ndirs, cbfunc, cbdata);
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_status_t abort2(const pmix_proc_t *proc, void *server_object, int status,
                            const char msg[], pmix_proc_t procs[], size_t nprocs,
                            const pmix_info_t info[], size_t ninfo,
                            pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object, status, msg, procs, nprocs, info, ninfo,
                            cbfunc, cbdata);
    return PMIX_ERR_NOT_SUPPORTED;
}

static int check(const char *what, bool ok)
{
    fprintf(stdout, "    %s: %s\n", ok ? "ok" : "FAILED", what);
    return ok ? CHILD_PASS : CHILD_FAIL;
}

/* Fill client_connected2 and every member after it */
static void fill_from_connected2(pmix_server_module_t *m)
{
    m->client_connected2 = connected2;
    m->session_control = sessctl;
    m->resource_block = resblock;
    m->tool_connected2 = toolconn2;
    m->log2 = hostlog2;
    m->abort2 = abort2;
}

/* What the unsized-module message begins with */
#define UNSIZED_MSG "without saying how large its"

/* Send our stderr down a pipe, and answer the end to read it from */
static int capture_stderr(int *saved)
{
    int p[2];

    fflush(stderr);
    if (0 != pipe(p)) {
        return -1;
    }
    *saved = dup(STDERR_FILENO);
    dup2(p[1], STDERR_FILENO);
    close(p[1]);
    /* the library may hold a copy of the write end, so do not wait for EOF */
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    return p[0];
}

/* Put stderr back, and count how many times what was written held needle */
static int count_captured(int rfd, int saved, const char *needle)
{
    static char buf[65536];
    size_t len = 0;
    ssize_t n;
    int count = 0;
    char *at;

    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    while (len < sizeof(buf) - 1) {
        n = read(rfd, buf + len, sizeof(buf) - 1 - len);
        if (0 < n) {
            len += n;
        } else if (0 > n && EINTR == errno) {
            continue;
        } else {
            break;
        }
    }
    close(rfd);
    buf[len] = '\0';
    for (at = strstr(buf, needle); NULL != at; at = strstr(at + 1, needle)) {
        ++count;
    }
    return count;
}

/* A zeroed module of `size` bytes ending where an unreadable page begins */
static pmix_server_module_t *module_at_page_end(size_t size)
{
    long pg = sysconf(_SC_PAGESIZE);
    char *base;

    base = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (MAP_FAILED == base || 0 != mprotect(base + pg, pg, PROT_NONE)) {
        fprintf(stdout, "    could not set up a guard page\n");
        exit(CHILD_FAIL);
    }
    memset(base, 0, pg);
    return (pmix_server_module_t *) (base + pg - size);
}

static int start_server(pmix_status_t (*init)(pmix_server_module_t *, size_t,
                                              pmix_info_t *, size_t),
                        pmix_server_module_t *m, size_t size)
{
    pmix_info_t info;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info, PMIX_SERVER_TMPDIR, tmpdir, PMIX_STRING);
    if (NULL != init) {
        rc = init(m, size, &info, 1);
    } else {
        /* the original symbol, as a host built against an earlier
         * release's headers calls it */
        rc = (PMIx_server_init)(m, &info, 1);
    }
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    server init failed: %s\n", PMIx_Error_string(rc));
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* the members a host built against v4.0 or v5.0's headers lacks */
static int lacks_newer(int rc)
{
    rc |= check("session_control is NULL", NULL == pmix_host_server.session_control);
    rc |= check("resource_block is NULL", NULL == pmix_host_server.resource_block);
    rc |= check("tool_connected2 is NULL", NULL == pmix_host_server.tool_connected2);
    rc |= check("log2 is NULL", NULL == pmix_host_server.log2);
    rc |= check("abort2 is NULL", NULL == pmix_host_server.abort2);
    return rc;
}

/* a v4.0-sized module, given its size */
static int run_init2_small(void)
{
    size_t size = offsetof(pmix_server_module_t, session_control);
    pmix_server_module_t *m = module_at_page_end(size);
    int rc;

    m->client_connected2 = connected2;
    if (CHILD_PASS != start_server(PMIx_server_init2, m, size)) {
        return CHILD_FAIL;
    }
    rc = check("client_connected2, its last member, was taken",
               connected2 == pmix_host_server.client_connected2);
    rc = lacks_newer(rc);
    PMIx_server_finalize();
    return rc;
}

/* a v4.0-sized module, by the original symbol */
static int run_init_symbol_small(void)
{
    size_t size = offsetof(pmix_server_module_t, session_control);
    pmix_server_module_t *m = module_at_page_end(size);
    int rc;

    m->client_connected2 = connected2;
    if (CHILD_PASS != start_server(NULL, m, 0)) {
        return CHILD_FAIL;
    }
    rc = check("client_connected2, its last member, was taken",
               connected2 == pmix_host_server.client_connected2);
    rc = lacks_newer(rc);
    PMIx_server_finalize();
    return rc;
}

/* a whole module, by the original symbol */
static int run_init_symbol_whole(void)
{
    pmix_server_module_t m;
    int rc;

    memset(&m, 0, sizeof(m));
    fill_from_connected2(&m);
    if (CHILD_PASS != start_server(NULL, &m, 0)) {
        return CHILD_FAIL;
    }
    rc = check("client_connected2 was taken", connected2 == pmix_host_server.client_connected2);
    rc = lacks_newer(rc);
    PMIx_server_finalize();
    return rc;
}

/* the original symbol, twice in one process */
static int run_init_symbol_message(void)
{
    pmix_server_module_t m;
    int saved, rfd, i, count, rc = CHILD_PASS;

    memset(&m, 0, sizeof(m));
    rfd = capture_stderr(&saved);
    if (0 > rfd) {
        return check("stderr was captured", false);
    }
    for (i = 0; i < 2; i++) {
        if (CHILD_PASS != start_server(NULL, &m, 0)) {
            rc = CHILD_FAIL;
            break;
        }
        PMIx_server_finalize();
    }
    count = count_captured(rfd, saved, UNSIZED_MSG);
    fprintf(stdout, "    the message was shown %d time(s)\n", count);
    rc |= check("the message was shown exactly once", 1 == count);
    return rc;
}

/* a whole module, by the macro a host of this release calls */
static int run_init_macro(void)
{
    pmix_server_module_t *m = module_at_page_end(sizeof(pmix_server_module_t));
    pmix_info_t info;
    pmix_status_t prc;
    int rc;

    m->tool_connected2 = toolconn2;
    m->abort2 = abort2;
    PMIX_INFO_LOAD(&info, PMIX_SERVER_TMPDIR, tmpdir, PMIX_STRING);
    prc = PMIx_server_init(m, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != prc) {
        fprintf(stdout, "    PMIx_server_init failed: %s\n", PMIx_Error_string(prc));
        return CHILD_FAIL;
    }
    rc = check("tool_connected2 was taken", toolconn2 == pmix_host_server.tool_connected2);
    rc |= check("abort2, the last member, was taken", abort2 == pmix_host_server.abort2);
    PMIx_server_finalize();
    return rc;
}

/* a size that ends partway into abort2 */
static int run_init2_partial(void)
{
    pmix_server_module_t m;
    int rc;

    memset(&m, 0, sizeof(m));
    m.resource_block = resblock;
    m.abort2 = abort2;
    if (CHILD_PASS != start_server(PMIx_server_init2, &m,
                                   offsetof(pmix_server_module_t, abort2) + 4)) {
        return CHILD_FAIL;
    }
    rc = check("resource_block was taken", resblock == pmix_host_server.resource_block);
    rc |= check("abort2, of which only part was given, is NULL",
                NULL == pmix_host_server.abort2);
    PMIx_server_finalize();
    return rc;
}

/* a module larger than ours, as a host of a later release has */
static int run_init2_larger(void)
{
    size_t size = sizeof(pmix_server_module_t) + 8 * sizeof(void *);
    pmix_server_module_t *m = module_at_page_end(size);
    int rc;

    /* what a later release would have appended */
    memset((char *) m + sizeof(pmix_server_module_t), 0xa5, size - sizeof(*m));
    m->abort2 = abort2;
    if (CHILD_PASS != start_server(PMIx_server_init2, m, size)) {
        return CHILD_FAIL;
    }
    rc = check("abort2 was taken", abort2 == pmix_host_server.abort2);
    PMIx_server_finalize();
    return rc;
}

static int start_tool(void)
{
    pmix_info_t info;
    pmix_proc_t me;
    bool flag = true;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info, PMIX_TOOL_DO_NOT_CONNECT, &flag, PMIX_BOOL);
    rc = PMIx_tool_init(&me, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a tool's v4.0-sized module, by the original symbol */
static int run_tool_symbol_small(void)
{
    size_t size = offsetof(pmix_server_module_t, session_control);
    pmix_server_module_t *m = module_at_page_end(size);
    pmix_status_t prc;
    int rc;

    m->client_connected2 = connected2;
    if (CHILD_PASS != start_tool()) {
        return CHILD_FAIL;
    }
    prc = (PMIx_tool_set_server_module)(m);
    rc = check("the module was accepted", PMIX_SUCCESS == prc);
    rc |= check("client_connected2, its last member, was taken",
                connected2 == pmix_host_server.client_connected2);
    rc = lacks_newer(rc);
    PMIx_tool_finalize();
    return rc;
}

/* a tool's whole module, by the original symbol */
static int run_tool_symbol_whole(void)
{
    pmix_server_module_t m;
    pmix_status_t prc;
    int rc;

    memset(&m, 0, sizeof(m));
    fill_from_connected2(&m);
    if (CHILD_PASS != start_tool()) {
        return CHILD_FAIL;
    }
    prc = (PMIx_tool_set_server_module)(&m);
    rc = check("the module was accepted", PMIX_SUCCESS == prc);
    rc |= check("client_connected2 was taken", connected2 == pmix_host_server.client_connected2);
    rc = lacks_newer(rc);
    PMIx_tool_finalize();
    return rc;
}

/* the original tool symbol, in two tool sessions of one process */
static int run_tool_symbol_message(void)
{
    pmix_server_module_t m;
    int saved, rfd, i, count, rc = CHILD_PASS;

    memset(&m, 0, sizeof(m));
    rfd = capture_stderr(&saved);
    if (0 > rfd) {
        return check("stderr was captured", false);
    }
    for (i = 0; i < 2; i++) {
        if (CHILD_PASS != start_tool()) {
            rc = CHILD_FAIL;
            break;
        }
        if (PMIX_SUCCESS != (PMIx_tool_set_server_module)(&m)) {
            rc = CHILD_FAIL;
        }
        PMIx_tool_finalize();
    }
    count = count_captured(rfd, saved, UNSIZED_MSG);
    fprintf(stdout, "    the message was shown %d time(s)\n", count);
    rc |= check("the module was accepted both times", CHILD_PASS == rc);
    rc |= check("the message was shown exactly once", 1 == count);
    return rc;
}

/* a tool's v4.0-sized module, given its size */
static int run_tool2_small(void)
{
    size_t size = offsetof(pmix_server_module_t, session_control);
    pmix_server_module_t *m = module_at_page_end(size);
    pmix_status_t prc;
    int rc;

    m->client_connected2 = connected2;
    if (CHILD_PASS != start_tool()) {
        return CHILD_FAIL;
    }
    prc = PMIx_tool_set_server_module2(m, size, NULL, 0);
    rc = check("the module was accepted", PMIX_SUCCESS == prc);
    rc |= check("client_connected2, its last member, was taken",
                connected2 == pmix_host_server.client_connected2);
    rc = lacks_newer(rc);
    PMIx_tool_finalize();
    return rc;
}

/* a tool's whole module, by the macro */
static int run_tool_macro(void)
{
    pmix_server_module_t *m = module_at_page_end(sizeof(pmix_server_module_t));
    pmix_status_t prc;
    int rc;

    m->abort2 = abort2;
    if (CHILD_PASS != start_tool()) {
        return CHILD_FAIL;
    }
    prc = PMIx_tool_set_server_module(m);
    rc = check("the module was accepted", PMIX_SUCCESS == prc);
    rc |= check("abort2, the last member, was taken", abort2 == pmix_host_server.abort2);
    PMIx_tool_finalize();
    return rc;
}

static void run_case(const char *name, int (*fn)(void))
{
    pid_t pid;
    int status;

    fprintf(stdout, "%s\n", name);
    fflush(stdout);
    pid = fork();
    if (0 == pid) {
        int rc = fn();
        fflush(stdout);
        _exit(rc);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        fprintf(stdout, "  FAIL: fork or wait failed\n");
        ++nfail;
        return;
    }
    if (WIFEXITED(status) && CHILD_PASS == WEXITSTATUS(status)) {
        fprintf(stdout, "  PASS\n");
        ++npass;
    } else if (WIFSIGNALED(status)) {
        fprintf(stdout, "  FAIL: died on signal %d - read past the module\n",
                WTERMSIG(status));
        ++nfail;
    } else {
        fprintf(stdout, "  FAIL: child status 0x%x\n", status);
        ++nfail;
    }
}

int main(void)
{
    const char *base = getenv("TMPDIR");

    snprintf(tmpdir, sizeof(tmpdir), "%s/pmix-msz-XXXXXX", (NULL == base) ? "/tmp" : base);
    if (NULL == mkdtemp(tmpdir)) {
        fprintf(stderr, "could not make a scratch directory\n");
        return 1;
    }
    fprintf(stdout, "server_module_size: how much of a host's module is read\n");
    run_case("PMIx_server_init2 reads a v4.0-sized module no further than its size",
             run_init2_small);
    run_case("the original PMIx_server_init symbol reads a v4.0-sized module no further",
             run_init_symbol_small);
    run_case("the original PMIx_server_init symbol takes nothing after client_connected2",
             run_init_symbol_whole);
    run_case("the original PMIx_server_init symbol says so once per process",
             run_init_symbol_message);
    run_case("PMIx_server_init, by its macro, takes the whole module", run_init_macro);
    run_case("a size ending partway into a member does not take that member",
             run_init2_partial);
    run_case("a module larger than this release's gives this release's members",
             run_init2_larger);
    run_case("the original PMIx_tool_set_server_module symbol reads a v4.0-sized module "
             "no further", run_tool_symbol_small);
    run_case("the original PMIx_tool_set_server_module symbol takes nothing after "
             "client_connected2", run_tool_symbol_whole);
    run_case("the original PMIx_tool_set_server_module symbol says so once per process",
             run_tool_symbol_message);
    run_case("PMIx_tool_set_server_module2 reads a v4.0-sized module no further than its size",
             run_tool2_small);
    run_case("PMIx_tool_set_server_module, by its macro, takes the whole module",
             run_tool_macro);
    rmdir(tmpdir);

    fprintf(stdout, "\nserver_module_size: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
