/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * What a tool or client makes of a server it reached over TCP on this
 * host, by what the kernel's table of TCP connections says of the
 * server's end (pmix_ptl_base_check_server).
 *
 * The check runs the moment our end is connected - and our end is
 * connected once the server's SYN-ACK arrives, a moment before the
 * server's kernel has taken our ACK and made its end an established
 * connection. A check that looked once refused a real server now and then
 * (on macOS CI). So: connect to a listener of our own,
 * check it the instant the socket is writable, many times over - it must
 * be ours every time.
 *
 * And the waiting is bounded: a connection whose server end is no longer
 * an established one - the server has closed it - is refused, and soon,
 * with PMIX_ERR_UNREACH: there is nobody left to talk to.
 *
 * While the table does not list the connection, the check asks again for
 * as long as ptl_base_handshake_wait_time runs - a server listed after a
 * second and a half is taken, one never listed is refused with
 * PMIX_ERR_INVALID_CRED when the wait is over, and one that closes meanwhile
 * is refused at once (pmix_util_getid_test_unlisted stands in for a
 * server slow to accept).
 *
 * Where there is no table to ask (pmix_util_getid_test_no_tcp_table), a
 * server is refused unless its file vouches for it, and taken if it does.
 *
 * A server that is taken is recorded as running as the user the kernel
 * names, or as (uid_t) -1 where it names none.
 *
 * And the decision itself (pmix_ptl_base_judge_server), apart from any
 * socket, with fake map files standing in for /proc/self/uid_map and
 * gid_map: an id mapped into our user namespace and one from outside it,
 * for the uid and the gid; with the server's identity given and not; and
 * with its source vouching and not. In a user namespace whose map does not
 * take every id to itself, the overflow id is how the kernel shows any id
 * from outside it - so it is never matched to an identity, even where the
 * map has an entry for it (a subordinate-id range that covers 65534), and
 * the server is judged as unnamed. With the identity map it is an id like
 * any other.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_getid.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define NCONNECTS 2000

/* a PMIX_SERVER_UID naming the uids given */
#define UIDS(...)                                                                 \
    (&(pmix_ptl_uid_list_t){.given = true, .uids = (uid_t[]){__VA_ARGS__},        \
                            .nuids = sizeof((uid_t[]){__VA_ARGS__}) / sizeof(uid_t)})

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

static pmix_server_module_t mymodule = {0};

/* a listener on 127.0.0.1, at a port of the kernel's choosing */
static int listen_lo(struct sockaddr_in *addr)
{
    socklen_t len = sizeof(*addr);
    int sd;

    sd = socket(AF_INET, SOCK_STREAM, 0);
    if (0 > sd) {
        return -1;
    }
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (0 != bind(sd, (struct sockaddr *) addr, sizeof(*addr)) ||
        0 != listen(sd, 128) ||
        0 != getsockname(sd, (struct sockaddr *) addr, &len)) {
        close(sd);
        return -1;
    }
    return sd;
}

/* connect without blocking, and return as soon as the socket is
 * writable - where cnct_connected checks the server */
static int connect_now(const struct sockaddr_in *addr)
{
    struct pollfd pfd;
    int sd, err = 0;
    socklen_t errlen = sizeof(err);

    sd = socket(AF_INET, SOCK_STREAM, 0);
    if (0 > sd) {
        return -1;
    }
    fcntl(sd, F_SETFL, fcntl(sd, F_GETFL) | O_NONBLOCK);
    if (0 != connect(sd, (const struct sockaddr *) addr, sizeof(*addr))) {
        if (EINPROGRESS != errno) {
            close(sd);
            return -1;
        }
        pfd.fd = sd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (1 != poll(&pfd, 1, 5000) ||
            0 != getsockopt(sd, SOL_SOCKET, SO_ERROR, &err, &errlen) || 0 != err) {
            close(sd);
            return -1;
        }
    }
    return sd;
}

/* PMIX_SERVER_UID as a caller gives it - a number or a list - and what
 * the connect then takes */
static void parse_case(const char *name, const char *str, bool ok, size_t nuids,
                       uid_t first, uid_t last)
{
    pmix_value_t val;
    pmix_ptl_uid_list_t list = PMIX_PTL_UID_LIST_STATIC_INIT;
    pmix_status_t rc;

    PMIX_VALUE_LOAD(&val, str, PMIX_STRING);
    rc = pmix_ptl_base_uid_list_parse(&val, &list);
    PMIX_VALUE_DESTRUCT(&val);
    if (ok) {
        report(name, PMIX_SUCCESS == rc && list.given && nuids == list.nuids &&
                     first == list.uids[0] && last == list.uids[list.nuids - 1],
               PMIx_Error_string(rc));
    } else {
        report(name, PMIX_ERR_BAD_PARAM == rc && !list.given && NULL == list.uids,
               PMIx_Error_string(rc));
    }
    pmix_ptl_base_uid_list_clear(&list);
}

