/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Where a server writes the rendezvous files tools find it by, and where a
 * tool looks for them - see src/mca/ptl/base/ptl_base_rndz.c.
 *
 *   - a server's tool files go in <system tmpdir>/pmix-user.<uid>, made
 *     mode 0700, and none in its session tmpdir
 *   - a pmix-user directory that is not the server's - a link, or one
 *     others can write - is reported; the server starts, and writes no
 *     tool files there
 *   - in its place the server writes them in $XDG_RUNTIME_DIR/pmix, where
 *     that is a directory of its user's nobody else can write, and a tool
 *     finds it there; not in one others can write
 *   - a non-root system server's file goes in its pmix-user directory, or
 *     in the system tmpdir when the host names one; a named one it had to
 *     make is removed at finalize, its pmix-user directory in it included
 *   - a tool finds a server by its pid in the server's user's directory;
 *     a file elsewhere below the system tmpdir, where a server of an
 *     earlier release writes, is found only with legacy servers on (ptl_base_legacy_servers)
 *   - a file a tool finds is believed only of its writer: one renamed for
 *     another pid leads to a server the kernel says is not that process,
 *     which is refused; one others may write is passed over; and, as
 *     root, one owned by another user leads to a server the kernel says
 *     is not that user, refused, and a system server's file owned by a
 *     user the tool does not list is not taken
 *   - as root, a singleton looking for the system server passes over a
 *     file at the system tmpdir owned by a user it does not take, and
 *     reaches the server whose file is in root's pmix-user directory
 *   - as root, a file of another user's at a server's name is left alone:
 *     the server starts, writes no file there, and does not touch it
 *   - a session-level server needs a rendezvous ID, or else the session's
 *     ID, and its file is named by it: servers of two sessions share a node, a second of one session
 *     does not start; a tool finds the one whose session it names, the only
 *     one when it names none, and none when there are several
 *   - two servers whose host names no namespace start side by side
 *   - two servers of one namespace and session on one node: without
 *     PMIX_SERVER_RNDZ_DEFER the second does not start; with it, the one
 *     told to defer writes only its file by pid, and a tool naming the
 *     session, the namespace, or nothing reaches the other - while one
 *     naming the deferring server's pid reaches that one
 *   - a session-level server asked to connect to a scheduler, where there
 *     is none, does not take its own session file for the server to find
 *   - the file of a system server that is gone, ahead of that of one that
 *     is running: a tool and a singleton reach the running one, and connect
 *     to no server they would not take to find out
 *   - a scheduler and a system controller write their role's file and the
 *     tool files too, and a tool finds either by its pid; a system
 *     controller that is also the system server writes both system files
 *
 * Each server and tool runs in a child of its own.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SKIP 77

static int npass = 0;
static int nfail = 0;
static char base[512];
static int ntools = 0;

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    char ns[64];

    (void) info;
    (void) ninfo;
    snprintf(ns, sizeof(ns), "rndzdirs.tool.%d", ntools++);
    PMIX_LOAD_PROCID(&proc, ns, 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected_fn
};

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

static bool is_file(const char *path)
{
    struct stat st;

    return 0 == lstat(path, &st) && S_ISREG(st.st_mode);
}

/* the path of a regular file in dir whose name starts with prefix and
 * ends with suffix - the host name between is the server's to choose -
 * in path, or "" */
static bool find_file(const char *dir, const char *prefix, const char *suffix, char *path,
                      size_t len)
{
    struct dirent *ep;
    size_t pl = strlen(prefix), sl = strlen(suffix), nl;
    DIR *dp = opendir(dir);
    bool found = false;

    path[0] = '\0';
    if (NULL == dp) {
        return false;
    }
    while (!found && NULL != (ep = readdir(dp))) {
        nl = strlen(ep->d_name);
        if (nl >= pl + sl && 0 == strncmp(ep->d_name, prefix, pl) &&
            0 == strcmp(ep->d_name + nl - sl, suffix)) {
            nl = (size_t) snprintf(path, len, "%s/%s", dir, ep->d_name);
            /* a path cut short names some other file, or none */
            found = nl < len && is_file(path);
        }
    }
    closedir(dp);
    return found;
}

/* The host directory of the rendezvous tree in `dir` - its one entry
 * not beginning with '.' that is a directory - into host */
static bool host_dir(const char *dir, char *host, size_t len)
{
    struct dirent *ep;
    struct stat st;
    char path[2048];
    DIR *dp = opendir(dir);
    bool found = false;

    host[0] = '\0';
    if (NULL == dp) {
        return false;
    }
    while (!found && NULL != (ep = readdir(dp))) {
        if ('.' == ep->d_name[0]) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", dir, ep->d_name);
        if (0 == lstat(path, &st) && S_ISDIR(st.st_mode)) {
            snprintf(host, len, "%s", ep->d_name);
            found = true;
        }
    }
    closedir(dp);
    return found;
}

/* `dir`/<host>/<kind>/<name>, in path, if it is a file there */
static bool tree_file(const char *dir, const char *kind, const char *name, char *path,
                      size_t len)
{
    char host[512];

    path[0] = '\0';
    if (!host_dir(dir, host, sizeof(host))) {
        return false;
    }
    snprintf(path, len, "%s/%s/%s/%s", dir, host, kind, name);
    return is_file(path);
}

static mode_t mode_of(const char *path)
{
    struct stat st;

    return (0 == lstat(path, &st)) ? (st.st_mode & 07777) : 0;
}

/* A server in a child: tool support, the system tmpdir `sys` (or the
 * default, $TMPDIR, when `name_sys` is false), the session tmpdir `sess`,
 * and the system server role with `system`. It says over `ready` whether
 * its init succeeded, and stays up until `go` is written or closed */
/* the next server started is a session-level one: with this rendezvous
 * ID, or with none (NO_ID); NOT_SESSION when it is not one. With
 * next_sched >= 0 it is given that PMIX_SESSION_ID too */
#define NOT_SESSION -1
#define NO_ID -2
static long next_session = NOT_SESSION;
static long next_sched = -1;
/* the next server started is also asked, optionally, to connect to a
 * scheduler */
static bool next_connect = false;
/* the next server started also holds this role (PMIX_SERVER_SCHEDULER or
 * PMIX_SERVER_SYS_CONTROLLER), or none when NULL */
static const char *next_role = NULL;
/* the next server started is of this namespace, at this rank (when not
 * NULL), and is told to leave the names it shares with another server of
 * its namespace to that one (PMIX_SERVER_RNDZ_DEFER) */
static const char *next_nspace = NULL;
static pmix_rank_t next_rank = 0;
static bool next_defer = false;

