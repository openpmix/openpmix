/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for the descriptors that travel with a message - see
 * "Descriptors travel with a message" in src/mca/ptl/base/AGENTS.md.
 *
 * A buffer carries open descriptors (pmix_buffer_t's fds), and the ptl
 * sends them with the message over the local socket and hands them to
 * the buffer it delivers. The cases stand two fake peers up on the two
 * ends of a socket pair - one that sends, with the real send handler, and
 * one that receives, with the real recv handler and a posted recv - and
 * check that:
 *
 *  - descriptors arrive with their message, in the order they were added,
 *    each still the file it was when it was sent;
 *  - a message with no payload brings its descriptors too;
 *  - more than one sendmsg carries (253, Linux's limit) all arrive, in
 *    order across the batches;
 *  - one the callback takes is its own, and every other is closed - the
 *    sender's copies once the message has gone, the receiver's with the
 *    buffer it was delivered in;
 *  - one sent by reference to a pmix_fd_holder_t arrives even once the
 *    holder's maker has let go of it, and messages queued to a peer that
 *    is not reading share the holder's descriptor rather than each
 *    holding a copy;
 *  - on Linux, more descriptors than the open-file limit, sent to a peer
 *    that is slow to read, wait and then all arrive: the kernel refuses
 *    a send while too many are unread, and the connection is kept;
 *  - a process keeps descriptors only from its own server: from any other
 *    peer - a server's client, say - they are not delivered. On Linux
 *    they are never taken in at all: a record lock this process holds on
 *    a file shows it, since closing any descriptor for the file would
 *    drop the lock. macOS installs them even into a read with no room,
 *    so there they are taken and closed, which drops it;
 *  - any that come with the bytes of a connection request are closed;
 *  - a message read from a process this one serves is dropped if the
 *    connection was torn down before it was looked at, and one from this
 *    process's own server is not.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_tool.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/threads/pmix_threads.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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

#define NFILES  3
#define MANY    300

/* the files whose descriptors are sent, and what identifies each */
static int files[NFILES];
static struct stat fstats[NFILES];

/* what a delivery brought: how many descriptors, which file each was,
 * and the one the callback took */
typedef struct {
    pmix_ptl_posted_recv_t *rcv;
    volatile int calls;
    size_t nbytes;
    size_t nfds;
    int which[MANY];
    int taken;
} probe_t;

static int which_file(int fd)
{
    struct stat st;
    int i;

    if (0 > fd || 0 != fstat(fd, &st)) {
        return -1;
    }
    for (i = 0; i < NFILES; i++) {
        if (st.st_dev == fstats[i].st_dev && st.st_ino == fstats[i].st_ino) {
            return i;
        }
    }
    return -1;
}

static void probe_cb(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr, pmix_buffer_t *buf,
                     void *cbdata)
{
    probe_t *p = (probe_t *) cbdata;
    size_t n;
    PMIX_HIDE_UNUSED_PARAMS(peer, hdr);

    p->nbytes = buf->bytes_used;
    p->nfds = buf->nfds;
    for (n = 0; n < buf->nfds && n < MANY; n++) {
        p->which[n] = which_file(buf->fds[n]);
    }
    /* keep the second, if there is one: it is ours from here */
    p->taken = pmix_bfrops_base_buffer_take_fd(buf, 1);
    ++p->calls;
}

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    void (*fn)(void *arg);
    void *arg;
} shift_t;
static PMIX_CLASS_INSTANCE(shift_t, pmix_object_t, NULL, NULL);

static void shift_hdlr(int sd, short args, void *cbdata)
{
    shift_t *s = (shift_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    s->fn(s->arg);
    PMIX_WAKEUP_THREAD(&s->lock);
}

/* run fn on the progress thread, which owns the peers and the recv list */
static void on_progress_thread(void (*fn)(void *arg), void *arg)
{
    shift_t *s = PMIX_NEW(shift_t);
    PMIX_CONSTRUCT_LOCK(&s->lock);
    s->fn = fn;
    s->arg = arg;
    PMIX_THREADSHIFT(s, shift_hdlr);
    PMIX_WAIT_THREAD(&s->lock);
    PMIX_DESTRUCT_LOCK(&s->lock);
    PMIX_RELEASE(s);
}

static void pause_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* wait up to two seconds for a delivery */
static int wait_call(probe_t *p)
{
    int i;
    for (i = 0; i < 200 && 0 == p->calls; i++) {
        pause_ms(10);
    }
    return p->calls;
}

/* how many descriptors this process has open */
static int nopen(void)
{
    int fd, n = 0, max = (int) sysconf(_SC_OPEN_MAX);

    if (0 >= max || 65536 < max) {
        max = 65536;
    }
    for (fd = 0; fd < max; fd++) {
        if (-1 != fcntl(fd, F_GETFD)) {
            ++n;
        }
    }
    return n;
}

/* the sending and receiving ends of one socket pair */
typedef struct {
    pmix_peer_t *snd;
    pmix_peer_t *rcv;
} pair_t;

static pmix_peer_t *fake_peer(const char *name, int sd)
{
    pmix_peer_t *peer = PMIX_NEW(pmix_peer_t);

    peer->nptr = PMIX_NEW(pmix_namespace_t);
    peer->nptr->nspace = strdup(name);
    peer->nptr->compat.type = pmix_globals.mypeer->nptr->compat.type;
    peer->nptr->compat.bfrops = pmix_globals.mypeer->nptr->compat.bfrops;
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->pname.nspace = strdup(name);
    peer->info->pname.rank = 0;
    peer->sd = sd;
    pmix_ptl_base_set_nonblocking(peer->sd);
    return peer;
}

static void make_pair(void *arg)
{
    pair_t *p = (pair_t *) arg;
    int sv[2];

    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        perror("socketpair");
        exit(1);
    }
    p->snd = fake_peer("fds.sender", sv[0]);
    pmix_event_assign(&p->snd->send_event, pmix_globals.evbase, p->snd->sd,
                      EV_WRITE | EV_PERSIST, pmix_ptl_base_send_handler, p->snd);
    p->rcv = fake_peer("fds.receiver", sv[1]);
    pmix_event_assign(&p->rcv->recv_event, pmix_globals.evbase, p->rcv->sd,
                      EV_READ | EV_PERSIST, pmix_ptl_base_recv_handler, p->rcv);
    pmix_event_add(&p->rcv->recv_event, 0);
    p->rcv->recv_ev_active = true;
}

static void drop_pair(void *arg)
{
    pair_t *p = (pair_t *) arg;

    if (p->snd->send_ev_active) {
        pmix_event_del(&p->snd->send_event);
        p->snd->send_ev_active = false;
    }
    if (p->rcv->recv_ev_active) {
        pmix_event_del(&p->rcv->recv_event);
        p->rcv->recv_ev_active = false;
    }
    CLOSE_THE_SOCKET(p->snd->sd);
    CLOSE_THE_SOCKET(p->rcv->sd);
    PMIX_RELEASE(p->snd);
    PMIX_RELEASE(p->rcv);
}

/* which peer this process takes for its server */
static pmix_peer_t *myserver = NULL;
static void set_server(void *arg)
{
    pmix_client_globals.myserver = (pmix_peer_t *) arg;
}

typedef struct {
    probe_t *probe;
    pmix_peer_t *peer;
    pmix_ptl_tag_t tag;
} post_t;

static void post_recv(void *arg)
{
    post_t *p = (post_t *) arg;
    pmix_ptl_posted_recv_t *rcv = PMIX_NEW(pmix_ptl_posted_recv_t);

    rcv->peer = p->peer;
    rcv->tag = p->tag;
    rcv->cbfunc = probe_cb;
    rcv->cbdata = p->probe;
    p->probe->rcv = rcv;
    pmix_list_prepend(&pmix_ptl_base.posted_recvs, &rcv->super);
}

typedef struct {
    pmix_peer_t *peer;
    pmix_buffer_t *buf;
    pmix_ptl_tag_t tag;
    pmix_status_t rc;
} oneway_t;

static void do_oneway(void *arg)
{
    oneway_t *o = (oneway_t *) arg;
    PMIX_PTL_SEND_ONEWAY(o->rc, o->peer, o->buf, o->tag);
}

/* Send a message from p->snd to p->rcv carrying nfds descriptors - the
 * i'th of files[i % NFILES] - and a payload unless empty. Answers what
 * was delivered in *probe, and the send's status */
static pmix_status_t send_fds(pair_t *p, probe_t *probe, size_t nfds, bool empty,
                              pmix_ptl_tag_t tag)
{
    post_t post = {probe, p->rcv, tag};
    oneway_t o;
    size_t n;
    pmix_status_t rc;

    memset(probe, 0, sizeof(*probe));
    probe->taken = -1;
    on_progress_thread(post_recv, &post);

    o.peer = p->snd;
    o.tag = tag;
    o.buf = PMIX_NEW(pmix_buffer_t);
    if (!empty) {
        o.buf->base_ptr = strdup("hello");
        o.buf->bytes_allocated = 6;
        o.buf->bytes_used = 6;
    }
    for (n = 0; n < nfds; n++) {
        rc = pmix_bfrops_base_buffer_add_fd(o.buf, files[n % NFILES], NULL);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(o.buf);
            return rc;
        }
    }
    on_progress_thread(do_oneway, &o);
    if (PMIX_SUCCESS == o.rc) {
        wait_call(probe);
    }
    /* long enough for the send to finish and release its copies */
    pause_ms(100);
    return o.rc;
}

