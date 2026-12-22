/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for pmix_util_getid(), pmix_util_getpid() and
 * pmix_util_getid_tcp().
 *
 * pmix_util_getid() has no caller in PMIx and none in PRRTE, but
 * pmix_getid.h is installed and the symbol is exported, so it is API and
 * has to keep working. Nothing else in the tree exercises it, which is
 * what this test is for: it pins the two things a consumer is entitled
 * to - that a connected AF_UNIX socket yields this process's own
 * credentials, and that a descriptor which is not a socket is refused
 * rather than answered with whatever the stack held.
 *
 * pmix_util_getid_tcp() is what psec/native authenticates a connection
 * with. Its cases cover what it answers and what it declines: a loopback
 * connection in every address shape the listener can hand us is owned by
 * us, so is one whose far end a child process holds, and a connection
 * whose peer has already closed answers
 * PMIX_ERR_NOT_FOUND. A process out of descriptors - which on Linux
 * cannot open what it asks the kernel through - is not told that the
 * platform has no table (PMIX_ERR_NOT_SUPPORTED): native would then take
 * a peer at its word, in a server that takes legacy clients.
 *
 * pmix_util_getpid() is what the server hands its host as a connecting
 * process's pid. A child that connects to our AF_UNIX listener must be
 * reported by its own pid, and a TCP connection - which carries none -
 * must answer PMIX_ERR_NOT_FOUND rather than a number.
 *
 * pmix_util_proc_start() is what a connection token is bound to with
 * its pid. A process answers the same each time, and across an exec; a
 * child answers differently from this process; one that has gone does
 * not answer.
 *
 * pmix_util_getpid_tcp() and pmix_util_proc_getenv(), built only with
 * legacy clients, are how a server identifies a client of an earlier
 * release. The test starts again with known variables, and a forked
 * copy holds the connecting end of a loopback connection: it is found
 * whatever pid is claimed, a socket two processes hold names neither
 * unless one is claimed, and the environment read is the one it was
 * started with.
 *
 * Exit 0 if all tests pass, 1 otherwise, 77 to skip.
 */

#include "src/include/pmix_config.h"
#include "src/include/pmix_globals.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <sys/resource.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <signal.h>

#include "src/util/pmix_getid.h"

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        npass++;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        nfail++;
    }
}

/* A socketpair is the only portable way to get a connected AF_UNIX
 * socket without a filesystem rendezvous, and both ends belong to this
 * process - so the credentials the kernel reports are ours, whichever
 * of the two routes pmix_util_getid() was compiled with. */
static void test_socketpair_reports_us(void)
{
    int sd[2];
    uid_t uid = (uid_t) -1;
    gid_t gid = (gid_t) -1;
    pmix_status_t rc;

    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sd)) {
        report("getid on a socketpair (socketpair failed)", 0);
        return;
    }

    rc = pmix_util_getid(sd[0], &uid, &gid);
    report("getid on a socketpair == PMIX_SUCCESS", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        report("getid reports our own uid", uid == geteuid());
        /* the two routes disagree about which group id they report -
         * SO_PEERCRED gives the real gid, getpeereid the effective one -
         * so accept either rather than encode a platform difference */
        report("getid reports one of our own gids", gid == getegid() || gid == getgid());
    } else {
        report("getid reports our own uid (skipped)", 0);
        report("getid reports one of our own gids (skipped)", 0);
    }

    close(sd[0]);
    close(sd[1]);
}

/* Both ends are symmetric; ask the other one too, since a route that
 * consulted the listening side rather than the descriptor it was given
 * would still pass the test above. */
static void test_both_ends_agree(void)
{
    int sd[2];
    uid_t uid0 = (uid_t) -1, uid1 = (uid_t) -2;
    gid_t gid0 = (gid_t) -1, gid1 = (gid_t) -2;
    pmix_status_t rc0, rc1;

    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sd)) {
        report("getid agrees on both ends (socketpair failed)", 0);
        return;
    }

    rc0 = pmix_util_getid(sd[0], &uid0, &gid0);
    rc1 = pmix_util_getid(sd[1], &uid1, &gid1);
    report("getid agrees on both ends of a socketpair",
           rc0 == rc1 && (PMIX_SUCCESS != rc0 || (uid0 == uid1 && gid0 == gid1)));

    close(sd[0]);
    close(sd[1]);
}

/* A pipe is a descriptor, not a socket. Both routes ask the kernel about
 * a socket and both are told ENOTSOCK, so this must come back as a
 * refusal - never as PMIX_SUCCESS over an untouched uid. */
