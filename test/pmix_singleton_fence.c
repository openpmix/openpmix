/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

/* A singleton that starts a server to support it - the path Open MPI
 * takes when a singleton calls MPI_Comm_spawn - must be able to complete
 * a collective with that server.
 *
 * The sequence mirrors Open MPI and PRRTE. The singleton initializes
 * with no server and names itself. The server is started with
 * PMIX_SINGLETON naming that process, which enters its rank without the
 * host, and reports its URI down a pipe; the host then registers the
 * singleton's namespace and rank as it would any local client's. The
 * singleton re-initializes with that URI as PMIX_SERVER_URI and calls
 * PMIx_Fence.
 *
 * The host's registration used to add a second entry for the rank the
 * server had already entered. A collective counts its local participants
 * from the namespace's rank list, so the fence then waited for two
 * contributions from a single process and never completed - which is
 * how MPI_Comm_disconnect hung after a singleton spawn. The fence here
 * carries a timeout so that a regression fails instead of hanging.
 *
 * The test also checks that the host's registration is adopted rather
 * than dropped (its server_object is what the client_connected upcall
 * receives), and that the host registering the same rank a second time
 * is refused - which the server also logs, so a PMIX_ERR_DUPLICATE_KEY
 * message in the output is expected. */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pmix.h"
#include "pmix_server.h"

/* seconds the singleton's fence may take before the server times it out */
#define FENCE_TIMEOUT 5
/* seconds the whole child may take before it is killed */
#define CHILD_TIMEOUT 60

extern char **environ;

/* what the host hands the server for the singleton, and what the
 * client_connected upcall received for it */
static int host_object;
static void *volatile connected_object = NULL;
static volatile bool connected_called = false;

static pmix_status_t client_connected(const pmix_proc_t *proc, void *server_object,
                                      pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    (void) proc;
    (void) cbfunc;
    (void) cbdata;
    connected_object = server_object;
    connected_called = true;
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_status_t client_finalized(const pmix_proc_t *proc, void *server_object,
                                      pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    (void) proc;
    (void) server_object;
    (void) cbfunc;
    (void) cbdata;
    return PMIX_OPERATION_SUCCEEDED;
}

/* the singleton is the only participant anywhere, so once the server
 * passes the fence up, it is complete */
static pmix_status_t fence_nb(const pmix_proc_t procs[], size_t nprocs,
                              const pmix_info_t info[], size_t ninfo,
                              char *data, size_t ndata,
                              pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    (void) procs;
    (void) nprocs;
    (void) info;
    (void) ninfo;
    (void) data;
    (void) ndata;
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, NULL, 0, cbdata, NULL, NULL);
    }
    return PMIX_SUCCESS;
}

static pmix_server_module_t module = {
    .client_connected = client_connected,
    .client_finalized = client_finalized,
    .fence_nb = fence_nb
};

static void clear_environment(void)
{
    int n;

    for (n = 0; NULL != environ[n];) {
        if (0 == strncmp(environ[n], "PMIX_", strlen("PMIX_"))) {
            char *eq = strchr(environ[n], '=');
            char *name;
            if (NULL == eq) {
                n++;
                continue;
            }
            name = strndup(environ[n], (size_t) (eq - environ[n]));
            unsetenv(name);
            free(name);
            n = 0;
            continue;
        }
        n++;
    }
}

static int read_all(int fd, char *buf, size_t size)
{
    size_t got = 0;
    ssize_t rc;

    memset(buf, 0, size);
    while (got < size - 1) {
        rc = read(fd, &buf[got], size - 1 - got);
        if (0 > rc) {
            if (EINTR == errno || EAGAIN == errno) {
                continue;
            }
            return -1;
        }
        if (0 == rc) {
            break;
        }
        got += (size_t) rc;
    }
    return (0 < got) ? 0 : -1;
}

static int write_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;
    ssize_t rc;

    while (done < len) {
        rc = write(fd, &buf[done], len - done);
        if (0 > rc) {
            if (EINTR == errno || EAGAIN == errno) {
                continue;
            }
            return -1;
        }
        done += (size_t) rc;
    }
    return 0;
}

/* The singleton: name itself, tell the parent its name, wait for the
 * server's URI, connect, and fence */
static int singleton(int name_fd, int uri_fd)
{
    pmix_proc_t me;
    pmix_info_t info;
    pmix_status_t rc;
    uint32_t tmo = FENCE_TIMEOUT;
    char uri[4096];

    rc = PMIx_Init(&me, NULL, 0);
    if (PMIX_ERR_UNREACH != rc && PMIX_SUCCESS != rc) {
        fprintf(stderr, "singleton: first PMIx_Init returned %s\n", PMIx_Error_string(rc));
        return 1;
    }
    if (0 != strncmp(me.nspace, "singleton.", strlen("singleton."))) {
        fprintf(stderr, "singleton: came up as %s:%u, not as a singleton\n", me.nspace, me.rank);
        return 1;
    }
    if (0 != write_all(name_fd, me.nspace, strlen(me.nspace) + 1)) {
        perror("singleton: write");
        return 1;
    }
    close(name_fd);

    if (0 != read_all(uri_fd, uri, sizeof(uri))) {
        fprintf(stderr, "singleton: no server URI\n");
        return 1;
    }
    close(uri_fd);

    PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
    rc = PMIx_Init(&me, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "singleton: PMIx_Init with the server's URI returned %s\n",
                PMIx_Error_string(rc));
        return 1;
    }

    PMIX_INFO_LOAD(&info, PMIX_TIMEOUT, &tmo, PMIX_UINT32);
    rc = PMIx_Fence(&me, 1, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "singleton: PMIx_Fence returned %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* once for each PMIx_Init */
    PMIx_Finalize(NULL, 0);
    PMIx_Finalize(NULL, 0);
    return 0;
}

