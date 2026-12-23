/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit test: a PMIX_TIMEOUT given to PMIx_Init or PMIx_tool_init bounds
 * the connect, the handshake and the wait for the job data together.
 *
 * A stand-in server takes the connection and then:
 *
 *   - never answers;
 *   - sends its answer a byte at a time, each well within the timeout,
 *     which together take far longer;
 *   - completes the handshake, and never answers the request for the job
 *     data - or answers it after the init has given up, which must do
 *     nothing: the init's own memory is gone by then.
 *
 * Each init must return PMIX_ERR_TIMEOUT once the timeout has passed. So
 * must that of a client no server was named to, which finds such a server
 * by a system server's file: a server that does not answer is not the same
 * as none, and the client is not a singleton. With no PMIX_TIMEOUT an init
 * waits on for the job data, and a value that is not a count of seconds is
 * refused.
 *
 * The cases run side by side, each in processes of its own.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/ptl_types.h"

#include <arpa/inet.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define SERVER_ID "init.timeout.server"
#define HOST      "init-timeout-host"
/* the timeout given, and how much later than it an init may return: the
 * whole of the process's setup and teardown, on a loaded machine */
#define TIMEOUT 2
#define SLACK   6

typedef enum {
    SILENT,
    TRICKLE,
    NO_JOB_DATA,
    LATE_DATA,
    CLOSES
} stub_t;

typedef struct {
    const char *name;
    stub_t stub;
    bool tool;
    bool system;  // found by a system server's file, rather than named
    int timeout;  // -1 for none
    int want;
} case_t;

static const case_t cases[] = {
    {"a client of a server that never answers", SILENT, false, false, TIMEOUT, PMIX_ERR_TIMEOUT},
    {"a tool of a server that never answers", SILENT, true, false, TIMEOUT, PMIX_ERR_TIMEOUT},
    {"a client that finds such a server for itself", SILENT, false, true, TIMEOUT,
     PMIX_ERR_TIMEOUT},
    {"a client of a server that answers a byte at a time", TRICKLE, false, false, TIMEOUT,
     PMIX_ERR_TIMEOUT},
    {"a tool of a server that answers a byte at a time", TRICKLE, true, false, TIMEOUT,
     PMIX_ERR_TIMEOUT},
    {"a client given no job data", NO_JOB_DATA, false, false, TIMEOUT, PMIX_ERR_TIMEOUT},
    {"a tool given no job data", NO_JOB_DATA, true, false, TIMEOUT, PMIX_ERR_TIMEOUT},
    {"a client whose job data comes too late", LATE_DATA, false, false, TIMEOUT,
     PMIX_ERR_TIMEOUT},
    {"a tool whose job data comes too late", LATE_DATA, true, false, TIMEOUT, PMIX_ERR_TIMEOUT},
    {"a client with no timeout waits for its job data", CLOSES, false, false, -1,
     PMIX_ERR_LOST_CONNECTION},
    {"a tool with no timeout waits for its job data", CLOSES, true, false, -1,
     PMIX_ERR_LOST_CONNECTION},
    {"a client with a timeout of 0 waits for its job data", CLOSES, false, false, 0,
     PMIX_ERR_LOST_CONNECTION},
    {"a client whose timeout is no count of seconds", SILENT, false, false, -2,
     PMIX_ERR_BAD_PARAM},
};
#define NCASES (sizeof(cases) / sizeof(cases[0]))

static bool read_all(int sd, void *buf, size_t len)
{
    size_t got = 0;
    ssize_t n;

    while (got < len) {
        n = read(sd, (char *) buf + got, len - got);
        if (0 >= n) {
            return false;
        }
        got += (size_t) n;
    }
    return true;
}

static bool skip(int sd, size_t len)
{
    char buf[1024];
    size_t n;

    while (0 < len) {
        n = (sizeof(buf) < len) ? sizeof(buf) : len;
        if (!read_all(sd, buf, n)) {
            return false;
        }
        len -= n;
    }
    return true;
}

static bool send_u32(int sd, uint32_t val)
{
    val = htonl(val);
    return (ssize_t) sizeof(val) == write(sd, &val, sizeof(val));
}

/* the choice a server answers an offer with: a status, a length, and
 * native, v70, a fully described buffer and hash */