static void test_not_a_socket(void)
{
    int fds[2];
    uid_t uid = (uid_t) 4242;
    gid_t gid = (gid_t) 4242;
    pmix_status_t rc;

    if (0 != pipe(fds)) {
        report("getid on a pipe (pipe failed)", 0);
        return;
    }

    rc = pmix_util_getid(fds[0], &uid, &gid);
    report("getid on a pipe != PMIX_SUCCESS", PMIX_SUCCESS != rc);
    report("getid on a pipe leaves the out-params alone",
           (uid_t) 4242 == uid && (gid_t) 4242 == gid);

    close(fds[0]);
    close(fds[1]);
}

static void test_closed_fd(void)
{
    uid_t uid = (uid_t) 4242;
    gid_t gid = (gid_t) 4242;
    pmix_status_t rc;
    int sd[2];

    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sd)) {
        report("getid on a closed fd (socketpair failed)", 0);
        return;
    }
    close(sd[0]);
    close(sd[1]);

    rc = pmix_util_getid(sd[0], &uid, &gid);
    report("getid on a closed fd != PMIX_SUCCESS", PMIX_SUCCESS != rc);
}

/* ---------------------------------------------------------------- */

/* A connected pair over a real TCP listener. `family` is the listener's;
 * `connect_v4` connects over IPv4 regardless, which against an AF_INET6
 * listener that also takes IPv4 is how a dual-stack server comes to hold
 * an IPv4 peer as a v4-mapped IPv6 address. Answers false - and the
 * caller skips - where the host cannot build that shape (no IPv6, or no
 * dual stack). */