static int wait_child(pid_t pid)
{
    int status, n;
    pid_t rc;

    for (n = 0; n < 10 * CHILD_TIMEOUT; n++) {
        rc = waitpid(pid, &status, WNOHANG);
        if (pid == rc) {
            if (WIFSIGNALED(status)) {
                fprintf(stderr, "singleton killed by signal %d\n", WTERMSIG(status));
                return 1;
            }
            return (WIFEXITED(status) && 0 == WEXITSTATUS(status)) ? 0 : 1;
        }
        if (0 > rc && EINTR != errno) {
            perror("waitpid");
            return 1;
        }
        usleep(100000);
    }
    fprintf(stderr, "singleton did not finish within %d seconds\n", CHILD_TIMEOUT);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return 1;
}

int main(int argc, char *argv[])
{
    int name_pipe[2], uri_pipe[2], report_pipe[2] = {-1, -1};
    char nspace[PMIX_MAX_NSLEN + 1], singleton_id[PMIX_MAX_NSLEN + 16];
    char tmpl[] = "/tmp/pmix_singleton_fence.XXXXXX";
    char *tmpdir, report_fd[16], uri[4096];
    pmix_info_t info[3];
    pmix_proc_t proc;
    pmix_status_t rc;
    pid_t pid;
    int failed = 0;
    bool server_up = false;

    (void) argc;
    (void) argv;

    clear_environment();

    if (0 != pipe(name_pipe) || 0 != pipe(uri_pipe)) {
        perror("pipe");
        return 1;
    }
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (0 > pid) {
        perror("fork");
        return 1;
    }
    if (0 == pid) {
        close(name_pipe[0]);
        close(uri_pipe[1]);
        exit(singleton(name_pipe[1], uri_pipe[0]));
    }
    close(name_pipe[1]);
    close(uri_pipe[0]);

    /* learn the singleton's name */
    if (0 != read_all(name_pipe[0], nspace, sizeof(nspace))) {
        fprintf(stderr, "no name from the singleton\n");
        close(uri_pipe[1]);
        wait_child(pid);
        return 1;
    }
    close(name_pipe[0]);
    snprintf(singleton_id, sizeof(singleton_id), "%s.0", nspace);

    tmpdir = mkdtemp(tmpl);
    if (NULL == tmpdir) {
        perror("mkdtemp");
        close(uri_pipe[1]);
        wait_child(pid);
        return 1;
    }
    /* the server writes its URI down this pipe and closes its end, as
     * prte does for Open MPI */
    if (0 != pipe(report_pipe)) {
        perror("pipe");
        failed = 1;
        goto done;
    }
    snprintf(report_fd, sizeof(report_fd), "%d", report_pipe[1]);

    /* start a server to support it */
    PMIX_INFO_LOAD(&info[0], PMIX_SINGLETON, singleton_id, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_SERVER_TMPDIR, tmpdir, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_TCP_REPORT_URI, report_fd, PMIX_STRING);
    rc = PMIx_server_init(&module, info, 3);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init returned %s\n", PMIx_Error_string(rc));
        close(report_pipe[1]);
        failed = 1;
        goto done;
    }
    server_up = true;

    /* the host registers the singleton's job as it would any other */
    rc = PMIx_server_register_nspace(nspace, 1, NULL, 0, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(stderr, "PMIx_server_register_nspace returned %s\n", PMIx_Error_string(rc));
        failed = 1;
        goto done;
    }
    PMIX_LOAD_PROCID(&proc, nspace, 0);
    rc = PMIx_server_register_client(&proc, geteuid(), getegid(), &host_object, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(stderr, "PMIx_server_register_client returned %s\n", PMIx_Error_string(rc));
        failed = 1;
        goto done;
    }
    /* a second registration by the host is a genuine duplicate */
    rc = PMIx_server_register_client(&proc, geteuid(), getegid(), &host_object, NULL, NULL);
    if (PMIX_ERR_DUPLICATE_KEY != rc) {
        fprintf(stderr, "second PMIx_server_register_client returned %s, not %s\n",
                PMIx_Error_string(rc), PMIx_Error_string(PMIX_ERR_DUPLICATE_KEY));
        failed = 1;
        goto done;
    }

    /* only now let the singleton connect, so that its fence finds the
     * host's registration in place */
    if (0 != read_all(report_pipe[0], uri, sizeof(uri))) {
        fprintf(stderr, "the server reported no URI\n");
        failed = 1;
        goto done;
    }
    if (0 != write_all(uri_pipe[1], uri, strlen(uri) + 1)) {
        perror("write");
        failed = 1;
        goto done;
    }

done:
    if (0 <= report_pipe[0]) {
        close(report_pipe[0]);
    }
    close(uri_pipe[1]);
    if (0 != wait_child(pid)) {
        failed = 1;
    }
    if (0 == failed) {
        if (!connected_called) {
            fprintf(stderr, "the host was never told the singleton connected\n");
            failed = 1;
        } else if (connected_object != &host_object) {
            fprintf(stderr, "client_connected received server_object %p, not the host's %p\n",
                    connected_object, (void *) &host_object);
            failed = 1;
        }
    }
    if (server_up) {
        PMIx_server_finalize();
    }
    rmdir(tmpdir);

    fprintf(stdout, "%s singleton-fence\n", (0 == failed) ? "PASS" : "FAIL");
    return failed;
}
