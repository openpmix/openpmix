/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Clients and tools of earlier releases - legacy clients.
 *
 * They connect over TCP, which a process of this release on the server's
 * host never uses. A server takes them only when ptl_base_legacy_clients
 * (or ptl_base_legacy_peers, which sets it and ptl_base_legacy_servers),
 * or the PMIX_SERVER_LEGACY_PEERS attribute, which overrides both, says so
 * - and only in a build configured --enable-legacy-clients. In a build
 * without it, asking for them by ptl_base_legacy_clients fails the init;
 * the attribute there asks for nothing, since a host cannot know how the
 * library it runs against was built, and the server starts with no TCP
 * listener. ptl_base_legacy_servers
 * alone is a client's or tool's question, and opens no listener. A tool
 * asking it in a build without legacy servers fails its init, as a server
 * asking for legacy clients in a build without them does; asked by
 * ptl_base_legacy_peers, it asks such a build for nothing.
 *
 * By default a server takes none, and has no TCP listener. Where it
 * reports where it is - the PMIX_SERVER_URIxx variables
 * PMIx_server_setup_fork sets, its rendezvous files, and the
 * PMIX_SERVER_URI it stores - names its local socket. With legacy
 * clients, all of them name its TCP listener, and the local socket's
 * address is given beside it. PMIX_MYSERVER_URI names the local socket
 * either way.
 *
 * Each case runs in a child forked before any PMIx call.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_environ.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHILD_PASS 0
#define CHILD_FAIL 1
#define CHILD_SKIP 77

static int npass = 0;
static int nfail = 0;
static char tmpdir[1024];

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

static pmix_server_module_t mymodule = {0};

static int check(const char *what, bool ok)
{
    fprintf(stdout, "    %s: %s\n", what, ok ? "yes" : "NO");
    return ok ? CHILD_PASS : CHILD_FAIL;
}

/* whether s begins with the URI of the listener lt */
static bool names(const char *s, const pmix_listener_t *lt)
{
    return NULL != s && NULL != lt->uri && 0 == strncmp(s, lt->uri, strlen(lt->uri));
}

/* whether the URI the server stored under key names the listener lt */
static bool stored_names(const char *key, const pmix_listener_t *lt)
{
    pmix_value_t *val = NULL;
    bool ok;

    if (PMIX_SUCCESS != PMIx_Get(&pmix_globals.myid, key, NULL, 0, &val) || NULL == val ||
        PMIX_STRING != val->type) {
        fprintf(stdout, "    %s: (none)\n", key);
        if (NULL != val) {
            PMIX_VALUE_RELEASE(val);
        }
        return false;
    }
    fprintf(stdout, "    %s=%s\n", key, val->data.string);
    ok = names(val->data.string, lt);
    PMIX_VALUE_RELEASE(val);
    return ok;
}