static bool tcp_pair(int family, bool connect_v4, int *client, int *server)
{
    struct sockaddr_storage addr;
    struct sockaddr_in *a4 = (struct sockaddr_in *) &addr;
    struct sockaddr_in6 *a6 = (struct sockaddr_in6 *) &addr;
    struct sockaddr_in to4;
    socklen_t alen;
    int lsd, off = 0;
    uint16_t port;

    *client = *server = -1;
    lsd = socket(family, SOCK_STREAM, 0);
    if (0 > lsd) {
        return false;
    }
    memset(&addr, 0, sizeof(addr));
    if (AF_INET == family) {
        a4->sin_family = AF_INET;
        a4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        alen = sizeof(*a4);
    } else {
        a6->sin6_family = AF_INET6;
        if (connect_v4) {
            /* take IPv4 on the same socket - bound to the mapped
             * loopback so the listener is not reachable from off-host */
            (void) setsockopt(lsd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
            (void) inet_pton(AF_INET6, "::ffff:127.0.0.1", &a6->sin6_addr);
        } else {
            a6->sin6_addr = in6addr_loopback;
        }
        alen = sizeof(*a6);
    }
    if (0 != bind(lsd, (struct sockaddr *) &addr, alen) || 0 != listen(lsd, 1) ||
        0 != getsockname(lsd, (struct sockaddr *) &addr, &alen)) {
        close(lsd);
        return false;
    }
    port = (AF_INET == family) ? a4->sin_port : a6->sin6_port;

    if (connect_v4) {
        memset(&to4, 0, sizeof(to4));
        to4.sin_family = AF_INET;
        to4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to4.sin_port = port;
        *client = socket(AF_INET, SOCK_STREAM, 0);
        if (0 > *client || 0 != connect(*client, (struct sockaddr *) &to4, sizeof(to4))) {
            goto fail;
        }
    } else {
        *client = socket(family, SOCK_STREAM, 0);
        if (0 > *client || 0 != connect(*client, (struct sockaddr *) &addr, alen)) {
            goto fail;
        }
    }
    *server = accept(lsd, NULL, NULL);
    if (0 > *server) {
        goto fail;
    }
    close(lsd);
    return true;

fail:
    if (0 <= *client) {
        close(*client);
    }
    *client = -1;
    close(lsd);
    return false;
}

static void test_tcp_shape(const char *shape, int family, bool connect_v4)
{
    char label[256];
    int client, server;
    uid_t uid = (uid_t) 4242;
    pmix_status_t rc;

    if (!tcp_pair(family, connect_v4, &client, &server)) {
        fprintf(stdout, "  SKIP: %s loopback (not available here)\n", shape);
        return;
    }

    rc = pmix_util_getid_tcp(server, &uid);
    snprintf(label, sizeof(label), "getid_tcp on the accepting end of a %s connection", shape);
    report(label, PMIX_SUCCESS == rc && uid == geteuid());

    /* and from the other side: the peer there is the accepted socket,
     * which this process created too */
    uid = (uid_t) 4242;
    rc = pmix_util_getid_tcp(client, &uid);
    snprintf(label, sizeof(label), "getid_tcp on the connecting end of a %s connection", shape);
    report(label, PMIX_SUCCESS == rc && uid == geteuid());

    close(client);
    close(server);
}

/* A peer that has closed leaves its end in FIN_WAIT/TIME_WAIT, which
 * carries no owner. Only an established connection is answered. */
static void test_tcp_peer_gone(void)
{
    int client, server, n;
    uid_t uid = (uid_t) 4242;
    pmix_status_t rc = PMIX_SUCCESS;
    char c;

    if (!tcp_pair(AF_INET, false, &client, &server)) {
        fprintf(stdout, "  SKIP: peer-gone case (no IPv4 loopback)\n");
        return;
    }
    close(client);
    /* wait for the FIN to land, so the peer's end has left ESTABLISHED */
    for (n = 0; n < 100; n++) {
        if (0 == recv(server, &c, 1, MSG_DONTWAIT)) {
            break;
        }
        usleep(10000);
    }
    rc = pmix_util_getid_tcp(server, &uid);
    report("getid_tcp refuses a connection whose peer has closed",
           PMIX_ERR_NOT_FOUND == rc);
    report("getid_tcp leaves the out-param alone when it refuses", (uid_t) 4242 == uid);
    close(server);
}

/* Out of descriptors, the lookup is no answer - but never "no table".
 * Run in a child, which spends every descriptor it may open */
static void test_tcp_out_of_descriptors(void)
{
    int client, server, status;
    struct rlimit rl;
    pid_t pid;
    uid_t uid;
    pmix_status_t rc;

    if (!tcp_pair(AF_INET, false, &client, &server)) {
        fprintf(stdout, "  SKIP: out-of-descriptors case (no IPv4 loopback)\n");
        return;
    }
    fflush(stdout);
    pid = fork();
    if (0 == pid) {
        if (0 == getrlimit(RLIMIT_NOFILE, &rl) && 64 < rl.rlim_cur) {
            rl.rlim_cur = 64;
            (void) setrlimit(RLIMIT_NOFILE, &rl);
        }
        while (0 <= dup(0)) {
        }
        rc = pmix_util_getid_tcp(server, &uid);
        fprintf(stdout, "    with no descriptor left: %s\n", PMIx_Error_string(rc));
        fflush(stdout);
        _exit(PMIX_ERR_NOT_SUPPORTED == rc ? 1 : 0);
    }
    report("getid_tcp out of descriptors does not answer that there is no table",
           0 < pid && pid == waitpid(pid, &status, 0) && WIFEXITED(status) &&
               0 == WEXITSTATUS(status));
    close(client);
    close(server);
}

/* Every case above connects this process to itself, so the peer's uid
 * and ours are the same number - and a lookup that found the wrong end of
 * the connection, our own socket instead of the peer's, would pass them
 * all. Running as root, we can make the peer somebody else: a child drops
 * to another uid before it creates its socket, and the answer has to be
 * that uid, not ours. */
static void test_tcp_other_user(void)
{
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int lsd, sd, status, sync[2];
    uid_t other = (uid_t) 4243, uid = (uid_t) 4242;
    pid_t pid;
    char c = 0;
    ssize_t n;
    pmix_status_t rc;

    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: cross-user case (needs root)\n");
        return;
    }
    lsd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (0 > lsd || 0 != bind(lsd, (struct sockaddr *) &addr, sizeof(addr)) ||
        0 != listen(lsd, 1) || 0 != getsockname(lsd, (struct sockaddr *) &addr, &alen) ||
        0 != pipe(sync)) {
        report("cross-user case setup", 0);
        return;
    }
    pid = fork();
    if (0 == pid) {
        /* drop privilege BEFORE the socket exists - the kernel records
         * the uid that created it */
        close(sync[1]);
        if (0 != setgid((gid_t) other) || 0 != setuid(other)) {
            _exit(2);
        }
        sd = socket(AF_INET, SOCK_STREAM, 0);
        if (0 > sd || 0 != connect(sd, (struct sockaddr *) &addr, sizeof(addr))) {
            _exit(3);
        }
        /* hold the connection open until the parent has asked */
        n = read(sync[0], &c, 1);
        _exit((1 == n) ? 0 : 4);
    }
    close(sync[0]);
    sd = accept(lsd, NULL, NULL);
    rc = pmix_util_getid_tcp(sd, &uid);
    report("getid_tcp names the peer's uid, not ours", PMIX_SUCCESS == rc && other == uid);
    n = write(sync[1], &c, 1);
    PMIX_HIDE_UNUSED_PARAMS(n);
    close(sync[1]);
    (void) waitpid(pid, &status, 0);
    close(sd);
    close(lsd);
}

