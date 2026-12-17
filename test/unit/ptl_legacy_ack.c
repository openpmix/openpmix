/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * A connect-ack laid out the way a released v4.1 peer lays it out must
 * still connect.
 *
 * v4.1.0 through v4.2.2 counted the connector-flag byte twice when sizing
 * the message, so a connect-ack ends with one zero byte after the gds name.
 * A peer sending no info blob therefore has that byte where the blob would
 * be. The server used to ignore the failure to unpack an info count from
 * it; hardening the blob parse turned that failure into a refused
 * connection, and every v4.1 client failed PMIx_Init against the new
 * server - which only the cross-version CI leg noticed. See
 * PMIX_PTL_LEGACY_PAD in ptl_base_connection_hdlr.c.
 *
 * Each case runs a real server in a forked child, which starts a separate
 * process - this test again, exec'd - to send the message on a raw socket
 * and hand back the status word it is answered with. The client case
 * covers pmix_ptl_base_connection_handler's parse; the tool case covers
 * process_tool_request's, which carried the same strict check. A
 * scheduler of v4.2 or later given no name sends PMIX_SCHEDULER_WITH_ID
 * with an empty one; it is taken as a scheduler that needs a name, named
 * by the host, and - since it reads none back - sent none.
 *
 * The connecting process is a process of its own, exec'd with the
 * environment PMIx_server_setup_fork prepared, because that is what a
 * server checks a peer of an earlier release by: it finds the process
 * holding the connection, reads the rank's token from the environment it
 * was started with, and gives the host that process's pid. So the cases
 * also cover the refusals - a client started without its rank's token,
 * or with another rank's, one that declares an earlier release while
 * naming this release's wire format, and a second process started with
 * the token the first was accepted with and bound to its pid - and check
 * that the host is given the pid of the process that connected, and the
 * release it declared. The process accepted connects again, and is
 * refused while it looks as if it started later than the one its token
 * was bound to - a process given the same pid
 * (pmix_util_proc_start_test_shift). With the server made unable to look at the owner's
 * processes (pmix_util_getpid_test_denied), a tool that names no rank is
 * taken and the host given no pid, and a client is refused. With the
 * search limited to one descriptor (ptl_base_legacy_search_max_fds), a
 * client is refused and the server's message names the limit. With
 * ptl_base_max_pending_connections at one, a client that connects while
 * another waits to be looked for is refused, the other taken, and one
 * that connects once that one has gone taken too.
 *
 * Each case also requires the server to log no error for the message. The
 * parsers once unpacked a count out of the pad and took the failure as
 * "no blob" - correctly, but the unpack logged a PMIX ERROR line for it, so
 * a server printed two for every v4.1 or v4.2 client it took. The child's
 * stderr goes to a file in the scratch directory, which is searched for
 * that line.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops_types.h"
#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/base/ptl_base_handshake.h"
#include "src/util/pmix_getid.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define LEGACY_NSPACE  "legacy.ns"
#define LEGACY_VERSION "4.1.3"
#define LEGACY_PSEC    "native"
#define LEGACY_BFROPS  "v41"
#define LEGACY_GDS     "hash"

#define CHILD_PASS  0
#define CHILD_FAIL  1
#define CHILD_SETUP 2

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

/* this test, as exec'd to be the connecting process */
static const char *self;

/* the connecting process sends the connect-ack of a scheduler of an
 * earlier release given no name - PMIX_SCHEDULER_WITH_ID, with an empty
 * one - in place of a tool's */
static bool as_sched = false;

/* what the connecting process reports when the server sent it a name
 * after the status: a scheduler of an earlier release reads none */
#define ANSWER_SENT_NAME (INT32_MIN + 1)

/* what the host was told of the connection - written on the server's
 * progress thread before it answers, read once the answer is in */
static volatile pid_t host_pid = 0;
static volatile bool host_version = false;

