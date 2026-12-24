/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * IOF output delivery: what happens at the end of a stream.
 *
 * A source that closes its output is announced by a zero-byte delivery.
 * Two things used to go wrong when one arrived, and both of them are
 * silent - the output simply never appears:
 *
 *  - The shared stdout/stderr sinks (fd 1 and fd 2) are fed by every
 *    source a server outputs for, but the write handler treated a
 *    zero-byte marker as "this channel is finished": it returned with
 *    the sink still flagged "pending" and its write event un-armed.
 *    Since output is only ever queued-and-armed when "pending" is clear,
 *    every later chunk from every other source then sat in the queue
 *    unwritten until finalize.
 *
 *  - Output that does not end in a newline is held back as a "residual"
 *    until the rest of the line shows up. The end of the stream is the
 *    last chance to write it, and the zero-byte path did not look: a
 *    server flushed it at finalize (late, and out of order) and a client
 *    or tool never flushed it at all.
 *
 * Deregistering an IOF pull also removes the copies of it that jobs
 * spawned under it inherited, and the host is told to stop for their
 * jobs as well as the request's own.
 * A file that one sink writes for stdout and stderr together, with
 * PMIX_IOF_MERGE_STDERR_STDOUT, is closed only once both channels have
 * ended, and output for a sink that has been closed is not queued.
 * A partial line is held only up to iof_max_partial_line bytes: a source
 * that never writes a newline must not be held without end, so a longer
 * one is written out as it stands.
 *
 * This drives the real path by standing a pipe up in place of stdout and
 * another in place of stderr, then handing the library output through
 * PMIx_server_IOF_deliver.
 */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"

#include "src/common/pmix_iof.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/server/pmix_server_ops.h"

#define WAIT_USEC    20000
#define WAIT_TRIES   250
#define SETTLE_TRIES 25
#define BUFSIZE      4096

static FILE *out = NULL; /* the real stdout, saved before we take it */
static int rfd = -1;     /* read end of the pipe standing in for stdout */
static int efd = -1;     /* read end of the pipe standing in for stderr */
static int failures = 0;

static void report(const char *what, bool pass)
{
    fprintf(out, "%-62s : %s\n", what, pass ? "PASS" : "FAIL");
    fflush(out);
    if (!pass) {
        ++failures;
    }
}

/* Collect what shows up on a captured stream, stopping once we have
 * "want" bytes or run out of patience. Returns the byte count; the
 * result is NUL-terminated so it can be compared as a string. */
static size_t collect(int fd, char *buf, size_t want)
{
    size_t got = 0;
    int i;
    ssize_t n;

    for (i = 0; i < WAIT_TRIES && got < want; i++) {
        n = read(fd, &buf[got], BUFSIZE - 1 - got);
        if (0 < n) {
            got += (size_t) n;
            continue;
        }
        usleep(WAIT_USEC);
    }
    buf[got] = '\0';
    return got;
}

/* Give the progress thread a good run at whatever we handed it, for the
 * cases where the assertion is that nothing comes out yet. */
static size_t settle(int fd, char *buf)
{
    size_t got = 0;
    int i;
    ssize_t n;

    for (i = 0; i < SETTLE_TRIES; i++) {
        usleep(WAIT_USEC);
        n = read(fd, &buf[got], BUFSIZE - 1 - got);
        if (0 < n) {
            got += (size_t) n;
        }
    }
    buf[got] = '\0';
    return got;
}

static bool deliver(const pmix_proc_t *src, pmix_iof_channel_t channel,
                    const char *data, size_t len)
{
    pmix_byte_object_t bo;
    pmix_status_t rc;

    bo.bytes = (char *) data;
    bo.size = len;
    rc = PMIx_server_IOF_deliver(src, channel, &bo, NULL, 0, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(out, "PMIx_server_IOF_deliver failed: %s\n", PMIx_Error_string(rc));
        fflush(out);
        return false;
    }
    return true;
}

/* What the blocking form of the two IOF push APIs returned when called
 * from the progress thread, and a flag saying the attempt has happened. */
static pmix_status_t wb_deliver = PMIX_SUCCESS;
static pmix_status_t wb_flow = PMIX_SUCCESS;
static volatile bool wb_done = false;

/* Runs on the progress thread - a delivery completion is invoked from
 * there, which is exactly the position a host is in when it forwards
 * output from inside one of our callbacks.
 *
 * Both APIs must refuse the blocking form here rather than wait on the
 * loop they are standing in. What that refusal must NOT do is hand the
 * request caddy back with our proc and byte object still attached: the
 * caddy destructor frees both unconditionally, so the refusal used to
 * free two objects living in this frame. Against an unfixed library
 * this aborts in the allocator rather than failing a check. */