static void test_tcp_not_tcp(void)
{
    int sd[2], lsd;
    uid_t uid = (uid_t) 4242;
    struct sockaddr_in a4;

    report("getid_tcp refuses a negative descriptor",
           PMIX_ERR_BAD_PARAM == pmix_util_getid_tcp(-1, &uid));

    if (0 == socketpair(AF_UNIX, SOCK_STREAM, 0, sd)) {
        report("getid_tcp refuses an AF_UNIX socket",
               PMIX_ERR_BAD_PARAM == pmix_util_getid_tcp(sd[0], &uid));
        close(sd[0]);
        close(sd[1]);
    }

    /* a listener has no peer at all */
    lsd = socket(AF_INET, SOCK_STREAM, 0);
    if (0 <= lsd) {
        memset(&a4, 0, sizeof(a4));
        a4.sin_family = AF_INET;
        a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (0 == bind(lsd, (struct sockaddr *) &a4, sizeof(a4)) && 0 == listen(lsd, 1)) {
            report("getid_tcp refuses a listening socket",
                   PMIX_ERR_BAD_PARAM == pmix_util_getid_tcp(lsd, &uid));
        }
        close(lsd);
    }
    report("getid_tcp never wrote the out-param", (uid_t) 4242 == uid);
}

/* The far end of the connection is held by another process, not this
 * one: a forked copy keeps the connecting end and this one closes its
 * own, as a server's peer always is. macOS's TCP table shows a process
 * that is not root only its own connections, so this is the case a
 * lookup there must find some other way - and does, by the process
 * holding the socket */
static void test_tcp_child_holds(void)
{
    int c, s, status, sync[2];
    char ch = 'x';
    ssize_t n;
    pid_t child;
    uid_t uid = (uid_t) 4242;
    pmix_status_t rc;

    if (0 != pipe(sync)) {
        report("getid_tcp: setup (pipe)", 0);
        return;
    }
    if (!tcp_pair(AF_INET, false, &c, &s)) {
        report("getid_tcp: setup (no loopback connection)", 0);
        close(sync[0]);
        close(sync[1]);
        return;
    }
    child = fork();
    if (0 > child) {
        report("getid_tcp: setup (fork failed)", 0);
        close(c);
        close(s);
        close(sync[0]);
        close(sync[1]);
        return;
    }
    if (0 == child) {
        /* hold the connecting end until the parent has asked */
        close(s);
        close(sync[1]);
        n = read(sync[0], &ch, 1);
        _exit((1 == n) ? 0 : 1);
    }
    close(c);
    close(sync[0]);
    rc = pmix_util_getid_tcp(s, &uid);
    report("getid_tcp names the owner of a socket another process holds",
           PMIX_SUCCESS == rc && getuid() == uid);
    n = write(sync[1], &ch, 1);
    PMIX_HIDE_UNUSED_PARAMS(n);
    close(sync[1]);
    (void) waitpid(child, &status, 0);
    close(s);
}

/* pmix_util_proc_start() tells a process from another that had the same
 * pid: a process's answer is the same each time it is asked, and across
 * an exec; a child's differs from ours; and a process that has gone has
 * none */
static void test_proc_start(void)
{
    uint64_t mine = 0, again = 0, before = 0, after = 0, gone = 0;
    pmix_status_t rc;
    int status, sync[2], execd[2];
    char ch = 'x';
    ssize_t n;
    pid_t child;

    rc = pmix_util_proc_start(getpid(), &mine);
    if (PMIX_ERR_NOT_SUPPORTED == rc) {
        fprintf(stdout, "pmix_util_proc_start is not supported here - skipping its cases\n");
        return;
    }
    report("proc_start answers for this process, the same each time",
           PMIX_SUCCESS == rc && 0 != mine &&
           PMIX_SUCCESS == pmix_util_proc_start(getpid(), &again) && mine == again);
    report("proc_start refuses pid 0", PMIX_ERR_BAD_PARAM == pmix_util_proc_start(0, &again));

    /* Linux counts in clock ticks, so the child starts at least one
     * later than this process did */
    usleep(50000);
    if (0 != pipe(sync)) {
        report("proc_start: setup (pipe)", 0);
        return;
    }
    if (0 != pipe(execd)) {
        report("proc_start: setup (pipe)", 0);
        close(sync[0]);
        close(sync[1]);
        return;
    }
    (void) fcntl(execd[1], F_SETFD, FD_CLOEXEC);
    child = fork();
    if (0 > child) {
        report("proc_start: setup (fork failed)", 0);
        close(sync[0]);
        close(sync[1]);
        close(execd[0]);
        close(execd[1]);
        return;
    }
    if (0 == child) {
        char *args[] = {"/bin/sh", "-c", "read x", NULL};

        close(sync[1]);
        close(execd[0]);
        /* wait to be asked about, then become another program, reading
         * from the pipe until the parent closes it */
        n = read(sync[0], &ch, 1);
        if (1 != n) {
            _exit(1);
        }
        dup2(sync[0], STDIN_FILENO);
        execv(args[0], args);
        /* say the exec failed, on the end it would have closed */
        n = write(execd[1], &ch, 1);
        _exit(1);
    }
    close(sync[0]);
    close(execd[1]);
    rc = pmix_util_proc_start(child, &before);
    report("proc_start answers for a child, and not as for this process",
           PMIX_SUCCESS == rc && before != mine);
    n = write(sync[1], &ch, 1);
    /* the exec closes the child's end: the read returns 0 then, and a
     * byte if the exec failed */
    n = read(execd[0], &ch, 1);
    close(execd[0]);
    rc = pmix_util_proc_start(child, &after);
    report("...and the same after it execs", 0 == n && PMIX_SUCCESS == rc && before == after);
    close(sync[1]);
    (void) waitpid(child, &status, 0);
    report("...and none once it has gone",
           PMIX_ERR_NOT_FOUND == pmix_util_proc_start(child, &gone));
}