/* Send one message from p->snd to p->rcv carrying holder's descriptor by
 * reference, with a payload of len bytes. Does not wait for delivery */
/* send a message of len bytes carrying nrefs references to holder */
static pmix_status_t send_refs(pair_t *p, pmix_fd_holder_t *holder, int nrefs, size_t len,
                               pmix_ptl_tag_t tag)
{
    oneway_t o;
    pmix_status_t rc;
    int n;

    o.peer = p->snd;
    o.tag = tag;
    o.buf = PMIX_NEW(pmix_buffer_t);
    o.buf->base_ptr = calloc(1, len);
    o.buf->bytes_allocated = len;
    o.buf->bytes_used = len;
    for (n = 0; n < nrefs; n++) {
        rc = pmix_bfrops_base_buffer_add_fd_ref(o.buf, holder, NULL);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(o.buf);
            return rc;
        }
    }
    on_progress_thread(do_oneway, &o);
    return o.rc;
}

static pmix_status_t send_ref(pair_t *p, pmix_fd_holder_t *holder, size_t len,
                              pmix_ptl_tag_t tag)
{
    return send_refs(p, holder, 1, len, tag);
}

static void stop_reading(void *arg)
{
    pmix_peer_t *peer = (pmix_peer_t *) arg;

    if (peer->recv_ev_active) {
        pmix_event_del(&peer->recv_event);
        peer->recv_ev_active = false;
    }
}