static pid_t start_server(const char *sys, bool name_sys, const char *sess, bool system,
                          int *readyfd, int *gofd)
{
    int rp[2], gp[2];
    pid_t pid;
    char c;

    if (0 != pipe(rp) || 0 != pipe(gp)) {
        return -1;
    }
    pid = fork();
    if (0 == pid) {
        pmix_info_t info[15];
        bool flag = true;
        size_t n = 0;
        uint32_t sessid, schedid;
        pmix_status_t rc;

        close(rp[0]);
        if (NOT_SESSION != next_session) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_SESSION_SUPPORT, &flag, PMIX_BOOL);
        }
        if (0 <= next_session) {
            sessid = (uint32_t) next_session;
            PMIX_INFO_LOAD(&info[n++], PMIX_SESSION_RNDZ_ID, &sessid, PMIX_UINT32);
        }
        if (0 <= next_sched) {
            schedid = (uint32_t) next_sched;
            PMIX_INFO_LOAD(&info[n++], PMIX_SESSION_ID, &schedid, PMIX_UINT32);
        }
        close(gp[1]);
        setenv("TMPDIR", sys, 1);
        PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
        PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_TMPDIR, sess, PMIX_STRING);
        if (name_sys) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SYSTEM_TMPDIR, sys, PMIX_STRING);
        }
        if (system) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_SYSTEM_SUPPORT, &flag, PMIX_BOOL);
        }
        if (next_connect) {
            PMIX_INFO_LOAD(&info[n++], PMIX_CONNECT_TO_SCHEDULER, &flag, PMIX_BOOL);
            PMIX_INFO_LOAD(&info[n++], PMIX_TOOL_CONNECT_OPTIONAL, &flag, PMIX_BOOL);
        }
        if (NULL != next_role) {
            PMIX_INFO_LOAD(&info[n++], next_role, &flag, PMIX_BOOL);
        }
        if (NULL != next_nspace) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_NSPACE, next_nspace, PMIX_STRING);
            PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_RANK, &next_rank, PMIX_PROC_RANK);
        }
        if (next_defer) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_RNDZ_DEFER, &flag, PMIX_BOOL);
        }
        rc = PMIx_server_init(&mymodule, info, n);
        c = (PMIX_SUCCESS == rc) ? 'y' : 'n';
        if (1 != write(rp[1], &c, 1)) {
            _exit(1);
        }
        if (0 > read(gp[0], &c, 1)) {
            /* told to go either way */
        }
        if (PMIX_SUCCESS == rc) {
            PMIx_server_finalize();
        }
        _exit(0);
    }
    close(rp[1]);
    close(gp[0]);
    *readyfd = rp[0];
    *gofd = gp[1];
    return pid;
}

static bool server_up(int readyfd)
{
    char c = 'n';

    return 1 == read(readyfd, &c, 1) && 'y' == c;
}

static void stop_server(pid_t pid, int readyfd, int gofd)
{
    int status;

    close(gofd);
    close(readyfd);
    waitpid(pid, &status, 0);
}

/* a tool in a child that asks for the server with this pid - returns its
 * init status */
static pmix_status_t tool_by_pid(const char *sys, pid_t spid, bool legacy)
{
    int fds[2], status;
    pmix_status_t rc = PMIX_ERROR;
    pid_t pid;

    if (0 != pipe(fds)) {
        return rc;
    }
    pid = fork();
    if (0 == pid) {
        pmix_info_t info[2];
        pmix_proc_t me;

        close(fds[0]);
        setenv("TMPDIR", sys, 1);
        setenv("PMIX_MCA_ptl_base_legacy_servers", legacy ? "1" : "0", 1);
        PMIX_INFO_LOAD(&info[0], PMIX_SERVER_PIDINFO, &spid, PMIX_PID);
        PMIX_INFO_LOAD(&info[1], PMIX_TOOL_CONNECT_OPTIONAL, NULL, PMIX_BOOL);
        rc = PMIx_tool_init(&me, info, 1);
        if ((ssize_t) sizeof(rc) != write(fds[1], &rc, sizeof(rc))) {
            _exit(1);
        }
        if (PMIX_SUCCESS == rc) {
            PMIx_tool_finalize();
        }
        _exit(0);
    }
    close(fds[1]);
    if ((ssize_t) sizeof(rc) != read(fds[0], &rc, sizeof(rc))) {
        rc = PMIX_ERROR;
    }
    close(fds[0]);
    waitpid(pid, &status, 0);
    return rc;
}

/* a tool in a child that asks for a session's server (sessid >= 0), or for
 * none - returns its init status, and in *spid the pid of the server it
 * reached (from its namespace, pmix-server-<host>-<pid>) */
static pmix_status_t tool_to_session(const char *sys, long sessid, pid_t *spid)
{
    int fds[2], status;
    pmix_status_t rc = PMIX_ERROR;
    pid_t pid, got = 0;

    if (0 != pipe(fds)) {
        return rc;
    }
    pid = fork();
    if (0 == pid) {
        pmix_info_t info[1];
        pmix_proc_t me;
        pmix_value_t *val = NULL;
        uint32_t id = (uint32_t) sessid;
        const char *dash;

        close(fds[0]);
        setenv("TMPDIR", sys, 1);
        setenv("PMIX_MCA_ptl_base_legacy_servers", "0", 1);
        if (0 <= sessid) {
            PMIX_INFO_LOAD(&info[0], PMIX_SESSION_RNDZ_ID, &id, PMIX_UINT32);
        }
        rc = PMIx_tool_init(&me, (0 <= sessid) ? info : NULL, (0 <= sessid) ? 1 : 0);
        if (PMIX_SUCCESS == rc &&
            PMIX_SUCCESS == PMIx_Get(&me, PMIX_SERVER_NSPACE, NULL, 0, &val) &&
            NULL != val && PMIX_STRING == val->type &&
            NULL != (dash = strrchr(val->data.string, '-'))) {
            got = (pid_t) strtol(dash + 1, NULL, 10);
        }
        if (NULL != val) {
            PMIX_VALUE_RELEASE(val);
        }
        if ((ssize_t) sizeof(rc) != write(fds[1], &rc, sizeof(rc)) ||
            (ssize_t) sizeof(got) != write(fds[1], &got, sizeof(got))) {
            _exit(1);
        }
        if (PMIX_SUCCESS == rc) {
            PMIx_tool_finalize();
        }
        _exit(0);
    }
    close(fds[1]);
    if ((ssize_t) sizeof(rc) != read(fds[0], &rc, sizeof(rc)) ||
        (ssize_t) sizeof(got) != read(fds[0], &got, sizeof(got))) {
        rc = PMIX_ERROR;
    }
    close(fds[0]);
    waitpid(pid, &status, 0);
    *spid = got;
    return rc;
}

/* a tool in a child that asks for the system server, the system tmpdir
 * named - returns its init status */
static pmix_status_t tool_to_system(const char *sys)
{
    int fds[2], status;
    pmix_status_t rc = PMIX_ERROR;
    pid_t pid;

    if (0 != pipe(fds)) {
        return rc;
    }
    pid = fork();
    if (0 == pid) {
        pmix_info_t info[2];
        pmix_proc_t me;
        bool flag = true;

        close(fds[0]);
        setenv("TMPDIR", sys, 1);
        setenv("PMIX_SYSTEM_TMPDIR", sys, 1);
        PMIX_INFO_LOAD(&info[0], PMIX_CONNECT_TO_SYSTEM, &flag, PMIX_BOOL);
        rc = PMIx_tool_init(&me, info, 1);
        if ((ssize_t) sizeof(rc) != write(fds[1], &rc, sizeof(rc))) {
            _exit(1);
        }
        if (PMIX_SUCCESS == rc) {
            PMIx_tool_finalize();
        }
        _exit(0);
    }
    close(fds[1]);
    if ((ssize_t) sizeof(rc) != read(fds[0], &rc, sizeof(rc))) {
        rc = PMIX_ERROR;
    }
    close(fds[0]);
    waitpid(pid, &status, 0);
    return rc;
}

static void scratch(char *path, size_t len, const char *name)
{
    snprintf(path, len, "%s/%s", base, name);
    mkdir(path, 0700);
}