/* A child process connects to our AF_UNIX listener; the descriptor we
 * accept must report the child's pid. */
static void test_getpid_child(void)
{
    struct sockaddr_un sun;
    char dir[] = "/tmp/pmix-getpid-XXXXXX";
    int lsd, csd, ssd, status;
    pid_t child, got = 0;
    pmix_status_t rc;
    char c;

    if (NULL == mkdtemp(dir)) {
        report("getpid: setup (mkdtemp failed)", 0);
        return;
    }
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/s", dir);
    lsd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (0 > lsd || 0 != bind(lsd, (struct sockaddr *) &sun, sizeof(sun)) ||
        0 != listen(lsd, 1)) {
        report("getpid: setup (listener failed)", 0);
        goto out;
    }
    child = fork();
    if (0 > child) {
        report("getpid: setup (fork failed)", 0);
        goto out;
    }
    if (0 == child) {
        csd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (0 > csd || 0 != connect(csd, (struct sockaddr *) &sun, sizeof(sun))) {
            _exit(1);
        }
        /* hold the connection until the parent has asked */
        (void) !read(csd, &c, 1);
        _exit(0);
    }
    ssd = accept(lsd, NULL, NULL);
    if (0 > ssd) {
        report("getpid: setup (accept failed)", 0);
    } else {
        rc = pmix_util_getpid(ssd, &got);
        if (PMIX_ERR_NOT_SUPPORTED == rc) {
            fprintf(stdout, "    SKIP  pmix_util_getpid is not supported here\n");
        } else {
            report("getpid reports the connecting child's pid",
                   PMIX_SUCCESS == rc && got == child);
        }
        close(ssd);
    }
    (void) waitpid(child, &status, 0);
out:
    if (0 <= lsd) {
        close(lsd);
    }
    unlink(sun.sun_path);
    rmdir(dir);
}

/* pmix_util_id_to_parent reads a namespace map: each line maps a run of
 * ids inside to a run outside */
static void test_id_to_parent(void)
{
    char path[64];
    FILE *fp;
    uint32_t out = 0;

    snprintf(path, sizeof(path), "/tmp/pmix_util_idmap.%lu", (unsigned long) getpid());
    fp = fopen(path, "w");
    if (NULL == fp) {
        report("a namespace map can be written for the test", 0);
        return;
    }
    /* as rootless containers map: root inside is the user, and a range of
     * subordinate ids follows */
    fprintf(fp, "         0       1000          1\n         1     100000      65536\n");
    fclose(fp);
    report("root inside maps to the user outside",
           PMIX_SUCCESS == pmix_util_id_to_parent(path, 0, &out) && 1000 == out);
    report("an id in the second run maps into it",
           PMIX_SUCCESS == pmix_util_id_to_parent(path, 5, &out) && 100004 == out);
    report("the last id of a run maps, the next does not",
           PMIX_SUCCESS == pmix_util_id_to_parent(path, 65536, &out) && 165535 == out &&
               PMIX_ERR_NOT_FOUND == pmix_util_id_to_parent(path, 65537, &out));
    unlink(path);
    report("no map file is not supported",
           PMIX_ERR_NOT_SUPPORTED == pmix_util_id_to_parent(path, 0, &out));
}

#if PMIX_ENABLE_LEGACY_CLIENTS
/* A copy of this process, forked, holding every descriptor it holds -
 * among them the connecting end of a loopback connection. Its environment
 * is the one this process was started with: main() re-execs the test with
 * the variables below. The child is the only process holding that end
 * once the caller closes its own copy */
static pid_t start_holder(void)
{
    pid_t child;

    child = fork();
    if (0 == child) {
        sleep(30);
        _exit(0);
    }
    return child;
}

static void stop_holder(pid_t child)
{
    int status;

    if (0 < child) {
        (void) kill(child, SIGKILL);
        (void) waitpid(child, &status, 0);
    }
}

/* pmix_util_getpid_tcp and pmix_util_proc_getenv: the process holding the
 * far end of a TCP connection, and the environment it started with */