/* take back a recv posted on a fixed tag, which stays posted */
static void unpost(void *arg)
{
    probe_t *probe = (probe_t *) arg;

    pmix_list_remove_item(&pmix_ptl_base.posted_recvs, &probe->rcv->super);
    PMIX_RELEASE(probe->rcv);
    probe->rcv = NULL;
}

#if defined(__linux__) && defined(ETOOMANYREFS)
static void start_reading(void *arg)
{
    pmix_peer_t *peer = (pmix_peer_t *) arg;

    if (!peer->recv_ev_active) {
        pmix_event_add(&peer->recv_event, 0);
        peer->recv_ev_active = true;
    }
}

/* a tag below the dynamic range, whose recv takes every message on it */
#define FDS_FIXED_TAG 50
#endif

/* each of the first nfds delivered is the file it was sent as */
static bool in_order(probe_t *probe, size_t nfds, char *detail, size_t len)
{
    size_t n;

    for (n = 0; n < nfds; n++) {
        if (probe->which[n] != (int) (n % NFILES)) {
            snprintf(detail, len, "descriptor %lu is file %d, not %d", (unsigned long) n,
                     probe->which[n], (int) (n % NFILES));
            return false;
        }
    }
    return true;
}

/* Whether this process still holds the write lock on fd's file, as a
 * process of its own sees it */
