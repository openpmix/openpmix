/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * The paths a server works in, and the report file it writes - see
 * src/mca/ptl/base/ptl_base_tmpdir.c and the report block of
 * ptl_base_listener.c.
 *
 *   - pmix_ptl_base_judge_dir, case by case: who owns a directory, who may
 *     write it, the sticky bit, a user private group, the tmpdir itself
 *   - a server whose tmpdir lies below a directory others may write,
 *     without the sticky bit, will not start; with the sticky bit it does;
 *     as root, one below another user's directory will not, and a tmpdir
 *     of another user's that only they can write is used (Slurm's shape)
 *   - a tmpdir whose path cannot be resolved (a loop of links) is
 *     refused, or passed with warn; one of which only the root exists is
 *     judged by the root
 *   - a report file already there is reused only if it is ours, and is
 *     left 0644 whatever it was or the umask is; as root, another user's
 *     file stops the server and is left as it was
 *   - pmix_ptl_base_open_safe_dir: every directory on the path is judged,
 *     the last included, and a link followed only if root or our own user
 *     owns it
 *   - a server that is not root writes its report file in a directory
 *     others may write, and through a link; as root, neither that
 *     directory, nor one of another user's, nor another user's link is
 *     gone through, unless ptl_base_tmpdir_check says so
 *
 * The cases marked "as root" and "not root" each need a run as that user.
 * Each server runs in a child of its own.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SKIP 77

static int npass = 0;
static int nfail = 0;
static char base[512];
static pmix_server_module_t mymodule = {0};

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

static void test_judge(void)
{
    uid_t me = 1000, other = 4242;

#define J(o, m, last, unm, upg) pmix_ptl_base_judge_dir((o), (m), (last), me, (unm), (upg))
    report("judge: a directory above, root's 0755", PMIX_PTL_DIR_OK == J(0, 0755, false, false, false),
           "refused");
    report("judge: ...our own 0700", PMIX_PTL_DIR_OK == J(me, 0700, false, false, false),
           "refused");
    report("judge: ...another user's 0755, refused",
           PMIX_PTL_DIR_OWNER == J(other, 0755, false, false, false), "taken");
    report("judge: ...one from outside our user namespace, as root's",
           PMIX_PTL_DIR_OK == J(65534, 0755, false, true, false), "refused");
    report("judge: ...root's 0777, refused", PMIX_PTL_DIR_WRITABLE == J(0, 0777, false, false, false),
           "taken");
    report("judge: ...root's 1777, as /tmp", PMIX_PTL_DIR_OK == J(0, 01777, false, false, false),
           "refused");
    report("judge: ...our own 0775, refused",
           PMIX_PTL_DIR_WRITABLE == J(me, 0775, false, false, false), "taken");
    report("judge: ...but with a private group", PMIX_PTL_DIR_OK == J(me, 0775, false, false, true),
           "refused");
    report("judge: ...which does not excuse others writing",
           PMIX_PTL_DIR_WRITABLE == J(me, 0777, false, false, true), "taken");
    report("judge: the tmpdir itself, another user's 0700 - Slurm's",
           PMIX_PTL_DIR_OK == J(other, 0700, true, false, false), "refused");
    report("judge: ...another user's 0770, refused",
           PMIX_PTL_DIR_WRITABLE == J(other, 0770, true, false, false), "taken");
    report("judge: ...another user's 1777, refused: the sticky bit does not make it theirs",
           PMIX_PTL_DIR_WRITABLE == J(other, 01777, true, false, false), "taken");
    report("judge: ...root's 1777, as /tmp itself", PMIX_PTL_DIR_OK == J(0, 01777, true, false, false),
           "refused");
    report("judge: ...root's 0777, refused - an emptyDir needs warn or silent",
           PMIX_PTL_DIR_WRITABLE == J(0, 0777, true, false, false), "taken");
#undef J
}

/* a server in a child with this session tmpdir and report file (NULL:
 * none) - PMIX_SUCCESS if its init succeeded */