static void test_getpid_tcp(void)
{
    char *value = NULL;
    int c, s;
    pid_t child, got, other;
    pmix_status_t rc;

    /* set now, so it is in this process's environ but not in the block it
     * was started with, which its forked child shares */
    (void) setenv("PMIX_UTIL_GETID_LATE", "late", 1);
    if (!tcp_pair(AF_INET, false, &c, &s)) {
        report("getpid_tcp: setup (no loopback connection)", 0);
        return;
    }
    child = start_holder();
    if (0 > child) {
        report("getpid_tcp: setup (fork failed)", 0);
        close(c);
        close(s);
        return;
    }
    close(c);

    rc = pmix_util_proc_getenv(child, "PMIX_UTIL_GETID_A", &value);
    if (NULL == getenv("PMIX_UTIL_GETID_A")) {
        fprintf(stdout, "    SKIP  the test could not be started with its variables\n");
        free(value);
        value = NULL;
    } else if (PMIX_ERR_NOT_SUPPORTED == rc) {
        fprintf(stdout, "    SKIP  pmix_util_proc_getenv is not supported here\n");
    } else {
        report("proc_getenv reads a variable of the child",
               PMIX_SUCCESS == rc && NULL != value && 0 == strcmp(value, "alpha"));
        free(value);
        value = NULL;
        rc = pmix_util_proc_getenv(child, "PMIX_UTIL_GETID_AB", &value);
        report("proc_getenv reads an empty value, not a longer name's",
               PMIX_SUCCESS == rc && NULL != value && '\0' == value[0]);
        free(value);
        value = NULL;
        rc = pmix_util_proc_getenv(child, "PMIX_UTIL_GETID_ABC", &value);
        report("proc_getenv keeps an '=' inside the value",
               PMIX_SUCCESS == rc && NULL != value && 0 == strcmp(value, "long=value"));
        free(value);
        value = NULL;
        rc = pmix_util_proc_getenv(child, "PMIX_UTIL_GETID", &value);
        report("proc_getenv does not take a prefix of a name",
               PMIX_ERR_NOT_FOUND == rc && NULL == value);
        rc = pmix_util_proc_getenv(child, "PMIX_UTIL_GETID_LATE", &value);
        report("proc_getenv reads the environment the process started with",
               PMIX_ERR_NOT_FOUND == rc && NULL == value);
    }

    got = 0;
    rc = pmix_util_getpid_tcp(s, 0, &got);
    if (PMIX_ERR_NOT_SUPPORTED == rc) {
        fprintf(stdout, "    SKIP  pmix_util_getpid_tcp is not supported here\n");
        stop_holder(child);
        close(s);
        return;
    }
    report("getpid_tcp finds the holder with no claim", PMIX_SUCCESS == rc && got == child);
    got = 0;
    rc = pmix_util_getpid_tcp(s, child, &got);
    report("getpid_tcp takes a claim that holds the socket", PMIX_SUCCESS == rc && got == child);
    got = 0;
    rc = pmix_util_getpid_tcp(s, getpid(), &got);
    report("getpid_tcp passes over a claim that does not hold it",
           PMIX_SUCCESS == rc && got == child);
    got = 0;
    rc = pmix_util_getpid_tcp(s, 1, &got);
    report("getpid_tcp passes over a claim of another user's process",
           PMIX_SUCCESS == rc && got == child);
    stop_holder(child);

    got = 4242;
    rc = pmix_util_getpid_tcp(s, child, &got);
    report("getpid_tcp finds no holder once the child is gone",
           PMIX_SUCCESS != rc && 4242 == got);
    close(s);

    rc = pmix_util_proc_getenv(child, "PMIX_UTIL_GETID_A", &value);
    report("proc_getenv of a process that is gone is not found",
           (PMIX_ERR_NOT_FOUND == rc || PMIX_ERR_NOT_SUPPORTED == rc) && NULL == value);

    /* a socket two processes hold: neither is chosen unless claimed */
    if (!tcp_pair(AF_INET, false, &c, &s)) {
        report("getpid_tcp: setup (no loopback connection)", 0);
        return;
    }
    child = start_holder();
    got = 4242;
    rc = pmix_util_getpid_tcp(s, 0, &got);
    report("getpid_tcp names no holder of a socket two processes hold",
           PMIX_ERR_NOT_FOUND == rc && 4242 == got);
    rc = pmix_util_getpid_tcp(s, child, &got);
    report("getpid_tcp takes the claimed one of two holders", PMIX_SUCCESS == rc && got == child);
    other = getpid();
    rc = pmix_util_getpid_tcp(s, other, &got);
    report("getpid_tcp takes the other claimed holder", PMIX_SUCCESS == rc && got == other);
    stop_holder(child);
    close(c);
    close(s);

    report("proc_getenv refuses a pid of 0",
           PMIX_ERR_BAD_PARAM == pmix_util_proc_getenv(0, "X", &value));
    report("proc_getenv refuses an empty name",
           PMIX_ERR_BAD_PARAM == pmix_util_proc_getenv(getpid(), "", &value));
}
#endif