static bool lock_held(int fd)
{
    pid_t me = getpid(), pid;
    int status;

    pid = fork();
    if (0 == pid) {
        struct flock fl;

        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        if (0 != fcntl(fd, F_GETLK, &fl)) {
            _exit(2);
        }
        _exit((F_WRLCK == fl.l_type && me == fl.l_pid) ? 0 : 1);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        return false;
    }
    return WIFEXITED(status) && 0 == WEXITSTATUS(status);
}

/* A process of its own sends one message, carrying a descriptor for path,
 * on sd: the bytes framed as the ptl frames them */
static pid_t send_raw(int sd, const char *path, pmix_ptl_tag_t tag)
{
    pid_t pid = fork();

    if (0 == pid) {
        pmix_ptl_hdr_t hdr;
        char data[sizeof(hdr) + 6];
        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int))];
        } ctl;
        struct msghdr mh;
        struct iovec iov;
        struct cmsghdr *cm;
        int fd = open(path, O_RDONLY);

        if (0 > fd) {
            _exit(2);
        }
        memset(&hdr, 0, sizeof(hdr));
        hdr.tag = htonl(tag);
        hdr.nbytes = htonl(6);
        memcpy(data, &hdr, sizeof(hdr));
        memcpy(data + sizeof(hdr), "hello", 6);
        iov.iov_base = data;
        iov.iov_len = sizeof(data);
        memset(&mh, 0, sizeof(mh));
        memset(&ctl, 0, sizeof(ctl));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctl.buf;
        mh.msg_controllen = sizeof(ctl.buf);
        cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fd, sizeof(int));
        _exit((ssize_t) sizeof(data) == sendmsg(sd, &mh, 0) ? 0 : 1);
    }
    return pid;
}

/* what a connection request's reader does with descriptors: the bytes
 * arrive, and nothing is left open */
static void test_no_fds(int base)
{
    static const size_t counts[] = {1, 253, 254};
    struct msghdr mh;
    struct iovec iov;
    struct cmsghdr *cm;
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(254 * sizeof(int))];
    } ctl;
    char byte = 'x', got, name[120], detail[80];
    size_t n, i;
    ssize_t rc;
    int sv[2], now;

    for (n = 0; n < sizeof(counts) / sizeof(counts[0]); n++) {
        if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
            perror("socketpair");
            exit(1);
        }
        iov.iov_base = &byte;
        iov.iov_len = 1;
        memset(&mh, 0, sizeof(mh));
        memset(&ctl, 0, sizeof(ctl));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctl.buf;
        mh.msg_controllen = CMSG_SPACE(counts[n] * sizeof(int));
        cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(counts[n] * sizeof(int));
        for (i = 0; i < counts[n]; i++) {
            memcpy(CMSG_DATA(cm) + i * sizeof(int), &files[0], sizeof(int));
        }
        rc = sendmsg(sv[0], &mh, 0);
        if (0 > rc) {
            /* more than this system takes in one message */
            fprintf(stdout, "  SKIP: %lu descriptors with a request (%s)\n",
                    (unsigned long) counts[n], strerror(errno));
            close(sv[0]);
            close(sv[1]);
            continue;
        }
        got = '\0';
        rc = pmix_ptl_base_recv_no_fds(sv[1], &got, 1);
        close(sv[0]);
        close(sv[1]);
        now = nopen();
        snprintf(name, sizeof(name), "%lu descriptors with a request's bytes are closed",
                 (unsigned long) counts[n]);
        snprintf(detail, sizeof(detail), "read %ld, %d open, %d before", (long) rc, now, base);
        report(name, 1 == rc && 'x' == got && base == now, detail);
    }
}