static void wouldblock_cbfunc(pmix_status_t status, void *cbdata)
{
    pmix_proc_t src;
    pmix_byte_object_t bo;
    (void) status;
    (void) cbdata;

    PMIX_LOAD_PROCID(&src, "wouldblock", 0);
    bo.bytes = (char *) "never emitted\n";
    bo.size = 14;
    wb_deliver = PMIx_server_IOF_deliver(&src, PMIX_FWD_STDOUT_CHANNEL, &bo,
                                         NULL, 0, NULL, NULL);
    wb_flow = PMIx_server_IOF_flow_control(&src, PMIX_FWD_STDIN_CHANNEL, true,
                                           NULL, 0, NULL, NULL);
    wb_done = true;
}

/* What the host was asked to stop. pmix_server_iof_fn_t is documented as
 * removing this server from the distribution list "for the specified
 * channel/proc combination", and the deregistration wire message carries
 * neither - the request being torn down is the only place they exist. The
 * handler used to hand the host a freshly allocated caddy with all three
 * still empty, so the host kept relaying that job's output to a server
 * with no registration left to match it. The procs have to be copied
 * here: the array belongs to the caddy, which is released on the way out
 * of the handler. */
static pmix_proc_t stop_procs[8];
static size_t stop_nprocs = SIZE_MAX;
static pmix_iof_channel_t stop_channels = PMIX_FWD_NO_CHANNELS;
static bool stop_directive = false;

static pmix_status_t stub_iof_pull(const pmix_proc_t procs[], size_t nprocs,
                                   const pmix_info_t directives[], size_t ndirs,
                                   pmix_iof_channel_t channels,
                                   pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;

    (void) cbfunc;
    (void) cbdata;

    stop_nprocs = nprocs;
    stop_channels = channels;
    stop_directive = false;
    for (n = 0; n < nprocs && n < 8 && NULL != procs; n++) {
        memcpy(&stop_procs[n], &procs[n], sizeof(pmix_proc_t));
    }
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], PMIX_IOF_STOP)) {
            stop_directive = true;
        }
    }
    /* refusing keeps the handler's cleanup on the path this test drives;
     * everything worth checking has already been recorded */
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_server_module_t mymodule = {.push_stdin = NULL,
                                        .iof_pull = stub_iof_pull};

static void iof_op_stub(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
}

/* Drive one IOF DEREGISTER off a hand-packed wire buffer whose directive
 * count is whatever the caller says. The handler sizes its array as
 * "count + 1" so it can append the stop directive, and seeds that last
 * slot itself - so a count near SIZE_MAX wraps the sum to zero,
 * PMIx_Info_create answers NULL for a zero-element array, and the seed
 * is written at info[SIZE_MAX]. A count that merely fails to survive the
 * round trip through the int32_t the unpack consumes is the same
 * hazard one step smaller. Both must be refused before any allocation. */
static pmix_status_t do_iofdereg_refid(size_t claimed_ninfo, size_t refid)
{
    pmix_buffer_t *buf;
    pmix_status_t rc;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &claimed_ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &refid, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    rc = pmix_server_iofdereg(pmix_globals.mypeer, buf, iof_op_stub, NULL);
    PMIX_RELEASE(buf);
    return rc;
}

static pmix_status_t do_iofdereg(size_t claimed_ninfo)
{
    return do_iofdereg_refid(claimed_ninfo, 0);
}

/* The same deregistration, sent by the given peer */
static pmix_status_t do_iofdereg_from(pmix_peer_t *peer, size_t refid)
{
    pmix_buffer_t *buf;
    pmix_status_t rc;
    size_t zero = 0;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, peer, buf, &zero, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, buf, &refid, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    rc = pmix_server_iofdereg(peer, buf, iof_op_stub, NULL);
    PMIX_RELEASE(buf);
    return rc;
}

/* A connected peer with no socket, under an identity of its own: the
 * forwarding path will not send a process its own output, nor anything
 * to the server itself, so a peer that shared the server's name would
 * never be forwarded to. It shares the server's namespace object for
 * its bfrops module. */