#if PMIX_ENABLE_LEGACY_CLIENTS
/* The search for the process holding a connection looks through no more
 * than pmix_util_tcp_search_max_fds descriptors: a child holding the far
 * end behind 64 others is not found within 16, and is with no limit */
static void test_search_limit(void)
{
    int c, s, n, extra[64];
    pid_t child, got;
    size_t saved = pmix_util_tcp_search_max_fds;
    pmix_status_t rc;

    for (n = 0; n < 64; n++) {
        extra[n] = open("/dev/null", O_RDONLY);
    }
    if (!tcp_pair(AF_INET, false, &c, &s)) {
        report("search limit: setup (no loopback connection)", 0);
        return;
    }
    child = start_holder();
    for (n = 0; n < 64; n++) {
        if (0 <= extra[n]) {
            close(extra[n]);
        }
    }
    close(c);
    if (0 > child) {
        report("search limit: setup (fork failed)", 0);
        close(s);
        return;
    }
    got = 0;
    if (PMIX_ERR_NOT_SUPPORTED == pmix_util_getpid_tcp(s, child, &got)) {
        fprintf(stdout, "    SKIP  pmix_util_getpid_tcp is not supported here\n");
    } else {
        pmix_util_tcp_search_max_fds = 16;
        got = 4242;
        rc = pmix_util_getpid_tcp(s, child, &got);
        report("getpid_tcp gives up past its descriptor limit",
               PMIX_ERR_RESOURCE_BUSY == rc && 4242 == got);
        rc = pmix_util_pid_holds_tcp(s, child);
        report("pid_holds_tcp gives up past its descriptor limit", PMIX_ERR_RESOURCE_BUSY == rc);
        pmix_util_tcp_search_max_fds = 0;
        rc = pmix_util_getpid_tcp(s, 0, &got);
        report("getpid_tcp with no limit finds the holder", PMIX_SUCCESS == rc && got == child);
        report("pid_holds_tcp with no limit finds it holds the connection",
               PMIX_SUCCESS == pmix_util_pid_holds_tcp(s, child));
        pmix_util_tcp_search_max_fds = saved;
    }
    stop_holder(child);
    close(s);
}
#endif

#if PMIX_ENABLE_LEGACY_CLIENTS
/* Pass one open descriptor over a connected AF_UNIX socket. Returns
 * PMIX_SUCCESS on success. */
static pmix_status_t send_fd(int over, int fd)
{
    struct msghdr msg;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int))], c = 0;
    struct cmsghdr *cm;

    memset(&msg, 0, sizeof(msg));
    memset(cbuf, 0, sizeof(cbuf));
    iov.iov_base = &c;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(int));
    return (1 == sendmsg(over, &msg, 0)) ? PMIX_SUCCESS : PMIX_ERROR;
}

static int recv_fd(int over)
{
    struct msghdr msg;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int))], c = 0;
    struct cmsghdr *cm;
    int fd = -1;

    memset(&msg, 0, sizeof(msg));
    iov.iov_base = &c;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    if (1 != recvmsg(over, &msg, 0)) {
        return -1;
    }
    cm = CMSG_FIRSTHDR(&msg);
    if (NULL == cm || SOL_SOCKET != cm->cmsg_level || SCM_RIGHTS != cm->cmsg_type) {
        return -1;
    }
    memcpy(&fd, CMSG_DATA(cm), sizeof(int));
    return fd;
}

/* The connecting end of a TCP connection is created by one user but ends
 * up held only by a process running as root (a descriptor passed to it).
 * The kernel still records the creating user as the socket's owner, so
 * the root process is not that user's and must not be reported as the
 * connection's holder: a /proc entry owned by root is a non-dumpable
 * process of the owner only when its real uid is the owner's.
 * getpid_tcp must therefore refuse rather than name the root process.
 * Needs root, so it can both become another user and read the status of
 * a root-owned process. */
