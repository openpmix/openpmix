/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * pmix_util_run_as() - work done as another user, in a child that has
 * become that user - waits for the child for at most
 * pmix_util_runas_timeout seconds.
 *
 * A root server opens a job's output files this way for the job's owner.
 * These cases cover a child that never finishes and one
 * that is stopped, which the parent used to wait for in waitpid() with
 * no bound.
 *
 * Only a privileged process can become another user, so every case
 * that runs a helper needs root, and those are reported as SKIP without
 * it. Each runs in a forked child under alarm(): against an unbounded
 * library a stalled helper is a hang, and it is reported as one instead
 * of taking make check down with it.
 *
 * Test cases, without root:
 *
 *   the helper's groups                -> the gid first, then the
 *                                         others in order, the gid not
 *                                         twice
 *   ... more than fit                  -> as many as fit, the gid first
 *   PMIX_RUNAS_STRERROR() in the child -> "", and the message outside it
 *
 *   pmix_util_run_as_child(), as ourselves:
 *   the helper's process               -> a child, where pmix_util_run_as()
 *                                         runs it in place
 *   a helper that never finishes       -> -1, ETIMEDOUT, at the timeout;
 *                                         with and without a descriptor -
 *                                         and killed and reaped. In place
 *                                         it was waited for with no bound
 *   a helper that opens a file         -> the descriptor
 *   the helper's groups                -> ours: nothing is dropped
 *   the helper's signal handlers       -> none: a signal we handle has its
 *                                         default action there, one we
 *                                         ignore is ignored, and our own
 *                                         handler and mask are untouched
 *
 *   several helpers at once            -> each one's end is noticed when
 *                                         it comes, whatever else runs
 *
 * and as root:
 *
 *   a user with more groups than
 *   setgroups() takes                  -> the helper runs, with the gid
 *                                         and as many groups as fit. It
 *                                         used to fail the drop
 *   on Linux, a server whose
 *   capabilities survive setuid()      -> the helper has none, and is
 *                                         refused a file only root may
 *                                         read. It used to keep
 *                                         CAP_DAC_OVERRIDE and read it
 *
 *   a helper that never finishes       -> -1, ETIMEDOUT, at the timeout;
 *                                         with and without a descriptor
 *   a helper that stops itself         -> the same
 *   ... and neither is left behind     -> killed, and reaped
 *   a helper that fails, while the
 *   host has SIGCHLD set to SIG_IGN    -> -1. The child is reaped by the
 *                                         kernel before we can ask, and
 *                                         the answer used to be read off
 *                                         the ECHILD as success
 *   ... one that succeeds              -> 0
 *   a helper that opens a file         -> the descriptor
 *   pmix_util_run_as_unbounded()       -> may take longer than the timeout
 */

#include "src/include/pmix_config.h"

#include "src/util/pmix_runas.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__) && defined(HAVE_LINUX_CAPABILITY_H)
#    include <linux/securebits.h>
#    include <sys/prctl.h>
#    define TEST_CAPS 1
#else
#    define TEST_CAPS 0
#endif

/* ids no real account should have */
#define OTHER_UID 4242
#define OTHER_GID 4343
#define TIMEOUT 1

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

static double now_s(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (double) tv.tv_sec + (double) tv.tv_usec / 1e6;
}

/* what a helper does - each writes its pid first, so the case can find
 * out afterwards whether it is still there */
typedef struct {
    int pidfd;
    int what;
} helper_t;

enum {
    H_HANG,
    H_STOP,
    H_FAIL,
    H_OK,
    H_OPEN,
    H_GROUPS,
    H_ROOTFILE,
    H_OURGROUPS,
    H_HANDLERS,
    H_DIE,
    H_SLOW
};

/* for H_OURGROUPS: ours, read before the helper runs */
static gid_t our_groups[1024];
static int nour_groups = 0;

/* for H_ROOTFILE: a file only root may read */
static char rootfile[64];

/* for H_GROUPS: how many groups the helper should find, and room to
 * read them */
static gid_t *groups_buf = NULL;
static size_t groups_want = 0;

/* does the helper have exactly groups_want groups, OTHER_GID among
 * them? */
static int has_groups(void)
{
    int n, i;

    n = getgroups((int) groups_want, groups_buf);
    if (0 > n || (size_t) n != groups_want) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (OTHER_GID == groups_buf[i]) {
            return 0;
        }
    }
    return -1;
}

static volatile sig_atomic_t nhandled = 0;

static void on_signal(int sig)
{
    (void) sig;
    ++nhandled;
}