static pmix_status_t server_with(const char *tmpdir, const char *repfile, mode_t umsk)
{
    int status;
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (0 == pid) {
        pmix_info_t info[3];
        size_t n = 0;
        pmix_status_t rc;

        umask(umsk);
        PMIX_INFO_LOAD(&info[n++], PMIX_SERVER_TMPDIR, tmpdir, PMIX_STRING);
        PMIX_INFO_LOAD(&info[n++], PMIX_SYSTEM_TMPDIR, tmpdir, PMIX_STRING);
        if (NULL != repfile) {
            PMIX_INFO_LOAD(&info[n++], PMIX_TCP_REPORT_URI, repfile, PMIX_STRING);
        }
        rc = PMIx_server_init(&mymodule, info, n);
        if (PMIX_SUCCESS == rc) {
            /* finalize removes a report file it wrote: keep it to look at */
            if (NULL != repfile) {
                char keep[1100];
                snprintf(keep, sizeof(keep), "%s.kept", repfile);
                if (0 != link(repfile, keep)) {
                    _exit(3);
                }
            }
            PMIx_server_finalize();
            _exit(0);
        }
        _exit(1);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        return PMIX_ERROR;
    }
    return (WIFEXITED(status) && 0 == WEXITSTATUS(status)) ? PMIX_SUCCESS : PMIX_ERROR;
}

static mode_t mode_of(const char *path)
{
    struct stat st;

    return (0 == lstat(path, &st)) ? (st.st_mode & 07777) : 0;
}

static void test_paths(void)
{
    char parent[700], tmpdir[800];

    snprintf(parent, sizeof(parent), "%s/open", base);
    snprintf(tmpdir, sizeof(tmpdir), "%s/t", parent);
    if (0 != mkdir(parent, 0700) || 0 != mkdir(tmpdir, 0700)) {
        report("paths: fixture", 0, strerror(errno));
        return;
    }
    report("a server whose tmpdir is ours, below directories of ours, starts",
           PMIX_SUCCESS == server_with(tmpdir, NULL, 022), "refused");
    chmod(parent, 0777);
    report("one below a directory others may write, without the sticky bit, does not",
           PMIX_SUCCESS != server_with(tmpdir, NULL, 022), "started");
    chmod(parent, 01777);
    report("...and does, with the sticky bit", PMIX_SUCCESS == server_with(tmpdir, NULL, 022),
           "refused");
    chmod(parent, 0700);

    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: a directory above of another user's - not running as root\n");
        fprintf(stdout, "  SKIP: a tmpdir of another user's - not running as root\n");
        return;
    }
    /* root, as Slurm's server is: the parent is root's here */
    chmod(base, 0755);
    chmod(parent, 0755);
    if (0 != chown(parent, 4242, 4242)) {
        report("paths as root: fixture", 0, strerror(errno));
        return;
    }
    report("as root, one below a directory of another user's does not start",
           PMIX_SUCCESS != server_with(tmpdir, NULL, 022), "started");
    if (0 != chown(parent, 0, 0) || 0 != chown(tmpdir, 4242, 4242)) {
        report("paths as root: fixture", 0, strerror(errno));
        return;
    }
    report("...and one whose tmpdir is another user's, that only they can write, does",
           PMIX_SUCCESS == server_with(tmpdir, NULL, 022), "refused");
    if (0 != chown(tmpdir, 0, 0)) {
        fprintf(stderr, "could not restore the tmpdir's owner\n");
    }
}

/* pmix_ptl_base_check_tmpdirs() on one session tmpdir, under one
 * setting, in a child of our own */
static pmix_status_t check_with(const char *tmpdir, const char *setting)
{
    int status;
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (0 == pid) {
        pmix_ptl_base.tmpdir_check = (char *) setting;
        pmix_ptl_base.session_tmpdir = (char *) tmpdir;
        pmix_ptl_base.system_tmpdir = NULL;
        _exit(PMIX_SUCCESS == pmix_ptl_base_check_tmpdirs() ? 0 : 1);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        return PMIX_ERROR;
    }
    return (WIFEXITED(status) && 0 == WEXITSTATUS(status)) ? PMIX_SUCCESS : PMIX_ERROR;
}

