/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit test: PMIx_Init tells "there is no server for me" apart from
 * "I was told where my server is and could not reach it".
 *
 * PMIX_ERR_UNREACH from PMIx_Init means the first: no server was
 * described to this process, so it comes up as a singleton - initialized,
 * with an identity of its own, owing a PMIx_Finalize. Consumers act on
 * that; Open MPI's MPI_Init, for one, carries on as a singleton when it
 * sees it.
 *
 * A process launched by a server is told where that server is, in its
 * environment. If that connection failed, PMIx_Init used to take the same
 * singleton path and return the same PMIX_ERR_UNREACH - leaving a process
 * that carried the launcher's namespace and rank, none of its job data,
 * and a status its caller read as "fine, run alone". The failure then
 * surfaced far from its cause: in CI, a server that dropped one client's
 * connection became an MPI_Init that could not pair its TCP interfaces
 * with those of peers on its own node, because that one rank had no
 * locality information for anybody.
 *
 * The contract now: a process given a server - by its environment or by a
 * PMIX_SERVER_URI directive - that cannot reach it gets
 * PMIX_ERR_COMM_FAILURE, and the library is left uninitialized. Only a
 * process given no server at all is a singleton.
 *
 * Each case runs PMIx_Init in a forked child, which reports the status and
 * whether the library was left initialized. The cases:
 *
 *   - no server described             -> PMIX_ERR_UNREACH, initialized
 *   - environment names a port with
 *     nothing listening                -> PMIX_ERR_COMM_FAILURE, not initialized
 *   - environment names a server that
 *     accepts and closes without a
 *     reply (the shape of the CI
 *     failure)                         -> PMIX_ERR_COMM_FAILURE, not initialized
 *   - a PMIX_SERVER_URI directive
 *     names a port with nothing
 *     listening                        -> PMIX_ERR_COMM_FAILURE, not initialized
 *   - environment names a server that
 *     answers with a request for a
 *     security handshake and then
 *     waits                            -> a failure at once, not initialized
 *   - a PMIX_SERVER_URI directive that
 *     is not a string, or names no URI
 *     variable before the URI          -> PMIX_ERR_BAD_PARAM, not initialized
 *   - a PMIX_SERVER_URI41 directive in
 *     a process whose environment says
 *     its launcher is v3.1             -> the directive's server is taken
 *                                         for a v4.1 one: PMIX_ERR_COMM_FAILURE
 *                                         at the dead port, not
 *                                         PMIX_ERR_OUTDATED
 *   - a PMIX_SERVER_URI directive whose
 *     variable names a wire format this
 *     PMIx does not have               -> PMIX_ERR_COMM_FAILURE, not initialized
 *                                         - the client freed a pointer into the
 *                                         directive's copy, and aborted
 *
 * The same contract holds for a later PMIx_Init by a process that came up
 * as a singleton - the path Open MPI takes when a singleton starts a DVM to
 * spawn from and then joins it with a PMIX_SERVER_URI directive. That call
 * used to report success whatever became of the connection, leaving a
 * singleton that believed it had joined a server. Now:
 *
 *   - a repeat with no server described
 *                                      -> PMIX_SUCCESS, counted
 *   - a PMIX_SERVER_URI directive
 *     naming a port with nothing
 *     listening                        -> PMIX_ERR_COMM_FAILURE
 *   - ...or a server that accepts and
 *     closes without a reply           -> PMIX_ERR_COMM_FAILURE
 *   - ...or a directive naming no URI
 *     variable before the URI          -> PMIX_ERR_BAD_PARAM
 *
 * and a call that fails is not counted: the process is still the
 * singleton it was, with the same identity, still able to fence on its
 * own, and its one PMIx_Finalize finalizes the library.
 *
 * In a PMIx built without legacy server support, every server here that
 * is reached over TCP is of an earlier release (v4.1, by the variable it is
 * named in), and is refused before any connection: PMIX_ERR_NOT_SUPPORTED,
 * not initialized. The handshake case needs a connection, and is skipped.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"

/* what a case over TCP expects: `rc` from a server of v4.1, which a PMIx
 * without legacy server support refuses before connecting */
#if PMIX_ENABLE_LEGACY_SERVERS
#define OVER_TCP(rc) (rc)
#else
#define OVER_TCP(rc) PMIX_ERR_NOT_SUPPORTED
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_NSPACE "client-connect-fail@1"
#define SERVER_ID   "client-connect-fail@0.0"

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

/* Remove everything that tells a process where its server is, and who it
 * is, so each case starts from exactly what it sets. Other PMIX_* variables
 * - the test environment's MCA settings among them - are left alone. */