static void test_tcp_root_holder(void)
{
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int lsd, sd = -1, pass[2], peerfd, status;
    uid_t other = (uid_t) 4242;
    pid_t pid, got = 0;
    pmix_status_t rc;

    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: root-holder case (needs root)\n");
        return;
    }
    lsd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (0 > lsd || 0 != bind(lsd, (struct sockaddr *) &addr, sizeof(addr)) ||
        0 != listen(lsd, 1) || 0 != getsockname(lsd, (struct sockaddr *) &addr, &alen) ||
        0 != socketpair(AF_UNIX, SOCK_STREAM, 0, pass)) {
        report("root-holder case setup", 0);
        return;
    }
    pid = fork();
    if (0 == pid) {
        int csd;
        close(pass[0]);
        /* become the owner BEFORE the socket exists, so the kernel
         * records that uid as its owner */
        if (0 != setgid((gid_t) other) || 0 != setuid(other)) {
            _exit(2);
        }
        csd = socket(AF_INET, SOCK_STREAM, 0);
        if (0 > csd || 0 != connect(csd, (struct sockaddr *) &addr, sizeof(addr)) ||
            PMIX_SUCCESS != send_fd(pass[1], csd)) {
            _exit(3);
        }
        _exit(0);
    }
    close(pass[1]);
    sd = accept(lsd, NULL, NULL);
    peerfd = recv_fd(pass[0]);    /* now this (root) process holds it */
    close(pass[0]);
    (void) waitpid(pid, &status, 0);   /* the owner's process is gone */
    if (0 > sd || 0 > peerfd) {
        report("root-holder case setup (accept/pass)", 0);
        close(lsd);
        return;
    }
    rc = pmix_util_getpid_tcp(sd, getpid(), &got);
    if (PMIX_ERR_NOT_SUPPORTED == rc) {
        fprintf(stdout, "  SKIP: root-holder case (getpid_tcp not supported)\n");
    } else {
        report("getpid_tcp does not name a root process as a non-root owner's holder",
               PMIX_SUCCESS != rc || got != getpid());
    }
    close(peerfd);
    close(sd);
    close(lsd);
}
#endif

int main(int argc, char **argv)
{
    int sd[2], c, s;
    uid_t uid;
    gid_t gid;
    bool unix_supported = true;

    PMIX_HIDE_UNUSED_PARAMS(argc, argv);
#if PMIX_ENABLE_LEGACY_CLIENTS
    /* start again with the variables proc_getenv is to find in the
     * environment a process was started with. If the exec fails, the
     * cases that need them skip */
    if (NULL == getenv("PMIX_UTIL_GETID_A")) {
        (void) setenv("PMIX_UTIL_GETID_A", "alpha", 1);
        (void) setenv("PMIX_UTIL_GETID_AB", "", 1);
        (void) setenv("PMIX_UTIL_GETID_ABC", "long=value", 1);
        (void) execv(argv[0], argv);
        (void) unsetenv("PMIX_UTIL_GETID_A");
    }
#endif

    /* A platform with neither SO_PEERCRED nor getpeereid() answers
     * PMIX_ERR_NOT_SUPPORTED to everything; there is nothing to test
     * there for the AF_UNIX half. */
    if (0 == socketpair(AF_UNIX, SOCK_STREAM, 0, sd)) {
        pmix_status_t rc = pmix_util_getid(sd[0], &uid, &gid);
        close(sd[0]);
        close(sd[1]);
        unix_supported = (PMIX_ERR_NOT_SUPPORTED != rc);
    }

    if (unix_supported) {
        fprintf(stdout, "\n=== pmix_util_getid ===\n");
        test_socketpair_reports_us();
        test_both_ends_agree();
        test_not_a_socket();
        test_closed_fd();
        test_getpid_child();
    } else {
        fprintf(stdout, "pmix_util_getid is not supported here - skipping its cases\n");
    }


    fprintf(stdout, "\n=== pmix_util_proc_start ===\n");
    test_proc_start();

    fprintf(stdout, "\n=== pmix_util_id_to_parent ===\n");
    test_id_to_parent();

    fprintf(stdout, "\n=== pmix_util_getid_tcp ===\n");
    test_tcp_not_tcp();
    if (tcp_pair(AF_INET, false, &c, &s)) {
        pmix_status_t rc = pmix_util_getid_tcp(s, &uid);
        close(c);
        close(s);
        if (PMIX_ERR_NOT_SUPPORTED == rc) {
            fprintf(stdout, "pmix_util_getid_tcp is not supported here - skipping its cases\n");
            goto done;
        }
    }
    test_tcp_shape("IPv4", AF_INET, false);
    test_tcp_shape("IPv6", AF_INET6, false);
    test_tcp_shape("v4-mapped IPv6", AF_INET6, true);
    test_tcp_child_holds();
    test_tcp_peer_gone();
    test_tcp_out_of_descriptors();
    test_tcp_other_user();
#if PMIX_ENABLE_LEGACY_CLIENTS
    fprintf(stdout, "\n=== pmix_util_getpid_tcp, pmix_util_proc_getenv ===\n");
    test_getpid_tcp();
    test_search_limit();
    test_tcp_root_holder();
#endif
    if (tcp_pair(AF_INET, false, &c, &s)) {
        pid_t p = 0;
        pmix_status_t rc = pmix_util_getpid(s, &p);
        report("getpid on a TCP connection reports no pid",
               PMIX_ERR_NOT_FOUND == rc || PMIX_ERR_NOT_SUPPORTED == rc);
        close(c);
        close(s);
    }

done:
    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);
    if (0 == npass && 0 == nfail) {
        return 77;
    }
    return (nfail > 0) ? 1 : 0;
}