static void on_siginfo(int sig, siginfo_t *si, void *ctx)
{
    (void) sig;
    (void) si;
    (void) ctx;
    ++nhandled;
}

/* what the signals self_handlers() set up do in the helper */
static int handlers_default(void)
{
    struct sigaction sa;
    sigset_t mask;

    if (0 != sigaction(SIGUSR1, NULL, &sa) || SIG_DFL != sa.sa_handler ||
        0 != sigaction(SIGUSR2, NULL, &sa) || 0 != (sa.sa_flags & SA_SIGINFO) ||
        SIG_DFL != sa.sa_handler || 0 != sigaction(SIGHUP, NULL, &sa) ||
        SIG_IGN != sa.sa_handler || 0 != sigprocmask(SIG_SETMASK, NULL, &mask) ||
        0 != sigismember(&mask, SIGUSR1) || 1 != sigismember(&mask, SIGALRM)) {
        return -1;
    }
    return 0;
}

static int helper(void *arg)
{
    helper_t *h = (helper_t *) arg;
    pid_t me = getpid();

    if (0 <= h->pidfd) {
        /* glibc marks write() warn_unused_result, which a cast does not
         * quiet */
        ssize_t n = write(h->pidfd, &me, sizeof(me));
        (void) n;
    }
    switch (h->what) {
    case H_HANG:
        for (;;) {
            pause();
        }
    case H_STOP:
        (void) kill(me, SIGSTOP);
        return 0;
    case H_FAIL:
        return -1;
    case H_OK:
        return 0;
    case H_GROUPS:
        return has_groups();
    case H_HANDLERS:
        return handlers_default();
    case H_DIE:
        /* without a word: the parent learns of it from the socket's end */
        _exit(3);
    case H_SLOW:
        usleep((TIMEOUT * 1000 + 500) * 1000);
        return 0;
    case H_OURGROUPS: {
        gid_t mine[1024];
        int n = getgroups(1024, mine);

        if (n != nour_groups) {
            return -1;
        }
        return (0 == n || 0 == memcmp(mine, our_groups, n * sizeof(gid_t))) ? 0 : -1;
    }
    case H_ROOTFILE: {
        /* success is being refused it */
        int fd = open(rootfile, O_RDONLY);

        if (0 <= fd) {
            close(fd);
            return -1;
        }
        return (EACCES == errno) ? 0 : -1;
    }
    default:
        return open("/dev/null", O_RDONLY);
    }
}

/* Run one case in a child of our own. The child's exit status is the
 * verdict: 0 passed, 1 failed, and dying to the alarm is a hang */
typedef int (*case_fn_t)(void);

static void run_case(const char *name, case_fn_t fn)
{
    pid_t pid;
    int status;

    pid = fork();
    if (0 > pid) {
        report(name, 0);
        return;
    }
    if (0 == pid) {
        alarm(4 * TIMEOUT + 5);
        _exit(fn());
    }
    while (0 > waitpid(pid, &status, 0) && EINTR == errno) {
    }
    if (WIFSIGNALED(status) && SIGALRM == WTERMSIG(status)) {
        fprintf(stdout, "        (hung: still waiting at %d seconds)\n", 4 * TIMEOUT + 5);
        report(name, 0);
        return;
    }
    report(name, WIFEXITED(status) && 0 == WEXITSTATUS(status));
}

/* the helper's pid, as it wrote it */
static pid_t helper_pid(int rd)
{
    pid_t pid = -1;

    if (sizeof(pid) != read(rd, &pid, sizeof(pid))) {
        return -1;
    }
    return pid;
}

/* gone, and not a zombie either: kill(pid, 0) succeeds on a zombie */
static int gone(pid_t pid)
{
    int n;

    for (n = 0; n < 50; n++) {
        pmix_util_runas_finalize();
        if (0 != kill(pid, 0) && ESRCH == errno) {
            return 1;
        }
        usleep(20000);
    }
    return 0;
}

/* a helper that fails is not one that ran out of time, whatever errno was
 * left by something else */
static int refuses(void *arg)
{
    (void) arg;
    return -1;
}

static int failed_not_late(void)
{
    int rc;

    pmix_util_runas_timeout = TIMEOUT;
    errno = ETIMEDOUT;
    rc = pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, true, refuses, NULL);
    if (-1 != rc || ETIMEDOUT == errno) {
        return 1;
    }
    /* as ourselves it is run in place */
    errno = ETIMEDOUT;
    rc = pmix_util_run_as(geteuid(), getegid(), NULL, 0, true, refuses, NULL);
    return (-1 == rc && ETIMEDOUT != errno) ? 0 : 1;
}