static void clear_server_env(void)
{
    extern char **environ;
    char **names = NULL;
    size_t n, count = 0;

    for (n = 0; NULL != environ[n]; n++) {
        ++count;
    }
    names = calloc(count + 1, sizeof(char *));
    if (NULL == names) {
        return;
    }
    count = 0;
    for (n = 0; NULL != environ[n]; n++) {
        const char *eq = strchr(environ[n], '=');
        if (NULL == eq) {
            continue;
        }
        if (0 == strncmp(environ[n], "PMIX_SERVER_URI", strlen("PMIX_SERVER_URI"))
            || 0 == strncmp(environ[n], "PMIX_NAMESPACE=", strlen("PMIX_NAMESPACE="))
            || 0 == strncmp(environ[n], "PMIX_RANK=", strlen("PMIX_RANK="))
            || 0 == strncmp(environ[n], "PMIX_VERSION=", strlen("PMIX_VERSION="))) {
            names[count] = strndup(environ[n], (size_t) (eq - environ[n]));
            if (NULL != names[count]) {
                ++count;
            }
        }
    }
    for (n = 0; n < count; n++) {
        unsetenv(names[n]);
        free(names[n]);
    }
    free(names);
}

/* the environment a launcher gives a client it starts, pointing at port */
static void set_launched_env(int port)
{
    char uri[128];

    snprintf(uri, sizeof(uri), SERVER_ID ";tcp4://127.0.0.1:%d", port);
    setenv("PMIX_SERVER_URI41", uri, 1);
    setenv("PMIX_NAMESPACE", TEST_NSPACE, 1);
    setenv("PMIX_RANK", "0", 1);
}

/* a loopback TCP socket bound to an ephemeral port, listening or not */
static int bound_socket(int *port, bool listening)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int sd, one = 1;

    sd = socket(AF_INET, SOCK_STREAM, 0);
    if (0 > sd) {
        return -1;
    }
    (void) setsockopt(sd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (0 != bind(sd, (struct sockaddr *) &addr, sizeof(addr))
        || 0 != getsockname(sd, (struct sockaddr *) &addr, &len)
        || (listening && 0 != listen(sd, 4))) {
        close(sd);
        return -1;
    }
    *port = ntohs(addr.sin_port);
    return sd;
}

/* A port nothing is listening on. Binding and closing leaves the port
 * unused, so a connect to it is refused - which is what a client sees when
 * the server it was told about is no longer there. */
static int dead_port(void)
{
    int port = 0;
    int sd = bound_socket(&port, false);

    if (0 > sd) {
        return -1;
    }
    close(sd);
    return port;
}

typedef struct {
    int status;
    int initialized;
} result_t;

/* In the child: run PMIx_Init, report what it said and whether the library
 * is initialized, and clean up only what PMIx_Init says is ours to clean. */
static void child_init(int wfd, pmix_info_t *info, size_t ninfo)
{
    pmix_proc_t me;
    result_t res;
    ssize_t w;

    res.status = PMIx_Init(&me, info, ninfo);
    res.initialized = PMIx_Initialized() ? 1 : 0;
    w = write(wfd, &res, sizeof(res));
    (void) w;
    if (PMIX_SUCCESS == res.status || PMIX_ERR_UNREACH == res.status) {
        PMIx_Finalize(NULL, 0);
    }
    _exit(0);
}

/* In the parent: wait for the child's result. A child that never answers
 * is killed and counted as having hung. */
static bool collect(pid_t child, int rfd, result_t *res)
{
    struct pollfd pfd;
    ssize_t r = -1;
    int status;

    pfd.fd = rfd;
    pfd.events = POLLIN;
    if (0 < poll(&pfd, 1, 60000)) {
        r = read(rfd, res, sizeof(*res));
    }
    close(rfd);
    if ((ssize_t) sizeof(*res) != r) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        return false;
    }
    waitpid(child, &status, 0);
    return true;
}

static void expect(const char *name, bool got, const result_t *res,
                   pmix_status_t want, int want_init)
{
    char detail[256];

    if (!got) {
        report(name, 0, "the child hung or died without reporting");
        return;
    }
    snprintf(detail, sizeof(detail), "PMIx_Init returned %s with the library %s; "
             "expected %s with it %s",
             PMIx_Error_string(res->status), res->initialized ? "initialized" : "not initialized",
             PMIx_Error_string(want), want_init ? "initialized" : "not initialized");
    report(name, want == res->status && want_init == res->initialized, detail);
}