static void note_info(const pmix_info_t *info, size_t ninfo)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_PROC_PID) && PMIX_PID == info[n].value.type) {
            host_pid = info[n].value.data.pid;
        } else if (PMIx_Check_key(info[n].key, PMIX_VERSION_INFO) &&
                   PMIX_STRING == info[n].value.type && NULL != info[n].value.data.string &&
                   0 == strcmp(info[n].value.data.string, LEGACY_VERSION)) {
            host_version = true;
        }
    }
}

static void tool_connected(pmix_info_t *info, size_t ninfo, pmix_tool_connection_cbfunc_t cbfunc,
                           void *cbdata)
{
    pmix_proc_t proc;

    note_info(info, ninfo);
    PMIX_LOAD_PROCID(&proc, "legacy.tool", 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static pmix_status_t client_connected2(const pmix_proc_t *proc, void *server_object,
                                       pmix_info_t info[], size_t ninfo, pmix_op_cbfunc_t cbfunc,
                                       void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object, cbfunc, cbdata);

    note_info(info, ninfo);
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected,
    .client_connected2 = client_connected2
};

/* the token the connecting process is started with */
typedef enum {
    TOKEN_RIGHT,     /* its rank's, as setup_fork prepared it */
    TOKEN_NONE,      /* none: its rank was registered, never prepared for it */
    TOKEN_OTHER_RANK /* the one setup_fork prepared for rank 1 */
} token_mode_t;

typedef struct {
    bool tool;
    token_mode_t token;
    const char *bfrops;
    pmix_status_t expect;
    /* a second process, started with the same environment once the first
     * was accepted, which the rank's token - bound to the first - must
     * not let in */
    bool again;
    /* the server may not look at the processes of the connection's
     * owner, as for another user's peer */
    bool denied;
    /* the same process, once accepted, connects again: refused while it
     * looks as if it started later than the process the token was bound
     * to - one given the same pid - and taken when it does not */
    bool reconnect;
    /* the server looks through no more than one descriptor for the
     * process holding the connection, and says so */
    bool limited;
    /* ptl_base_max_pending_connections is 1: the process connects again
     * while its first connection waits to be looked for, and that second
     * connection is refused PMIX_ERR_OUT_OF_RESOURCE */
    bool crowded;
    /* with `tool`: the connect-ack is a nameless scheduler's (as_sched) */
    bool sched;
} legacy_case_t;

/* Build the connect-ack a v4.1 simple client or self-started tool sends,
 * with no info blob - and the trailing pad byte. With as_sched, a
 * scheduler's of an earlier release given no name: its uid and gid, then
 * an empty namespace and an invalid rank */
static char *build_legacy_ack(bool tool, const char *bfrops, const pmix_byte_object_t *cred,
                              size_t *sz)
{
    pmix_ptl_hdr_t hdr;
    pmix_proc_t proc;
    char *msg;
    size_t csize, payload;
    uint8_t flag, bftype = PMIX_BFROP_BUFFER_NON_DESC;

    PMIX_LOAD_PROCID(&proc, LEGACY_NSPACE, 0);
    payload = strlen(LEGACY_PSEC) + 1 + sizeof(uint32_t) + cred->size + 1;
    if (tool && as_sched) {
        flag = PMIX_SCHEDULER_WITH_ID;
        PMIX_LOAD_PROCID(&proc, NULL, PMIX_RANK_INVALID);
        payload += 2 * sizeof(uint32_t) + strlen(proc.nspace) + 1 + sizeof(uint32_t);
    } else if (tool) {
        flag = PMIX_TOOL_NEEDS_ID;
        payload += 2 * sizeof(uint32_t);
    } else {
        flag = PMIX_SIMPLE_CLIENT;
        payload += strlen(proc.nspace) + 1 + sizeof(uint32_t);
    }
    payload += strlen(LEGACY_VERSION) + 1 + strlen(bfrops) + 1 + 1
               + strlen(LEGACY_GDS) + 1;
    payload += 1; // the byte v4.1 counted twice

    memset(&hdr, 0, sizeof(hdr));
    hdr.pindex = -1;
    hdr.tag = UINT32_MAX;
    hdr.nbytes = (uint32_t) payload; // host order, as every release sends it

    *sz = sizeof(hdr) + payload;
    msg = (char *) calloc(1, *sz);
    memcpy(msg, &hdr, sizeof(hdr));
    csize = sizeof(hdr);

    PMIX_PTL_PUT_STRING(LEGACY_PSEC);
    PMIX_PTL_PUT_U32(cred->size);
    PMIX_PTL_PUT_BLOB(cred->bytes, cred->size);
    PMIX_PTL_PUT_U8(flag);
    if (tool) {
        PMIX_PTL_PUT_U32(getuid());
        PMIX_PTL_PUT_U32(getgid());
        if (as_sched) {
            PMIX_PTL_PUT_PROCID(proc);
        }
    } else {
        PMIX_PTL_PUT_PROCID(proc);
    }
    PMIX_PTL_PUT_STRING(LEGACY_VERSION);
    PMIX_PTL_PUT_STRING(bfrops);
    PMIX_PTL_PUT_U8(bftype);
    PMIX_PTL_PUT_STRING(LEGACY_GDS);
    /* the pad byte is already zero */
    return msg;
}

/* Open a connection to the server at `port` and send it the
 * connect-ack: the socket, or -1 */
static int legacy_send(int port, bool tool, const char *bfrops)
{
    pmix_byte_object_t cred;
    char credbytes[sizeof(uid_t) + sizeof(gid_t)];
    uid_t euid;
    gid_t egid;
    struct sockaddr_in sa;
    struct timeval tv = {20, 0};
    char *msg;
    size_t sz;
    int sd;

    sd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (0 > sd || 0 != connect(sd, (struct sockaddr *) &sa, sizeof(sa))) {
        return -1;
    }
    setsockopt(sd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* a native credential over TCP, as psec/native builds one: the
     * effective uid, then the effective gid */
    euid = geteuid();
    egid = getegid();
    memcpy(credbytes, &euid, sizeof(uid_t));
    memcpy(credbytes + sizeof(uid_t), &egid, sizeof(gid_t));
    cred.bytes = credbytes;
    cred.size = sizeof(uid_t) + sizeof(gid_t);
    msg = build_legacy_ack(tool, bfrops, &cred, &sz);
    if ((ssize_t) sz != write(sd, msg, sz)) {
        free(msg);
        close(sd);
        return -1;
    }
    free(msg);
    return sd;
}

/* Write the status word the connection `sd` is answered with to `fd` -
 * INT32_MIN if it closes without one - and close it */
static int legacy_answer(int fd, int sd)
{
    uint32_t reply;
    int32_t answer = INT32_MIN;

    /* the first thing back is the status, in network order */
    if (sizeof(reply) == read(sd, &reply, sizeof(reply))) {
        answer = (int32_t) ntohl(reply);
    }
    if (as_sched && PMIX_SUCCESS == answer) {
        char ns[PMIX_MAX_NSLEN + 1];
        size_t got = 0;
        ssize_t r;

        /* next is the server's own namespace - not the name the host gave
         * us, which we would not read */
        while (got < sizeof(ns) && 0 < (r = read(sd, ns + got, sizeof(ns) - got))) {
            got += (size_t) r;
        }
        ns[PMIX_MAX_NSLEN] = '\0';
        if (sizeof(ns) == got && 0 == strcmp(ns, "legacy.tool")) {
            answer = ANSWER_SENT_NAME;
        }
    }
    if (sizeof(answer) != write(fd, &answer, sizeof(answer))) {
        return CHILD_SETUP;
    }
    close(sd);
    return CHILD_PASS;
}

/* One connection: send the connect-ack to the server at `port` and write
 * the status word it is answered with to `fd` */
static int legacy_connect(int fd, int port, bool tool, const char *bfrops)
{
    int sd = legacy_send(port, tool, bfrops);

    if (0 > sd) {
        return CHILD_SETUP;
    }
    return legacy_answer(fd, sd);
}

/* Two connections, the second opened while the first waits for its
 * answer: write the second's answer to `fd`, then the first's - and then
 * that of a third, opened once the first has closed */
static int legacy_crowd(int fd, int port, bool tool, const char *bfrops)
{
    int rc, first = legacy_send(port, tool, bfrops);

    if (0 > first) {
        return CHILD_SETUP;
    }
    /* the first is being looked for by now */
    usleep(300000);
    if (CHILD_PASS != legacy_connect(fd, port, tool, bfrops)) {
        close(first);
        return CHILD_SETUP;
    }
    rc = legacy_answer(fd, first);
    if (CHILD_PASS != rc) {
        return rc;
    }
    /* the server has seen the first close by now */
    usleep(300000);
    return legacy_connect(fd, port, tool, bfrops);
}

/* The connecting process: connect `rounds` times, each after the first
 * once a byte arrives on `gofd` */
static int legacy_client(int fd, int port, bool tool, const char *bfrops, int rounds, int gofd)
{
    char go;
    int k, rc = CHILD_PASS;

    if (0 == rounds) {
        return legacy_crowd(fd, port, tool, bfrops);
    }
    for (k = 0; k < rounds && CHILD_PASS == rc; k++) {
        if (0 < k && 1 != read(gofd, &go, 1)) {
            return CHILD_SETUP;
        }
        rc = legacy_connect(fd, port, tool, bfrops);
    }
    return rc;
}

/* the answer to the connecting process's next connection, after the
 * byte that lets it connect */
static pmix_status_t next_answer(int gofd, int fd)
{
    int32_t answer = INT32_MIN;
    char go = 'x';

    /* the server has seen the last connection close by now */
    usleep(300000);
    if (1 != write(gofd, &go, 1) || sizeof(answer) != read(fd, &answer, sizeof(answer))) {
        return (pmix_status_t) INT32_MIN;
    }
    return (pmix_status_t) answer;
}

/* A server that takes legacy clients, and the process that connects to
 * it, started with the environment the case calls for */
static int legacy_child(const legacy_case_t *lc)
{
    pmix_status_t rc;
    pmix_proc_t proc;
    pmix_nspace_t ns;
    char *p, **env = NULL, portstr[16], fdstr[16], gostr[16];
    char *args[] = {(char *) self, "--legacy-client", fdstr, portstr,
                    lc->tool ? (lc->sched ? "2" : "1") : "0", (char *) lc->bfrops,
                    lc->reconnect ? "3" : (lc->crowded ? "0" : "1"), gostr, NULL};
    int32_t answer;
    int pfd[2], gfd[2], status;
    pid_t client, second;

    if (lc->limited) {
        setenv("PMIX_MCA_ptl_base_legacy_search_max_fds", "1", 1);
    }
    if (lc->crowded) {
        setenv("PMIX_MCA_ptl_base_max_pending_connections", "1", 1);
    }
    {
        /* tools connect here, which a server takes only with tool support */
        pmix_info_t tsinfo;
        bool tsflag = true;

        PMIX_INFO_LOAD(&tsinfo, PMIX_SERVER_TOOL_SUPPORT, &tsflag, PMIX_BOOL);
        rc = PMIx_server_init(&mymodule, &tsinfo, 1);
        PMIX_INFO_DESTRUCT(&tsinfo);
    }
    if (PMIX_SUCCESS != rc) {
        return CHILD_SETUP;
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    pmix_util_getpid_test_denied = lc->denied;
    if (lc->crowded) {
        /* long enough for the second connection to arrive */
        pmix_ptl_base_legacy_search_test_delay = 1000000;
    }
#endif
    env = PMIx_Argv_copy(environ);
    if (!lc->tool) {
        pmix_info_t jsinfo;
        uint32_t jsize = 2;
        pmix_rank_t r;

        PMIX_INFO_LOAD(&jsinfo, PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
        PMIX_LOAD_NSPACE(ns, LEGACY_NSPACE);
        rc = PMIx_server_register_nspace(ns, 2, &jsinfo, 1, NULL, NULL);
        PMIX_INFO_DESTRUCT(&jsinfo);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            fprintf(stderr, "register_nspace: %s\n", PMIx_Error_string(rc));
            return CHILD_SETUP;
        }
        for (r = 0; r < 2; r++) {
            PMIX_LOAD_PROCID(&proc, LEGACY_NSPACE, r);
            rc = PMIx_server_register_client(&proc, getuid(), getgid(), NULL, NULL, NULL);
            if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
                fprintf(stderr, "register_client: %s\n", PMIx_Error_string(rc));
                return CHILD_SETUP;
            }
        }
        if (TOKEN_NONE != lc->token) {
            PMIX_LOAD_PROCID(&proc, LEGACY_NSPACE, (TOKEN_RIGHT == lc->token) ? 0 : 1);
            rc = PMIx_server_setup_fork(&proc, &env);
            if (PMIX_SUCCESS != rc) {
                fprintf(stderr, "setup_fork: %s\n", PMIx_Error_string(rc));
                return CHILD_SETUP;
            }
        }
    }
    if (NULL == pmix_ptl_base.listener.uri ||
        NULL == (p = strrchr(pmix_ptl_base.listener.uri, ':'))) {
        return CHILD_SETUP;
    }
    snprintf(portstr, sizeof(portstr), "%d", atoi(p + 1));
    if (0 != pipe(pfd)) {
        return CHILD_SETUP;
    }
    if (0 != pipe(gfd)) {
        return CHILD_SETUP;
    }
    snprintf(fdstr, sizeof(fdstr), "%d", pfd[1]);
    snprintf(gostr, sizeof(gostr), "%d", gfd[0]);
    client = fork();
    if (0 > client) {
        return CHILD_SETUP;
    }
    if (0 == client) {
        close(pfd[0]);
        close(gfd[1]);
        execve(self, args, env);
        _exit(CHILD_SETUP);
    }
    close(pfd[1]);
    close(gfd[0]);
    if (sizeof(answer) != read(pfd[0], &answer, sizeof(answer))) {
        close(gfd[1]);
        (void) waitpid(client, &status, 0);
        fprintf(stderr, "the connecting process did not report\n");
        return CHILD_SETUP;
    }
    if (lc->crowded) {
        /* that was the second connection's answer; the first's follows */
        if (PMIX_ERR_OUT_OF_RESOURCE != (pmix_status_t) answer) {
            fprintf(stderr, "a client connecting while another waited to be looked for was "
                            "answered %s, expected %s\n",
                    PMIx_Error_string((pmix_status_t) answer),
                    PMIx_Error_string(PMIX_ERR_OUT_OF_RESOURCE));
            close(gfd[1]);
            (void) waitpid(client, &status, 0);
            return CHILD_FAIL;
        }
        if (sizeof(answer) != read(pfd[0], &answer, sizeof(answer))) {
            close(gfd[1]);
            (void) waitpid(client, &status, 0);
            fprintf(stderr, "the connecting process did not report its first connection\n");
            return CHILD_SETUP;
        }
        if (PMIX_SUCCESS == (pmix_status_t) answer) {
            int32_t third = INT32_MIN;

            /* the first has left the count of clients waiting */
            if (sizeof(third) != read(pfd[0], &third, sizeof(third)) ||
                PMIX_SUCCESS != (pmix_status_t) third) {
                fprintf(stderr, "a client connecting once the one waiting was taken was "
                                "answered %s\n",
                        PMIx_Error_string((pmix_status_t) third));
                close(gfd[1]);
                (void) waitpid(client, &status, 0);
                return CHILD_FAIL;
            }
        }
    }
    if (lc->reconnect && PMIX_SUCCESS == (pmix_status_t) answer) {
        pmix_status_t later, again;

        pmix_util_proc_start_test_shift = 1;
        later = next_answer(gfd[1], pfd[0]);
        pmix_util_proc_start_test_shift = 0;
        again = next_answer(gfd[1], pfd[0]);
        if (PMIX_ERR_INVALID_CRED != later || PMIX_SUCCESS != again) {
            fprintf(stderr, "connecting again as a later process was answered %s, and as "
                            "itself %s\n",
                    PMIx_Error_string(later), PMIx_Error_string(again));
            close(gfd[1]);
            (void) waitpid(client, &status, 0);
            return CHILD_FAIL;
        }
    }
    close(gfd[1]);
    (void) waitpid(client, &status, 0);
    if (lc->again && PMIX_SUCCESS == (pmix_status_t) answer) {
        int32_t again = INT32_MIN;
        int wfd[2];

        /* the first process closed its end of the pipe as it reported, so
         * the second has a pipe of its own */
        if (0 != pipe(wfd)) {
            return CHILD_SETUP;
        }
        snprintf(fdstr, sizeof(fdstr), "%d", wfd[1]);
        second = fork();
        if (0 > second) {
            return CHILD_SETUP;
        }
        if (0 == second) {
            close(wfd[0]);
            execve(self, args, env);
            _exit(CHILD_SETUP);
        }
        close(wfd[1]);
        if (sizeof(again) != read(wfd[0], &again, sizeof(again))) {
            (void) waitpid(second, &status, 0);
            fprintf(stderr, "the second connecting process did not report\n");
            return CHILD_SETUP;
        }
        (void) waitpid(second, &status, 0);
        if (PMIX_ERR_INVALID_CRED != (pmix_status_t) again) {
            fprintf(stderr, "a second process with the rank's token was answered %s, "
                            "expected %s\n",
                    PMIx_Error_string((pmix_status_t) again),
                    PMIx_Error_string(PMIX_ERR_INVALID_CRED));
            return CHILD_FAIL;
        }
    }
    PMIx_Argv_free(env);

    if (INT32_MIN == answer) {
        fprintf(stderr, "closed without a status\n");
        return CHILD_FAIL;
    }
    if (ANSWER_SENT_NAME == answer) {
        fprintf(stderr, "the server sent the scheduler the host's name, which it does not "
                        "read\n");
        return CHILD_FAIL;
    }
    if (lc->expect != (pmix_status_t) answer) {
        fprintf(stderr, "answered %s, expected %s\n", PMIx_Error_string((pmix_status_t) answer),
                PMIx_Error_string(lc->expect));
        return CHILD_FAIL;
    }
    if (PMIX_SUCCESS == lc->expect && lc->denied) {
        if (0 != host_pid) {
            fprintf(stderr, "the host was given pid %ld, which the server could not have "
                            "found\n",
                    (long) host_pid);
            return CHILD_FAIL;
        }
    } else if (PMIX_SUCCESS == lc->expect) {
        if (host_pid != client) {
            fprintf(stderr, "the host was given pid %ld, not %ld\n", (long) host_pid,
                    (long) client);
            return CHILD_FAIL;
        }
        if (!lc->tool && !host_version) {
            fprintf(stderr, "the host was not given the client's release\n");
            return CHILD_FAIL;
        }
    }
    if (lc->limited) {
        /* the server's message is written from its progress thread */
        usleep(300000);
    }
    /* no finalize: the server would wait on a peer this test never runs */
    return CHILD_PASS;
}

static char scratch[256];

/* whether the child's stderr holds a line the library logs for an
 * error - echoing all of it, which also carries the child's own reason
 * for a failure */
static bool logged_error(const char *path, const char *says, bool *said)
{
    char line[512];
    bool found = false;
    FILE *fp = fopen(path, "r");

    *said = false;
    if (NULL == fp) {
        return true;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        fprintf(stdout, "    stderr: %s", line);
        if (NULL != strstr(line, "PMIX ERROR")) {
            found = true;
        }
        if (NULL != says && NULL != strstr(line, says)) {
            *said = true;
        }
    }
    fclose(fp);
    return found;
}

static void run_case(const char *name, const char *quiet, const legacy_case_t *lc)
{
    pid_t pid;
    int status, fd;
    char detail[64], errpath[300];

    snprintf(errpath, sizeof(errpath), "%s/%s.stderr", scratch, lc->tool ? "tool" : "client");
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (0 == pid) {
        alarm(30);
        fd = open(errpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (0 <= fd) {
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
        _exit(legacy_child(lc));
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        report(name, 0, "fork/wait failed");
    } else if (WIFSIGNALED(status)) {
        snprintf(detail, sizeof(detail), "child died on signal %d", WTERMSIG(status));
        report(name, 0, detail);
    } else if (CHILD_SETUP == WEXITSTATUS(status)) {
        report(name, 0, "test setup failed");
    } else {
        bool said;
        bool logged = logged_error(errpath, lc->limited ? "ptl_base_legacy_search_max_fds" : NULL,
                                   &said);

        report(name, CHILD_PASS == WEXITSTATUS(status) && (!lc->limited || said),
               (CHILD_PASS == WEXITSTATUS(status)) ? "the server did not name the limit"
                                                    : "see above");
        if (NULL != quiet) {
            report(quiet, !logged, "the server logged an error");
        }
    }
}

/* The servers here exit without finalizing, which leaves their socket
 * directories and rendezvous files behind: give them a directory of their
 * own, removed when the test ends */

static int scratch_rm(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    PMIX_HIDE_UNUSED_PARAMS(st, flag, ftw);
    return remove(path);
}

static void scratch_done(void)
{
    if ('\0' != scratch[0]) {
        (void) nftw(scratch, scratch_rm, 16, FTW_DEPTH | FTW_PHYS);
    }
}

static bool scratch_start(void)
{
    const char *base = getenv("TMPDIR");

    snprintf(scratch, sizeof(scratch), "%s/pmix_ut.XXXXXX", (NULL == base) ? "/tmp" : base);
    if (NULL == mkdtemp(scratch)) {
        scratch[0] = '\0';
        return false;
    }
    setenv("TMPDIR", scratch, 1);
    atexit(scratch_done);
    return true;
}

int main(int argc, char **argv)
{
    static const legacy_case_t padded_client = {false, TOKEN_RIGHT, LEGACY_BFROPS, PMIX_SUCCESS,
                                                false, false, false, false, false, false};
    static const legacy_case_t bound_client = {false, TOKEN_RIGHT, LEGACY_BFROPS, PMIX_SUCCESS,
                                               true, false, false, false, false, false};
    static const legacy_case_t padded_tool = {true, TOKEN_NONE, LEGACY_BFROPS, PMIX_SUCCESS,
                                              false, false, false, false, false, false};
    static const legacy_case_t no_token = {false, TOKEN_NONE, LEGACY_BFROPS,
                                           PMIX_ERR_INVALID_CRED, false, false, false, false,
                                           false, false};
    static const legacy_case_t other_token = {false, TOKEN_OTHER_RANK, LEGACY_BFROPS,
                                              PMIX_ERR_INVALID_CRED, false, false, false, false,
                                           false, false};
    static const legacy_case_t client_v70 = {false, TOKEN_RIGHT, "v70", PMIX_ERR_NOT_SUPPORTED,
                                             false, false, false, false, false, false};
    static const legacy_case_t tool_v70 = {true, TOKEN_NONE, "v70", PMIX_ERR_NOT_SUPPORTED,
                                           false, false, false, false, false, false};
    static const legacy_case_t denied_tool = {true, TOKEN_NONE, LEGACY_BFROPS, PMIX_SUCCESS,
                                              false, true, false, false, false, false};
    static const legacy_case_t denied_client = {false, TOKEN_RIGHT, LEGACY_BFROPS,
                                                PMIX_ERR_INVALID_CRED, false, true, false, false,
                                                false, false};
    static const legacy_case_t restarted_client = {false, TOKEN_RIGHT, LEGACY_BFROPS,
                                                   PMIX_SUCCESS, false, false, true, false,
                                                   false, false};
    static const legacy_case_t crowded_client = {false, TOKEN_RIGHT, LEGACY_BFROPS,
                                                 PMIX_SUCCESS, false, false, false, false,
                                                 true, false};
    static const legacy_case_t limited_client = {false, TOKEN_RIGHT, LEGACY_BFROPS,
                                                 PMIX_ERR_INVALID_CRED, false, false, false,
                                                 true, false, false};
    static const legacy_case_t nameless_sched = {true, TOKEN_NONE, LEGACY_BFROPS, PMIX_SUCCESS,
                                                 false, false, false, false, false, true};

    if (8 == argc && 0 == strcmp(argv[1], "--legacy-client")) {
        as_sched = (2 == atoi(argv[4]));
        return legacy_client(atoi(argv[2]), atoi(argv[3]), 0 != atoi(argv[4]), argv[5],
                             atoi(argv[6]), atoi(argv[7]));
    }
    self = argv[0];
#if PMIX_ENABLE_LEGACY_CLIENTS
    /* these cases are about the TCP listener, which a server opens for
     * clients and tools of earlier releases */
    setenv("PMIX_MCA_ptl_base_legacy_clients", "1", 1);
#else
    fprintf(stdout, "this PMIx takes no clients or tools of earlier releases, so a "
                    "server has no TCP listener for these cases\n");
    return 77;
#endif
#if !PMIX_UTIL_HAVE_GETPID_TCP
    fprintf(stdout, "a server here cannot find the process holding a TCP connection, so it "
                    "takes no client or tool of an earlier release\n");
    return 77;
#endif
    if (!scratch_start()) {
        fprintf(stderr, "could not make a scratch directory\n");
        return 1;
    }

    fprintf(stdout, "\n=== v4.1-shaped connect-ack unit tests ===\n\n");
    run_case("a v4.1 client's padded connect-ack connects, and the host is given its pid "
             "and release",
             "...and the server logs no error for it", &padded_client);
    run_case("a v4.1 tool's padded connect-ack connects, and the host is given its pid",
             "...and the server logs no error for it", &padded_tool);
    run_case("a scheduler of an earlier release given no name connects, named by the host, "
             "and is sent no name",
             "...and the server logs no error for it", &nameless_sched);

    fprintf(stdout, "\n=== identifying a client of an earlier release ===\n\n");
    run_case("a client started without its rank's token is refused", NULL, &no_token);
    run_case("a client started with another rank's token is refused", NULL, &other_token);
    run_case("a client declaring v4.1 and naming v70 is refused", NULL, &client_v70);
    run_case("a second process with the token the first bound is refused", NULL, &bound_client);
    run_case("the first process connects again, but not as one that took its pid later",
             NULL, &restarted_client);
    run_case("a tool declaring v4.1 and naming v70 is refused", NULL, &tool_v70);

    fprintf(stdout, "\n=== a peer whose owner's processes the server may not look at ===\n\n");
    run_case("a tool that names no rank is taken, and the host is given no pid", NULL,
             &denied_tool);
    run_case("a client is refused", NULL, &denied_client);

    fprintf(stdout, "\n=== a search for the peer's process that meets its limit ===\n\n");
    run_case("a client whose process is not found within ptl_base_legacy_search_max_fds "
             "descriptors is refused, and the server names the limit",
             NULL, &limited_client);

    fprintf(stdout, "\n=== clients waiting to be looked for ===\n\n");
    run_case("a client that connects while ptl_base_max_pending_connections clients wait to "
             "be looked for is refused PMIX_ERR_OUT_OF_RESOURCE, the one waiting taken, and "
             "one after it taken",
             NULL, &crowded_client);
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