static pmix_peer_t *mkpeer(const char *nspace, pmix_rank_t rank)
{
    pmix_peer_t *p;

    p = PMIX_NEW(pmix_peer_t);
    if (NULL == p) {
        return NULL;
    }
    PMIX_RETAIN(pmix_globals.mypeer->nptr);
    p->nptr = pmix_globals.mypeer->nptr;
    memcpy(&p->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    p->info = PMIX_NEW(pmix_rank_info_t);
    p->info->pname.nspace = strdup(nspace);
    p->info->pname.rank = rank;
    return p;
}

/* is any output from this namespace sitting in the server's IOF cache? */
static bool cached_from(const char *nspace)
{
    pmix_iof_cache_t *iof;

    PMIX_LIST_FOREACH (iof, &pmix_server_globals.iof, pmix_iof_cache_t) {
        if (PMIX_CHECK_NSPACE(iof->source.nspace, nspace)) {
            return true;
        }
    }
    return false;
}

/* Register a one-process job as a host does for a spawned one whose
 * request named its output channels: all three are stated, as the server
 * that took the request resolved them - see pmix_server_state_channels().
 * "file", when not NULL, is the job's output file prefix */
static bool register_named(const char *name, bool stdout_on, bool stderr_on, const char *file)
{
    pmix_info_t info[7];
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1, uid = (uint32_t) geteuid(), gid = (uint32_t) getegid();
    bool diag = false;
    size_t n, ninfo = 4;

    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_FWD_STDOUT, &stdout_on, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_FWD_STDERR, &stderr_on, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[3], PMIX_FWD_STDDIAG, &diag, PMIX_BOOL);
    if (NULL != file) {
        PMIX_INFO_LOAD(&info[4], PMIX_IOF_OUTPUT_TO_FILE, file, PMIX_STRING);
        PMIX_INFO_LOAD(&info[5], PMIX_USERID, &uid, PMIX_UINT32);
        PMIX_INFO_LOAD(&info[6], PMIX_GRPID, &gid, PMIX_UINT32);
        ninfo = 7;
    }
    PMIX_LOAD_NSPACE(ns, name);
    rc = PMIx_server_register_nspace(ns, 1, info, ninfo, NULL, NULL);
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(out, "PMIx_server_register_nspace failed: %s\n", PMIx_Error_string(rc));
        fflush(out);
        return false;
    }
    return true;
}

/* register a one-process job whose stdout and stderr go together to
 * the output file with prefix "file" */
static bool register_merged(const char *name, const char *file)
{
    pmix_info_t info[6];
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t one = 1, uid = (uint32_t) geteuid(), gid = (uint32_t) getegid();
    bool yes = true;
    size_t n;

    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_IOF_MERGE_STDERR_STDOUT, &yes, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_IOF_OUTPUT_TO_FILE, file, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_IOF_FILE_ONLY, &yes, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[4], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[5], PMIX_GRPID, &gid, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, name);
    rc = PMIx_server_register_nspace(ns, 1, info, 6, NULL, NULL);
    for (n = 0; n < 6; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        fprintf(out, "PMIx_server_register_nspace failed: %s\n", PMIx_Error_string(rc));
        fflush(out);
        return false;
    }
    return true;
}

/* how many chunks are queued on the sinks of a namespace, and how many
 * of those sinks are still open - read on the progress thread */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *nspace;
    size_t queued;
    size_t open;
    size_t nsinks;
} sink_view_t;
static PMIX_CLASS_INSTANCE(sink_view_t, pmix_object_t, NULL, NULL);

static void read_sinks(int sd, short args, void *cbdata)
{
    sink_view_t *v = (sink_view_t *) cbdata;
    pmix_namespace_t *ns;
    pmix_iof_sink_t *sink;
    (void) sd;
    (void) args;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL == ns->nspace || 0 != strcmp(ns->nspace, v->nspace)) {
            continue;
        }
        PMIX_LIST_FOREACH (sink, &ns->sinks, pmix_iof_sink_t) {
            ++v->nsinks;
            v->queued += pmix_list_get_size(&sink->wev.outputs);
            if (0 <= sink->wev.fd || NULL != sink->wev.file) {
                ++v->open;
            }
        }
    }
    PMIX_WAKEUP_THREAD(&v->lock);
}

static void view_sinks(const char *nspace, size_t *nsinks, size_t *open, size_t *queued)
{
    sink_view_t *v = PMIX_NEW(sink_view_t);

    PMIX_CONSTRUCT_LOCK(&v->lock);
    v->nspace = nspace;
    pmix_event_assign(&v->ev, pmix_globals.evbase, -1, EV_WRITE, read_sinks, v);
    pmix_event_active(&v->ev, EV_WRITE, 1);
    PMIX_WAIT_THREAD(&v->lock);
    PMIX_DESTRUCT_LOCK(&v->lock);
    *nsinks = v->nsinks;
    *open = v->open;
    *queued = v->queued;
    PMIX_RELEASE(v);
}