static void test_unresolved(void)
{
    char loop[700], tmpdir[800], missing[128];

    snprintf(loop, sizeof(loop), "%s/loop", base);
    snprintf(tmpdir, sizeof(tmpdir), "%s/t", loop);
    if (0 != symlink(loop, loop)) {
        report("unresolved: fixture", 0, strerror(errno));
        return;
    }
    report("a tmpdir whose path is a loop of links is refused",
           PMIX_SUCCESS != check_with(tmpdir, "refuse"), "passed");
    report("...and passed, with warn", PMIX_SUCCESS == check_with(tmpdir, "warn"), "refused");
    /* nothing of it there but the root, which is judged */
    snprintf(missing, sizeof(missing), "/ptltmp-missing-%ld/t", (long) getpid());
    report("a tmpdir of which only the root is there is judged by the root",
           PMIX_SUCCESS == check_with(missing, "refuse"), "refused");
    (void) unlink(loop);
}

static void test_report_file(void)
{
    char tmpdir[700], path[800], kept[900], buf[64];
    const char *body = "not ours\n";
    struct stat st;
    ssize_t n;
    int fd;

    snprintf(tmpdir, sizeof(tmpdir), "%s/rep", base);
    snprintf(path, sizeof(path), "%s/uri.txt", tmpdir);
    snprintf(kept, sizeof(kept), "%s.kept", path);
    if (0 != mkdir(tmpdir, 0700)) {
        report("report file: fixture", 0, strerror(errno));
        return;
    }
    /* ours, left 0666 by an earlier run */
    fd = open(path, O_WRONLY | O_CREAT, 0600);
    if (0 > fd || 0 != fchmod(fd, 0666)) {
        report("report file: fixture", 0, strerror(errno));
        return;
    }
    close(fd);
    report("a report file of ours already there is reused",
           PMIX_SUCCESS == server_with(tmpdir, path, 022), "refused");
    report("...and left 0644", 0644 == mode_of(kept), "another mode");
    unlink(kept);
    unlink(path);

    /* a new one, whatever the umask */
    report("a new report file is written under a umask of 077",
           PMIX_SUCCESS == server_with(tmpdir, path, 077), "refused");
    report("...and is 0644 all the same", 0644 == mode_of(kept), "another mode");
    unlink(kept);
    unlink(path);

    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: a report file of another user's - not running as root\n");
        return;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (0 > fd || (ssize_t) strlen(body) != write(fd, body, strlen(body)) ||
        0 != fchown(fd, 4242, 4242)) {
        report("report file as root: fixture", 0, strerror(errno));
        return;
    }
    close(fd);
    report("a report file of another user's stops the server",
           PMIX_SUCCESS != server_with(tmpdir, path, 022), "started");
    fd = open(path, O_RDONLY);
    n = (0 > fd) ? -1 : read(fd, buf, sizeof(buf) - 1);
    if (0 <= fd) {
        close(fd);
    }
    buf[(0 < n) ? n : 0] = '\0';
    report("...and is left as it was",
           0 == stat(path, &st) && 4242 == st.st_uid && 0 == strcmp(buf, body),
           "changed or removed");
    unlink(path);
}

/* open a directory with pmix_ptl_base_open_safe_dir: whether it opened
 * `want`, or (NULL) refused it naming `named` - or, that NULL too, failed
 * with `err` and judged nothing unsafe */
static bool safe_dir(const char *dir, const char *want, const char *named, int err)
{
    pmix_ptl_unsafe_dir_t bad;
    struct stat a, b;
    size_t len;
    bool ok;
    int fd, e;

    fd = pmix_ptl_base_open_safe_dir(dir, &bad);
    e = errno;
    if (0 > fd) {
        if (NULL != want) {
            fprintf(stderr, "%s: %s (%s: %s)\n", dir, strerror(e), bad.path,
                    (NULL == bad.why) ? "-" : bad.why);
            return false;
        }
        if (NULL == named) {
            return NULL == bad.why && err == e;
        }
        /* the path has its links resolved, so look only at its end */
        len = strlen(named);
        return NULL != bad.why && EPERM == e && len <= strlen(bad.path) &&
               0 == strcmp(bad.path + strlen(bad.path) - len, named);
    }
    ok = (NULL != want && 0 == fstat(fd, &a) && 0 == stat(want, &b) && a.st_dev == b.st_dev &&
          a.st_ino == b.st_ino);
    close(fd);
    return ok;
}