static void test_tool_files(void)
{
    char sys[700], sess[700], udir[800], pidfile[1024], detail[1200], suffix[64], host[512];
    char hdir[1400], kdir[1408], ldir[1440];
    pid_t spid;
    int ready, go;
    bool found;

    scratch(sys, sizeof(sys), "sys1");
    scratch(sess, sizeof(sess), "sess1");
    snprintf(udir, sizeof(udir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    spid = start_server(sys, false, sess, false, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("tool files: the server starts", 0, "init failed");
        return;
    }
    snprintf(suffix, sizeof(suffix), "%lu", (unsigned long) spid);
    found = tree_file(udir, "pid", suffix, pidfile, sizeof(pidfile));
    snprintf(detail, sizeof(detail), "%s: file %s, directory mode %04o", udir,
             found ? "there" : "missing", (unsigned) mode_of(udir));
    report("a server's tool files go in its pmix-user directory, made 0700",
           found && 0700 == mode_of(udir), detail);
    report("...and none in its session tmpdir",
           !tree_file(sess, "pid", suffix, pidfile, sizeof(pidfile)), "one is there");
    /* <host>/pid/<pid>, and its lock in pid/.lock - each directory 0700 */
    (void) host_dir(udir, host, sizeof(host));
    snprintf(hdir, sizeof(hdir), "%s/%s", udir, host);
    snprintf(kdir, sizeof(kdir), "%s/pid", hdir);
    snprintf(ldir, sizeof(ldir), "%s/.lock/%lu", kdir, (unsigned long) spid);
    snprintf(detail, sizeof(detail), "host %s %04o, pid %04o, lock %s", host,
             (unsigned) mode_of(hdir), (unsigned) mode_of(kdir), is_file(ldir) ? "there" : "missing");
    report("...in <host>/pid, each directory made 0700, with its lock in the lock directory "
           "there",
           found && 0700 == mode_of(hdir) && 0700 == mode_of(kdir) && is_file(ldir), detail);

    /* a tool finds it there by its pid */
    report("a tool finds a server by its pid in that directory",
           PMIX_SUCCESS == tool_by_pid(sys, spid, false), "not found");
    stop_server(spid, ready, go);
}

/* With legacy clients on, a server also writes the two flat names a tool
 * of a release before v7.0 searches for - pmix.<host>.tool.<pid> and
 * pmix.<host>.tool.<nspace> - beside the tree; one too long to be a name
 * is passed over, and the server still starts. Without them, none */
static void legacy_case(const char *tag, const char *nspace, bool legacy, bool defer,
                        bool want_pid, bool want_ns)
{
    char sys[700], sess[700], udir[800], host[512], pidname[1400], nsname[1400];
    char name[80], detail[3400];
    pid_t spid;
    int ready, go;
    bool pid_there, ns_there, tree_there;

    snprintf(name, sizeof(name), "lsys-%s", tag);
    scratch(sys, sizeof(sys), name);
    snprintf(name, sizeof(name), "lsess-%s", tag);
    scratch(sess, sizeof(sess), name);
    snprintf(udir, sizeof(udir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    if (legacy) {
        setenv("PMIX_MCA_ptl_base_legacy_clients", "1", 1);
    }
    next_nspace = nspace;
    next_defer = defer;
    spid = start_server(sys, false, sess, false, &ready, &go);
    next_nspace = NULL;
    next_defer = false;
    unsetenv("PMIX_MCA_ptl_base_legacy_clients");
    snprintf(detail, sizeof(detail), "legacy names (%s): the server starts", tag);
    if (0 > spid || !server_up(ready)) {
        report(detail, 0, "init failed");
        if (0 < spid) {
            stop_server(spid, ready, go);
        }
        return;
    }
    report(detail, 1, "");
    (void) host_dir(udir, host, sizeof(host));
    snprintf(pidname, sizeof(pidname), "%s/pmix.%s.tool.%lu", udir, host, (unsigned long) spid);
    snprintf(nsname, sizeof(nsname), "%s/pmix.%s.tool.%s", udir, host, nspace);
    pid_there = is_file(pidname);
    ns_there = is_file(nsname);
    tree_there = tree_file(udir, "pid", strrchr(pidname, '.') + 1, detail, sizeof(detail));
    snprintf(detail, sizeof(detail), "by pid %s, by namespace %s, tree pid file %s",
             pid_there ? "there" : "missing", ns_there ? "there" : "missing",
             tree_there ? "there" : "missing");
    snprintf(name, sizeof(name), "legacy names (%s): the flat names are as expected", tag);
    report(name, want_pid == pid_there && want_ns == ns_there && tree_there, detail);
    stop_server(spid, ready, go);
    snprintf(name, sizeof(name), "legacy names (%s): ...and gone at finalize", tag);
    report(name, !is_file(pidname) && !is_file(nsname), "one is left");
}

static void test_legacy_names(void)
{
    char longns[PMIX_MAX_NSLEN + 1];

    memset(longns, 'n', PMIX_MAX_NSLEN);
    longns[PMIX_MAX_NSLEN] = '\0';
    legacy_case("off", "lgcy-off", false, false, false, false);
#if PMIX_ENABLE_LEGACY_CLIENTS
    legacy_case("on", "lgcy-on", true, false, true, true);
    legacy_case("long", longns, true, false, true, false);
    legacy_case("defer", "lgcy-defer", true, true, true, false);
#else
    fprintf(stdout, "  SKIP: legacy names with legacy clients - no legacy client support built\n");
#endif
}

static void test_sessions(void)
{
    char sys[700], s1[700], s2[700], s3[700], udir[800], path[1024];
    pid_t a, b, c, got;
    int ra, ga, rb, gb, rc3, gc;
    bool aup, bup, cup;
    pmix_status_t rc;

    scratch(sys, sizeof(sys), "sys5");
    scratch(s1, sizeof(s1), "sess5a");
    scratch(s2, sizeof(s2), "sess5b");
    scratch(s3, sizeof(s3), "sess5c");
    snprintf(udir, sizeof(udir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());

    /* a session-level server with no rendezvous ID */
    next_session = NO_ID;
    a = start_server(sys, false, s1, false, &ra, &ga);
    aup = (0 < a && server_up(ra));
    report("a session-level server given no rendezvous ID does not start", !aup, "it started");
    if (0 < a) {
        stop_server(a, ra, ga);
    }

    /* the session's ID names the file when no rendezvous ID is given */
    next_sched = 21;
    a = start_server(sys, false, s1, false, &ra, &ga);
    aup = (0 < a && server_up(ra));
    report("...but given the session's ID instead, it starts", aup, "init failed");
    if (aup) {
        report("...and its file is named by the session's ID",
               tree_file(udir, "session", "21", path, sizeof(path)), "no such file");
        rc = tool_to_session(sys, 21, &got);
        report("...by which a tool reaches it", PMIX_SUCCESS == rc && got == a,
               PMIx_Error_string(rc));
    }
    if (0 < a) {
        stop_server(a, ra, ga);
    }
    /* and a rendezvous ID, given as well, is the one used */
    next_session = 22;
    a = start_server(sys, false, s1, false, &ra, &ga);
    aup = (0 < a && server_up(ra));
    report("a session-level server given both IDs starts", aup, "init failed");
    if (aup) {
        report("...and its file is named by the rendezvous ID, not the session's",
               tree_file(udir, "session", "22", path, sizeof(path)) &&
                   !tree_file(udir, "session", "21", path, sizeof(path)),
               "named otherwise");
    }
    if (0 < a) {
        stop_server(a, ra, ga);
    }
    next_sched = -1;

    /* two sessions on one node */
    next_session = 11;
    a = start_server(sys, false, s1, false, &ra, &ga);
    aup = (0 < a && server_up(ra));
    report("a session-level server starts", aup, "init failed");
    if (!aup) {
        next_session = NOT_SESSION;
        return;
    }
    report("...and its file is named by its session",
           tree_file(udir, "session", "11", path, sizeof(path)), "no such file");
    rc = tool_to_session(sys, -1, &got);
    report("a tool that names no server reaches the only session-level one",
           PMIX_SUCCESS == rc && got == a, PMIx_Error_string(rc));

    next_session = 12;
    b = start_server(sys, false, s2, false, &rb, &gb);
    bup = (0 < b && server_up(rb));
    report("a server of another session starts beside it", bup, "init failed");

    next_session = 11;
    c = start_server(sys, false, s3, false, &rc3, &gc);
    cup = (0 < c && server_up(rc3));
    report("a second server of the first session does not", !cup, "it started");
    if (0 < c) {
        stop_server(c, rc3, gc);
    }
    next_session = NOT_SESSION;

    if (bup) {
        rc = tool_to_session(sys, 12, &got);
        report("a tool that names a session reaches its server", PMIX_SUCCESS == rc && got == b,
               PMIx_Error_string(rc));
        rc = tool_to_session(sys, 11, &got);
        report("...and the other's, naming that one", PMIX_SUCCESS == rc && got == a,
               PMIx_Error_string(rc));
        rc = tool_to_session(sys, -1, &got);
        report("a tool that names none, with two, reaches neither", PMIX_SUCCESS != rc,
               "it connected");
        rc = tool_to_session(sys, 13, &got);
        report("a tool that names a session with no server here is refused", PMIX_SUCCESS != rc,
               "it connected");
        stop_server(b, rb, gb);
    }
    stop_server(a, ra, ga);

    /* two servers whose host names no namespace - a file is one per
     * namespace, so the default one must differ between them */
    a = start_server(sys, false, s1, false, &ra, &ga);
    aup = (0 < a && server_up(ra));
    b = start_server(sys, false, s2, false, &rb, &gb);
    bup = (0 < b && server_up(rb));
    report("two servers given no namespace start side by side", aup && bup,
           aup ? "the second failed" : "the first failed");
    if (0 < b) {
        stop_server(b, rb, gb);
    }
    if (0 < a) {
        stop_server(a, ra, ga);
    }
}

/* a tool in a child that asks for a server by session (sessid >= 0), by
 * namespace (nspace not NULL), by pid (spid > 0), or - none of those - for
 * none: returns its init status, and in *rank the rank of the server it
 * reached */
static pmix_status_t tool_reach(const char *sys, long sessid, const char *nspace, pid_t spid,
                                pmix_rank_t *rank)
{
    int fds[2], status;
    pmix_status_t rc = PMIX_ERROR;
    pmix_rank_t got = PMIX_RANK_INVALID;
    pid_t pid;

    if (0 != pipe(fds)) {
        return rc;
    }
    pid = fork();
    if (0 == pid) {
        pmix_info_t info[1];
        pmix_proc_t me, *servers = NULL;
        size_t n = 0, nservers = 0;
        uint32_t id = (uint32_t) sessid;

        close(fds[0]);
        setenv("TMPDIR", sys, 1);
        setenv("PMIX_MCA_ptl_base_legacy_servers", "0", 1);
        if (0 <= sessid) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SESSION_RNDZ_ID, &id, PMIX_UINT32);
        } else if (NULL != nspace) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_NSPACE, nspace, PMIX_STRING);
        } else if (0 < spid) {
            PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_PIDINFO, &spid, PMIX_PID);
        }
        rc = PMIx_tool_init(&me, (0 < n) ? info : NULL, n);
        if (PMIX_SUCCESS == rc &&
            PMIX_SUCCESS == PMIx_tool_get_servers(&servers, &nservers) && 1 == nservers) {
            got = servers[0].rank;
        }
        if (NULL != servers) {
            PMIX_PROC_FREE(servers, nservers);
        }
        if ((ssize_t) sizeof(rc) != write(fds[1], &rc, sizeof(rc)) ||
            (ssize_t) sizeof(got) != write(fds[1], &got, sizeof(got))) {
            _exit(1);
        }
        if (PMIX_SUCCESS == rc) {
            PMIx_tool_finalize();
        }
        _exit(0);
    }
    close(fds[1]);
    if ((ssize_t) sizeof(rc) != read(fds[0], &rc, sizeof(rc)) ||
        (ssize_t) sizeof(got) != read(fds[0], &got, sizeof(got))) {
        rc = PMIX_ERROR;
    }
    close(fds[0]);
    waitpid(pid, &status, 0);
    *rank = got;
    return rc;
}