static void test_uid_lists(uid_t me)
{
    pmix_value_t val;
    pmix_ptl_uid_list_t list = PMIX_PTL_UID_LIST_STATIC_INIT, copy = PMIX_PTL_UID_LIST_STATIC_INIT;
    pmix_ptl_uid_list_t saved;
    uint32_t u32 = 4242;
    bool flag = true;
    char *str;
    pmix_status_t rc;

    PMIX_VALUE_LOAD(&val, &u32, PMIX_UINT32);
    rc = pmix_ptl_base_uid_list_parse(&val, &list);
    report("uids: a number is one uid", PMIX_SUCCESS == rc && list.given && 1 == list.nuids &&
                                            4242 == list.uids[0],
           PMIx_Error_string(rc));
    rc = pmix_ptl_base_uid_list_copy(&copy, &list);
    report("uids: a list copies", PMIX_SUCCESS == rc && copy.given && 1 == copy.nuids &&
                                      4242 == copy.uids[0] && copy.uids != list.uids,
           PMIx_Error_string(rc));
    pmix_ptl_base_uid_list_clear(&copy);
    pmix_ptl_base_uid_list_clear(&list);
    report("uids: a cleared list is not given", !list.given && NULL == list.uids &&
                                                    0 == list.nuids, "still given");
    PMIX_VALUE_LOAD(&val, &flag, PMIX_BOOL);
    rc = pmix_ptl_base_uid_list_parse(&val, &list);
    report("uids: a value that is neither a number nor a string is refused",
           PMIX_ERR_BAD_PARAM == rc && !list.given, PMIx_Error_string(rc));
    u32 = UINT32_MAX;
    PMIX_VALUE_LOAD(&val, &u32, PMIX_UINT32);
    rc = pmix_ptl_base_uid_list_parse(&val, &list);
    report("uids: the number that names no uid is refused",
           PMIX_ERR_BAD_PARAM == rc && !list.given, PMIx_Error_string(rc));

    parse_case("uids: one uid as a string", "1000", true, 1, 1000, 1000);
    parse_case("uids: a list", "0,1000,42", true, 3, 0, 42);
    parse_case("uids: blanks around an entry are allowed", " 0 , 1000,\t42 ", true, 3, 0, 42);
    parse_case("uids: the highest uid", "4294967294", true, 1, 4294967294U, 4294967294U);
    parse_case("uids: an empty string is refused", "", false, 0, 0, 0);
    parse_case("uids: a leading comma is refused", ",1000", false, 0, 0, 0);
    parse_case("uids: a trailing comma is refused", "1000,", false, 0, 0, 0);
    parse_case("uids: an empty entry is refused", "1000,,42", false, 0, 0, 0);
    parse_case("uids: a blank entry is refused", "1000, ,42", false, 0, 0, 0);
    parse_case("uids: a name is refused", "1000,root", false, 0, 0, 0);
    parse_case("uids: a negative number is refused", "-1", false, 0, 0, 0);
    parse_case("uids: the number that names no uid is refused", "4294967295", false, 0, 0, 0);
    parse_case("uids: a number past 32 bits is refused", "4294967296", false, 0, 0, 0);
    parse_case("uids: trailing junk is refused", "1000x", false, 0, 0, 0);

    str = pmix_ptl_base_uid_list_string(UIDS(0, 1000, 42));
    report("uids: a list prints as it was given", NULL != str && 0 == strcmp(str, "0,1000,42"),
           (NULL == str) ? "NULL" : str);
    free(str);

    /* what the connect under way takes: given, the list and only the
     * list; not given, our own user */
    saved = pmix_ptl_base.server_uids;
    pmix_ptl_base.server_uids = *UIDS(me + 1);
    report("taken: a listed user is taken", pmix_ptl_base_uid_taken(me + 1), "refused");
    report("taken: ...and our own, unlisted, is not", !pmix_ptl_base_uid_taken(me), "taken");
    report("taken: root is requested only by being listed", !pmix_ptl_base_root_requested(),
           "requested");
    pmix_ptl_base.server_uids = *UIDS(me + 1, 0);
    report("taken: ...and then it is", pmix_ptl_base_root_requested() &&
                                           pmix_ptl_base_uid_taken(0), "not requested");
    pmix_ptl_base.server_uids.given = false;
    report("taken: not given, our own user is taken", pmix_ptl_base_uid_taken(me), "refused");
    report("taken: ...and no other", !pmix_ptl_base_uid_taken(me + 1), "taken");
    pmix_ptl_base.server_uids = saved;
}

/* what the last check recorded of the server's user */
static uid_t noted_uid = 0;
static gid_t noted_gid = 0;

static pmix_status_t check_sd_as(int sd, bool vouched, const pmix_ptl_uid_list_t *required)
{
    pmix_peer_t *peer;
    pmix_status_t rc;

    peer = PMIX_NEW(pmix_peer_t);
    peer->sd = sd; /* closed when the peer is released */
    peer->transport = NULL;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    rc = pmix_ptl_base_check_server(peer, false, 0, 0, vouched, required);
    noted_uid = peer->info->uid;
    noted_gid = peer->info->gid;
    PMIX_RELEASE(peer);
    return rc;
}

static pmix_status_t check_sd_vouched(int sd, bool vouched)
{
    return check_sd_as(sd, vouched, NULL);
}