static void test_safe_dir(void)
{
    char top[600], a[700], ab[800], lnk[700], path[900], cwd[PMIX_PATH_MAX];

    snprintf(top, sizeof(top), "%s/safe", base);
    snprintf(a, sizeof(a), "%s/a", top);
    snprintf(ab, sizeof(ab), "%s/b", a);
    snprintf(lnk, sizeof(lnk), "%s/l", top);
    if (0 != mkdir(top, 0700) || 0 != mkdir(a, 0700) || 0 != mkdir(ab, 0700)) {
        report("safe dir: fixture", 0, strerror(errno));
        return;
    }
    report("safe dir: ours, below ours, is opened", safe_dir(ab, ab, NULL, 0), "it is not");
    snprintf(path, sizeof(path), "%s//./b/../b/", a);
    report("safe dir: ...by a path with //, . and ..", safe_dir(path, ab, NULL, 0), "it is not");
    snprintf(path, sizeof(path), "%s/none", ab);
    report("safe dir: one not there is ENOENT, and nothing is unsafe",
           safe_dir(path, NULL, NULL, ENOENT), "it is not");
    if (NULL != getcwd(cwd, sizeof(cwd)) && 0 == chdir(a)) {
        report("safe dir: a relative path", safe_dir("b", ab, NULL, 0), "not opened");
        report("safe dir: the one we are in", safe_dir("", a, NULL, 0), "not opened");
        chmod(top, 0777);
        report("safe dir: ...whose own path is walked", safe_dir("b", NULL, "/safe", 0),
               "it is not");
        chmod(top, 0700);
        if (0 != chdir(cwd)) {
            fprintf(stderr, "could not return to %s\n", cwd);
        }
    }

    chmod(a, 0777);
    report("safe dir: one above that others may write is refused, and named",
           safe_dir(ab, NULL, "/safe/a", 0), "it is not");
    chmod(a, 01777);
    report("safe dir: ...and taken with the sticky bit", safe_dir(ab, ab, NULL, 0), "refused");
    chmod(a, 0700);
    chmod(ab, 0777);
    report("safe dir: the last is judged the same", safe_dir(ab, NULL, "/safe/a/b", 0),
           "it is not");
    chmod(ab, 0700);

    /* links of our own: relative, absolute, up, and in a loop */
    snprintf(path, sizeof(path), "%s/b", lnk);
    if (0 != symlink("a", lnk)) {
        report("safe dir: fixture", 0, strerror(errno));
        return;
    }
    report("safe dir: our link, relative, is followed", safe_dir(path, ab, NULL, 0), "it is not");
    chmod(a, 0777);
    report("safe dir: ...and where it leads is judged", safe_dir(path, NULL, "/safe/a", 0),
           "it is not");
    chmod(a, 0700);
    (void) unlink(lnk);
    if (0 != symlink(a, lnk)) {
        report("safe dir: fixture", 0, strerror(errno));
        return;
    }
    report("safe dir: ...an absolute one", safe_dir(path, ab, NULL, 0), "not followed");
    (void) unlink(lnk);
    if (0 != symlink("a/b/..", lnk)) {
        report("safe dir: fixture", 0, strerror(errno));
        return;
    }
    report("safe dir: ...one with .. in it", safe_dir(path, ab, NULL, 0), "not followed");
    (void) unlink(lnk);
    if (0 != symlink("l", lnk)) {
        report("safe dir: fixture", 0, strerror(errno));
        return;
    }
    report("safe dir: a loop of links is ELOOP", safe_dir(path, NULL, NULL, ELOOP), "it is not");
    (void) unlink(lnk);

    if (0 != geteuid()) {
        fprintf(stdout, "  SKIP: another user's directory or link - not running as root\n");
        return;
    }
    if (0 != symlink("a", lnk) || 0 != lchown(lnk, 4242, 4242)) {
        report("safe dir as root: fixture", 0, strerror(errno));
        return;
    }
    report("safe dir: as root, another user's link is not followed",
           safe_dir(path, NULL, "/safe/l", 0), "it is");
    (void) unlink(lnk);
    if (0 != chown(ab, 4242, 4242)) {
        report("safe dir as root: fixture", 0, strerror(errno));
        return;
    }
    report("safe dir: ...nor another user's directory taken, as the last",
           safe_dir(ab, NULL, "/safe/a/b", 0), "it is");
}

/* a server reporting to `path`, whether its init succeeded and, if so,
 * wrote it. `real` is the same file by a path of its own */