/* Two servers of one namespace - a DVM's controller and the daemon placed
 * beside it - on one node, both session-level servers of one session.
 * The namespace and session files are the namespace's on the node, so
 * only one may hold them; the host says which by telling the other
 * PMIX_SERVER_RNDZ_DEFER */
static void test_shared_names(void)
{
    char sys[700], s1[700], s2[700], udir[800], path[1024], name[256];
    const char *ns = "rndz-dvm@0";
    pid_t a, b;
    int ra, ga, rb, gb;
    bool aup, bup;
    pmix_rank_t got;
    pmix_status_t rc;

    scratch(sys, sizeof(sys), "sysshare");
    scratch(s1, sizeof(s1), "sessharea");
    scratch(s2, sizeof(s2), "sessshareb");
    snprintf(udir, sizeof(udir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    snprintf(name, sizeof(name), "%s", ns);

    /* neither told to defer: the second finds the names held */
    next_session = 31;
    next_nspace = ns;
    next_rank = 0;
    a = start_server(sys, false, s1, false, &ra, &ga);
    aup = (0 < a && server_up(ra));
    report("a server of a namespace and session starts", aup, "init failed");
    next_rank = 1;
    b = start_server(sys, false, s2, false, &rb, &gb);
    bup = (0 < b && server_up(rb));
    report("...and a second of both, beside it and not told to defer, does not", !bup,
           "it started");
    if (0 < b) {
        stop_server(b, rb, gb);
    }
    if (0 < a) {
        stop_server(a, ra, ga);
    }

    /* the first told to defer */
    next_rank = 0;
    next_defer = true;
    a = start_server(sys, false, s1, false, &ra, &ga);
    aup = (0 < a && server_up(ra));
    next_defer = false;
    report("a server told to defer starts", aup, "init failed");
    if (!aup) {
        if (0 < a) {
            stop_server(a, ra, ga);
        }
        next_session = NOT_SESSION;
        next_nspace = NULL;
        return;
    }
    report("...writes no session file and no file by namespace",
           !tree_file(udir, "session", "31", path, sizeof(path)) &&
               !tree_file(udir, "ns", name, path, sizeof(path)),
           path);
    rc = tool_reach(sys, -1, NULL, a, &got);
    report("...and a tool naming its pid reaches it", PMIX_SUCCESS == rc && 0 == got,
           PMIx_Error_string(rc));

    next_rank = 1;
    b = start_server(sys, false, s2, false, &rb, &gb);
    bup = (0 < b && server_up(rb));
    report("the other server of its namespace and session starts beside it", bup,
           "init failed");
    if (bup) {
        report("...and holds the session file and the file by namespace",
               tree_file(udir, "session", "31", path, sizeof(path)) &&
                   tree_file(udir, "ns", name, path, sizeof(path)),
               "a file is missing");
        rc = tool_reach(sys, 31, NULL, 0, &got);
        report("a tool naming the session reaches the other", PMIX_SUCCESS == rc && 1 == got,
               PMIx_Error_string(rc));
        rc = tool_reach(sys, -1, ns, 0, &got);
        report("...as does one naming the namespace", PMIX_SUCCESS == rc && 1 == got,
               PMIx_Error_string(rc));
        rc = tool_reach(sys, -1, NULL, 0, &got);
        report("...and one naming nothing - one session server, not two",
               PMIX_SUCCESS == rc && 1 == got, PMIx_Error_string(rc));
        rc = tool_reach(sys, -1, NULL, a, &got);
        report("...while one naming the deferring server's pid still reaches it",
               PMIX_SUCCESS == rc && 0 == got, PMIx_Error_string(rc));
    }
    if (0 < b) {
        stop_server(b, rb, gb);
    }
    stop_server(a, ra, ga);
    next_session = NOT_SESSION;
    next_nspace = NULL;
    next_rank = 0;
}

/* A session-level server that is to connect to a scheduler if there is
 * one: there is none, and its own session file - which names its session
 * as the host's PMIX_SESSION_RNDZ_ID does - is not the server it is to
 * find. Taking it, the server dialled itself and waited out the handshake
 * for an answer it could not give until its init was done */
static void test_session_connect(void)
{
    char sys[700], sess[700];
    pid_t spid;
    int ready, go;
    time_t start;
    bool up;

    scratch(sys, sizeof(sys), "sysconn");
    scratch(sess, sizeof(sess), "sessconn");
    next_session = 31;
    next_connect = true;
    start = time(NULL);
    spid = start_server(sys, true, sess, false, &ready, &go);
    next_connect = false;
    next_session = NOT_SESSION;
    up = (0 <= spid && server_up(ready));
    report("a session server whose scheduler connect finds none starts",
           up && 15 > time(NULL) - start, up ? "it took the handshake's wait" : "init failed");
    if (0 <= spid) {
        stop_server(spid, ready, go);
    }
}

static void test_not_ours(void)
{
    char sys[700], sess[700], udir[800], elsewhere[700], pidfile[1024], suffix[64];
    pid_t spid;
    int ready, go;
    bool up;

    /* a link at the name, to a directory of ours elsewhere */
    scratch(sys, sizeof(sys), "sys2");
    scratch(sess, sizeof(sess), "sess2");
    scratch(elsewhere, sizeof(elsewhere), "elsewhere");
    snprintf(udir, sizeof(udir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    if (0 != symlink(elsewhere, udir)) {
        report("not ours: fixture", 0, strerror(errno));
        return;
    }
    spid = start_server(sys, false, sess, false, &ready, &go);
    up = (0 < spid && server_up(ready));
    snprintf(suffix, sizeof(suffix), "%lu", (unsigned long) spid);
    report("a link at the pmix-user name: the server starts, writing no tool files through it",
           up && !tree_file(elsewhere, "pid", suffix, pidfile, sizeof(pidfile)),
           up ? "a file went through the link" : "init failed");
    stop_server(spid, ready, go);
    unlink(udir);

    /* a directory others may write */
    if (0 != mkdir(udir, 0700) || 0 != chmod(udir, 0777)) {
        report("not ours: fixture", 0, strerror(errno));
        return;
    }
    spid = start_server(sys, false, sess, false, &ready, &go);
    up = (0 < spid && server_up(ready));
    snprintf(suffix, sizeof(suffix), "%lu", (unsigned long) spid);
    report("a pmix-user directory others may write: the server starts, writing no tool files "
           "in it",
           up && !tree_file(udir, "pid", suffix, pidfile, sizeof(pidfile)),
           up ? "a file was written there" : "init failed");
    stop_server(spid, ready, go);
    rmdir(udir);
}

/* a pmix-user directory others can write, and XDG_RUNTIME_DIR naming
 * `run`, made with `mode` */
static void elsewhere_case(const char *tag, mode_t mode, bool taken)
{
    char sys[700], sess[700], run[700], udir[800], rdir[800], pidfile[1024], suffix[64];
    char name[128];
    pid_t spid;
    int ready, go;
    bool up, found;

    snprintf(name, sizeof(name), "sys-%s", tag);
    scratch(sys, sizeof(sys), name);
    snprintf(name, sizeof(name), "sess-%s", tag);
    scratch(sess, sizeof(sess), name);
    snprintf(name, sizeof(name), "run-%s", tag);
    scratch(run, sizeof(run), name);
    snprintf(udir, sizeof(udir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    snprintf(rdir, sizeof(rdir), "%s/pmix", run);
    if (0 != chmod(run, mode) || 0 != mkdir(udir, 0700) || 0 != chmod(udir, 0777)) {
        report("elsewhere: fixture", 0, strerror(errno));
        return;
    }
    setenv("XDG_RUNTIME_DIR", run, 1);
    spid = start_server(sys, false, sess, false, &ready, &go);
    up = (0 < spid && server_up(ready));
    snprintf(suffix, sizeof(suffix), "%lu", (unsigned long) spid);
    found = tree_file(rdir, "pid", suffix, pidfile, sizeof(pidfile));
    if (taken) {
        report("a pmix-user directory not the server's: its tool files go in "
               "$XDG_RUNTIME_DIR/pmix",
               up && found && !tree_file(udir, "pid", suffix, pidfile, sizeof(pidfile)),
               !up ? "init failed" : found ? "a file was written in the pmix-user directory"
                                           : "no file in $XDG_RUNTIME_DIR/pmix");
        report("...where a tool of the user finds the server by its pid",
               up && PMIX_SUCCESS == tool_by_pid(sys, spid, false), "not found");
    } else {
        report("an $XDG_RUNTIME_DIR others can write is not used: the server starts, writing "
               "no tool files there",
               up && !found, up ? "a file was written there" : "init failed");
    }
    stop_server(spid, ready, go);
    unsetenv("XDG_RUNTIME_DIR");
}

static void test_elsewhere(void)
{
    elsewhere_case("ours", 0700, true);
    elsewhere_case("open", 0777, false);
}

/* a singleton in a child, the system tmpdir named, its messages kept in
 * errfile - returns its init status, and in *said whether it says the
 * server did not accept it, which it can say only of a server it reached */
static pmix_status_t singleton_to_system(const char *sys, const char *errfile, bool *said)
{
    int fds[2], status;
    pmix_status_t rc = PMIX_ERROR;
    char line[512];
    FILE *fp;
    pid_t pid;

    *said = false;
    if (0 != pipe(fds)) {
        return rc;
    }
    pid = fork();
    if (0 == pid) {
        pmix_proc_t me;

        close(fds[0]);
        setenv("TMPDIR", sys, 1);
        setenv("PMIX_SYSTEM_TMPDIR", sys, 1);
        if (NULL == freopen(errfile, "w", stderr)) {
            _exit(1);
        }
        rc = PMIx_Init(&me, NULL, 0);
        fflush(stderr);
        if ((ssize_t) sizeof(rc) != write(fds[1], &rc, sizeof(rc))) {
            _exit(1);
        }
        if (PMIX_SUCCESS == rc || PMIX_ERR_UNREACH == rc) {
            PMIx_Finalize(NULL, 0);
        }
        _exit(0);
    }
    close(fds[1]);
    if ((ssize_t) sizeof(rc) != read(fds[0], &rc, sizeof(rc))) {
        rc = PMIX_ERROR;
    }
    close(fds[0]);
    waitpid(pid, &status, 0);
    fp = fopen(errfile, "r");
    while (NULL != fp && NULL != fgets(line, sizeof(line), fp)) {
        if (NULL != strstr(line, "did not accept it")) {
            *said = true;
        }
    }
    if (NULL != fp) {
        fclose(fp);
    }
    return rc;
}

/* a copy of `from`, at `to`, owned by `owner` */
static bool copy_owned(const char *from, const char *to, uid_t owner)
{
    char buf[4096];
    ssize_t n;
    int in, out;
    bool ok;

    in = open(from, O_RDONLY);
    out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0644);
    ok = (0 <= in && 0 <= out);
    while (ok && 0 < (n = read(in, buf, sizeof(buf)))) {
        ok = (n == write(out, buf, (size_t) n));
    }
    ok = ok && 0 == fchmod(out, 0644) && 0 == fchown(out, owner, (gid_t) -1);
    if (0 <= in) {
        close(in);
    }
    if (0 <= out) {
        close(out);
    }
    return ok;
}

static void test_singleton_system(void)
{
    char top[700], sess[700], sdir[800], path[1024], copy[1600], errfile[800], detail[160];
    const char *slash;
    pmix_status_t rc;
    pid_t spid;
    int ready, go;
    bool said;

    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: a singleton passing over a system file of another user - not "
                        "running as root\n");
        return;
    }
    scratch(top, sizeof(top), "sys10");
    scratch(sess, sizeof(sess), "sess10");
    /* the server's file in root's pmix-user directory, which a singleton
     * looks in after the system tmpdir */
    snprintf(sdir, sizeof(sdir), "%s/pmix-user.0", top);
    if (0 != mkdir(sdir, 0700)) {
        report("singleton system: fixture", 0, strerror(errno));
        return;
    }
    spid = start_server(sdir, true, sess, true, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("singleton system: the server starts", 0, "init failed");
        return;
    }
    if (!find_file(sdir, "pmix.sys.", "", path, sizeof(path)) ||
        NULL == (slash = strrchr(path, '/'))) {
        report("singleton system: fixture", 0, "no system file");
        stop_server(spid, ready, go);
        return;
    }
    /* and a file at the system tmpdir, ahead of it, owned by a user the
     * singleton does not take */
    snprintf(copy, sizeof(copy), "%s%s", top, slash);
    snprintf(errfile, sizeof(errfile), "%s/singleton.err", top);
    if (!copy_owned(path, copy, 4242)) {
        report("singleton system: fixture", 0, strerror(errno));
    } else {
        rc = singleton_to_system(top, errfile, &said);
        snprintf(detail, sizeof(detail), "init %s, %s", PMIx_Error_string(rc),
                 said ? "the server was reached" : "the server was not reached");
        report("a singleton passes over a system file owned by a user it does not take, and "
               "reaches the server whose file is in a later directory",
               PMIX_ERR_UNREACH == rc && said, detail);
    }
    unlink(copy);
    stop_server(spid, ready, go);
}

/* a copy of the system server's file `from`, at `to`, naming the local
 * socket `sock` and, unless NULL, the wire formats `formats` alone. No
 * lock can be asked about it */
static bool copy_with_socket(const char *from, const char *to, const char *sock,
                             const char *formats)
{
    char line[2048], *p;
    FILE *in, *out;
    bool named = false;

    in = fopen(from, "r");
    out = fopen(to, "w");
    while (NULL != in && NULL != out && NULL != fgets(line, sizeof(line), in)) {
        if (0 == strncmp(line, PMIX_PTL_LOCK_TAG, strlen(PMIX_PTL_LOCK_TAG))) {
            /* a lock this process knows no way to ask about */
            fprintf(out, "%sunknown\n", PMIX_PTL_LOCK_TAG);
        } else if (NULL != formats &&
                   0 == strncmp(line, PMIX_PTL_BFROPS_TAG, strlen(PMIX_PTL_BFROPS_TAG))) {
            continue;
        } else if (NULL != (p = strstr(line, "usock://"))) {
            *p = '\0';
            fprintf(out, "%susock://%s\n", line, sock);
            named = true;
        } else {
            fputs(line, out);
        }
    }
    if (NULL != in) {
        fclose(in);
    }
    if (NULL != out) {
        if (NULL != formats) {
            fprintf(out, "%s%s\n", PMIX_PTL_BFROPS_TAG, formats);
        }
        fclose(out);
        chmod(to, 0644);
    }
    return named;
}

/* a socket bound at `path` - listening, or not */
static int bind_socket(const char *path, bool listening)
{
    struct sockaddr_un sa;
    int sd;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (sizeof(sa.sun_path) <= strlen(path)) {
        return -1;
    }
    memcpy(sa.sun_path, path, strlen(path) + 1);
    sd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (0 > sd || 0 != bind(sd, (struct sockaddr *) &sa, sizeof(sa)) ||
        (listening && 0 != listen(sd, 5)) || 0 != fcntl(sd, F_SETFL, O_NONBLOCK)) {
        if (0 <= sd) {
            close(sd);
        }
        return -1;
    }
    return sd;
}

/* how many connections were made to a listening socket */
static int connections_made(int sd)
{
    int n = 0, fd;

    while (0 <= (fd = accept(sd, NULL, NULL))) {
        close(fd);
        ++n;
    }
    return n;
}

/* whether a tool, and a singleton, each looking for the system server
 * reach one */
static void system_reached(const char *top, const char *name, bool want_tool,
                           bool want_singleton)
{
    char errfile[800], what[300];
    pmix_status_t rc;
    bool said;

    rc = tool_to_system(top);
    snprintf(what, sizeof(what), "%s: a tool %s", name,
             want_tool ? "reaches the one running" : "reaches none");
    report(what, want_tool == (PMIX_SUCCESS == rc), PMIx_Error_string(rc));
    snprintf(errfile, sizeof(errfile), "%s/singleton.err", top);
    rc = singleton_to_system(top, errfile, &said);
    snprintf(what, sizeof(what), "%s: a singleton %s", name,
             want_singleton ? "reaches the one running" : "reaches none");
    report(what, want_singleton == said, PMIx_Error_string(rc));
}

/* The system tmpdir holds the file of a server that is gone, and a later
 * directory - our own pmix-user one - that of one that is running: the
 * running one is reached. A server is connected to, to learn whether it is
 * there, only where its file is one we would take it from */
static void test_stale_system(void)
{
    char top[700], sess[700], sdir[800], path[1024], stale[1700], lock[1800], sock[1100];
    char *slash;
    pid_t spid;
    int ready, go, sd, n;
    FILE *fp;

    scratch(top, sizeof(top), "sys12");
    scratch(sess, sizeof(sess), "sess12");
    snprintf(sdir, sizeof(sdir), "%s/pmix-user.%lu", top, (unsigned long) geteuid());
    if (0 != mkdir(sdir, 0700)) {
        report("stale system file: fixture", 0, strerror(errno));
        return;
    }
    spid = start_server(sdir, true, sess, true, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("stale system file: the server starts", 0, "init failed");
        return;
    }
    if (!find_file(sdir, "pmix.sys.", "", path, sizeof(path)) ||
        NULL == (slash = strrchr(path, '/'))) {
        report("stale system file: fixture", 0, "no system file");
        stop_server(spid, ready, go);
        return;
    }
    snprintf(stale, sizeof(stale), "%s%s", top, slash);
    snprintf(sock, sizeof(sock), "%s/gone.sock", top);

    /* nothing at its socket's path */
    if (!copy_with_socket(path, stale, sock, NULL)) {
        report("stale system file: fixture", 0, "no local socket named");
        stop_server(spid, ready, go);
        return;
    }
    system_reached(top, "a system file whose socket is gone, ahead of another", true, true);

    /* a socket left there, that nothing listens on */
    sd = bind_socket(sock, false);
    system_reached(top, "...whose socket nothing listens on", 0 <= sd, 0 <= sd);
    if (0 <= sd) {
        close(sd);
    }
    unlink(sock);

    /* one whose lock says it is gone, whatever answers at its socket */
    sd = bind_socket(sock, true);
    snprintf(lock, sizeof(lock), "%s/.%s%s", top, slash + 1, PMIX_PTL_LOCK_SUFFIX);
    fp = fopen(stale, "a");
    if (0 > sd || NULL == fp) {
        report("stale system file: fixture", 0, strerror(errno));
    } else {
        fclose(fp);
        unlink(stale);
        if (copy_owned(path, stale, geteuid()) &&
            0 <= (n = open(lock, O_WRONLY | O_CREAT | O_EXCL, 0600))) {
            close(n);
            system_reached(top, "...whose lock nothing holds", true, true);
        } else {
            report("stale system file: fixture", 0, strerror(errno));
        }
        unlink(lock);
    }

    /* one with no wire format of ours is not connected to to find out */
    if (0 <= sd && copy_with_socket(path, stale, sock, "v99")) {
        (void) connections_made(sd);
        report("a system server with no wire format of ours, ahead of another: a tool reaches "
               "the other",
               PMIX_SUCCESS == tool_to_system(top), "init failed");
        n = connections_made(sd);
        report("...having made no connection to it", 0 == n, "it was connected to");
    }
    /* nor is one of a user we do not take */
    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: a system server of another user is not connected to - not "
                        "running as root\n");
    } else if (0 <= sd && copy_with_socket(path, stale, sock, NULL) &&
               0 == chown(stale, 4242, (gid_t) -1)) {
        system_reached(top, "a system file of a user we do not take, ahead of another", true,
                       true);
        n = connections_made(sd);
        report("...having made no connection to its server", 0 == n, "it was connected to");
        unlink(stale);
    }

    /* and one alone is connected to once, not to find out first */
    stop_server(spid, ready, go);
    if (0 <= sd) {
        close(sd);
    }
    unlink(sock);
    system_reached(top, "with no system server running", false, false);
    unlink(stale);
}

static void test_system_files(void)
{
    char sys[700], sess[700], path[1024], dir[800];
    pid_t spid;
    int ready, go;

    if (0 == geteuid()) {
        struct stat st;

        /* root, with no system tmpdir named: /run/pmix, where /run is root's */
        if (0 != stat("/run", &st) || !S_ISDIR(st.st_mode) || 0 != st.st_uid) {
            fprintf(stdout, "  SKIP: a root system server's file - no /run of root's here\n");
        } else {
            scratch(sys, sizeof(sys), "sys3");
            scratch(sess, sizeof(sess), "sess3");
            spid = start_server(sys, false, sess, true, &ready, &go);
            if (0 > spid || !server_up(ready)) {
                report("root system file: the server starts", 0, "init failed");
                return;
            }
            report("a root system server's file goes in /run/pmix, made 0755",
                   find_file("/run/pmix", "pmix.sys.", "", path, sizeof(path)) &&
                       0755 == mode_of("/run/pmix"),
                   "not there");
            stop_server(spid, ready, go);
        }
    } else {
        scratch(sys, sizeof(sys), "sys3");
        scratch(sess, sizeof(sess), "sess3");
        spid = start_server(sys, false, sess, true, &ready, &go);
        if (0 > spid || !server_up(ready)) {
            report("system file: the server starts", 0, "init failed");
            return;
        }
        snprintf(dir, sizeof(dir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
        report("a non-root system server's file goes in its pmix-user directory",
               find_file(dir, "pmix.sys.", "", path, sizeof(path)), dir);
        stop_server(spid, ready, go);
    }

    scratch(sys, sizeof(sys), "sys4");
    scratch(sess, sizeof(sess), "sess4");
    spid = start_server(sys, true, sess, true, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("system file, named tmpdir: the server starts", 0, "init failed");
        return;
    }
    report("...and in the system tmpdir the host names, when it names one",
           find_file(sys, "pmix.sys.", "", path, sizeof(path)), sys);
    stop_server(spid, ready, go);

    /* a named system tmpdir that is not there is made, and holds our
     * pmix-user directory too - both go at finalize */
    scratch(sess, sizeof(sess), "sessmk");
    snprintf(sys, sizeof(sys), "%s/sysmk", base);
    spid = start_server(sys, true, sess, true, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("system file, tmpdir to make: the server starts", 0, "init failed");
        return;
    }
    snprintf(dir, sizeof(dir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    report("a named system tmpdir that is not there is made, with the tool files in it",
           find_file(sys, "pmix.sys.", "", path, sizeof(path)) &&
               host_dir(dir, path, sizeof(path)),
           sys);
    stop_server(spid, ready, go);
    report("...and removed at finalize, its pmix-user directory included",
           0 != access(sys, F_OK), "still present");
}

/* A server of `role` (`file` its role's file's prefix, `dtag` naming its
 * directories), with the system
 * server role too when `system`: the role's file goes in the system tmpdir
 * the host names, and - as for any server that takes tools - the files by
 * pid and by namespace in its pmix-user directory, by which a tool finds it */
static void role_case(const char *dtag, const char *tag, const char *role, const char *file,
                      bool system)
{
    char sys[700], sess[700], udir[800], path[1024], name[64], suffix[64], detail[1200];
    char hostname[512], nsdir[1400];
    pid_t spid;
    int ready, go;

    snprintf(name, sizeof(name), "sys-%s", dtag);
    scratch(sys, sizeof(sys), name);
    snprintf(name, sizeof(name), "sess-%s", dtag);
    scratch(sess, sizeof(sess), name);
    snprintf(udir, sizeof(udir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    next_role = role;
    spid = start_server(sys, true, sess, system, &ready, &go);
    next_role = NULL;
    if (0 > spid || !server_up(ready)) {
        snprintf(detail, sizeof(detail), "%s: the server starts", tag);
        report(detail, 0, "init failed");
        return;
    }

    snprintf(detail, sizeof(detail), "a %s writes its file in the system tmpdir", tag);
    report(detail, find_file(sys, file, "", path, sizeof(path)), sys);
    if (system) {
        snprintf(detail, sizeof(detail), "...and, as the system server too, pmix.sys");
        report(detail, find_file(sys, "pmix.sys.", "", path, sizeof(path)), sys);
    }
    snprintf(suffix, sizeof(suffix), "%lu", (unsigned long) spid);
    snprintf(detail, sizeof(detail), "...and its file by pid in its pmix-user directory");
    report(detail, tree_file(udir, "pid", suffix, path, sizeof(path)), udir);
    /* its namespace, pmix-server-<host>-<pid>, ends in its pid */
    snprintf(suffix, sizeof(suffix), "-%lu", (unsigned long) spid);
    snprintf(detail, sizeof(detail), "...and its file by namespace there");
    (void) host_dir(udir, hostname, sizeof(hostname));
    snprintf(nsdir, sizeof(nsdir), "%s/%s/ns", udir, hostname);
    report(detail, find_file(nsdir, "pmix-server-", suffix, path, sizeof(path)), udir);
    snprintf(detail, sizeof(detail), "a tool finds a %s by its pid", tag);
    report(detail, PMIX_SUCCESS == tool_by_pid(sys, spid, false), "not found");
    stop_server(spid, ready, go);
}

static void test_role_files(void)
{
    role_case("sched", "scheduler", PMIX_SERVER_SCHEDULER, "pmix.sched.", false);
    role_case("ctrl", "system controller", PMIX_SERVER_SYS_CONTROLLER, "pmix.sysctrlr.", false);
    role_case("ctrlsys", "system controller and system server", PMIX_SERVER_SYS_CONTROLLER,
              "pmix.sysctrlr.", true);
}

static void test_legacy_walk(void)
{
    char sys[700], sess[700], old[800], from[1100], to[1100], dir[800], suffix[64], host[256];
    pid_t spid;
    int ready, go;

    scratch(sys, sizeof(sys), "sys5");
    scratch(sess, sizeof(sess), "sess5");
    spid = start_server(sys, false, sess, false, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("legacy walk: the server starts", 0, "init failed");
        return;
    }
    /* its file moved to where a server of an earlier release would have
     * left it: below the system tmpdir, outside any pmix-user directory */
    snprintf(old, sizeof(old), "%s/olddir", sys);
    mkdir(old, 0700);
    snprintf(dir, sizeof(dir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    snprintf(suffix, sizeof(suffix), "%lu", (unsigned long) spid);
    if (!tree_file(dir, "pid", suffix, from, sizeof(from)) ||
        !host_dir(dir, host, sizeof(host))) {
        report("legacy walk: fixture", 0, "the server wrote no file by pid");
        stop_server(spid, ready, go);
        return;
    }
    /* under the name an earlier release gives it */
    snprintf(to, sizeof(to), "%s/pmix.%s.tool.%lu", old, host, (unsigned long) spid);
    if (0 != rename(from, to)) {
        report("legacy walk: fixture", 0, strerror(errno));
        stop_server(spid, ready, go);
        return;
    }
    report("a server's file outside the pmix-user directories is not found without legacy servers",
           PMIX_SUCCESS != tool_by_pid(sys, spid, false), "found");
#if PMIX_ENABLE_LEGACY_SERVERS
    report("...and is found with them", PMIX_SUCCESS == tool_by_pid(sys, spid, true),
           "not found");
#else
    fprintf(stdout, "  SKIP: ...and is found with them - no legacy server support built\n");
#endif
    /* back, so the server removes it */
    (void) rename(to, from);
    stop_server(spid, ready, go);
}

/* the server's file by pid, renamed for `newpid`, with `mode` and owner
 * `owner` ((uid_t) -1: as it is); returns the new path in to */
static bool move_pidfile(const char *sys, pid_t spid, pid_t newpid, mode_t mode, uid_t owner,
                         char *to, size_t len)
{
    char dir[800], from[1100], suffix[64];

    snprintf(dir, sizeof(dir), "%s/pmix-user.%lu", sys, (unsigned long) geteuid());
    snprintf(suffix, sizeof(suffix), "%lu", (unsigned long) spid);
    if (!tree_file(dir, "pid", suffix, from, sizeof(from))) {
        return false;
    }
    /* <host>/pid/<pid> - in the same directory */
    snprintf(to, len, "%.*s%lu", (int) (strrchr(from, '/') + 1 - from), from,
             (unsigned long) newpid);
    if (0 != rename(from, to) || 0 != chmod(to, mode)) {
        return false;
    }
    return (uid_t) -1 == owner || 0 == chown(to, owner, (gid_t) -1);
}

/* the file at `from` back at the name for `spid`, with `mode` */
static bool move_pidfile_back(const char *from, const char *sys, pid_t spid, mode_t mode)
{
    char to[1100];

    (void) sys;
    snprintf(to, sizeof(to), "%.*s%lu", (int) (strrchr(from, '/') + 1 - from), from,
             (unsigned long) spid);
    return 0 == rename(from, to) && 0 == chmod(to, mode);
}

static void test_claims(void)
{
    char sys[700], sess[700], to[1100], path[1024];
    pid_t spid, other = 999999;
    int ready, go;

    scratch(sys, sizeof(sys), "sys6");
    scratch(sess, sizeof(sess), "sess6");
    spid = start_server(sys, false, sess, false, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("claims: the server starts", 0, "init failed");
        return;
    }
    /* its file, now named for a process it is not */
    if (!move_pidfile(sys, spid, other, 0644, (uid_t) -1, to, sizeof(to))) {
        report("claims: fixture", 0, strerror(errno));
    } else {
        report("a file found by pid whose server the kernel says is another process is refused",
               PMIX_SUCCESS != tool_by_pid(sys, other, false), "taken");
        /* back at its own name, but one its group may write: passed over */
        if (!move_pidfile_back(to, sys, spid, 0664)) {
            report("claims: fixture", 0, strerror(errno));
        } else {
            report("a file found by pid that others may write is passed over",
                   PMIX_SUCCESS != tool_by_pid(sys, spid, false), "taken");
        }
    }
    stop_server(spid, ready, go);

    /* one owned by another user - as root, who can give it one */
    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: a tool file owned by another user - not running as root\n");
        fprintf(stdout, "  SKIP: a system server's file owned by an unlisted user - not running "
                        "as root\n");
        return;
    }
    scratch(sys, sizeof(sys), "sys7");
    scratch(sess, sizeof(sess), "sess7");
    spid = start_server(sys, false, sess, false, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("claims as root: the server starts", 0, "init failed");
        return;
    }
    if (!move_pidfile(sys, spid, spid, 0644, 4242, to, sizeof(to))) {
        report("claims as root: fixture", 0, strerror(errno));
    } else {
        report("a file owned by another user whose server the kernel says is ours is refused",
               PMIX_SUCCESS != tool_by_pid(sys, spid, false), "taken");
    }
    stop_server(spid, ready, go);

    scratch(sys, sizeof(sys), "sys8");
    scratch(sess, sizeof(sess), "sess8");
    spid = start_server(sys, true, sess, true, &ready, &go);
    if (0 > spid || !server_up(ready)) {
        report("system file as root: the server starts", 0, "init failed");
        return;
    }
    if (!find_file(sys, "pmix.sys.", "", path, sizeof(path)) ||
        0 != chown(path, 4242, (gid_t) -1)) {
        report("system file as root: fixture", 0, "no system file to give away");
    } else {
        report("a system server's file owned by a user this process does not list is not taken",
               PMIX_SUCCESS != tool_to_system(sys), "taken");
    }
    stop_server(spid, ready, go);
}

static void test_foreign(void)
{
    char sys[700], sess[700], path[1024], buf[64];
    const char *body = "another user's file\n";
    struct stat st;
    pid_t spid;
    int ready, go, fd;
    ssize_t n;

    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: another user's file at a server's name - not running as "
                        "root\n");
        return;
    }
    scratch(sys, sizeof(sys), "sys9");
    scratch(sess, sizeof(sess), "sess9");
    /* learn the name: the system server's file, which it removes again */
    spid = start_server(sys, true, sess, true, &ready, &go);
    if (0 > spid || !server_up(ready) || !find_file(sys, "pmix.sys.", "", path, sizeof(path))) {
        report("foreign: fixture", 0, "no system file to learn the name from");
        return;
    }
    stop_server(spid, ready, go);
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (0 > fd || (ssize_t) strlen(body) != write(fd, body, strlen(body)) ||
        0 != fchown(fd, 4242, 4242)) {
        report("foreign: fixture", 0, strerror(errno));
        return;
    }
    close(fd);
    spid = start_server(sys, true, sess, true, &ready, &go);
    report("a server finding another user's file at its name starts",
           0 < spid && server_up(ready), "init failed");
    stop_server(spid, ready, go);
    fd = open(path, O_RDONLY);
    n = (0 > fd) ? -1 : read(fd, buf, sizeof(buf) - 1);
    if (0 <= fd) {
        close(fd);
    }
    buf[(0 < n) ? n : 0] = '\0';
    report("...and leaves the file as it was",
           0 == stat(path, &st) && 4242 == st.st_uid && 0 == strcmp(buf, body),
           "it was changed or removed");
    unlink(path);
}

int main(void)
{
    const char *tmp = getenv("TMPDIR");
    char cmd[600];

    fprintf(stdout, "\n=== where rendezvous files are written and looked for ===\n\n");
    snprintf(base, sizeof(base), "%s/rndzdirs.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(base)) {
        fprintf(stdout, "no scratch directory - skipping\n");
        return SKIP;
    }
    /* a socket's path must fit: a long TMPDIR leaves no room for ours */
    if (60 < strlen(base)) {
        fprintf(stdout, "the scratch directory's path is too long for a socket - skipping\n");
        rmdir(base);
        return SKIP;
    }
    setenv("PMIX_MCA_mca_base_param_files", "none", 1);
    /* the cases that use it name their own */
    unsetenv("XDG_RUNTIME_DIR");
    signal(SIGPIPE, SIG_IGN);
    alarm(300);

    test_tool_files();
    test_sessions();
    test_shared_names();
    test_session_connect();
    test_not_ours();
    test_elsewhere();
    test_system_files();
    test_role_files();
    test_legacy_walk();
    test_legacy_names();
    test_claims();
    test_singleton_system();
    test_stale_system();
    test_foreign();

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
    if (0 != system(cmd)) {
        fprintf(stderr, "could not remove %s\n", base);
    }
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