static void test_no_server(void)
{
    int fds[2];
    pid_t child;
    result_t res;
    bool got;

    if (0 != pipe(fds)) {
        report("no server described", 0, "pipe failed");
        return;
    }
    child = fork();
    if (0 == child) {
        close(fds[0]);
        clear_server_env();
        child_init(fds[1], NULL, 0);
    }
    close(fds[1]);
    got = collect(child, fds[0], &res);
    expect("no server described: singleton", got, &res, PMIX_ERR_UNREACH, 1);
}

static void test_env_dead_port(void)
{
    int fds[2], port;
    pid_t child;
    result_t res;
    bool got;

    port = dead_port();
    if (0 > port || 0 != pipe(fds)) {
        report("environment names a dead port", 0, "setup failed");
        return;
    }
    child = fork();
    if (0 == child) {
        close(fds[0]);
        clear_server_env();
        set_launched_env(port);
        child_init(fds[1], NULL, 0);
    }
    close(fds[1]);
    got = collect(child, fds[0], &res);
    expect("environment names a port with nothing listening", got, &res,
           OVER_TCP(PMIX_ERR_COMM_FAILURE), 0);
}

static void test_env_dropped_connection(void)
{
    int fds[2], port = 0, lsd, csd;
    pid_t child;
    result_t res;
    bool got;
    struct pollfd pfd;
    char buf[4096];

    lsd = bound_socket(&port, true);
    if (0 > lsd || 0 != pipe(fds)) {
        report("server drops the connection", 0, "setup failed");
        return;
    }
    child = fork();
    if (0 == child) {
        close(fds[0]);
        close(lsd);
        clear_server_env();
        set_launched_env(port);
        child_init(fds[1], NULL, 0);
    }
    close(fds[1]);
    /* Be the server that accepts the connection and never answers it: take
     * whatever the client sends, then close without a reply. The client
     * reads EOF where the status of its connect-ack should be. */
    pfd.fd = lsd;
    pfd.events = POLLIN;
    if (0 < poll(&pfd, 1, 30000)) {
        csd = accept(lsd, NULL, NULL);
        if (0 <= csd) {
            pfd.fd = csd;
            if (0 < poll(&pfd, 1, 2000)) {
                ssize_t r = read(csd, buf, sizeof(buf));
                (void) r;
            }
            close(csd);
        }
    }
    close(lsd);
    got = collect(child, fds[0], &res);
    expect("server accepts and closes without a reply", got, &res,
           OVER_TCP(PMIX_ERR_COMM_FAILURE), 0);
}

static void test_directive_dead_port(void)
{
    int fds[2], port;
    pid_t child;
    result_t res;
    bool got;
    char uri[160];
    pmix_info_t info;

    port = dead_port();
    if (0 > port || 0 != pipe(fds)) {
        report("directive names a dead port", 0, "setup failed");
        return;
    }
    child = fork();
    if (0 == child) {
        close(fds[0]);
        clear_server_env();
        snprintf(uri, sizeof(uri), "PMIX_SERVER_URI41;" SERVER_ID ";tcp4://127.0.0.1:%d", port);
        PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
        child_init(fds[1], &info, 1);
    }
    close(fds[1]);
    got = collect(child, fds[0], &res);
    expect("PMIX_SERVER_URI directive names a port with nothing listening", got, &res,
           OVER_TCP(PMIX_ERR_COMM_FAILURE), 0);
}

/* A PMIX_SERVER_URI directive the client cannot use as one: a bool, a
 * NULL string, or a string with nothing before its first ';' */
static void directive_case(const char *name, int kind)
{
    int fds[2], port;
    pid_t child;
    result_t res;
    bool got, flag = true;
    char uri[160];
    pmix_info_t info;

    port = dead_port();
    if (0 > port || 0 != pipe(fds)) {
        report(name, 0, "setup failed");
        return;
    }
    child = fork();
    if (0 == child) {
        close(fds[0]);
        clear_server_env();
        if (0 == kind) {
            PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, &flag, PMIX_BOOL);
        } else if (1 == kind) {
            PMIX_INFO_CONSTRUCT(&info);
            PMIX_LOAD_KEY(info.key, PMIX_SERVER_URI);
            info.value.type = PMIX_STRING;
            info.value.data.string = NULL;
        } else if (2 == kind) {
            snprintf(uri, sizeof(uri), ";" SERVER_ID ";tcp4://127.0.0.1:%d", port);
            PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
        } else if (4 == kind) {
            /* a wire format no PMIx has */
            snprintf(uri, sizeof(uri), "PMIX_SERVER_URI99;" SERVER_ID ";tcp4://127.0.0.1:%d",
                     port);
            PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
        } else {
            /* the launcher's release, in the environment, is not the
             * directive's server's */
            setenv("PMIX_VERSION", "3.1.0", 1);
            snprintf(uri, sizeof(uri), "PMIX_SERVER_URI41;" SERVER_ID ";tcp4://127.0.0.1:%d",
                     port);
            PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
        }
        child_init(fds[1], &info, 1);
    }
    close(fds[1]);
    got = collect(child, fds[0], &res);
    expect(name, got, &res,
           (3 == kind) ? OVER_TCP(PMIX_ERR_COMM_FAILURE)
                       : ((4 == kind) ? PMIX_ERR_COMM_FAILURE : PMIX_ERR_BAD_PARAM),
           0);
}