static bool reports_to(const char *tmpdir, const char *path, const char *real)
{
    char kept[1100], kreal[1100];
    bool ok;

    snprintf(kept, sizeof(kept), "%s.kept", path);
    snprintf(kreal, sizeof(kreal), "%s.kept", real);
    ok = (PMIX_SUCCESS == server_with(tmpdir, path, 022) && 0644 == mode_of(kreal));
    (void) unlink(kept);
    return ok;
}

static void test_report_dir(void)
{
    char tmpdir[600], dir[600], lnk[600], path[700], lpath[700];
    struct stat st;

    snprintf(tmpdir, sizeof(tmpdir), "%s/rt", base);
    snprintf(dir, sizeof(dir), "%s/rd", base);
    snprintf(lnk, sizeof(lnk), "%s/rl", base);
    snprintf(path, sizeof(path), "%s/uri", dir);
    snprintf(lpath, sizeof(lpath), "%s/uri", lnk);
    if (0 != mkdir(tmpdir, 0700) || 0 != mkdir(dir, 0700) || 0 != symlink("rd", lnk)) {
        report("report dir: fixture", 0, strerror(errno));
        return;
    }
    report("a report file in our own directory is written", reports_to(tmpdir, path, path),
           "it is not");
    report("...and through a link of our own", reports_to(tmpdir, lpath, path), "it is not");

    chmod(dir, 0777);
    if (0 != geteuid()) {
        report("not root: ...in a directory others may write", reports_to(tmpdir, path, path),
               "it is not");
        report("not root: ...and there through a link", reports_to(tmpdir, lpath, path),
               "it is not");
        chmod(dir, 0770);
        report("not root: ...in one its group may write", reports_to(tmpdir, path, path),
               "it is not");
        chmod(dir, 0700);
        fprintf(stdout, "  SKIP: the directories a root server reports in - not running as root\n");
        return;
    }
    report("as root, one in a directory others may write stops the server",
           PMIX_SUCCESS != server_with(tmpdir, path, 022), "started");
    report("...and is not made", 0 != lstat(path, &st) && ENOENT == errno, "it is there");
    setenv("PMIX_MCA_ptl_base_tmpdir_check", "warn", 1);
    report("...but is written with ptl_base_tmpdir_check=warn", reports_to(tmpdir, path, path),
           "it is not");
    setenv("PMIX_MCA_ptl_base_tmpdir_check", "silent", 1);
    report("...and with silent", reports_to(tmpdir, path, path), "it is not");
    unsetenv("PMIX_MCA_ptl_base_tmpdir_check");
    chmod(dir, 01777);
    report("...and in one with the sticky bit", reports_to(tmpdir, path, path), "it is not");
    chmod(dir, 0755);

    if (0 != lchown(lnk, 4242, 4242)) {
        report("report dir as root: fixture", 0, strerror(errno));
        return;
    }
    report("as root, one through another user's link stops the server",
           PMIX_SUCCESS != server_with(tmpdir, lpath, 022), "started");
    report("...and is not made where the link leads", 0 != lstat(path, &st) && ENOENT == errno,
           "it is there");
    if (0 != chown(dir, 4242, 4242)) {
        report("report dir as root: fixture", 0, strerror(errno));
        return;
    }
    report("as root, one in another user's directory stops the server",
           PMIX_SUCCESS != server_with(tmpdir, path, 022), "started");
    report("...and is not made", 0 != lstat(path, &st) && ENOENT == errno, "it is there");
}

int main(void)
{
    const char *tmp = getenv("TMPDIR");
    char cmd[600];

    fprintf(stdout, "\n=== a server's paths, and its report file ===\n\n");
    snprintf(base, sizeof(base), "%s/ptltmp.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(base)) {
        fprintf(stdout, "no scratch directory - skipping\n");
        return SKIP;
    }
    if (60 < strlen(base)) {
        fprintf(stdout, "the scratch directory's path is too long for a socket - skipping\n");
        rmdir(base);
        return SKIP;
    }
    setenv("PMIX_MCA_mca_base_param_files", "none", 1);

    test_judge();
    test_paths();
    test_unresolved();
    test_report_file();
    test_safe_dir();
    test_report_dir();

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
    if (0 != system(cmd)) {
        fprintf(stderr, "could not remove %s\n", base);
    }
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