static void mark_closed(void *arg)
{
    ((pmix_peer_t *) arg)->closed = true;
}

int main(int argc, char **argv)
{
    pmix_proc_t myproc;
    pmix_info_t info;
    pmix_status_t rc;
    pair_t pair;
    probe_t probe;
    struct rlimit rl;
    const char *tmpdir = getenv("TMPDIR");
    char detail[160];
    int base, now, i;
    bool ok;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    PMIX_INFO_LOAD(&info, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &info, 1);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    fprintf(stdout, "\n=== ptl descriptors ===\n\n");

    if (NULL == tmpdir || '\0' == tmpdir[0]) {
        tmpdir = "/tmp";
    }
    for (i = 0; i < NFILES; i++) {
        char tmpl[1024];

        snprintf(tmpl, sizeof(tmpl), "%s/pmix-ptl-fds-XXXXXX", tmpdir);
        files[i] = mkstemp(tmpl);
        if (0 > files[i] || 0 != fstat(files[i], &fstats[i])) {
            perror("mkstemp");
            return 1;
        }
        unlink(tmpl);
    }

    on_progress_thread(make_pair, &pair);
    myserver = pmix_client_globals.myserver;
    on_progress_thread(set_server, pair.rcv);
    pair.rcv->upstream = false;
    base = nopen();

    /* ---- from this process's server ---- */
    rc = send_fds(&pair, &probe, NFILES, false, PMIX_PTL_TAG_DYNAMIC + 1);
    snprintf(detail, sizeof(detail), "rc %s, %d calls, %lu bytes, %lu descriptors",
             PMIx_Error_string(rc), probe.calls, (unsigned long) probe.nbytes,
             (unsigned long) probe.nfds);
    ok = PMIX_SUCCESS == rc && 1 == probe.calls && 6 == probe.nbytes && NFILES == probe.nfds;
    if (ok) {
        ok = in_order(&probe, NFILES, detail, sizeof(detail));
    }
    report("descriptors arrive with their message, in order, each the file it was", ok,
           detail);
    now = nopen();
    snprintf(detail, sizeof(detail), "%d open, %d before", now, base);
    report("the one the callback took is still open, and only that one", base + 1 == now &&
           1 == which_file(probe.taken), detail);
    if (0 <= probe.taken) {
        close(probe.taken);
    }

    rc = send_fds(&pair, &probe, 2, true, PMIX_PTL_TAG_DYNAMIC + 2);
    snprintf(detail, sizeof(detail), "rc %s, %d calls, %lu bytes, %lu descriptors",
             PMIx_Error_string(rc), probe.calls, (unsigned long) probe.nbytes,
             (unsigned long) probe.nfds);
    ok = PMIX_SUCCESS == rc && 1 == probe.calls && 0 == probe.nbytes && 2 == probe.nfds;
    if (ok) {
        ok = in_order(&probe, 2, detail, sizeof(detail));
    }
    report("a message with no payload brings its descriptors", ok, detail);
    if (0 <= probe.taken) {
        close(probe.taken);
    }

    /* the sender's copies, the receiver's, and the originals, at once */
    getrlimit(RLIMIT_NOFILE, &rl);
    if (rl.rlim_cur < 4 * MANY && rl.rlim_max >= 4 * MANY) {
        rl.rlim_cur = 4 * MANY;
        setrlimit(RLIMIT_NOFILE, &rl);
        getrlimit(RLIMIT_NOFILE, &rl);
    }
    if (rl.rlim_cur < 4 * MANY) {
        fprintf(stdout, "  SKIP: %d descriptors in one message (open-file limit %lu)\n", MANY,
                (unsigned long) rl.rlim_cur);
    } else {
        rc = send_fds(&pair, &probe, MANY, false, PMIX_PTL_TAG_DYNAMIC + 3);
        snprintf(detail, sizeof(detail), "rc %s, %d calls, %lu bytes, %lu descriptors",
                 PMIx_Error_string(rc), probe.calls, (unsigned long) probe.nbytes,
                 (unsigned long) probe.nfds);
        ok = PMIX_SUCCESS == rc && 1 == probe.calls && 6 == probe.nbytes &&
             MANY == probe.nfds;
        if (ok) {
            ok = in_order(&probe, MANY, detail, sizeof(detail));
        }
        report("more descriptors than one sendmsg carries all arrive, in order", ok, detail);
        if (0 <= probe.taken) {
            close(probe.taken);
        }
    }
    now = nopen();
    snprintf(detail, sizeof(detail), "%d open, %d before", now, base);
    report("every descriptor sent is closed once its message is done with", base == now,
           detail);

    /* ---- a copy that would be sent refuses an empty slot ---- */
    {
        pmix_buffer_t *src = PMIX_NEW(pmix_buffer_t), *dst = PMIX_NEW(pmix_buffer_t);
        int fd;

        (void) pmix_bfrops_base_buffer_add_fd(src, files[0], NULL);
        (void) pmix_bfrops_base_buffer_add_fd(src, files[1], NULL);
        fd = pmix_bfrops_base_buffer_take_fd(src, 0);
        report("a buffer with an empty slot is not copied for sending",
               PMIX_ERR_BAD_PARAM == pmix_bfrops_base_buffer_copy_fds(dst, src), "copied");
        if (0 <= fd) {
            close(fd);
        }
        PMIX_RELEASE(src);
        PMIX_RELEASE(dst);
    }

    /* ---- descriptors shared by reference ---- */
    {
        pmix_fd_holder_t *holder = PMIX_NEW(pmix_fd_holder_t);
        post_t post = {&probe, pair.rcv, PMIX_PTL_TAG_DYNAMIC + 5};

        /* the message's reference is the last one: it still arrives */
        holder->fd = dup(files[0]);
        memset(&probe, 0, sizeof(probe));
        probe.taken = -1;
        on_progress_thread(post_recv, &post);
        rc = send_ref(&pair, holder, 6, PMIX_PTL_TAG_DYNAMIC + 5);
        PMIX_RELEASE(holder);
        if (PMIX_SUCCESS == rc) {
            wait_call(&probe);
        }
        pause_ms(100);
        snprintf(detail, sizeof(detail), "rc %s, %d calls, %lu descriptors, file %d",
                 PMIx_Error_string(rc), probe.calls, (unsigned long) probe.nfds,
                 (0 < probe.nfds) ? probe.which[0] : -1);
        report("a descriptor sent by reference arrives after its holder lets go of it",
               PMIX_SUCCESS == rc && 1 == probe.calls && 1 == probe.nfds && 0 == probe.which[0],
               detail);
        now = nopen();
        snprintf(detail, sizeof(detail), "%d open, %d before", now, base);
        report("...and closes once the message is done with it", base == now, detail);
    }
    {
        /* A peer that is not reading: what cannot be written waits in the
         * send queue, and every message there shares the holder's one
         * descriptor rather than holding one of its own. As many as the
         * queue keeps for one peer (PMIX_PTL_MAX_QUEUED_FD_MSGS) */
        pmix_fd_holder_t *holder = PMIX_NEW(pmix_fd_holder_t);
        pair_t stuck;
        int queued_base, nok = 0;

        on_progress_thread(make_pair, &stuck);
        on_progress_thread(stop_reading, stuck.rcv);
        holder->fd = dup(files[0]);
        queued_base = nopen();
        for (i = 0; i < PMIX_PTL_MAX_QUEUED_FD_MSGS; i++) {
            if (PMIX_SUCCESS == send_ref(&stuck, holder, 256 * 1024, PMIX_PTL_TAG_DYNAMIC + 6)) {
                ++nok;
            }
        }
        pause_ms(100);
        now = nopen();
        snprintf(detail, sizeof(detail), "%d sent, %d open, %d before", nok, now, queued_base);
        report("messages queued to a peer that is not reading hold no descriptors of their own",
               PMIX_PTL_MAX_QUEUED_FD_MSGS == nok && queued_base == now, detail);
        PMIX_RELEASE(holder);
        on_progress_thread(drop_pair, &stuck);
        pause_ms(100);
        now = nopen();
        snprintf(detail, sizeof(detail), "%d open, %d before", now, base);
        report("...and the descriptor closes once they are dropped", base == now, detail);
    }

#if defined(__linux__) && defined(ETOOMANYREFS)
    {
        /* Linux counts a descriptor sent and not yet read against the
         * sender's open-file limit, and refuses a send past it. Messages
         * to a peer that is slow to read wait for it, and go once it does:
         * the peer is not dropped. They are as many as the queue keeps for
         * one peer (PMIX_PTL_MAX_QUEUED_FD_MSGS), carrying between them
         * more descriptors than the limit */
        pmix_fd_holder_t *holder = PMIX_NEW(pmix_fd_holder_t);
        struct rlimit saved, low;
        pair_t slow;
        post_t post;
        int fd, top = 0, nmsg = PMIX_PTL_MAX_QUEUED_FD_MSGS, nfds, per, nok = 0;

        on_progress_thread(make_pair, &slow);
        on_progress_thread(stop_reading, slow.rcv);
        memset(&probe, 0, sizeof(probe));
        probe.taken = -1;
        post.probe = &probe;
        post.peer = slow.rcv;
        post.tag = FDS_FIXED_TAG;
        on_progress_thread(post_recv, &post);
        holder->fd = dup(files[0]);
        for (fd = 0; fd < 65536; fd++) {
            if (-1 != fcntl(fd, F_GETFD)) {
                top = fd;
            }
        }
        getrlimit(RLIMIT_NOFILE, &saved);
        low = saved;
        low.rlim_cur = (rlim_t) top + 32;
        per = ((int) low.rlim_cur + 40 + nmsg - 1) / nmsg;
        nfds = per * nmsg;
        if (0 != setrlimit(RLIMIT_NOFILE, &low)) {
            fprintf(stdout, "  SKIP: cannot lower the open-file limit\n");
        } else {
            for (i = 0; i < nmsg; i++) {
                if (PMIX_SUCCESS == send_refs(&slow, holder, per, 16, FDS_FIXED_TAG)) {
                    ++nok;
                }
            }
            pause_ms(200);
            on_progress_thread(start_reading, slow.rcv);
            for (i = 0; i < 500 && probe.calls < nmsg; i++) {
                pause_ms(10);
            }
            setrlimit(RLIMIT_NOFILE, &saved);
            /* the receiver is not this process's server, so it does not
             * keep what it is sent: the limit counted is the sender's */
            snprintf(detail, sizeof(detail),
                     "%d of %d delivered, carrying %d descriptors, %d queued, socket %s",
                     probe.calls, nmsg, nfds, nok, (0 <= slow.snd->sd) ? "open" : "closed");
            report("more descriptors than the open-file limit, sent to a slow reader, all arrive",
                   nmsg == nok && nmsg == probe.calls && 0 <= slow.snd->sd, detail);
        }
        on_progress_thread(unpost, &probe);
        PMIX_RELEASE(holder);
        on_progress_thread(drop_pair, &slow);
        pause_ms(100);
    }
#endif

    /* ---- from a peer that is not this process's server ---- */
    on_progress_thread(set_server, myserver);
    rc = send_fds(&pair, &probe, NFILES, false, PMIX_PTL_TAG_DYNAMIC + 4);
    snprintf(detail, sizeof(detail), "rc %s, %d calls, %lu bytes, %lu descriptors",
             PMIx_Error_string(rc), probe.calls, (unsigned long) probe.nbytes,
             (unsigned long) probe.nfds);
    report("descriptors from a peer that is not this process's server are not delivered",
           PMIX_SUCCESS == rc && 1 == probe.calls && 6 == probe.nbytes && 0 == probe.nfds,
           detail);
    now = nopen();
    snprintf(detail, sizeof(detail), "%d open, %d before", now, base);
    report("...and are closed", base == now, detail);

    /* ---- ...and never taken in: closing one would drop our lock ---- */
    {
        char lpath[1024];
        struct flock fl;
        int lfd, status = -1;
        pid_t child;
        pair_t raw;

        snprintf(lpath, sizeof(lpath), "%s/pmix-ptl-fds-lock-XXXXXX", tmpdir);
        lfd = mkstemp(lpath);
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        if (0 > lfd || 0 != fcntl(lfd, F_SETLK, &fl) || !lock_held(lfd)) {
            report("a record lock to watch is taken", false, strerror(errno));
        } else {
            on_progress_thread(make_pair, &raw);
            {
                post_t post = {&probe, raw.rcv, PMIX_PTL_TAG_DYNAMIC + 5};

                memset(&probe, 0, sizeof(probe));
                probe.taken = -1;
                on_progress_thread(post_recv, &post);
            }
            child = send_raw(raw.snd->sd, lpath, PMIX_PTL_TAG_DYNAMIC + 5);
            wait_call(&probe);
            if (0 < child) {
                (void) waitpid(child, &status, 0);
            }
            snprintf(detail, sizeof(detail), "sender exit %d, %d calls, %lu descriptors",
                     WIFEXITED(status) ? WEXITSTATUS(status) : -1, probe.calls,
                     (unsigned long) probe.nfds);
            report("a message from another process with a descriptor is delivered without it",
                   0 == status && 1 == probe.calls && 0 == probe.nfds, detail);
#if defined(__linux__)
            report("...and this process's lock on that file is still held", lock_held(lfd),
                   "the descriptor was taken in and closed");
#endif
            on_progress_thread(drop_pair, &raw);
        }
        if (0 <= lfd) {
            close(lfd);
            unlink(lpath);
        }
    }

    test_no_fds(nopen());

    /* ---- a message whose connection was torn down since it was read ---- */
    on_progress_thread(mark_closed, pair.rcv);
    rc = send_fds(&pair, &probe, 0, false, PMIX_PTL_TAG_DYNAMIC + 7);
    snprintf(detail, sizeof(detail), "rc %s, %d calls", PMIx_Error_string(rc), probe.calls);
    report("a message from a departed process is dropped", PMIX_SUCCESS == rc && 0 == probe.calls,
           detail);
    on_progress_thread(unpost, &probe);
    on_progress_thread(set_server, pair.rcv);
    rc = send_fds(&pair, &probe, 0, false, PMIX_PTL_TAG_DYNAMIC + 8);
    snprintf(detail, sizeof(detail), "rc %s, %d calls", PMIx_Error_string(rc), probe.calls);
    report("...and one from this process's server is not", PMIX_SUCCESS == rc && 1 == probe.calls,
           detail);
    on_progress_thread(set_server, myserver);

    on_progress_thread(drop_pair, &pair);
    for (i = 0; i < NFILES; i++) {
        close(files[i]);
    }

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    PMIx_tool_finalize();
    return (0 == nfail) ? 0 : 1;
}