/* A singleton's later PMIx_Init, given (or not given) a server */
typedef struct {
    int first;         /* status of the first PMIx_Init */
    int second;        /* status of the later one */
    int same_id;       /* the later one left the identity as it was */
    int fence;         /* status of a fence afterwards, alone */
    int init_after1;   /* initialized after one PMIx_Finalize */
} reinit_result_t;

enum { REINIT_NONE, REINIT_DEAD_PORT, REINIT_DROPPED, REINIT_BAD_DIRECTIVE };

static void child_reinit(int wfd, int kind, int port)
{
    pmix_proc_t first, second;
    pmix_info_t info;
    reinit_result_t res;
    char uri[160];
    ssize_t w;

    memset(&res, 0, sizeof(res));
    memset(&second, 0, sizeof(second));
    res.first = PMIx_Init(&first, NULL, 0);
    if (REINIT_NONE == kind) {
        res.second = PMIx_Init(&second, NULL, 0);
    } else {
        if (REINIT_BAD_DIRECTIVE == kind) {
            snprintf(uri, sizeof(uri), ";" SERVER_ID ";tcp4://127.0.0.1:%d", port);
        } else {
            snprintf(uri, sizeof(uri), "PMIX_SERVER_URI41;" SERVER_ID ";tcp4://127.0.0.1:%d",
                     port);
        }
        PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
        res.second = PMIx_Init(&second, &info, 1);
        PMIX_INFO_DESTRUCT(&info);
        if (PMIX_SUCCESS != res.second) {
            /* a failed call reports no identity - compare the one the
             * library holds now */
            PMIX_LOAD_PROCID(&second, first.nspace, first.rank);
        }
    }
    res.same_id = PMIX_CHECK_PROCID(&first, &second) ? 1 : 0;
    res.fence = PMIx_Fence(NULL, 0, NULL, 0);
    /* one finalize for the first call, and one for the later call only
     * if it succeeded */
    if (PMIX_SUCCESS == res.second) {
        PMIx_Finalize(NULL, 0);
    }
    PMIx_Finalize(NULL, 0);
    res.init_after1 = PMIx_Initialized() ? 1 : 0;
    w = write(wfd, &res, sizeof(res));
    (void) w;
    _exit(0);
}

static void reinit_case(const char *name, int kind, pmix_status_t want)
{
    int fds[2], port = 0, lsd = -1, csd, status;
    pid_t child;
    reinit_result_t res;
    struct pollfd pfd;
    ssize_t r = -1;
    char detail[384], buf[4096];

    if (REINIT_DROPPED == kind) {
        lsd = bound_socket(&port, true);
    } else {
        port = dead_port();
    }
    if (0 > port || (REINIT_DROPPED == kind && 0 > lsd) || 0 != pipe(fds)) {
        report(name, 0, "setup failed");
        if (0 <= lsd) {
            close(lsd);
        }
        return;
    }
    child = fork();
    if (0 == child) {
        close(fds[0]);
        if (0 <= lsd) {
            close(lsd);
        }
        clear_server_env();
        child_reinit(fds[1], kind, port);
    }
    close(fds[1]);
    if (0 <= lsd) {
        /* accept the connection and close it without a reply */
        pfd.fd = lsd;
        pfd.events = POLLIN;
        if (0 < poll(&pfd, 1, 30000)) {
            csd = accept(lsd, NULL, NULL);
            if (0 <= csd) {
                pfd.fd = csd;
                if (0 < poll(&pfd, 1, 2000)) {
                    ssize_t rr = read(csd, buf, sizeof(buf));
                    (void) rr;
                }
                close(csd);
            }
        }
        close(lsd);
    }
    pfd.fd = fds[0];
    pfd.events = POLLIN;
    if (0 < poll(&pfd, 1, 60000)) {
        r = read(fds[0], &res, sizeof(res));
    }
    close(fds[0]);
    if ((ssize_t) sizeof(res) != r) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        report(name, 0, "the child hung or died without reporting");
        return;
    }
    waitpid(child, &status, 0);
    snprintf(detail, sizeof(detail),
             "first PMIx_Init %s, later one %s (expected %s), identity %s, fence %s, "
             "library %s after its finalizes",
             PMIx_Error_string(res.first), PMIx_Error_string(res.second),
             PMIx_Error_string(want), res.same_id ? "kept" : "changed",
             PMIx_Error_string(res.fence), res.init_after1 ? "still initialized" : "finalized");
    report(name,
           PMIX_ERR_UNREACH == res.first && want == res.second && res.same_id &&
               PMIX_SUCCESS == res.fence && !res.init_after1,
           detail);
}