static pmix_status_t check_sd(int sd)
{
    return check_sd_vouched(sd, false);
}

/* with no table to ask: refused, unless vouched for */
static void test_no_table(const struct sockaddr_in *addr, int ls)
{
    pmix_status_t rc;
    int sd, as;

    pmix_util_getid_test_no_tcp_table = true;
    sd = connect_now(addr);
    as = accept(ls, NULL, NULL);
    rc = (0 > sd) ? PMIX_ERROR : check_sd_vouched(sd, false);
    report("no table: a server nothing vouches for is refused", PMIX_ERR_INVALID_CRED == rc,
           PMIx_Error_string(rc));
    if (0 <= as) {
        close(as);
    }
    sd = connect_now(addr);
    as = accept(ls, NULL, NULL);
    rc = (0 > sd) ? PMIX_ERROR : check_sd_vouched(sd, true);
    report("no table: a server its file vouches for is taken", PMIX_SUCCESS == rc,
           PMIx_Error_string(rc));
    report("no table: ...and recorded as a user we do not know",
           (uid_t) -1 == noted_uid && (gid_t) -1 == noted_gid, "recorded as one");
    if (0 <= as) {
        close(as);
    }
    /* ...but not where the caller named the uid it must run as: that
     * cannot be checked, whatever vouches for the address */
    sd = connect_now(addr);
    as = accept(ls, NULL, NULL);
    rc = (0 > sd) ? PMIX_ERROR : check_sd_as(sd, true, UIDS(geteuid()));
    report("no table: a vouched server is refused where PMIX_SERVER_UID is given",
           PMIX_ERR_INVALID_CRED == rc, PMIx_Error_string(rc));
    if (0 <= as) {
        close(as);
    }
    pmix_util_getid_test_no_tcp_table = false;
}

static double now(void);

/* While the table does not list a connection - the server has yet to
 * accept it (pmix_util_getid_test_unlisted) - the check asks again for as
 * long as ptl_base_handshake_wait_time runs, as the event-driven connect
 * does: a server listed only after about a second and a half is taken,
 * where looking for a second alone refused it; one never listed is
 * refused with PMIX_ERR_INVALID_CRED once the wait is over; and one whose end
 * closes meanwhile is refused at once with PMIX_ERR_UNREACH. With no wait
 * set (0, no deadline) it asks a fixed number of times and is refused,
 * soon - unless the connect has a PMIX_TIMEOUT of its own
 * (pmix_ptl_base.connect_wait and connect_deadline), which is then the
 * deadline, and its passing PMIX_ERR_TIMEOUT */
static pmix_status_t check_unlisted(const struct sockaddr_in *addr, int ls, int wait,
                                    int timeout, int looks, bool close_it, double *took)
{
    pmix_status_t rc;
    double start;
    int sd, as, saved = pmix_ptl_base.handshake_wait_time,
                saved_cw = pmix_ptl_base.connect_wait;
    struct pollfd pfd;

    sd = connect_now(addr);
    as = accept(ls, NULL, NULL);
    if (0 > sd || 0 > as) {
        if (0 <= sd) {
            close(sd);
        }
        if (0 <= as) {
            close(as);
        }
        return PMIX_ERROR;
    }
    if (close_it) {
        close(as);
        as = -1;
        pfd.fd = sd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        (void) poll(&pfd, 1, 5000); /* the server's FIN */
    }
    pmix_ptl_base.handshake_wait_time = wait;
    pmix_ptl_base.connect_wait = timeout;
    pmix_ptl_base_monotime(&pmix_ptl_base.connect_deadline);
    pmix_ptl_base.connect_deadline.tv_sec += timeout;
    pmix_util_getid_test_unlisted = looks;
    start = now();
    rc = check_sd(sd);
    *took = now() - start;
    pmix_util_getid_test_unlisted = 0;
    pmix_ptl_base.handshake_wait_time = saved;
    pmix_ptl_base.connect_wait = saved_cw;
    if (0 <= as) {
        close(as);
    }
    return rc;
}

static void test_unlisted(const struct sockaddr_in *addr, int ls)
{
    char detail[128];
    pmix_status_t rc;
    double took;

    /* thirty looks are about a second and a half */
    rc = check_unlisted(addr, ls, 60, 0, 30, false, &took);
    snprintf(detail, sizeof(detail), "%s after %.2fs", PMIx_Error_string(rc), took);
    report("unlisted: a server the table lists only after a second and a half is taken",
           PMIX_SUCCESS == rc, detail);
    rc = check_unlisted(addr, ls, 2, 0, INT_MAX, false, &took);
    snprintf(detail, sizeof(detail), "%s after %.2fs", PMIx_Error_string(rc), took);
    report("unlisted: a server never listed is refused with PMIX_ERR_INVALID_CRED once the "
           "handshake wait is over",
           PMIX_ERR_INVALID_CRED == rc && 1.9 < took && 6.0 > took, detail);
    rc = check_unlisted(addr, ls, 60, 0, INT_MAX, true, &took);
    snprintf(detail, sizeof(detail), "%s after %.2fs", PMIx_Error_string(rc), took);
    report("unlisted: a server that closes its end while unlisted is refused at once",
           PMIX_ERR_UNREACH == rc && 2.0 > took, detail);
    rc = check_unlisted(addr, ls, 0, 0, INT_MAX, false, &took);
    snprintf(detail, sizeof(detail), "%s after %.2fs", PMIx_Error_string(rc), took);
    report("unlisted: with no handshake wait, a server never listed is refused, soon",
           PMIX_ERR_INVALID_CRED == rc && 3.0 > took, detail);
    /* the connect's own PMIX_TIMEOUT is its deadline, whatever the
     * handshake wait - and it is that which ran out */
    rc = check_unlisted(addr, ls, 0, 2, INT_MAX, false, &took);
    snprintf(detail, sizeof(detail), "%s after %.2fs", PMIx_Error_string(rc), took);
    report("unlisted: with no handshake wait but a connect timeout, a server never listed is "
           "asked about until the timeout",
           PMIX_ERR_TIMEOUT == rc && 1.9 < took && 6.0 > took, detail);
}