static size_t build_choice(char *msg)
{
    static const char names[] = "native\0v70\0";
    uint32_t u32;
    size_t len = sizeof(names) - 1;

    memcpy(msg + 8, names, len);
    msg[8 + len++] = (char) PMIX_BFROP_BUFFER_FULLY_DESC;
    memcpy(msg + 8 + len, "hash", 5);
    len += 5;
    u32 = htonl((uint32_t) PMIX_SUCCESS);
    memcpy(msg, &u32, 4);
    u32 = htonl((uint32_t) len);
    memcpy(msg + 4, &u32, 4);
    return 8 + len;
}

/* what the server sends once it has the credential */
static bool accept_peer(int sd, bool tool)
{
    char nspace[PMIX_MAX_NSLEN + 1];

    if (!send_u32(sd, (uint32_t) PMIX_SUCCESS)) {
        return false;
    }
    if (!tool) {
        /* the client's index */
        return send_u32(sd, 0);
    }
    memset(nspace, 0, sizeof(nspace));
    snprintf(nspace, sizeof(nspace), "init.timeout.tool");
    if ((ssize_t) sizeof(nspace) != write(sd, nspace, sizeof(nspace)) || !send_u32(sd, 0)) {
        return false;
    }
    memset(nspace, 0, sizeof(nspace));
    snprintf(nspace, sizeof(nspace), SERVER_ID);
    return (ssize_t) sizeof(nspace) == write(sd, nspace, sizeof(nspace)) && send_u32(sd, 0) &&
           send_u32(sd, (uint32_t) PMIX_SUCCESS);
}

/* The server's part, until the peer has gone */
static bool serve(int lsd, const case_t *c)
{
    pmix_ptl_hdr_t hdr;
    char msg[256], byte;
    size_t len, n;
    int sd;

    sd = accept(lsd, NULL, NULL);
    if (0 > sd) {
        return false;
    }
    if (SILENT == c->stub) {
        while (0 < read(sd, msg, sizeof(msg))) {
        }
        return true;
    }
    /* the offer */
    if (!read_all(sd, &hdr, sizeof(hdr)) || !skip(sd, hdr.nbytes)) {
        return false;
    }
    len = build_choice(msg);
    if (TRICKLE == c->stub) {
        for (n = 0; n < len && 1 == write(sd, msg + n, 1); n++) {
            usleep(400000);
        }
        /* it must have given up before it had the whole */
        return n < len;
    }
    /* the credential, and then the request */
    if ((ssize_t) len != write(sd, msg, len) || !read_all(sd, &hdr, sizeof(hdr)) ||
        !skip(sd, hdr.nbytes) || !accept_peer(sd, c->tool) ||
        !read_all(sd, &hdr, sizeof(hdr)) || !skip(sd, ntohl(hdr.nbytes))) {
        return false;
    }
    if (CLOSES == c->stub) {
        sleep(TIMEOUT + 1);
        close(sd);
        return true;
    }
    if (LATE_DATA == c->stub) {
        /* on the tag the request named for it - a client has gone by then */
        sleep(TIMEOUT + 1);
        hdr.nbytes = htonl(8);
        (void) !write(sd, &hdr, sizeof(hdr));
        (void) !write(sd, "too late", 8);
    }
    while (0 < read(sd, &byte, 1)) {
    }
    return true;
}

typedef struct {
    int rc;
    long ms;
} result_t;

/* the process whose init it is */
static void run_init(const case_t *c, const char *dir, const char *uri, int wfd)
{
    struct timeval start, end;
    pmix_info_t info[2];
    pmix_proc_t me;
    result_t res;
    size_t n = 0;
    int tmo = c->timeout;

    setenv("PMIX_BFROP_BUFFER_TYPE", "PMIX_BFROP_BUFFER_FULLY_DESC", 1);
    if (c->system) {
        setenv("PMIX_SYSTEM_TMPDIR", dir, 1);
        setenv("PMIX_HOSTNAME", HOST, 1);
    } else {
        PMIX_INFO_LOAD(&info[n], PMIX_SERVER_URI, uri, PMIX_STRING);
        ++n;
        if (!c->tool) {
            setenv("PMIX_NAMESPACE", "init.timeout.client", 1);
            setenv("PMIX_RANK", "0", 1);
        }
    }
    if (-1 != tmo) {
        PMIX_INFO_LOAD(&info[n], PMIX_TIMEOUT, &tmo, PMIX_INT);
        ++n;
    }
    gettimeofday(&start, NULL);
    res.rc = c->tool ? PMIx_tool_init(&me, info, n) : PMIx_Init(&me, info, n);
    gettimeofday(&end, NULL);
    res.ms = (end.tv_sec - start.tv_sec) * 1000L + (end.tv_usec - start.tv_usec) / 1000L;
    if ((ssize_t) sizeof(res) != write(wfd, &res, sizeof(res))) {
        _exit(1);
    }
    if (LATE_DATA == c->stub) {
        /* be there when it comes */
        sleep(2);
    }
    _exit(0);
}