static int stalled_as(int what, int want_fd, int self)
{
    helper_t h;
    int p[2], rc, err;
    double t0, took;
    pid_t pid;

    if (0 != pipe(p)) {
        return 1;
    }
    h.pidfd = p[1];
    h.what = what;
    pmix_util_runas_timeout = TIMEOUT;
    t0 = now_s();
    if (self) {
        rc = pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, want_fd, helper, &h);
    } else {
        rc = pmix_util_run_as(OTHER_UID, OTHER_GID, NULL, 0, want_fd, helper, &h);
    }
    err = errno;
    took = now_s() - t0;
    close(p[1]);
    pid = helper_pid(p[0]);
    close(p[0]);
    if (0 <= rc || ETIMEDOUT != err) {
        fprintf(stdout, "        (returned %d, errno %d)\n", rc, err);
        return 1;
    }
    if (took < TIMEOUT - 0.1 || took > TIMEOUT + 2.0) {
        fprintf(stdout, "        (took %.2fs)\n", took);
        return 1;
    }
    if (0 >= pid || !gone(pid)) {
        fprintf(stdout, "        (helper %ld left behind)\n", (long) pid);
        return 1;
    }
    return 0;
}

static int stalled(int what, int want_fd)
{
    return stalled_as(what, want_fd, 0);
}

/* pmix_util_run_as_child() as ourselves */
static int self_where(int child)
{
    helper_t h;
    int p[2], rc;
    pid_t pid;

    if (0 != pipe(p)) {
        return 1;
    }
    h.pidfd = p[1];
    h.what = H_OK;
    pmix_util_runas_timeout = TIMEOUT;
    if (child) {
        rc = pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, 0, helper, &h);
    } else {
        rc = pmix_util_run_as(geteuid(), getegid(), NULL, 0, 0, helper, &h);
    }
    close(p[1]);
    pid = helper_pid(p[0]);
    close(p[0]);
    if (0 != rc || 0 >= pid) {
        fprintf(stdout, "        (returned %d, helper %ld)\n", rc, (long) pid);
        return 1;
    }
    if (child ? (getpid() == pid) : (getpid() != pid)) {
        fprintf(stdout, "        (helper ran in %ld, we are %ld)\n", (long) pid, (long) getpid());
        return 1;
    }
    return 0;
}

static int self_in_place(void)
{
    return self_where(0);
}

static int self_child(void)
{
    return self_where(1);
}

static int self_hang_nofd(void)
{
    return stalled_as(H_HANG, 0, 1);
}

static int self_hang_fd(void)
{
    return stalled_as(H_HANG, 1, 1);
}

/* Several threads have a helper at the same time. One that dies must be
 * noticed at once, although others that were started meanwhile, and could
 * have inherited its socket, go on running */
#define NTHREADS 4
#define NDIE 60

static void *hang_main(void *arg)
{
    helper_t h = {-1, H_HANG};
    int n;
    (void) arg;

    for (n = 0; n < 2; n++) {
        (void) pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, 0, helper, &h);
    }
    return NULL;
}

static void *die_main(void *arg)
{
    double *most = (double *) arg, t0, took;
    helper_t h = {-1, H_DIE};
    int n;

    for (n = 0; n < NDIE; n++) {
        t0 = now_s();
        (void) pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, 0, helper, &h);
        took = now_s() - t0;
        *most = (*most < took) ? took : *most;
    }
    return NULL;
}

static int self_many(void)
{
    pthread_t die[NTHREADS], hang[NTHREADS];
    double most[NTHREADS] = {0.0};
    int n, rc = 0;

    pmix_util_runas_timeout = TIMEOUT;
    for (n = 0; n < NTHREADS; n++) {
        if (0 != pthread_create(&die[n], NULL, die_main, &most[n]) ||
            0 != pthread_create(&hang[n], NULL, hang_main, NULL)) {
            return 1;
        }
    }
    for (n = 0; n < NTHREADS; n++) {
        pthread_join(die[n], NULL);
        pthread_join(hang[n], NULL);
        if (most[n] > 0.8 * TIMEOUT) {
            fprintf(stdout, "        (one was noticed after %.2fs)\n", most[n]);
            rc = 1;
        }
    }
    return rc;
}

/* pmix_util_run_as_unbounded() is not held to the timeout */
static int other_unbounded(void)
{
    helper_t h = {-1, H_SLOW};

    pmix_util_runas_timeout = TIMEOUT;
    return (0 == pmix_util_run_as_unbounded(OTHER_UID, OTHER_GID, NULL, 0, helper, &h)) ? 0 : 1;
}