#if PMIX_ENABLE_LEGACY_SERVERS
/* A server that answers the connect-ack with a request for a security
 * handshake, and then holds the connection open, waiting for the
 * handshake. The client runs none: it must fail at once, rather than wait
 * on the server, and be left uninitialized */
static void test_env_handshake_request(void)
{
    int fds[2], port = 0, lsd, csd;
    pid_t child;
    result_t res;
    bool got;
    struct pollfd pfd;
    struct timeval start, end;
    char buf[4096];
    uint32_t w = htonl((uint32_t) PMIX_ERR_READY_FOR_HANDSHAKE);
    double secs;

    lsd = bound_socket(&port, true);
    if (0 > lsd || 0 != pipe(fds)) {
        report("server asks for a handshake", 0, "setup failed");
        return;
    }
    gettimeofday(&start, NULL);
    child = fork();
    if (0 == child) {
        close(fds[0]);
        close(lsd);
        clear_server_env();
        set_launched_env(port);
        /* a client that waited on the server would wait this long */
        setenv("PMIX_MCA_ptl_base_handshake_wait_time", "20", 1);
        child_init(fds[1], NULL, 0);
    }
    close(fds[1]);
    pfd.fd = lsd;
    pfd.events = POLLIN;
    csd = -1;
    if (0 < poll(&pfd, 1, 30000)) {
        csd = accept(lsd, NULL, NULL);
        if (0 <= csd) {
            pfd.fd = csd;
            if (0 < poll(&pfd, 1, 2000)) {
                ssize_t r = read(csd, buf, sizeof(buf));
                (void) r;
            }
            if ((ssize_t) sizeof(w) != write(csd, &w, sizeof(w))) {
                close(csd);
                csd = -1;
            }
        }
    }
    got = collect(child, fds[0], &res);
    gettimeofday(&end, NULL);
    if (0 <= csd) {
        close(csd);
    }
    close(lsd);
    secs = (double) (end.tv_sec - start.tv_sec) + (end.tv_usec - start.tv_usec) / 1e6;
    if (got && 10.0 < secs) {
        report("server asks for a handshake: the client fails at once", 0,
               "the client waited on the server");
        return;
    }
    if (got && (PMIX_SUCCESS == res.status || PMIX_ERR_UNREACH == res.status ||
                res.initialized)) {
        expect("server asks for a handshake: the client fails at once", got, &res,
               PMIX_ERR_COMM_FAILURE, 0);
        return;
    }
    report("server asks for a handshake: the client fails at once", got,
           "the child hung or died without reporting");
}
#endif

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);

    fprintf(stdout, "client_connect_fail:\n");
    test_no_server();
    test_env_dead_port();
    test_env_dropped_connection();
    test_directive_dead_port();
#if PMIX_ENABLE_LEGACY_SERVERS
    test_env_handshake_request();
#else
    fprintf(stdout, "  SKIP: server asks for a handshake - no TCP connection is made to a "
                    "server of an earlier release\n");
#endif
    directive_case("a PMIX_SERVER_URI directive that is not a string is refused", 0);
    directive_case("...nor one whose string is NULL", 1);
    directive_case("...nor one naming no URI variable before the URI", 2);
    directive_case("a directive's server is of the release its variable names, not the "
                   "launcher's", 3);
    directive_case("a directive naming a wire format this PMIx lacks fails, and does not "
                   "abort", 4);
    reinit_case("a singleton's repeat PMIx_Init with no server succeeds", REINIT_NONE,
                PMIX_SUCCESS);
    reinit_case("a singleton's later PMIx_Init at a port with nothing listening fails",
                REINIT_DEAD_PORT, OVER_TCP(PMIX_ERR_COMM_FAILURE));
    reinit_case("...as does one at a server that closes without a reply", REINIT_DROPPED,
                OVER_TCP(PMIX_ERR_COMM_FAILURE));
    reinit_case("...and one whose directive names no URI variable", REINIT_BAD_DIRECTIVE,
                PMIX_ERR_BAD_PARAM);

    fprintf(stdout, "client_connect_fail: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