/* Wait for "path" to hold "want", and say whether it did */
static bool file_holds(const char *path, const char *want)
{
    char buf[BUFSIZE];
    ssize_t n;
    int fd, i;

    for (i = 0; i < WAIT_TRIES; i++) {
        fd = open(path, O_RDONLY);
        if (0 <= fd) {
            n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (0 < n) {
                buf[n] = '\0';
                if (0 == strcmp(buf, want)) {
                    return true;
                }
            }
        }
        usleep(WAIT_USEC);
    }
    return false;
}

/* Replace "fd" with the write end of a fresh pipe, handing back a
 * non-blocking read end.
 *
 * NOTE for anyone chasing a sanitizer failure in this test: stderr is one
 * of the streams this takes, and AddressSanitizer writes its report to
 * stderr - so the report goes into the capture pipe and is never seen.
 * CI shows "FAIL: iof_output" over a .log holding nothing but PASS lines
 * and a silent exit 1. Run it with
 * ASAN_OPTIONS=...:log_path=/tmp/asanrep to get the trace into a file
 * instead. */
static int capture(int fd)
{
    int pipefd[2];

    if (0 != pipe(pipefd)) {
        fprintf(out, "pipe failed: %s\n", strerror(errno));
        return -1;
    }
    if (0 > dup2(pipefd[1], fd)) {
        fprintf(out, "dup2 failed: %s\n", strerror(errno));
        return -1;
    }
    close(pipefd[1]);
    if (0 > fcntl(pipefd[0], F_SETFL, O_NONBLOCK)) {
        fprintf(out, "fcntl failed: %s\n", strerror(errno));
        return -1;
    }
    return pipefd[0];
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_proc_t src;
    int savedout;
    char buf[BUFSIZE];
    size_t got;
    (void) argc;
    (void) argv;

    /* keep a handle on the real stdout before we take it away, so the
     * results can still be reported */
    fflush(stdout);
    savedout = dup(fileno(stdout));
    if (0 > savedout) {
        fprintf(stderr, "dup of stdout failed: %s\n", strerror(errno));
        return 1;
    }
    out = fdopen(savedout, "w");
    if (NULL == out) {
        fprintf(stderr, "fdopen failed: %s\n", strerror(errno));
        return 1;
    }

    fprintf(out, "\n=== PMIx IOF output delivery unit test ===\n\n");
    fflush(out);

    /* the sinks are built on fd 1 and fd 2 during server init, so the
     * substitution has to be in place before that runs */
    fflush(stderr);
    rfd = capture(fileno(stdout));
    efd = capture(fileno(stderr));
    if (0 > rfd || 0 > efd) {
        return 1;
    }

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(out, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* init is free to write to either stream on its own account - e.g., the
     * show_help notice for a deprecated MCA variable set in the environment -
     * and that text would otherwise be read back as the start of the first
     * delivery checked on that stream. Nothing has been delivered yet, so
     * whatever is waiting is init's */
    (void) settle(rfd, buf);
    (void) settle(efd, buf);

    /* ---- baseline: a complete line is written out ---- */
    PMIX_LOAD_PROCID(&src, "outtest", 0);
    if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "alpha\n", 6)) {
        PMIx_server_finalize();
        return 1;
    }
    got = collect(rfd, buf, 6);
    report("a complete line reaches stdout", 6 == got && 0 == strcmp(buf, "alpha\n"));

    /* ---- one source closing must not silence the shared channel ---- */
    if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, NULL, 0)) {
        PMIx_server_finalize();
        return 1;
    }
    PMIX_LOAD_PROCID(&src, "outtest", 1);
    if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "beta\n", 5)) {
        PMIx_server_finalize();
        return 1;
    }
    got = collect(rfd, buf, 5);
    report("stdout still flows after another source closed",
           5 == got && 0 == strcmp(buf, "beta\n"));

    /* and the sink has to stay usable, not just take one more write */
    if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "gamma\n", 6)) {
        PMIx_server_finalize();
        return 1;
    }
    got = collect(rfd, buf, 6);
    report("and keeps flowing for every chunk after that",
           6 == got && 0 == strcmp(buf, "gamma\n"));

    /* ---- an unterminated last line is written when the stream ends ---- */
    PMIX_LOAD_PROCID(&src, "outtest", 2);
    if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "no-newline-here", 15)) {
        PMIx_server_finalize();
        return 1;
    }
    got = settle(rfd, buf);
    report("a partial line is held back until the line completes", 0 == got);

    if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, NULL, 0)) {
        PMIx_server_finalize();
        return 1;
    }
    got = collect(rfd, buf, 15);
    report("the partial line is written out when the stream closes",
           15 == got && 0 == strcmp(buf, "no-newline-here"));

    /* ---- a partial line is held only so far ---- */
    {
        size_t saved = pmix_globals.iof_max_partial_line;
        static const char longline[] = "0123456789abcdefghijklmnopqrstuv"; /* 32 */

        pmix_globals.iof_max_partial_line = 16;
        PMIX_LOAD_PROCID(&src, "outtest", 5);
        if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "0123456789", 10)) {
            PMIx_server_finalize();
            return 1;
        }
        got = settle(rfd, buf);
        report("a partial line under the limit is held", 0 == got);
        if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "abcdefghijklmnopqrstuv", 22)) {
            PMIx_server_finalize();
            return 1;
        }
        got = collect(rfd, buf, 32);
        report("one that reaches the limit is written out as it stands",
               32 == got && 0 == strcmp(buf, longline));
        report("and nothing of it is still held",
               0 == pmix_list_get_size(&pmix_server_globals.iof_residuals));
        pmix_globals.iof_max_partial_line = saved;
    }

    /* ---- stderr is a separate shared sink, and behaves the same ---- */
    PMIX_LOAD_PROCID(&src, "outtest", 3);
    if (!deliver(&src, PMIX_FWD_STDERR_CHANNEL, NULL, 0) ||
        !deliver(&src, PMIX_FWD_STDERR_CHANNEL, "delta\n", 6)) {
        PMIx_server_finalize();
        return 1;
    }
    got = collect(efd, buf, 6);
    report("stderr still flows after a source closed",
           6 == got && 0 == strcmp(buf, "delta\n"));

    /* ---- a job whose spawn named its output channels ----
     * Only the channels it named true reach our own stdout and stderr:
     * naming any of them is taken exactly as written, a "false" included */
    if (!register_named("fwdnamed", false, true, NULL)) {
        PMIx_server_finalize();
        return 1;
    }
    PMIX_LOAD_PROCID(&src, "fwdnamed", 0);
    if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "hidden\n", 7)) {
        PMIx_server_finalize();
        return 1;
    }
    got = settle(rfd, buf);
    report("a channel the job's spawn turned off is not written", 0 == got);
    if (!deliver(&src, PMIX_FWD_STDERR_CHANNEL, "shown\n", 6)) {
        PMIx_server_finalize();
        return 1;
    }
    got = collect(efd, buf, 6);
    report("one it turned on is", 6 == got && 0 == strcmp(buf, "shown\n"));

    /* ...and its output files are written as always: only the copy on
     * our own stdout is left off */
    {
        const char *tmp = getenv("TMPDIR");
        char dir[1024], prefix[1100], file[1200], cmd[1100];

        snprintf(dir, sizeof(dir), "%s/iofout.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
        if (NULL == mkdtemp(dir)) {
            fprintf(out, "mkdtemp failed: %s\n", strerror(errno));
            PMIx_server_finalize();
            return 1;
        }
        snprintf(prefix, sizeof(prefix), "%s/out", dir);
        snprintf(file, sizeof(file), "%s.fwdfile.0.out", prefix);
        if (!register_named("fwdfile", false, false, prefix)) {
            PMIx_server_finalize();
            return 1;
        }
        PMIX_LOAD_PROCID(&src, "fwdfile", 0);
        if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "filed\n", 6)) {
            PMIx_server_finalize();
            return 1;
        }
        report("its output file is still written", file_holds(file, "filed\n"));
        got = settle(rfd, buf);
        report("but not the copy on our own stdout", 0 == got);
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
        if (0 != system(cmd)) {
            fprintf(out, "could not remove %s\n", dir);
        }
    }

    /* ---- stdout and stderr merged into one output file ----
     * The file is written by one sink for both channels. Ending stdout
     * leaves it open for stderr, ending stderr as well closes it, and
     * output arriving after that is not queued */
    {
        const char *tmp = getenv("TMPDIR");
        char dir[1024], prefix[1100], file[1200], cmd[1100];
        size_t nsinks, open, queued;
        int i;

        snprintf(dir, sizeof(dir), "%s/iofmrg.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
        if (NULL == mkdtemp(dir)) {
            fprintf(out, "mkdtemp failed: %s\n", strerror(errno));
            PMIx_server_finalize();
            return 1;
        }
        snprintf(prefix, sizeof(prefix), "%s/out", dir);
        snprintf(file, sizeof(file), "%s.mrgfile.0.out", prefix);
        if (!register_merged("mrgfile", prefix)) {
            PMIx_server_finalize();
            return 1;
        }
        PMIX_LOAD_PROCID(&src, "mrgfile", 0);
        if (!deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "first\n", 6) ||
            !deliver(&src, PMIX_FWD_STDOUT_CHANNEL, NULL, 0) ||
            !deliver(&src, PMIX_FWD_STDERR_CHANNEL, "second\n", 7)) {
            PMIx_server_finalize();
            return 1;
        }
        report("merged file: stderr is written after stdout has ended",
               file_holds(file, "first\nsecond\n"));
        view_sinks("mrgfile", &nsinks, &open, &queued);
        report("merged file: one sink, still open, nothing queued",
               1 == nsinks && 1 == open && 0 == queued);
        if (!deliver(&src, PMIX_FWD_STDERR_CHANNEL, NULL, 0)) {
            PMIx_server_finalize();
            return 1;
        }
        open = 1;
        for (i = 0; i < WAIT_TRIES && 0 != open; i++) {
            view_sinks("mrgfile", &nsinks, &open, &queued);
            if (0 != open) {
                usleep(WAIT_USEC);
            }
        }
        report("merged file: the sink closes once stderr has ended too", 0 == open);
        if (!deliver(&src, PMIX_FWD_STDERR_CHANNEL, "late\n", 5) ||
            !deliver(&src, PMIX_FWD_STDOUT_CHANNEL, "late\n", 5)) {
            PMIx_server_finalize();
            return 1;
        }
        view_sinks("mrgfile", &nsinks, &open, &queued);
        report("merged file: output after the close is not queued", 0 == queued);
        report("merged file: and the file is as it was",
               file_holds(file, "first\nsecond\n"));
        got = settle(rfd, buf);
        report("merged file: nothing is copied to our own stdout", 0 == got);
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
        if (0 != system(cmd)) {
            fprintf(out, "could not remove %s\n", dir);
        }
    }

    /* ---- the blocking form, attempted from the progress thread ---- */
    {
        pmix_byte_object_t bo;
        int i;

        PMIX_LOAD_PROCID(&src, "outtest", 4);
        bo.bytes = (char *) "epsilon\n";
        bo.size = 8;
        /* this frame owns src and bo, and must still own them when the
         * completion returns - hence the wait rather than a fire and
         * forget */
        rc = PMIx_server_IOF_deliver(&src, PMIX_FWD_STDOUT_CHANNEL, &bo, NULL, 0,
                                     wouldblock_cbfunc, NULL);
        if (PMIX_SUCCESS != rc) {
            fprintf(out, "PMIx_server_IOF_deliver failed: %s\n", PMIx_Error_string(rc));
            PMIx_server_finalize();
            return 1;
        }
        for (i = 0; i < WAIT_TRIES && !wb_done; i++) {
            usleep(WAIT_USEC);
        }
        report("a delivery completion runs and is answered", wb_done);
        report("blocking IOF deliver from the progress thread is refused",
               PMIX_ERR_WOULD_BLOCK == wb_deliver);
        report("blocking IOF flow control from the progress thread is refused",
               PMIX_ERR_WOULD_BLOCK == wb_flow);
        got = collect(rfd, buf, 8);
        report("and the delivery that carried us there was still written",
               8 == got && 0 == strcmp(buf, "epsilon\n"));
    }

    /* ---- wire counts a client controls, in the deregister handler ----
     * these run last on purpose: a rejection logs to stderr, which is
     * still a pipe nothing reads from here on */
    report("a deregister count that wraps the +1 is refused",
           PMIX_ERR_BAD_PARAM == do_iofdereg(SIZE_MAX));
    report("a deregister count that truncates is refused",
           PMIX_ERR_BAD_PARAM == do_iofdereg((size_t) 0x80000000UL));
    /* and the screen must not cost the handler its ordinary job: a
     * well-formed count carries on to the handler lookup, which is what
     * rejects this one - nothing is registered under that refid */
    report("a well-formed deregister gets past the screen",
           PMIX_ERR_NOT_FOUND == do_iofdereg(0));

    /* ---- what the host is told to stop --------------------------------
     * Register a handler by hand, exactly as pmix_server_iofreg does, and
     * then deregister it. The host must be handed the channel/proc
     * combination the registration named; before this it was handed a
     * caddy nothing had filled in - no procs, no channels - so it had no
     * way to take this server off the distribution list. */
    {
        pmix_iof_req_t *req;
        pmix_status_t drc;
        int refid;

        req = PMIX_NEW(pmix_iof_req_t);
        PMIX_RETAIN(pmix_globals.mypeer);
        req->requestor = pmix_globals.mypeer;
        req->nprocs = 1;
        PMIX_PROC_CREATE(req->procs, 1);
        PMIX_LOAD_PROCID(&req->procs[0], "iof-dereg-ut", PMIX_RANK_WILDCARD);
        req->channels = PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL;
        refid = pmix_pointer_array_add(&pmix_globals.iof_requests, req);
        req->local_id = refid;

        /* keep the id in a local: a successful deregistration RELEASEs
         * the request, so "req" is a dangling pointer from the call below
         * onwards and reading req->local_id afterwards is a use-after-free */
        stop_nprocs = SIZE_MAX;
        stop_channels = PMIX_FWD_NO_CHANNELS;
        drc = do_iofdereg_refid(0, refid);
        report("the deregistration reached the host", PMIX_ERR_NOT_SUPPORTED == drc);
        report("the stop request carries PMIX_IOF_STOP", stop_directive);
        report("the stop request names the registered channels",
               (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL) == stop_channels);
        report("the stop request names the registered procs",
               1 == stop_nprocs
                   && 0 == strcmp(stop_procs[0].nspace, "iof-dereg-ut")
                   && PMIX_RANK_WILDCARD == stop_procs[0].rank);
        report("and the local registration is gone",
               NULL == pmix_pointer_array_get_item(&pmix_globals.iof_requests, refid));
    }

    /* ---- the copies a spawned job inherited go with the request -------
     * A request, two copies of it that jobs spawned under it inherited
     * (a child and a grandchild), and a copy of another request of the
     * same requestor. Deregistering the request removes it and its two
     * copies, and the host is told to stop for all three jobs; the other
     * copy stays. */
    {
        const char *nsp[4] = {"iof-inh-parent", "iof-inh-child", "iof-inh-grand",
                              "iof-inh-other"};
        size_t rid[4] = {7, 7, 7, 8};
        pmix_iof_req_t *reqs[4];
        int ids[4], k;
        pmix_status_t drc;
        bool child = false, grand = false, other = false;
        size_t n;

        for (k = 0; k < 4; k++) {
            reqs[k] = PMIX_NEW(pmix_iof_req_t);
            PMIX_RETAIN(pmix_globals.mypeer);
            reqs[k]->requestor = pmix_globals.mypeer;
            reqs[k]->nprocs = 1;
            PMIX_PROC_CREATE(reqs[k]->procs, 1);
            PMIX_LOAD_PROCID(&reqs[k]->procs[0], nsp[k], PMIX_RANK_WILDCARD);
            reqs[k]->channels = (2 == k) ? PMIX_FWD_STDERR_CHANNEL : PMIX_FWD_STDOUT_CHANNEL;
            reqs[k]->remote_id = rid[k];
            reqs[k]->inherited = (0 != k);
            ids[k] = pmix_pointer_array_add(&pmix_globals.iof_requests, reqs[k]);
            reqs[k]->local_id = ids[k];
        }

        stop_nprocs = SIZE_MAX;
        stop_channels = PMIX_FWD_NO_CHANNELS;
        drc = do_iofdereg_refid(0, ids[0]);
        report("inherited: the deregistration reached the host", PMIX_ERR_NOT_SUPPORTED == drc);
        for (n = 0; n < stop_nprocs && n < 8; n++) {
            if (0 == strcmp(stop_procs[n].nspace, nsp[1])) {
                child = true;
            } else if (0 == strcmp(stop_procs[n].nspace, nsp[2])) {
                grand = true;
            } else if (0 == strcmp(stop_procs[n].nspace, nsp[3])) {
                other = true;
            }
        }
        report("inherited: the stop names the request's job and both copies' jobs",
               3 == stop_nprocs && 0 == strcmp(stop_procs[0].nspace, nsp[0]) &&
                   child && grand);
        report("inherited: the stop does not name another request's copy", !other);
        report("inherited: the stop names every channel of the request and its copies",
               (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL) == stop_channels);
        report("inherited: the request and both copies are gone",
               NULL == pmix_pointer_array_get_item(&pmix_globals.iof_requests, ids[0]) &&
                   NULL == pmix_pointer_array_get_item(&pmix_globals.iof_requests, ids[1]) &&
                   NULL == pmix_pointer_array_get_item(&pmix_globals.iof_requests, ids[2]));
        report("inherited: another request's copy stays",
               reqs[3] == pmix_pointer_array_get_item(&pmix_globals.iof_requests, ids[3]));
        pmix_pointer_array_set_item(&pmix_globals.iof_requests, ids[3], NULL);
        PMIX_RELEASE(reqs[3]);
    }

    /* ---- only the peer that registered a request may remove it --------
     * Another peer naming its refid is answered as though the request
     * were not there, and the request - and the output it forwards -
     * stays exactly as it was. Forwarding is observed from
     * the cache: output a registration takes is not cached, output nobody
     * has asked for is. */
    {
        pmix_peer_t *owner, *other;
        pmix_iof_req_t *req;
        pmix_proc_t fsrc;
        pmix_status_t drc;
        int refid;

        owner = mkpeer("iof-owner-ut", 0);
        other = mkpeer("iof-other-ut", 0);
        if (NULL == owner || NULL == other) {
            fprintf(out, "could not create the peers\n");
            PMIx_server_finalize();
            return 1;
        }
        PMIX_LOAD_PROCID(&fsrc, "iof-fwd-ut", 0);

        req = PMIX_NEW(pmix_iof_req_t);
        PMIX_RETAIN(owner);
        req->requestor = owner;
        req->nprocs = 1;
        PMIX_PROC_CREATE(req->procs, 1);
        PMIX_LOAD_PROCID(&req->procs[0], "iof-fwd-ut", PMIX_RANK_WILDCARD);
        req->channels = PMIX_FWD_STDOUT_CHANNEL;
        refid = pmix_pointer_array_add(&pmix_globals.iof_requests, req);
        req->local_id = refid;

        stop_nprocs = SIZE_MAX;
        drc = do_iofdereg_from(other, (size_t) refid);
        report("another peer's deregistration of the request is not found",
               PMIX_ERR_NOT_FOUND == drc);
        report("...the host is not asked to stop forwarding", SIZE_MAX == stop_nprocs);
        report("...the request is still registered, unchanged",
               req == pmix_pointer_array_get_item(&pmix_globals.iof_requests, refid)
                   && owner == req->requestor && PMIX_FWD_STDOUT_CHANNEL == req->channels
                   && 1 == req->nprocs && 0 == strcmp(req->procs[0].nspace, "iof-fwd-ut")
                   && PMIX_RANK_WILDCARD == req->procs[0].rank);

        if (!deliver(&fsrc, PMIX_FWD_STDOUT_CHANNEL, "fwd-one\n", 8)) {
            PMIx_server_finalize();
            return 1;
        }
        (void) collect(rfd, buf, 8);
        report("...and the output it covers is still forwarded, not cached",
               !cached_from("iof-fwd-ut"));

        /* the owner's own deregistration does what it always did */
        stop_nprocs = SIZE_MAX;
        drc = do_iofdereg_from(owner, (size_t) refid);
        report("the registering peer's own deregistration reaches the host",
               PMIX_ERR_NOT_SUPPORTED == drc && 1 == stop_nprocs);
        report("...and removes the request",
               NULL == pmix_pointer_array_get_item(&pmix_globals.iof_requests, refid));

        /* with nobody registered, the same output is cached - which is
         * what makes the check above a check */
        if (!deliver(&fsrc, PMIX_FWD_STDOUT_CHANNEL, "fwd-two\n", 8)) {
            PMIx_server_finalize();
            return 1;
        }
        (void) collect(rfd, buf, 8);
        report("...after which that output is cached", cached_from("iof-fwd-ut"));

        PMIX_RELEASE(owner);
        PMIX_RELEASE(other);
    }

    /* --- a blocking PMIx_IOF_pull hands back its handle ----------------- *
     * The registration id reaches a non-blocking caller through regcbfunc,
     * and a NULL regcbfunc is what makes the call blocking - so the return
     * value is the only place the blocking form can put the handle
     * PMIx_IOF_deregister needs. pmix_tool.h documents it there: a
     * non-negative return is the id. It used to answer
     * PMIX_OPERATION_SUCCEEDED, which is negative, so the registration
     * could never be removed and a caller following the documented
     * contract read success as failure. A server is its own IOF target,
     * so the request is registered locally and nothing is sent. */
    {
        pmix_proc_t psrc;
        pmix_status_t id1, id2;
        pmix_iof_req_t *preq;

        PMIX_LOAD_PROCID(&psrc, "iof-pull-ut", PMIX_RANK_WILDCARD);
        id1 = PMIx_IOF_pull(&psrc, 1, NULL, 0, PMIX_FWD_STDOUT_CHANNEL, NULL, NULL, NULL);
        id2 = PMIx_IOF_pull(&psrc, 1, NULL, 0, PMIX_FWD_STDERR_CHANNEL, NULL, NULL, NULL);
        report("a blocking IOF pull returns a handle, not a status", 0 <= id1);
        report("a second blocking IOF pull returns a handle of its own",
               0 <= id2 && id2 != id1);
        preq = (0 <= id1) ? (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, id1)
                          : NULL;
        report("the handle names the registration it made",
               NULL != preq && PMIX_FWD_STDOUT_CHANNEL == preq->channels);
    }

    PMIx_server_finalize();
    close(rfd);
    close(efd);

    fprintf(out, "\n%s\n", (0 == failures) ? "ALL PASSED" : "FAILURES DETECTED");
    fflush(out);
    return (0 == failures) ? 0 : 1;
}