static int self_opens(void)
{
    helper_t h;
    int fd;

    h.pidfd = -1;
    h.what = H_OPEN;
    pmix_util_runas_timeout = TIMEOUT;
    fd = pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, 1, helper, &h);
    if (0 > fd) {
        return 1;
    }
    close(fd);
    return 0;
}

static int self_groups(void)
{
    helper_t h;

    nour_groups = getgroups(1024, our_groups);
    if (0 > nour_groups) {
        return 1;
    }
    h.pidfd = -1;
    h.what = H_OURGROUPS;
    pmix_util_runas_timeout = TIMEOUT;
    return (0 == pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, 0, helper, &h)) ? 0 : 1;
}

static int self_handlers(void)
{
    struct sigaction sa;
    sigset_t block, mask;
    helper_t h;

    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_signal;
    sigaction(SIGUSR1, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_flags = SA_SIGINFO;
    sa.sa_sigaction = on_siginfo;
    sigaction(SIGUSR2, &sa, NULL);
    /* a mask of ours, to see it in the helper and after */
    sigemptyset(&block);
    sigaddset(&block, SIGALRM);
    sigprocmask(SIG_BLOCK, &block, NULL);

    h.pidfd = -1;
    h.what = H_HANDLERS;
    pmix_util_runas_timeout = TIMEOUT;
    if (0 != pmix_util_run_as_child(geteuid(), getegid(), NULL, 0, 0, helper, &h)) {
        return 1;
    }
    raise(SIGUSR1);
    raise(SIGUSR2);
    sigprocmask(SIG_SETMASK, NULL, &mask);
    return (2 == nhandled && 1 == sigismember(&mask, SIGALRM) &&
            0 == sigismember(&mask, SIGUSR1)) ? 0 : 1;
}

static int hang_nofd(void)
{
    return stalled(H_HANG, 0);
}

static int hang_fd(void)
{
    return stalled(H_HANG, 1);
}

static int stop_nofd(void)
{
    return stalled(H_STOP, 0);
}

static int stop_fd(void)
{
    return stalled(H_STOP, 1);
}

static int answer_ignored(int what)
{
    helper_t h;
    int rc;

    h.pidfd = -1;
    h.what = what;
    pmix_util_runas_timeout = TIMEOUT;
    (void) signal(SIGCHLD, SIG_IGN);
    rc = pmix_util_run_as(OTHER_UID, OTHER_GID, NULL, 0, 0, helper, &h);
    (void) signal(SIGCHLD, SIG_DFL);
    if ((H_FAIL == what && -1 != rc) || (H_OK == what && 0 != rc)) {
        fprintf(stdout, "        (returned %d)\n", rc);
        return 1;
    }
    return 0;
}

static int fail_ignored(void)
{
    return answer_ignored(H_FAIL);
}

static int ok_ignored(void)
{
    return answer_ignored(H_OK);
}

static int opens(void)
{
    helper_t h;
    int fd;

    h.pidfd = -1;
    h.what = H_OPEN;
    pmix_util_runas_timeout = TIMEOUT;
    fd = pmix_util_run_as(OTHER_UID, OTHER_GID, NULL, 0, 1, helper, &h);
    if (0 > fd) {
        return 1;
    }
    close(fd);
    return 0;
}

/* a user the host gave more groups than setgroups() takes */
static int many_groups(void)
{
    helper_t h;
    gid_t *gids;
    long max = sysconf(_SC_NGROUPS_MAX);
    size_t n, ngids;
    int rc;

    if (0 >= max) {
        fprintf(stdout, "        (no group limit to exceed)\n");
        return 0;
    }
    ngids = (size_t) max + 5;
    gids = (gid_t *) malloc(ngids * sizeof(gid_t));
    groups_buf = (gid_t *) malloc(((size_t) max + 1) * sizeof(gid_t));
    if (NULL == gids || NULL == groups_buf) {
        return 1;
    }
    for (n = 0; n < ngids; n++) {
        gids[n] = (gid_t) (20000 + n);
    }
    groups_want = (size_t) max;
    h.pidfd = -1;
    h.what = H_GROUPS;
    pmix_util_runas_timeout = 4 * TIMEOUT;
    rc = pmix_util_run_as(OTHER_UID, OTHER_GID, gids, ngids, 0, helper, &h);
    free(gids);
    if (0 != rc) {
        fprintf(stdout, "        (returned %d, errno %d, %lu groups given, %ld taken)\n", rc,
                errno, (unsigned long) ngids, max);
        return 1;
    }
    return 0;
}

#if TEST_CAPS
/* A process whose capabilities survive setuid() - one given CAP_SETUID
 * by file capabilities is in the same state - must not pass them to the
 * helper */
static int caps_kept(void)
{
    helper_t h;
    int fd, rc;

    if (0 != prctl(PR_SET_SECUREBITS, SECBIT_NO_SETUID_FIXUP, 0, 0, 0)) {
        fprintf(stdout, "        (cannot keep capabilities across setuid here: %s)\n",
                strerror(errno));
        return 0;
    }
    snprintf(rootfile, sizeof(rootfile), "/tmp/runas_caps_XXXXXX");
    fd = mkstemp(rootfile);
    if (0 > fd) {
        return 1;
    }
    close(fd);
    (void) chmod(rootfile, S_IRUSR | S_IWUSR);
    h.pidfd = -1;
    h.what = H_ROOTFILE;
    pmix_util_runas_timeout = 4 * TIMEOUT;
    rc = pmix_util_run_as(OTHER_UID, OTHER_GID, NULL, 0, 0, helper, &h);
    (void) unlink(rootfile);
    if (0 != rc) {
        fprintf(stdout, "        (the helper read a file only root may, or did not run)\n");
        return 1;
    }
    return 0;
}
#endif

/* the list the helper's groups are made from */
static void test_group_list(void)
{
    const gid_t gids[] = {7, OTHER_GID, 8, 9};
    gid_t out[8];
    size_t n;

    n = pmix_util_runas_groups(OTHER_GID, gids, 4, out, 8);
    report("the helper's groups are the gid, then the others in order, the gid once",
           4 == n && OTHER_GID == out[0] && 7 == out[1] && 8 == out[2] && 9 == out[3]);

    n = pmix_util_runas_groups(OTHER_GID, gids, 4, out, 2);
    report("...as many as fit, the gid first",
           2 == n && OTHER_GID == out[0] && 7 == out[1]);

    n = pmix_util_runas_groups(OTHER_GID, NULL, 0, out, 8);
    report("...and the gid alone when the user has no others",
           1 == n && OTHER_GID == out[0]);
}

/* no strerror() in the helper */
static void test_strerror(void)
{
    const char *in, *out;

    pmix_util_runas_child = true;
    in = PMIX_RUNAS_STRERROR(ENOENT);
    pmix_util_runas_child = false;
    out = PMIX_RUNAS_STRERROR(ENOENT);
    report("PMIX_RUNAS_STRERROR() is empty in the helper and the message outside it",
           NULL != in && '\0' == in[0] && NULL != out && 0 == strcmp(out, strerror(ENOENT)));
}

int main(int argc, char **argv)
{
    (void) argc;
    (void) argv;

    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stdout, "runas_bound: work done as another user is bounded by a timeout\n");
    test_group_list();
    test_strerror();
    run_case("pmix_util_run_as() as ourselves runs the helper in place", self_in_place);
    run_case("pmix_util_run_as_child() as ourselves runs it in a child", self_child);
    run_case("...which is abandoned at the timeout if it never finishes", self_hang_nofd);
    run_case("...and when it was to return a descriptor", self_hang_fd);
    run_case("...whose descriptor comes back", self_opens);
    run_case("...and which has our groups", self_groups);
    run_case("...and in which our signal handlers are not set", self_handlers);
    run_case("...and whose end is noticed while others run", self_many);
    run_case("a helper that fails did not run out of time", failed_not_late);
    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: not running as root, so this process cannot become another user\n");
        fprintf(stdout, "runas_bound: %d passed, %d failed\n", npass, nfail);
        return (0 == nfail) ? 0 : 1;
    }

    run_case("a helper that never finishes is abandoned at the timeout", hang_nofd);
    run_case("...and when it was to return a descriptor", hang_fd);
    run_case("a helper that stops itself is abandoned at the timeout", stop_nofd);
    run_case("...and when it was to return a descriptor", stop_fd);
    run_case("a helper that fails is a failure when SIGCHLD is ignored", fail_ignored);
    run_case("a helper that succeeds is a success when SIGCHLD is ignored", ok_ignored);
    run_case("a helper's descriptor comes back", opens);
    run_case("a helper run without a limit may outlast the timeout", other_unbounded);
    run_case("a user with more groups than setgroups() takes is still served", many_groups);
#if TEST_CAPS
    run_case("a helper keeps no capability its server held across setuid()", caps_kept);
#endif

    fprintf(stdout, "runas_bound: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