/* the first line of the file, without its newline */
static char *first_line(const char *path)
{
    static char line[2048];
    FILE *fp;

    fp = (NULL == path) ? NULL : fopen(path, "r");
    if (NULL == fp) {
        return NULL;
    }
    if (NULL == fgets(line, sizeof(line), fp)) {
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    line[strcspn(line, "\n")] = '\0';
    return line;
}

#if PMIX_ENABLE_LEGACY_SUPPORT
#define SERVER_URI_VAR "PMIX_SERVER_URI41"
#else
#define SERVER_URI_VAR "PMIX_SERVER_URI70"
#endif

/* Start a server with tool support - so it writes a rendezvous file - and
 * legacy clients as `legacy` says: -1 not given, 0 false, 1 true. Check
 * that everything it reports names `want` */
static int check_server(int legacy, bool tcp_wanted)
{
    pmix_info_t info[3];
    size_t ninfo = 0;
    pmix_proc_t proc;
    char **env = NULL, *line, *var;
    bool flag = true, lflag = (1 == legacy);
    pmix_listener_t *want;
    int rc = CHILD_PASS;

    PMIX_INFO_LOAD(&info[ninfo], PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    ++ninfo;
    PMIX_INFO_LOAD(&info[ninfo], PMIX_SERVER_TMPDIR, tmpdir, PMIX_STRING);
    ++ninfo;
    if (0 <= legacy) {
        PMIX_INFO_LOAD(&info[ninfo], PMIX_SERVER_LEGACY_PEERS, &lflag, PMIX_BOOL);
        ++ninfo;
    }
    if (PMIX_SUCCESS != PMIx_server_init(&mymodule, info, ninfo)) {
        fprintf(stdout, "    PMIx_server_init failed\n");
        return CHILD_FAIL;
    }
    rc |= check("the server takes legacy clients as asked", tcp_wanted == pmix_ptl_base.legacy_clients);
    rc |= check(tcp_wanted ? "it has a TCP listener" : "it has no TCP listener",
                tcp_wanted == (0 <= pmix_ptl_base.listener.socket &&
                               NULL != pmix_ptl_base.listener.uri));
    rc |= check("it has its local socket", 0 <= pmix_ptl_base.local_listener.socket &&
                                               NULL != pmix_ptl_base.local_listener.uri);
    want = tcp_wanted ? &pmix_ptl_base.listener : &pmix_ptl_base.local_listener;

    line = first_line(pmix_ptl_base.pid_filename);
    fprintf(stdout, "    rendezvous file's first line: %s\n", (NULL == line) ? "(none)" : line);
    rc |= check("the rendezvous file names it", names(line, want));

    rc |= check("PMIX_SERVER_URI names it", stored_names(PMIX_SERVER_URI, want));
    rc |= check("PMIX_MYSERVER_URI names the local socket",
                stored_names(PMIX_MYSERVER_URI, &pmix_ptl_base.local_listener));

    PMIX_LOAD_PROCID(&proc, "legacy.client", 0);
    if (PMIX_SUCCESS != PMIx_server_setup_fork(&proc, &env)) {
        fprintf(stdout, "    PMIx_server_setup_fork failed\n");
        rc = CHILD_FAIL;
    } else {
        /* one variable for each wire format the server has - for v4.1
         * readers too, when it has theirs */
        var = pmix_getenv(SERVER_URI_VAR, env);
        fprintf(stdout, "    " SERVER_URI_VAR "=%s\n", (NULL == var) ? "(none)" : var);
        rc |= check(SERVER_URI_VAR " names it", names(var, want));
        var = pmix_getenv(PMIX_PTL_LOCAL_URI_ENV, env);
        rc |= check("the local socket is given beside it",
                    names(var, &pmix_ptl_base.local_listener));
        PMIx_Argv_free(env);
    }
    PMIx_server_finalize();
    return rc;
}

static int run_default(void)
{
    return check_server(-1, false);
}

/* the host's attribute true: legacy clients in a build that has them,
 * and in one that does not, a server that starts without them */
static int run_attr_on(void)
{
    return check_server(1, PMIX_ENABLE_LEGACY_CLIENTS);
}

/* a server whose parameter `param` is set: as the attribute does, when
 * `opens` - else as by default */
static int param_on(const char *param, bool opens)
{
    setenv(param, "1", 1);
#if PMIX_ENABLE_LEGACY_CLIENTS
    return check_server(-1, opens);
#else
    if (!opens) {
        return check_server(-1, false);
    }
    if (PMIX_SUCCESS == PMIx_server_init(&mymodule, NULL, 0)) {
        PMIx_server_finalize();
        return CHILD_FAIL;
    }
    return CHILD_PASS;
#endif
}

static int run_clients_param_on(void)
{
    return param_on("PMIX_MCA_ptl_base_legacy_clients", true);
}

/* ptl_base_legacy_peers asks for the directions this PMIx was built with:
 * in a build without legacy clients it asks a server for nothing */
static int run_peers_param_on(void)
{
    return param_on("PMIX_MCA_ptl_base_legacy_peers", PMIX_ENABLE_LEGACY_CLIENTS);
}

static int run_servers_param_on(void)
{
    return param_on("PMIX_MCA_ptl_base_legacy_servers", false);
}

/* a tool that connects to nothing, with `param` set: its init succeeds
 * when `ok` */
static int tool_param(const char *param, bool ok)
{
    pmix_info_t info;
    pmix_proc_t me;
    bool flag = true;
    pmix_status_t prc;

    setenv(param, "1", 1);
    PMIX_INFO_LOAD(&info, PMIX_TOOL_DO_NOT_CONNECT, &flag, PMIX_BOOL);
    prc = PMIx_tool_init(&me, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    fprintf(stdout, "    PMIx_tool_init with %s: %s\n", param, PMIx_Error_string(prc));
    if (PMIX_SUCCESS == prc) {
        PMIx_tool_finalize();
    }
    return ((PMIX_SUCCESS == prc) == ok) ? CHILD_PASS : CHILD_FAIL;
}

static int run_tool_servers_param(void)
{
    return tool_param("PMIX_MCA_ptl_base_legacy_servers", PMIX_ENABLE_LEGACY_SERVERS);
}

static int run_tool_peers_param(void)
{
    return tool_param("PMIX_MCA_ptl_base_legacy_peers", true);
}

static int run_attr_overrides(void)
{
    setenv("PMIX_MCA_ptl_base_legacy_clients", "1", 1);
    setenv("PMIX_MCA_ptl_base_legacy_peers", "1", 1);
    return check_server(0, false);
}

/* the attribute true overrides the parameter too: in a build without
 * legacy clients, the parameter alone fails the init and the attribute
 * with it does not */
static int run_attr_on_overrides(void)
{
    setenv("PMIX_MCA_ptl_base_legacy_clients", "1", 1);
    return check_server(1, PMIX_ENABLE_LEGACY_CLIENTS);
}

static void run_case(const char *name, int (*fn)(void))
{
    pid_t pid;
    int status;
    char detail[64];

    fflush(stdout);
    pid = fork();
    if (0 == pid) {
        exit(fn());
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        report(name, 0, "fork or wait failed");
        return;
    }
    if (WIFEXITED(status) && CHILD_SKIP == WEXITSTATUS(status)) {
        fprintf(stdout, "  SKIP: %s\n", name);
        return;
    }
    snprintf(detail, sizeof(detail), "child status 0x%x", status);
    report(name, WIFEXITED(status) && CHILD_PASS == WEXITSTATUS(status), detail);
}

int main(void)
{
    const char *base = getenv("TMPDIR");

    snprintf(tmpdir, sizeof(tmpdir), "%s/pmix-lgc-XXXXXX", (NULL == base) ? "/tmp" : base);
    if (NULL == mkdtemp(tmpdir)) {
        fprintf(stderr, "could not make a scratch directory\n");
        return 1;
    }
    unsetenv("PMIX_MCA_ptl_base_legacy_clients");
    unsetenv("PMIX_MCA_ptl_base_legacy_servers");
    unsetenv("PMIX_MCA_ptl_base_legacy_peers");
    fprintf(stdout, "Legacy clients (this build %s them):\n",
            PMIX_ENABLE_LEGACY_CLIENTS ? "supports" : "does not support");
    run_case("by default a server takes no legacy clients and reports its local socket",
             run_default);
#if PMIX_ENABLE_LEGACY_CLIENTS
    run_case("PMIX_SERVER_LEGACY_PEERS opens a TCP listener, which the server reports",
             run_attr_on);
    run_case("ptl_base_legacy_clients does the same", run_clients_param_on);
    run_case("ptl_base_legacy_peers does the same", run_peers_param_on);
#else
    run_case("PMIX_SERVER_LEGACY_PEERS asks for nothing this build lacks: the server "
             "starts, with no TCP listener",
             run_attr_on);
    run_case("asking with ptl_base_legacy_clients fails the init", run_clients_param_on);
    run_case("ptl_base_legacy_peers asks for nothing this build lacks: the server starts, "
             "with no TCP listener",
             run_peers_param_on);
#endif
    run_case("ptl_base_legacy_servers alone opens no TCP listener", run_servers_param_on);
    run_case("PMIX_SERVER_LEGACY_PEERS false overrides the parameters", run_attr_overrides);
    run_case("PMIX_SERVER_LEGACY_PEERS true overrides ptl_base_legacy_clients",
             run_attr_on_overrides);
    fprintf(stdout, "Legacy servers (this build %s them):\n",
            PMIX_ENABLE_LEGACY_SERVERS ? "supports" : "does not support");
#if PMIX_ENABLE_LEGACY_SERVERS
    run_case("a tool asking with ptl_base_legacy_servers initializes", run_tool_servers_param);
#else
    run_case("a tool asking with ptl_base_legacy_servers fails the init",
             run_tool_servers_param);
#endif
    run_case("a tool asking with ptl_base_legacy_peers initializes", run_tool_peers_param);
    rmdir(tmpdir);

    fprintf(stdout, "\nResults: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