/* Accept as a server does, from its own thread, while the main thread
 * connects and checks: a connection still in the accept queue has no
 * socket of the server's yet, which Linux lists with inode 0, and the
 * check waits for it to be accepted. Each accepted socket is held open
 * until the next arrives, so the server's end of the connection being
 * checked is still established */
static volatile bool accepting = true;

static void *acceptor(void *arg)
{
    struct pollfd pfd;
    int ls = *(int *) arg, as, prev = -1;

    pfd.fd = ls;
    pfd.events = POLLIN;
    while (accepting) {
        pfd.revents = 0;
        if (1 == poll(&pfd, 1, 100) && 0 <= (as = accept(ls, NULL, NULL))) {
            if (0 <= prev) {
                close(prev);
            }
            prev = as;
        }
    }
    if (0 <= prev) {
        close(prev);
    }
    return NULL;
}

static double now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static char mapdir[256];

/* a map file of the form /proc/self/uid_map has */
static void write_map(char *path, size_t len, const char *name, const char *body)
{
    FILE *fp;

    snprintf(path, len, "%s/%s", mapdir, name);
    fp = fopen(path, "w");
    if (NULL != fp) {
        fputs(body, fp);
        fclose(fp);
    }
}

static void test_judge(void)
{
    char all[512], some[512], none[512], shifted[512], subids[512], body[128];
    const char *tmp = getenv("TMPDIR");
    uid_t me = geteuid();
    uint32_t ovu, ovg;
    pmix_ptl_judgement_t j;

    snprintf(mapdir, sizeof(mapdir), "%s/judge.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(mapdir)) {
        report("judge: scratch directory", 0, strerror(errno));
        return;
    }
    /* every id mapped as itself, as with no user namespace */
    write_map(all, sizeof(all), "all", "0 0 4294967295\n");
    /* only our own uid and gid, as a rootless container maps them */
    snprintf(some, sizeof(some), "%lu %lu 1\n", (unsigned long) me, (unsigned long) me);
    write_map(some, sizeof(some), "some", some);
    /* inside ids 0-999 are outside ids 100000-100999 */
    write_map(shifted, sizeof(shifted), "shifted", "0 100000 1000\n");
    /* inside ids from 0 to past the overflow ids are outside ids from
     * 100000 on, as a rootless container's subordinate ids map them */
    ovu = pmix_util_overflow_uid();
    ovg = pmix_util_overflow_gid();
    snprintf(body, sizeof(body), "0 100000 %lu\n",
             (unsigned long) ((ovu > ovg) ? ovu : ovg) + 2);
    write_map(subids, sizeof(subids), "subids", body);
    snprintf(none, sizeof(none), "%s/nonexistent", mapdir);

    j = pmix_ptl_base_judge_server(all, all, true, me, true, getegid(), false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: a server of our own user, the kernel naming it", PMIX_PTL_SERVER_OK == j,
           "not taken");
    j = pmix_ptl_base_judge_server(all, all, true, 4242, true, 4343, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, true, NULL);
    report("judge: another user we know is refused, vouched or not",
           PMIX_PTL_SERVER_WRONG_USER == j, "not refused");
    j = pmix_ptl_base_judge_server(some, some, true, 65534, true, 65534, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: an id from outside our user namespace, nothing vouching, is refused",
           PMIX_PTL_SERVER_UNNAMED == j, "not refused as unnamed");
    j = pmix_ptl_base_judge_server(some, some, true, 65534, true, 65534, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, true, NULL);
    report("judge: ...and taken where its source vouches for it",
           PMIX_PTL_SERVER_OK_VOUCHED == j, "not taken");
    j = pmix_ptl_base_judge_server(some, some, true, 65534, true, 65534, true, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, true, NULL);
    report("judge: ...even with an identity given that it cannot be checked against",
           PMIX_PTL_SERVER_OK_VOUCHED == j, "not taken");
    j = pmix_ptl_base_judge_server(all, some, true, me, true, 65534, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: a mapped uid with a gid from outside is not named",
           PMIX_PTL_SERVER_UNNAMED == j, "named");
    j = pmix_ptl_base_judge_server(none, none, true, 4242, true, 4343, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: where there is no map, every id is named", PMIX_PTL_SERVER_WRONG_USER == j,
           "not judged by its id");
    j = pmix_ptl_base_judge_server(all, all, false, 0, false, 0, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: no answer at all, nothing vouching, is refused",
           PMIX_PTL_SERVER_UNNAMED == j, "not refused");
    j = pmix_ptl_base_judge_server(all, all, false, 0, false, 0, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, true, NULL);
    report("judge: ...and taken where its source vouches", PMIX_PTL_SERVER_OK_VOUCHED == j,
           "not taken");
    j = pmix_ptl_base_judge_server(all, all, true, 4242, true, 4343, true, 4242, 4343,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: the identity given is taken", PMIX_PTL_SERVER_OK == j, "not taken");
    j = pmix_ptl_base_judge_server(all, all, true, 4242, true, 4343, true, 4242, 1,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: ...but not with another group", PMIX_PTL_SERVER_WRONG_USER == j,
           "taken");
    j = pmix_ptl_base_judge_server(shifted, shifted, true, 5, true, 6, true, 100005, 100006,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: an identity given from outside matches the ids the maps translate to",
           PMIX_PTL_SERVER_OK == j, "not taken");
    j = pmix_ptl_base_judge_server(all, all, true, 4242, false, 0, true, 4242, 4343,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: over TCP, with no gid, the uid given is enough", PMIX_PTL_SERVER_OK == j,
           "not taken");

    /* the server said which user namespace it is in. In ours its ids are
     * numbered as the kernel numbers them for us, and only the numbers as
     * they are match; in another, only the ids the maps translate to -
     * a process of ours that happens to have the server's numbers is not
     * the server. With no word, only an identity map makes them one */
    j = pmix_ptl_base_judge_server(shifted, shifted, true, 5, true, 6, true, 5, 6,
                                   PMIX_PTL_USERNS_SAME, false, NULL);
    report("judge: a server in our user namespace matches the numbers it gave",
           PMIX_PTL_SERVER_OK == j, "not taken");
    j = pmix_ptl_base_judge_server(shifted, shifted, true, 5, true, 6, true, 100005, 100006,
                                   PMIX_PTL_USERNS_SAME, false, NULL);
    report("judge: ...and not the ids the maps would translate them to",
           PMIX_PTL_SERVER_WRONG_USER == j, "taken");
    j = pmix_ptl_base_judge_server(shifted, shifted, true, 5, true, 6, true, 5, 6,
                                   PMIX_PTL_USERNS_OTHER, false, NULL);
    report("judge: a server in another user namespace is not matched by a process of ours "
           "with the same numbers",
           PMIX_PTL_SERVER_WRONG_USER == j, "taken");
    j = pmix_ptl_base_judge_server(shifted, shifted, true, 5, true, 6, true, 100005, 100006,
                                   PMIX_PTL_USERNS_OTHER, false, NULL);
    report("judge: ...but matches the ids the maps translate the kernel's to",
           PMIX_PTL_SERVER_OK == j, "not taken");
    j = pmix_ptl_base_judge_server(shifted, shifted, true, 5, true, 6, true, 5, 6,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: with no word on its namespace and a map that shifts ids, the numbers as "
           "they are do not match",
           PMIX_PTL_SERVER_WRONG_USER == j, "taken");
    j = pmix_ptl_base_judge_server(all, all, true, 4242, true, 4343, true, 4242, 4343,
                                   PMIX_PTL_USERNS_OTHER, false, NULL);
    report("judge: with the identity map, another namespace's ids are the same numbers",
           PMIX_PTL_SERVER_OK == j, "not taken");

    /* the overflow ids, mapped by a subordinate-id range: no identity is
     * matched to them, by number or as the ids they map to */
    j = pmix_ptl_base_judge_server(subids, subids, true, ovu, true, ovg, true, ovu, ovg,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: the overflow ids do not match an identity given as those numbers",
           PMIX_PTL_SERVER_UNNAMED == j, "matched");
    j = pmix_ptl_base_judge_server(subids, subids, true, ovu, true, ovg, true, 100000 + ovu,
                                   100000 + ovg, PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: ...nor one given as the ids the map takes them to",
           PMIX_PTL_SERVER_UNNAMED == j, "matched");
    j = pmix_ptl_base_judge_server(subids, subids, true, ovu, true, ovg, true, ovu, ovg,
                                   PMIX_PTL_USERNS_UNSTATED, true, NULL);
    report("judge: ...and the server is taken only where its source vouches for it",
           PMIX_PTL_SERVER_OK_VOUCHED == j, "not taken");
    j = pmix_ptl_base_judge_server(subids, subids, true, 5, true, ovg, true, 100005,
                                   100000 + ovg, PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: a mapped uid with the overflow gid matches no identity",
           PMIX_PTL_SERVER_UNNAMED == j, "matched");
    j = pmix_ptl_base_judge_server(subids, subids, true, 5, true, 6, true, 100005, 100006,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: ids the subordinate range maps match the identity they map to",
           PMIX_PTL_SERVER_OK == j, "not taken");
    j = pmix_ptl_base_judge_server(subids, subids, true, ovu, false, 0, true, ovu, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: over TCP, the overflow uid matches no identity",
           PMIX_PTL_SERVER_UNNAMED == j, "matched");
    j = pmix_ptl_base_judge_server(all, all, true, ovu, true, ovg, true, ovu, ovg,
                                   PMIX_PTL_USERNS_UNSTATED, false, NULL);
    report("judge: with the identity map, those numbers are ids like any other",
           PMIX_PTL_SERVER_OK == j, "not taken");

    /* a server running as root is taken only where the caller said to -
     * by requiring uid 0 - and never in place of the identity the server
     * that started us gave */
    if (0 != me) {
        j = pmix_ptl_base_judge_server(all, all, true, 0, true, 0, false, 0, 0,
                                       PMIX_PTL_USERNS_UNSTATED, false, NULL);
        report("judge: a server running as root, not required, is refused",
               PMIX_PTL_SERVER_WRONG_USER == j, "taken");
        j = pmix_ptl_base_judge_server(all, all, true, 0, false, 0, false, 0, 0,
                                       PMIX_PTL_USERNS_UNSTATED, false, NULL);
        report("judge: ...over TCP too", PMIX_PTL_SERVER_WRONG_USER == j, "taken");
    }
    j = pmix_ptl_base_judge_server(all, all, true, 0, true, 0, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, UIDS(0));
    report("judge: a server running as root is taken where uid 0 is required",
           PMIX_PTL_SERVER_OK == j, "refused");
    j = pmix_ptl_base_judge_server(all, all, true, 0, true, 0, true, 4242, 4343,
                                   PMIX_PTL_USERNS_UNSTATED, false, UIDS(0));
    report("judge: requiring root does not replace the identity a starting server gave",
           PMIX_PTL_SERVER_WRONG_USER == j, "taken");

    /* PMIX_SERVER_UID names the users whose server is taken, and those
     * alone: we do what the caller says, not what a list it did not give
     * would have allowed */
    j = pmix_ptl_base_judge_server(all, all, true, 4242, true, 4343, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, UIDS(4242));
    report("judge: a user PMIX_SERVER_UID names is taken, though not our own or one "
           "ptl_base_server_access names",
           PMIX_PTL_SERVER_OK == j, "refused");
    j = pmix_ptl_base_judge_server(all, all, true, 4242, true, 4343, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, UIDS(7, 4242, 9));
    report("judge: ...any one of the users it lists", PMIX_PTL_SERVER_OK == j, "refused");
    j = pmix_ptl_base_judge_server(all, all, true, me, true, getegid(), false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, false, UIDS(me + 1));
    report("judge: our own user is refused where PMIX_SERVER_UID does not name it",
           PMIX_PTL_SERVER_WRONG_USER == j, "taken");
    if (0 != me) {
        j = pmix_ptl_base_judge_server(all, all, true, 0, true, 0, false, 0, 0,
                                       PMIX_PTL_USERNS_UNSTATED, false, UIDS(me));
        report("judge: root is refused where PMIX_SERVER_UID lists users, none of them 0",
               PMIX_PTL_SERVER_WRONG_USER == j, "taken");
    }
    j = pmix_ptl_base_judge_server(some, some, true, 65534, true, 65534, false, 0, 0,
                                   PMIX_PTL_USERNS_UNSTATED, true, UIDS(65534));
    report("judge: an id from outside our user namespace is not named by being listed",
           PMIX_PTL_SERVER_OK_VOUCHED == j &&
           PMIX_PTL_SERVER_UNNAMED == pmix_ptl_base_judge_required(j, 65534, UIDS(65534)),
           "taken");

    /* PMIX_SERVER_UID on top of a judgement: only a listed user stands */
    report("required: a server taken stands when it is the uid required",
           PMIX_PTL_SERVER_OK == pmix_ptl_base_judge_required(PMIX_PTL_SERVER_OK, me, UIDS(me)),
           "refused");
    report("required: ...and is refused when it is another, root included",
           PMIX_PTL_SERVER_WRONG_USER == pmix_ptl_base_judge_required(PMIX_PTL_SERVER_OK, 0,
                                                                      UIDS(me + 1)),
           "taken");
    report("required: a server taken because its source vouches is refused as unnamed",
           PMIX_PTL_SERVER_UNNAMED == pmix_ptl_base_judge_required(PMIX_PTL_SERVER_OK_VOUCHED,
                                                                   me, UIDS(me)),
           "taken");
    report("required: a refusal stands, even of the uid required",
           PMIX_PTL_SERVER_WRONG_USER == pmix_ptl_base_judge_required(PMIX_PTL_SERVER_WRONG_USER,
                                                                      4242, UIDS(4242)) &&
           PMIX_PTL_SERVER_UNNAMED == pmix_ptl_base_judge_required(PMIX_PTL_SERVER_UNNAMED,
                                                                   4242, UIDS(4242)),
           "taken");
    report("required: a server stands when its uid is any one the list names",
           PMIX_PTL_SERVER_OK == pmix_ptl_base_judge_required(PMIX_PTL_SERVER_OK, me,
                                                              UIDS(me + 1, me, me + 2)),
           "refused");

    test_uid_lists(me);

    /* what a server makes of a peer the kernel reports as the overflow id:
     * from outside only where the map has no line for that id */
    if (ovu != (uint32_t) me) {
        report("outside: the overflow uid a map does not cover names no process of ours",
               pmix_util_id_from_outside(some, ovu, ovu), "taken as ours");
    }
    report("outside: ...nor the overflow gid", pmix_util_id_from_outside(shifted, ovg, ovg),
           "taken as ours");
    report("outside: an id a subordinate-id range maps, the overflow id included, is ours",
           !pmix_util_id_from_outside(subids, ovu, ovu), "taken as from outside");
    report("outside: with the identity map, the overflow id is ours",
           !pmix_util_id_from_outside(all, ovu, ovu), "taken as from outside");
    report("outside: where there is no map, the overflow id is ours",
           !pmix_util_id_from_outside(none, ovu, ovu), "taken as from outside");
    report("outside: an id other than the overflow id is never from outside",
           !pmix_util_id_from_outside(shifted, 4242, ovu), "taken as from outside");
    unlink(all);
    unlink(some);
    unlink(shifted);
    unlink(subids);
    rmdir(mapdir);
}

/* Which connects are told to take a server running as root, and what a
 * search and a system server's lookup then make of a file of root's */
static bool dir_listed(bool system_role, const char *dir)
{
    char **dirs;
    bool listed = false;
    size_t n;

    dirs = pmix_ptl_base_rndz_dirs(system_role);
    for (n = 0; NULL != dirs && NULL != dirs[n]; n++) {
        listed = listed || (0 == strcmp(dirs[n], dir));
    }
    PMIx_Argv_free(dirs);
    return listed;
}

static void test_root_request(void)
{
    pmix_connection_t *cn;
    char *rootdir;

    pmix_ptl_base.server_uids = (pmix_ptl_uid_list_t) PMIX_PTL_UID_LIST_STATIC_INIT;
    report("root: not taken by a plain connect", !pmix_ptl_base_root_requested(), "taken");
    pmix_ptl_base.server_uids = *UIDS(0);
    report("root: taken by a connect whose PMIX_SERVER_UID is 0", pmix_ptl_base_root_requested(),
           "not taken");
    pmix_ptl_base.server_uids = *UIDS(4242);
    report("root: not by a PMIX_SERVER_UID of another", !pmix_ptl_base_root_requested(), "taken");
    pmix_ptl_base.server_uids = (pmix_ptl_uid_list_t) PMIX_PTL_UID_LIST_STATIC_INIT;

    if (0 == geteuid()) {
        fprintf(stdout, "  SKIP: files and directories of root's - running as root\n");
        return;
    }
    cn = PMIX_NEW(pmix_connection_t);
    cn->owner_known = true;
    cn->owner = 0;
    report("root: a system server's file of root's is passed over",
           !pmix_ptl_base_system_owner_ok(cn), "taken");
    report("root: ...and so is one a plain search finds", !pmix_ptl_base_search_owner_ok(cn),
           "taken");
    pmix_ptl_base.server_uids = *UIDS(0);
    report("root: a connect whose PMIX_SERVER_UID is 0 takes a system server's file of root's",
           pmix_ptl_base_system_owner_ok(cn), "passed over");
    report("root: ...and one a search finds", pmix_ptl_base_search_owner_ok(cn), "passed over");
    pmix_ptl_base.server_uids = (pmix_ptl_uid_list_t) PMIX_PTL_UID_LIST_STATIC_INIT;
    cn->owner = geteuid();
    report("root: a system server's file of our own user's is taken",
           pmix_ptl_base_system_owner_ok(cn), "passed over");
    pmix_ptl_base.server_uids = *UIDS(0);
    report("root: ...but not where PMIX_SERVER_UID names only root",
           !pmix_ptl_base_system_owner_ok(cn) && !pmix_ptl_base_search_owner_ok(cn), "taken");
    cn->owner = 4242;
    pmix_ptl_base.server_uids = *UIDS(0, 4242);
    report("root: a file of another user PMIX_SERVER_UID names is taken",
           pmix_ptl_base_system_owner_ok(cn) && pmix_ptl_base_search_owner_ok(cn),
           "passed over");
    pmix_ptl_base.server_uids = (pmix_ptl_uid_list_t) PMIX_PTL_UID_LIST_STATIC_INIT;
    PMIX_RELEASE(cn);

    /* root's places are looked in only by a connect told to take root's */
    rootdir = pmix_ptl_base_user_dir(0);
    if (NULL == rootdir) {
        report("root: root's pmix-user directory", 0, "no name for it");
        return;
    }
    report("root: a plain search does not look in root's directory",
           !dir_listed(false, rootdir), "looked in");
    report("root: ...nor a lookup of a system server, there or in /run/pmix",
           !dir_listed(true, rootdir) && !dir_listed(true, "/run/pmix"), "looked in");
    pmix_ptl_base.server_uids = *UIDS(0);
    report("root: with PMIX_SERVER_UID 0, a search looks in root's directory",
           dir_listed(false, rootdir), "not looked in");
    report("root: ...and a system server's lookup there and in /run/pmix",
           dir_listed(true, rootdir) && dir_listed(true, "/run/pmix"), "not looked in");
    free(rootdir);
    rootdir = pmix_ptl_base_user_dir(4242);
    pmix_ptl_base.server_uids = *UIDS(4242);
    report("dirs: a search looks in the directory of a user PMIX_SERVER_UID names",
           NULL != rootdir && dir_listed(false, rootdir), "not looked in");
    pmix_ptl_base.server_uids = (pmix_ptl_uid_list_t) PMIX_PTL_UID_LIST_STATIC_INIT;
    free(rootdir);
}

int main(void)
{
    struct sockaddr_in addr;
    struct pollfd pfd;
    char detail[128];
    int ls, sd, as, i, refused = 0, broken = 0;
    pthread_t tid;
    uid_t uid;
    pmix_status_t rc;
    double start, took;

    fprintf(stdout, "=== ptl check_server unit test ===\n\n");

    if (PMIX_SUCCESS != PMIx_server_init(&mymodule, NULL, 0)) {
        fprintf(stdout, "  FAIL: server init\n");
        return 1;
    }
    ls = listen_lo(&addr);
    if (0 > ls) {
        fprintf(stdout, "  FAIL: no listener on 127.0.0.1\n");
        PMIx_server_finalize();
        return 1;
    }

    test_judge();
    test_root_request();
    test_no_table(&addr, ls);
    test_unlisted(&addr, ls);

    /* is there a table to ask? Without one there is nothing more to check */
    sd = connect_now(&addr);
    as = accept(ls, NULL, NULL);
    rc = (0 > sd) ? PMIX_ERROR : pmix_util_getid_tcp(sd, &uid);
    if (0 <= sd) {
        close(sd);
    }
    if (0 <= as) {
        close(as);
    }
    if (PMIX_ERR_NOT_SUPPORTED == rc) {
        fprintf(stdout, "this platform has no table of TCP connections - skipping\n");
        close(ls);
        PMIx_server_finalize();
        return 77;
    }

    if (0 != pthread_create(&tid, NULL, acceptor, &ls)) {
        report("a server of our own is ours the moment we are connected", 0,
               "no thread to accept on");
        close(ls);
        PMIx_server_finalize();
        return 1;
    }
    for (i = 0; i < NCONNECTS; i++) {
        sd = connect_now(&addr);
        if (0 > sd) {
            ++broken;
            continue;
        }
        if (PMIX_SUCCESS != check_sd(sd)) {
            ++refused;
        }
    }
    accepting = false;
    pthread_join(tid, NULL);
    snprintf(detail, sizeof(detail), "%d of %d refused, %d did not connect", refused,
             NCONNECTS, broken);
    report("a server of our own is ours the moment we are connected", 0 == refused && 0 == broken,
           detail);

    /* PMIX_SERVER_UID: a server of our own uid is taken when that is the
     * uid required, and refused when another is */
    sd = connect_now(&addr);
    as = accept(ls, NULL, NULL);
    rc = (0 > sd) ? PMIX_ERROR : check_sd_as(sd, false, UIDS(geteuid()));
    report("required: a server of the uid PMIX_SERVER_UID names is taken", PMIX_SUCCESS == rc,
           PMIx_Error_string(rc));
    report("a server is recorded as the user the kernel names, with no group over TCP",
           geteuid() == noted_uid && (gid_t) -1 == noted_gid, "recorded as another");
    if (0 <= as) {
        close(as);
    }
    sd = connect_now(&addr);
    as = accept(ls, NULL, NULL);
    rc = (0 > sd) ? PMIX_ERROR : check_sd_as(sd, true, UIDS(geteuid() + 1));
    report("required: a server of any other uid is refused, vouched or not",
           PMIX_ERR_INVALID_CRED == rc, PMIx_Error_string(rc));
    if (0 <= as) {
        close(as);
    }
    sd = connect_now(&addr);
    as = accept(ls, NULL, NULL);
    rc = (0 > sd) ? PMIX_ERROR : check_sd_as(sd, false, UIDS(geteuid() + 1, geteuid()));
    report("required: a server of one of the uids a list names is taken", PMIX_SUCCESS == rc,
           PMIx_Error_string(rc));
    if (0 <= as) {
        close(as);
    }

    /* the server closes its end: ours is still connected, the server's is
     * no longer an established connection - and the close is there to be
     * read, so the check does not wait for the table to list it */
    sd = connect_now(&addr);
    as = accept(ls, NULL, NULL);
    if (0 > sd || 0 > as) {
        report("a server whose end has closed is refused, soon", 0, "could not connect");
    } else {
        close(as);
        pfd.fd = sd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        (void) poll(&pfd, 1, 5000); /* the server's FIN */
        start = now();
        rc = check_sd(sd);
        took = now() - start;
        snprintf(detail, sizeof(detail), "%s after %.2fs", PMIx_Error_string(rc), took);
        report("a server whose end has closed is refused, soon",
               PMIX_ERR_UNREACH == rc && 10.0 > took, detail);
    }

    close(ls);
    PMIx_server_finalize();
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