/* 0 if the case passed, else 1, having said why */
static int run_case(const case_t *c)
{
    char dir[] = "/tmp/pmix-inittmo.XXXXXX";
    char path[256], uri[512], file[256];
    struct sockaddr_un sa;
    result_t res = {0, 0};
    FILE *fp;
    int lsd, fds[2], status = -1;
    bool served, ok;
    pid_t child;

    alarm(60);
    signal(SIGPIPE, SIG_IGN);
    if (NULL == mkdtemp(dir)) {
        return 1;
    }
    snprintf(path, sizeof(path), "%s/s", dir);
    snprintf(file, sizeof(file), "%s/pmix.sys." HOST, dir);
    snprintf(uri, sizeof(uri), SERVER_ID ".0;usock://%s", path);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, strlen(path) + 1);
    lsd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (0 > lsd || 0 != bind(lsd, (struct sockaddr *) &sa, sizeof(sa)) || 0 != listen(lsd, 4) ||
        0 != pipe(fds)) {
        return 1;
    }
    if (c->system) {
        fp = fopen(file, "w");
        if (NULL == fp) {
            return 1;
        }
        fprintf(fp, "%s\n%s\n%lu\n", uri, PMIX_VERSION, (unsigned long) getpid());
        fclose(fp);
        chmod(file, 0644);
    }
    child = fork();
    if (0 == child) {
        close(lsd);
        close(fds[0]);
        run_init(c, dir, uri, fds[1]);
    }
    close(fds[1]);
    /* one refused for its directives connects to nothing */
    served = (0 < child) && (PMIX_ERR_BAD_PARAM == c->want || serve(lsd, c));
    if (!read_all(fds[0], &res, sizeof(res))) {
        res.rc = PMIX_ERROR;
    }
    if (0 < child) {
        waitpid(child, &status, 0);
    }
    unlink(file);
    unlink(path);
    rmdir(dir);

    ok = served && res.rc == c->want && WIFEXITED(status) && 0 == WEXITSTATUS(status);
    if (PMIX_ERR_TIMEOUT == c->want) {
        /* not before its time, nor long after */
        ok = ok && TIMEOUT * 1000L - 50 <= res.ms && (TIMEOUT + SLACK) * 1000L >= res.ms;
    } else if (PMIX_ERR_LOST_CONNECTION == c->want) {
        /* it waited past what the others were given */
        ok = ok && TIMEOUT * 1000L < res.ms;
    }
    if (!ok) {
        printf("    init returned %s after %ld ms, %s, exit status 0x%x\n",
               PMIx_Error_string(res.rc), res.ms,
               served ? "having been served as the case has it" : "not served as the case has it",
               (unsigned) status);
        fflush(stdout);
    }
    return ok ? 0 : 1;
}

int main(void)
{
    pid_t pids[NCASES];
    int status, nfail = 0;
    size_t n;

    printf("\n=== a PMIX_TIMEOUT bounds the whole of an init ===\n\n");
    fflush(stdout);
    unsetenv("PMIX_NAMESPACE");
    unsetenv("PMIX_RANK");
    /* these cases say where their files are */
    unsetenv("XDG_RUNTIME_DIR");
    setenv("PMIX_MCA_psec", "native", 1);
    for (n = 0; n < NCASES; n++) {
        pids[n] = fork();
        if (0 == pids[n]) {
            _exit(run_case(&cases[n]));
        }
    }
    for (n = 0; n < NCASES; n++) {
        status = -1;
        if (0 < pids[n]) {
            waitpid(pids[n], &status, 0);
        }
        if (WIFEXITED(status) && 0 == WEXITSTATUS(status)) {
            printf("  PASS: %s\n", cases[n].name);
        } else {
            printf("  FAIL: %s\n", cases[n].name);
            ++nfail;
        }
    }
    printf("\n%d passed, %d failed\n", (int) NCASES - nfail, nfail);
    return (0 == nfail) ? 0 : 1;
}
