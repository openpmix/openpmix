/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for reclaiming a stale rendezvous file.
 *
 * A server taking the scheduler role drops a "pmix.sched.<host>" contact
 * file in the system tmpdir so others can find it, and removes it again
 * when it finalizes. A server that is killed or that crashes therefore
 * leaves its file behind - and the listener setup used to treat any
 * pre-existing file as fatal, so the next scheduler could not start until
 * someone deleted the orphan by hand. Worse, the failure surfaced as
 * "the listener thread failed to start", which points at sockets rather
 * than at a leftover file.
 *
 * The file records the pid of the process that wrote it, so a leftover
 * can be told from a file belonging to a running server. These tests pin
 * that boundary: a file whose owner is gone (or that carries no usable
 * pid at all, as happens when its creator died partway thru writing it)
 * must be reclaimed, while a file whose owner is still alive must be left
 * untouched and must still fail the init. A file whose writer holds the
 * lock beside it is in use whatever its pid says.
 *
 * Each case runs in a forked child because PMIx_server_init() can only be
 * meaningfully called once per process. The "crashed predecessor" case
 * relies on that too: the child _exit()s without finalizing, which is
 * precisely how a real orphan is created.
 *
 * Every server here makes its socket beneath the tmpdir it is given, and
 * a tmpdir too long for a socket's path fails its init for that reason
 * alone - which says nothing about rendezvous files. So a child whose
 * socket would not fit says so instead of trying, and the program skips;
 * the symlink case, whose name is longer than the rest, skips by itself.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/mca/ptl/base/base.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* child exit codes */
#define CHILD_OK       0 /* init succeeded */
#define CHILD_INITFAIL 1 /* init failed */
#define CHILD_NOTMADE  2 /* init succeeded, but not everything was made */
#define CHILD_TOOLONG  3 /* the tmpdir cannot hold the server's socket */

#define SCHED_PREFIX "pmix.sched."

static int npass = 0;
static int nfail = 0;
static char tmpdir[PMIX_PATH_MAX];
static char moveddir[PMIX_PATH_MAX + 8];
/* the name of the rendezvous file within its directory, once known */
static const char *schedname = NULL;
/* the cases in which the server makes its directories itself: 1 moves
 * them all away, 2 puts another directory at the system tmpdir's name */
static int made_case = 0;
/* set by a case that points the server at a longer tmpdir than the
 * rest, and so handles CHILD_TOOLONG itself */
static bool may_be_too_long = false;
/* set by a case that looks at a running server's files: the child says
 * on hold_ready that it is up, and reads from hold_go whether to finalize
 * ('f') or to go without (anything else) */
static int hold_ready = -1;
static int hold_go = -1;

static void cleanup(void);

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

/* return the path of the scheduler rendezvous file in our tmpdir, or
 * NULL if none is there. Caller must free the returned string */
static char *sched_file(void)
{
    DIR *dp;
    struct dirent *entry;
    char *path = NULL;

    dp = opendir(tmpdir);
    if (NULL == dp) {
        return NULL;
    }
    while (NULL != (entry = readdir(dp))) {
        if (0 == strncmp(entry->d_name, SCHED_PREFIX, strlen(SCHED_PREFIX))) {
            if (0 > asprintf(&path, "%s/%s", tmpdir, entry->d_name)) {
                path = NULL;
            }
            break;
        }
    }
    closedir(dp);
    return path;
}

/* drop a rendezvous file that claims to be owned by the given pid. The
 * layout matches what the listener writes: uri, version, pid, uid:gid,
 * and a timestamp, one per line */
static void plant_file(const char *path, pid_t owner, bool truncated)
{
    FILE *fp;

    fp = fopen(path, "w");
    if (NULL == fp) {
        return;
    }
    if (!truncated) {
        fprintf(fp, "testns.0;tcp4://127.0.0.1:1\n%s\n%lu\n%lu:%lu\nsome time\n", PMIX_VERSION,
                (unsigned long) owner, (unsigned long) getuid(), (unsigned long) getgid());
    } else {
        /* the creator died before it got as far as the pid */
        fprintf(fp, "testns.0;tcp4://127.0.0.1:1\n");
    }
    fclose(fp);
}

/* the same layout, with the pid line given verbatim */
static void plant_file_pid(const char *path, const char *pidline)
{
    FILE *fp;

    fp = fopen(path, "w");
    if (NULL == fp) {
        return;
    }
    fprintf(fp, "testns.0;tcp4://127.0.0.1:1\n%s\n%s\n%lu:%lu\nsome time\n", PMIX_VERSION,
            pidline, (unsigned long) getuid(), (unsigned long) getgid());
    fclose(fp);
}

/* a pid no process has: a child that has exited and been reaped */
static pid_t reaped(void)
{
    pid_t pid = fork();
    int st;

    if (0 == pid) {
        _exit(0);
    }
    if (0 < pid) {
        (void) waitpid(pid, &st, 0);
    }
    return pid;
}

static bool file_exists(const char *path)
{
    struct stat buf;

    return (0 == stat(path, &buf));
}

/* the names in a directory, but for those listed in keep, joined by
 * spaces - or NULL if there are none. A directory that is not there says
 * so. Caller must free the result */
static char *leftovers(const char *dir, const char *const keep[])
{
    DIR *dp;
    struct dirent *entry;
    char *list = NULL, *tmp;
    size_t n;
    bool kept;

    dp = opendir(dir);
    if (NULL == dp) {
        return strdup("(the directory is gone)");
    }
    while (NULL != (entry = readdir(dp))) {
        if (0 == strcmp(entry->d_name, ".") || 0 == strcmp(entry->d_name, "..")) {
            continue;
        }
        kept = false;
        for (n = 0; NULL != keep && NULL != keep[n]; n++) {
            if (0 == strcmp(entry->d_name, keep[n])) {
                kept = true;
            }
        }
        if (kept) {
            continue;
        }
        if (0 > asprintf(&tmp, "%s%s%s", (NULL == list) ? "" : list,
                         (NULL == list) ? "" : " ", entry->d_name)) {
            break;
        }
        free(list);
        list = tmp;
    }
    closedir(dp);
    return list;
}

/* every entry below dir that is not a directory, by its path from dir -
 * NULL when there is none. The rendezvous tree's directories
 * (<host>/<kind>/.lock) are kept when the server finalizes, as the
 * pmix-user directory they are in is; what must go is every file */
static char *files_below(const char *dir, const char *rel)
{
    DIR *dp;
    struct dirent *entry;
    struct stat st;
    char path[PMIX_PATH_MAX * 2], sub[PMIX_PATH_MAX];
    char *list = NULL, *more, *tmp;

    snprintf(path, sizeof(path), "%s%s%s", dir, ('\0' == rel[0]) ? "" : "/", rel);
    dp = opendir(path);
    if (NULL == dp) {
        return NULL;
    }
    while (NULL != (entry = readdir(dp))) {
        if (0 == strcmp(entry->d_name, ".") || 0 == strcmp(entry->d_name, "..")) {
            continue;
        }
        snprintf(sub, sizeof(sub), "%s%s%s", rel, ('\0' == rel[0]) ? "" : "/", entry->d_name);
        snprintf(path, sizeof(path), "%s/%s", dir, sub);
        if (0 == lstat(path, &st) && S_ISDIR(st.st_mode)) {
            more = files_below(dir, sub);
        } else {
            more = strdup(sub);
        }
        if (NULL == more) {
            continue;
        }
        if (0 > asprintf(&tmp, "%s%s%s", (NULL == list) ? "" : list,
                         (NULL == list) ? "" : " ", more)) {
            free(more);
            break;
        }
        free(more);
        free(list);
        list = tmp;
    }
    closedir(dp);
    return list;
}

/* whether a directory holds an entry whose name starts with prefix */
static bool has_entry(const char *dir, const char *prefix)
{
    DIR *dp;
    struct dirent *entry;
    bool found = false;

    dp = opendir(dir);
    if (NULL == dp) {
        return false;
    }
    while (!found && NULL != (entry = readdir(dp))) {
        found = (0 == strncmp(entry->d_name, prefix, strlen(prefix)));
    }
    closedir(dp);
    return found;
}

/* The name of the server's topology file in dir - "hwloc.<pid>.<random>.sm"
 * - written to out; false if there is none */
static bool topo_file_in(const char *dir, char *out, size_t len)
{
    DIR *dp;
    struct dirent *entry;
    bool found = false;
    size_t n;

    dp = opendir(dir);
    if (NULL == dp) {
        return false;
    }
    while (!found && NULL != (entry = readdir(dp))) {
        n = strlen(entry->d_name);
        if (0 == strncmp(entry->d_name, "hwloc.", 6) && 3 < n && n < len &&
            0 == strcmp(entry->d_name + n - 3, ".sm")) {
            memcpy(out, entry->d_name, n + 1);
            found = true;
        }
    }
    closedir(dp);
    return found;
}

/* write a file holding a line, so it is not empty */
static void plant_line(const char *dir, const char *name)
{
    char path[PMIX_PATH_MAX * 2];
    FILE *fp;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    fp = fopen(path, "w");
    if (NULL != fp) {
        fprintf(fp, "not the server's\n");
        fclose(fp);
    }
}

/* attempt an init as the scheduler. If "clean" is false, we exit without
 * finalizing so our rendezvous file is left behind - i.e., we stand in
 * for a server that was killed */
static void child(bool clean)
{
    pmix_info_t info[2];
    size_t ninfo = 1;
    pmix_status_t rc;

    /* ptl/usock makes the socket at <tmpdir>/pmix-XXXXXX/pmix-<pid>, and
     * refuses a path that does not fit in a sockaddr_un. That failure is
     * about the tmpdir's length and nothing this program tests, so say
     * so rather than report it as the init failing */
    {
        struct sockaddr_un addr;
        const char *dir = getenv("PMIX_SERVER_TMPDIR");
        size_t len;

        len = strlen(NULL == dir ? tmpdir : dir) + strlen("/pmix-XXXXXX/pmix-") +
              (size_t) snprintf(NULL, 0, "%lu", (unsigned long) getpid());
        if (sizeof(addr.sun_path) <= len) {
            _exit(CHILD_TOOLONG);
        }
    }

    /* a case that stalls - e.g., on opening a FIFO - fails rather
     * than hanging the test suite */
    alarm(60);
    PMIX_INFO_LOAD(&info[0], PMIX_SERVER_SCHEDULER, NULL, PMIX_BOOL);
    if (NULL != schedname) {
        /* so the server writes its topology file too, where the platform can */
        PMIX_INFO_LOAD(&info[1], PMIX_SERVER_SHARE_TOPOLOGY, NULL, PMIX_BOOL);
        ninfo = 2;
    }
    rc = PMIx_server_init(&mymodule, info, ninfo);
    PMIX_INFO_DESTRUCT(&info[0]);
    if (2 == ninfo) {
        PMIX_INFO_DESTRUCT(&info[1]);
    }

    if (PMIX_SUCCESS != rc) {
        _exit(CHILD_INITFAIL);
    }
    if (0 <= hold_ready) {
        char c = 'r';

        if (1 != write(hold_ready, &c, 1) || 1 != read(hold_go, &c, 1) || 'f' != c) {
            _exit(CHILD_OK);
        }
    }
    if (!clean) {
        _exit(CHILD_OK);
    }
    if (2 == made_case) {
        char dir[PMIX_PATH_MAX * 2], old[PMIX_PATH_MAX * 2];

        snprintf(dir, sizeof(dir), "%s/my", tmpdir);
        snprintf(old, sizeof(old), "%s/my.old", tmpdir);
        if (0 != rename(dir, old) || 0 != mkdir(dir, 0700)) {
            _exit(CHILD_INITFAIL);
        }
        plant_line(dir, "decoy");
    } else if (1 == made_case) {
        char dir[PMIX_PATH_MAX * 2];

        /* everything the case is about was made: the socket's
         * directory, the report file, the rendezvous file and the
         * system one */
        snprintf(dir, sizeof(dir), "%s/uri", tmpdir);
        if (!has_entry(tmpdir, "pmix-") || !file_exists(dir)) {
            _exit(CHILD_NOTMADE);
        }
        snprintf(dir, sizeof(dir), "%s/mr/rndz", tmpdir);
        if (!file_exists(dir)) {
            _exit(CHILD_NOTMADE);
        }
        snprintf(dir, sizeof(dir), "%s/my", tmpdir);
        if (!has_entry(dir, SCHED_PREFIX)) {
            _exit(CHILD_NOTMADE);
        }
        /* another server's file in the rendezvous directory this one
         * made. Then the whole tree moves away */
        snprintf(dir, sizeof(dir), "%s/mr", tmpdir);
        plant_line(dir, "other");
        if (0 != rename(tmpdir, moveddir)) {
            _exit(CHILD_INITFAIL);
        }
    }
    if (NULL != schedname) {
        /* move the directory away and put a decoy at the old name, so
         * finalize can only get the right file by removing it from the
         * directory it was created in */
        char decoy[PMIX_PATH_MAX * 2], topo[128];
        FILE *fp;
        bool had_hwloc;

        /* the server's shmem topology, where this platform makes one, is
         * in the same directory and is owed the same treatment */
        had_hwloc = topo_file_in(tmpdir, topo, sizeof(topo));
        if (0 != rename(tmpdir, moveddir) || 0 != mkdir(tmpdir, 0700)) {
            _exit(CHILD_INITFAIL);
        }
        snprintf(decoy, sizeof(decoy), "%s/%s", tmpdir, schedname);
        fp = fopen(decoy, "w");
        if (NULL != fp) {
            fprintf(fp, "decoy\n");
            fclose(fp);
        }
        if (had_hwloc) {
            snprintf(decoy, sizeof(decoy), "%s/%s", tmpdir, topo);
            fp = fopen(decoy, "w");
            if (NULL != fp) {
                fprintf(fp, "decoy\n");
                fclose(fp);
            }
            /* tell the case its name */
            snprintf(decoy, sizeof(decoy), "%s/had-hwloc", moveddir);
            fp = fopen(decoy, "w");
            if (NULL != fp) {
                fprintf(fp, "%s\n", topo);
                fclose(fp);
            }
        }
    }
    PMIx_server_finalize();
    _exit(CHILD_OK);
}

/* fork a child to attempt the init and return its exit code, or -1 if
 * it did not exit normally */
static int run_child(bool clean)
{
    pid_t pid;
    int status;

    fflush(stdout);
    fflush(stderr);

    pid = fork();
    if (0 > pid) {
        return -1;
    }
    if (0 == pid) {
        child(clean);
        /* not reached */
        _exit(CHILD_INITFAIL);
    }
    if (pid != waitpid(pid, &status, 0)) {
        return -1;
    }
    if (!WIFEXITED(status)) {
        return -1;
    }
    if (CHILD_TOOLONG == WEXITSTATUS(status) && !may_be_too_long) {
        /* the base tmpdir itself, so nothing further can run. A skip
         * status would hide a case that already failed */
        fprintf(stdout, "  SKIP: %s is too long to hold a server's socket - "
                        "set TMPDIR to a shorter directory\n", tmpdir);
        cleanup();
        fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
        exit((0 < nfail) ? 1 : 77);
    }
    return WEXITSTATUS(status);
}

/* The value of a rendezvous file's lock line, or NULL if it has none */
static char *lock_value(const char *path)
{
    char line[1024], *value = NULL;
    FILE *fp = fopen(path, "r");

    if (NULL == fp) {
        return NULL;
    }
    while (NULL == value && NULL != fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\n")] = '\0';
        if (0 == strncmp(line, PMIX_PTL_LOCK_TAG, strlen(PMIX_PTL_LOCK_TAG))) {
            value = strdup(line + strlen(PMIX_PTL_LOCK_TAG));
        }
    }
    fclose(fp);
    return value;
}

/* What a reader makes of the lock a rendezvous file names */
static pmix_ptl_lock_state_t file_lock_state(const char *path)
{
    pmix_ptl_lock_state_t state = PMIX_PTL_LOCK_UNKNOWN;
    struct stat st;
    char *value = lock_value(path);

    if (NULL != value && 0 == stat(path, &st)) {
        state = pmix_ptl_base_lock_state(AT_FDCWD, path, st.st_uid, value);
    }
    free(value);
    return state;
}

/* Something the server may not use at the name of the lock beside its
 * rendezvous file - here a directory, as another user's file would be in
 * a tmpdir others share. The server takes a lock of a name of its own,
 * which the file names, and a reader finds it held while the server runs
 * and gone once it has gone; the next server takes the file, and removes
 * its own lock at finalize, leaving what was at the name */
static void case_lock_elsewhere(const char *path)
{
    const char *base = strrchr(path, '/') + 1;
    char lname[PMIX_PATH_MAX + 16], prefix[PMIX_PATH_MAX], bad[PMIX_PATH_MAX + 64];
    char *value, go;
    int ready[2], gofd[2], status;
    pid_t pid;
    bool started;

    snprintf(lname, sizeof(lname), "%.*s.%s.lock", (int) (base - path), path, base);
    snprintf(prefix, sizeof(prefix), ".%s.lock.", base);
    unlink(path);
    if (0 != mkdir(lname, 0700)) {
        report("a lock name taken: setup", 0, strerror(errno));
        return;
    }
    if (0 != pipe(ready) || 0 != pipe(gofd)) {
        report("a lock name taken: setup", 0, strerror(errno));
        rmdir(lname);
        return;
    }
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (0 == pid) {
        close(ready[0]);
        close(gofd[1]);
        hold_ready = ready[1];
        hold_go = gofd[0];
        child(true);
        _exit(CHILD_INITFAIL);
    }
    close(ready[1]);
    close(gofd[0]);
    started = (0 < pid && 1 == read(ready[0], &go, 1));
    report("a server starts though a file it may not use is at its lock's name", started,
           "init failed");
    if (started) {
        value = lock_value(path);
        report("...its file names a lock of a name of its own",
               NULL != value &&
                   0 == strncmp(value, PMIX_PTL_LOCK_FLOCK_AT, strlen(PMIX_PTL_LOCK_FLOCK_AT)) &&
                   0 == strncmp(value + strlen(PMIX_PTL_LOCK_FLOCK_AT), prefix, strlen(prefix)) &&
                   pmix_ptl_base_lock_alt_ok(path, value + strlen(PMIX_PTL_LOCK_FLOCK_AT)),
               (NULL == value) ? "no lock line" : value);
        free(value);
        report("...which a reader finds held while the server runs",
               PMIX_PTL_LOCK_HELD == file_lock_state(path), "not held");
        /* the file at the usual name goes: another server now takes the
         * usual lock, which says nothing of the running one's. Here the
         * running server's pid refuses its file too; from another pid
         * namespace only the lock would - see case_held_elsewhere */
        rmdir(lname);
        report("a server taking the usual lock refuses a running one's file whose lock has "
               "a name of its own",
               CHILD_INITFAIL == run_child(true), "init should have failed");
        report("...and leaves the file", file_exists(path), "file was removed");
        if (0 != mkdir(lname, 0700)) {
            report("a lock name taken: setup again", 0, strerror(errno));
        }
    }
    /* gone without finalizing, as a server that is killed */
    go = 'k';
    if (1 != write(gofd[1], &go, 1)) {
        report("a lock name taken: telling the server to go", 0, strerror(errno));
    }
    close(gofd[1]);
    close(ready[0]);
    if (0 < pid) {
        (void) waitpid(pid, &status, 0);
    }
    if (started) {
        report("...and gone once the server is", PMIX_PTL_LOCK_GONE == file_lock_state(path),
               "not gone");
        report("the next server takes the file", CHILD_OK == run_child(true), "init failed");
        report("...and at finalize removes the file and its own lock",
               !file_exists(path) && !has_entry(tmpdir, prefix), "something left");
    }
    {
        struct stat st;

        report("...leaving what was at the lock's name", 0 == stat(lname, &st) &&
               S_ISDIR(st.st_mode), "removed");
    }
    rmdir(lname);
    /* a reader takes only a name a server could have chosen for this
     * file: beside it, with the file's own name in it */
    snprintf(bad, sizeof(bad), "%s0123456789abcdef", prefix);
    report("a lock of a name of its own: the name a server chooses is taken",
           pmix_ptl_base_lock_alt_ok(path, bad), bad);
    snprintf(bad, sizeof(bad), "%s0123456789abcde", prefix);
    report("...one digit short is not", !pmix_ptl_base_lock_alt_ok(path, bad), bad);
    snprintf(bad, sizeof(bad), "%s0123456789abcdef0", prefix);
    report("...nor one digit long", !pmix_ptl_base_lock_alt_ok(path, bad), bad);
    snprintf(bad, sizeof(bad), "%s0123456789ABCDEF", prefix);
    report("...nor upper-case digits", !pmix_ptl_base_lock_alt_ok(path, bad), bad);
    snprintf(bad, sizeof(bad), "../%s0123456789abcdef", prefix);
    report("...nor one in another directory", !pmix_ptl_base_lock_alt_ok(path, bad), bad);
    report("...nor another file's",
           !pmix_ptl_base_lock_alt_ok(path, ".pmix.other.lock.0123456789abcdef"), "taken");
    report("...and a reader takes no lock line naming one that is not",
           PMIX_PTL_LOCK_UNKNOWN == pmix_ptl_base_lock_state(AT_FDCWD, path, getuid(),
                                                             PMIX_PTL_LOCK_FLOCK_AT "../x"),
           "taken");
}

/* A file whose lock has a name of its own that something holds, and whose
 * pid is gone - as a server's in another pid namespace looks. A server
 * starting at the name takes the usual lock, which says nothing of that
 * one: the file is in use, and kept */
static void case_held_elsewhere(const char *path)
{
    const char *base = strrchr(path, '/') + 1;
    char alt[PMIX_PATH_MAX], apath[PMIX_PATH_MAX * 2];
    FILE *fp;
    int lockfd;

    snprintf(alt, sizeof(alt), ".%s.lock.0123456789abcdef", base);
    snprintf(apath, sizeof(apath), "%.*s%s", (int) (base - path), path, alt);
    fp = fopen(path, "w");
    if (NULL == fp) {
        report("a lock held under its own name: setup", 0, strerror(errno));
        return;
    }
    fprintf(fp, "testns.0;tcp4://127.0.0.1:1\n%s\n%lu\n%lu:%lu\nsome time\n%s%s%s\n",
            PMIX_VERSION, (unsigned long) reaped(), (unsigned long) getuid(),
            (unsigned long) getgid(), PMIX_PTL_LOCK_TAG, PMIX_PTL_LOCK_FLOCK_AT, alt);
    fclose(fp);
    lockfd = open(apath, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (0 > lockfd || 0 != flock(lockfd, LOCK_EX | LOCK_NB)) {
        report("a lock held under its own name: setup", 0, "could not lock it");
    } else {
        report("a file whose lock under a name of its own is held is in use, though its pid "
               "is gone",
               CHILD_INITFAIL == run_child(true), "init should have failed");
        report("...and is preserved", file_exists(path), "file was removed");
    }
    if (0 <= lockfd) {
        close(lockfd);
    }
    /* and with nothing holding it, the file is stale, and goes with its
     * lock */
    report("...and once nothing holds it, is reclaimed", CHILD_OK == run_child(true),
           "init failed");
    report("...its lock with it", !file_exists(apath), "lock file left");
    unlink(path);
    unlink(apath);
}

/* remove what the servers we killed left in the tmpdir: the directories
 * their sockets are in */
static void clear_killed(void)
{
    char cmd[PMIX_PATH_MAX * 2];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'/pmix-*", tmpdir);
    if (0 != system(cmd)) {
        fprintf(stderr, "could not clear %s\n", tmpdir);
    }
}

/* remove everything we (or a server we started) left in the tmpdir */
static void cleanup(void)
{
    char cmd[PMIX_PATH_MAX * 2];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (0 != system(cmd)) {
        fprintf(stderr, "could not remove %s\n", tmpdir);
    }
}

int main(void)
{
    const char *base;
    char *path = NULL;
    char lname[PMIX_PATH_MAX + 16];
    FILE *fp;
    int rc, held, lockfd;

    fprintf(stdout, "Stale rendezvous file handling\n");

    /* work in a directory of our own so we cannot disturb - or be
     * disturbed by - anything else on this node */
    base = getenv("TMPDIR");
    if (NULL == base) {
        base = "/tmp";
    }
    snprintf(tmpdir, sizeof(tmpdir), "%s/pmix-rndz-XXXXXX", base);
    if (NULL == mkdtemp(tmpdir)) {
        fprintf(stderr, "could not create a temporary directory\n");
        return 1;
    }
    setenv("PMIX_SYSTEM_TMPDIR", tmpdir, 1);
    setenv("PMIX_SERVER_TMPDIR", tmpdir, 1);

    /* a scheduler must be able to start in a clean directory, and must
     * leave its rendezvous file behind if it does not finalize */
    rc = run_child(false);
    if (CHILD_OK != rc) {
        report("scheduler starts in a clean tmpdir", 0, "init failed");
        cleanup();
        fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
        return 1;
    }
    report("scheduler starts in a clean tmpdir", 1, NULL);

    path = sched_file();
    if (NULL == path) {
        report("killed scheduler leaves its file behind", 0, "no rendezvous file found");
        cleanup();
        fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
        return 1;
    }
    report("killed scheduler leaves its file behind", 1, NULL);

    /* the file names a pid that is now gone, so the next scheduler must
     * reclaim it instead of refusing to start */
    rc = run_child(true);
    report("stale file is reclaimed", CHILD_OK == rc, "init failed");
    /* and having created the file itself, that scheduler must have
     * removed it when it finalized */
    report("reclaimed file is removed at finalize", !file_exists(path), "file still present");

    /* a file naming a live process belongs to somebody else - refuse to
     * start, and leave the file alone. Our own pid serves as the live
     * owner: the child that reads it runs under a different pid, so it
     * has no reason to believe the file is its own */
    plant_file(path, getpid(), false);
    rc = run_child(true);
    report("live owner is not disturbed", CHILD_INITFAIL == rc, "init should have failed");
    report("live owner's file is preserved", file_exists(path), "file was removed");
    unlink(path);

    /* a file whose writer says it holds the lock beside it: one something
     * holds is in use, whatever its pid - which from another pid
     * namespace says nothing; one nothing holds is judged by its pid as
     * before, since a lock file can be removed from under a running
     * server - taken when the pid is gone, kept when it runs */
    for (held = 0; held < 3; held++) {
        fp = fopen(path, "w");
        if (NULL == fp) {
            report("a locked file: setup", 0, "could not write it");
            break;
        }
        fprintf(fp, "testns.0;tcp4://127.0.0.1:1\n%s\n%lu\n%lu:%lu\nsome time\nlock:flock\n",
                PMIX_VERSION, (unsigned long) ((2 == held) ? getpid() : reaped()),
                (unsigned long) getuid(), (unsigned long) getgid());
        fclose(fp);
        snprintf(lname, sizeof(lname), "%.*s.%s.lock", (int) (strrchr(path, '/') + 1 - path),
                 path, strrchr(path, '/') + 1);
        lockfd = open(lname, O_RDWR | O_CREAT, 0600);
        if (0 > lockfd || (0 == held && 0 != flock(lockfd, LOCK_EX | LOCK_NB))) {
            report("a locked file: setup", 0, "could not lock it");
            break;
        }
        if (0 != held) {
            close(lockfd);
        }
        rc = run_child(true);
        if (0 == held) {
            report("a file whose lock is held is not reclaimed, though its pid is gone",
                   CHILD_INITFAIL == rc,
                   "init should have failed");
            report("...and is preserved", file_exists(path), "file was removed");
            close(lockfd);
        } else if (1 == held) {
            report("a file whose lock nothing holds, and whose pid is gone, is reclaimed",
                   CHILD_OK == rc, "init failed");
        } else {
            report("...but not one whose pid runs", CHILD_INITFAIL == rc,
                   "init should have failed");
        }
        unlink(path);
        unlink(lname);
    }

    /* a name whose lock another server holds is that server's, whether
     * its file is there yet or not */
    snprintf(lname, sizeof(lname), "%.*s.%s.lock", (int) (strrchr(path, '/') + 1 - path), path,
             strrchr(path, '/') + 1);
    lockfd = open(lname, O_RDWR | O_CREAT, 0600);
    if (0 > lockfd || 0 != flock(lockfd, LOCK_EX | LOCK_NB)) {
        report("a held name: setup", 0, "could not lock it");
    } else {
        unlink(path);
        rc = run_child(true);
        report("a name whose lock another server holds is refused", CHILD_INITFAIL == rc,
               "init should have failed");
    }
    if (0 <= lockfd) {
        close(lockfd);
    }
    unlink(lname);

    /* and a file whose lock is held is in use though the name's lock
     * cannot be taken for another reason - here, a lock file only its
     * owner may read, which the next server opens to lock and cannot -
     * whatever its pid says */
    fp = fopen(path, "w");
    if (NULL != fp) {
        fprintf(fp, "testns.0;tcp4://127.0.0.1:1\n%s\n%lu\n%lu:%lu\nsome time\nlock:flock\n",
                PMIX_VERSION, (unsigned long) reaped(), (unsigned long) getuid(),
                (unsigned long) getgid());
        fclose(fp);
        lockfd = open(lname, O_RDONLY | O_CREAT, 0400);
        if (0 > lockfd || 0 != flock(lockfd, LOCK_EX | LOCK_NB)) {
            report("a read-only lock: setup", 0, "could not lock it");
        } else {
            rc = run_child(true);
            report("a file whose lock is held is in use, whatever takes the name",
                   CHILD_INITFAIL == rc, "init should have failed");
            report("...and is preserved", file_exists(path), "file was removed");
        }
        if (0 <= lockfd) {
            close(lockfd);
        }
        unlink(path);
        unlink(lname);
    }

    case_lock_elsewhere(path);
    case_held_elsewhere(path);

    /* a file that was never completely written names no owner at all,
     * so it too must be reclaimed */
    plant_file(path, 0, true);
    rc = run_child(true);
    report("truncated file is reclaimed", CHILD_OK == rc, "init failed");

    /* likewise a file whose pid line is unusable */
    plant_file(path, 0, false);
    rc = run_child(true);
    report("file with no usable pid is reclaimed", CHILD_OK == rc, "init failed");

    /* a pid too wide for a pid_t names no process. 4294967295 narrows to
     * -1, and kill(-1, 0) asks about every process we may signal - so it
     * always answered that the file had a live owner, and a scheduler
     * refused to start over a garbage line */
    plant_file_pid(path, "4294967295");
    rc = run_child(true);
    report("file whose pid does not fit a pid_t is reclaimed", CHILD_OK == rc, "init failed");

    /* something other than a regular file at the name - here a FIFO,
     * whose open would block until a writer came along - is not a file
     * we wrote, and must be reclaimed without stalling the server */
    unlink(path);
    if (0 == mkfifo(path, 0600)) {
        rc = run_child(true);
        report("FIFO at the name is reclaimed", CHILD_OK == rc, "init failed or stalled");
        unlink(path);
    }

    /* A tmpdir others may write, without the sticky bit, is one another
     * user could swap the server's directories in: refused by default.
     * A container's own such volume - a Kubernetes emptyDir at /tmp, root's
     * 0777 - is a normal place for a containerized server to work, which
     * ptl_base_tmpdir_check=warn or =silent allows. Ours at 0777 stands in */
    chmod(tmpdir, 0777);
    rc = run_child(true);
    report("a world-writable tmpdir without the sticky bit is refused by default",
           CHILD_OK != rc, "init succeeded");
    setenv("PMIX_MCA_ptl_base_tmpdir_check", "warn", 1);
    rc = run_child(true);
    report("...and accepted with ptl_base_tmpdir_check=warn", CHILD_OK == rc, "init failed");
    setenv("PMIX_MCA_ptl_base_tmpdir_check", "silent", 1);
    rc = run_child(true);
    report("...or =silent", CHILD_OK == rc, "init failed");
    unsetenv("PMIX_MCA_ptl_base_tmpdir_check");
    chmod(tmpdir, 01777);
    rc = run_child(true);
    report("...and accepted by default with the sticky bit", CHILD_OK == rc, "init failed");
    chmod(tmpdir, 0700);

    /* The directory is one we were handed, so whoever owns it is not
     * held against it: a host running its server with privilege commonly
     * gives it a per-job directory owned by the job's user. Only root can
     * make one to test with */
    if (0 == geteuid() && 0 == chown(tmpdir, 65534, 65534)) {
        rc = run_child(true);
        report("a given directory owned by another user is used", CHILD_OK == rc,
               "init failed");
        if (0 != chown(tmpdir, 0, 0)) {
            fprintf(stderr, "could not restore the tmpdir's owner\n");
        }
    }

    /* A tmpdir named through a symlink of our own is as much ours to
     * name as the directory itself - TMPDIR=/tmp on macOS is root's
     * link into /private. The tmpdir is the very directory the
     * rendezvous file is created in, and every server given such a
     * TMPDIR used to fail its init. A link of another user's is still
     * refused: anyone able to write where it sits could have put it
     * there. Only root can make one of those to test with */
    {
        char link[PMIX_PATH_MAX + 8];

        snprintf(link, sizeof(link), "%s.link", tmpdir);
        unlink(link);
        if (0 == symlink(tmpdir, link)) {
            setenv("PMIX_SYSTEM_TMPDIR", link, 1);
            setenv("PMIX_SERVER_TMPDIR", link, 1);
            may_be_too_long = true;
            rc = run_child(true);
            may_be_too_long = false;
            if (CHILD_TOOLONG == rc) {
                fprintf(stdout, "  SKIP: %s is too long to hold a server's socket, so no "
                                "symlinked tmpdir to check\n", link);
            } else {
                report("a tmpdir named through our own symlink is used", CHILD_OK == rc,
                       "init failed");
                report("its file is removed at finalize", !file_exists(path),
                       "file still present");
                if (0 == geteuid() && 0 == lchown(link, 65534, 65534)) {
                    rc = run_child(true);
                    report("a tmpdir named through another user's symlink is refused",
                           CHILD_INITFAIL == rc, "init should have failed");
                }
            }
            setenv("PMIX_SYSTEM_TMPDIR", tmpdir, 1);
            setenv("PMIX_SERVER_TMPDIR", tmpdir, 1);
            unlink(link);
        }
    }

    /* finalize removes the file from the directory it was created in,
     * not from whatever the name leads to by then */
    {
        char moved[PMIX_PATH_MAX * 2];

        snprintf(moveddir, sizeof(moveddir), "%s.moved", tmpdir);
        schedname = strrchr(path, '/') + 1;
        clear_killed();
        rc = run_child(true);
        schedname = NULL;
        snprintf(moved, sizeof(moved), "%s/%s", moveddir, strrchr(path, '/') + 1);
        report("file is removed from the directory it was created in",
               CHILD_OK == rc && !file_exists(moved), "file left in the moved directory");
        report("a file now at the old name is left alone", file_exists(path),
               "decoy was removed");
        snprintf(moved, sizeof(moved), "%s/had-hwloc", moveddir);
        if (file_exists(moved)) {
            char topo[128] = "";
            FILE *tfp = fopen(moved, "r");

            if (NULL != tfp) {
                if (NULL == fgets(topo, sizeof(topo), tfp)) {
                    topo[0] = '\0';
                }
                topo[strcspn(topo, "\n")] = '\0';
                fclose(tfp);
            }
            unlink(moved);
            snprintf(moved, sizeof(moved), "%s/%s", moveddir, topo);
            report("the topology file is removed from the directory it was created in",
                   '\0' != topo[0] && !file_exists(moved),
                   "topology file left in the moved directory");
            unlink(moved);
            snprintf(moved, sizeof(moved), "%s/%s", tmpdir, topo);
            report("a file now at its old name is left alone", file_exists(moved),
                   "decoy topology file was removed");
            unlink(moved);
        } else {
            fprintf(stdout, "  SKIP: no shmem topology on this platform, so no topology file to check\n");
        }
        snprintf(moved, sizeof(moved), "%s/%s", moveddir, strrchr(path, '/') + 1);
        unlink(moved);
        /* and nothing else the server made is left there either - its
         * socket's directory included. Its pmix-user directory, where its
         * tool files went, is shared by every server of its user in a
         * tmpdir it did not make, and stays: emptied of those files */
        {
            char udir[64], upath[PMIX_PATH_MAX * 2];
            const char *keep_user[] = {udir, NULL};
            char *left;

            snprintf(udir, sizeof(udir), "pmix-user.%lu", (unsigned long) geteuid());
            left = leftovers(moveddir, keep_user);
            report("nothing the server made is left in the moved directory", NULL == left,
                   (NULL == left) ? "" : left);
            free(left);
            snprintf(upath, sizeof(upath), "%s/%s", moveddir, udir);
            left = files_below(upath, "");
            report("...its tool files removed from its pmix-user directory there",
                   NULL == left, (NULL == left) ? "" : left);
            free(left);
        }
        snprintf(moved, sizeof(moved), "rm -rf '%s'", moveddir);
        if (0 != system(moved)) {
            fprintf(stderr, "could not remove %s\n", moveddir);
        }
        unlink(path);
    }

    /* The directories a server makes for itself - the system tmpdir, the
     * rendezvous file's - and the report file it writes are removed at
     * finalize from wherever they have come to be. The rendezvous
     * directory and a tmpdir it made go only if nothing but the server's
     * own files were in them */
    {
        char moved[PMIX_PATH_MAX * 2], *left;
        const char *keep_top[] = {"mr", NULL};
        const char *keep_rndz[] = {"other", NULL};

        snprintf(moveddir, sizeof(moveddir), "%s.moved", tmpdir);
        clear_killed();
        snprintf(moved, sizeof(moved), "%s/my", tmpdir);
        setenv("PMIX_SYSTEM_TMPDIR", moved, 1);
        snprintf(moved, sizeof(moved), "%s/mr/rndz", tmpdir);
        setenv("PMIX_LAUNCHER_RENDEZVOUS_FILE", moved, 1);
        snprintf(moved, sizeof(moved), "%s/uri", tmpdir);
        setenv("PMIX_MCA_ptl_base_report_uri", moved, 1);
        made_case = 1;
        rc = run_child(true);
        made_case = 0;
        unsetenv("PMIX_MCA_ptl_base_report_uri");
        report("a server whose directories are moved away finalizes", CHILD_OK == rc,
               (CHILD_NOTMADE == rc) ? "not everything was made" : "init failed");

        /* nothing but the rendezvous directory, which holds another
         * server's file, is left where the tmpdir went: not the socket's
         * directory, not the report file, not the empty system tmpdir */
        left = leftovers(moveddir, keep_top);
        report("what it made is removed from where it went, the empty tmpdir it made included",
               CHILD_OK == rc && NULL == left, (NULL == left) ? "" : left);
        free(left);
        snprintf(moved, sizeof(moved), "%s/mr", moveddir);
        left = leftovers(moved, keep_rndz);
        report("its rendezvous file is removed from the directory it made", NULL == left,
               (NULL == left) ? "" : left);
        free(left);
        snprintf(moved, sizeof(moved), "%s/mr/other", moveddir);
        report("...which is kept for another server's file", file_exists(moved),
               "the directory was removed with another server's file in it");


        snprintf(moved, sizeof(moved), "rm -rf '%s'", moveddir);
        if (0 != system(moved)) {
            fprintf(stderr, "could not remove %s\n", moveddir);
        }
        if (0 != mkdir(tmpdir, 0700)) {
            fprintf(stderr, "could not remake %s\n", tmpdir);
        }

        /* A rendezvous directory and a tmpdir it made, with nothing else
         * in them, go. And a directory now at a made directory's name is
         * not the one made: it is left alone, and the one made is emptied
         * of what the server put in it, and removed, under its new name */
        snprintf(moved, sizeof(moved), "%s/mr2/rndz", tmpdir);
        setenv("PMIX_LAUNCHER_RENDEZVOUS_FILE", moved, 1);
        snprintf(moved, sizeof(moved), "%s/my", tmpdir);
        setenv("PMIX_SYSTEM_TMPDIR", moved, 1);
        made_case = 2;
        rc = run_child(true);
        made_case = 0;
        unsetenv("PMIX_LAUNCHER_RENDEZVOUS_FILE");
        setenv("PMIX_SYSTEM_TMPDIR", tmpdir, 1);
        snprintf(moved, sizeof(moved), "%s/mr2", tmpdir);
        report("an empty rendezvous directory it made is removed",
               CHILD_OK == rc && !file_exists(moved), "still present");
        snprintf(moved, sizeof(moved), "%s/my/decoy", tmpdir);
        report("a directory now at a made one's name is left alone",
               CHILD_OK == rc && file_exists(moved), "decoy was removed");
        snprintf(moved, sizeof(moved), "%s/my.old", tmpdir);
        report("...and the one made is removed under its new name",
               CHILD_OK == rc && !file_exists(moved), "still present");
        {
            char cmd[PMIX_PATH_MAX * 3];

            snprintf(cmd, sizeof(cmd), "rm -rf '%s/my' '%s/my.old'", tmpdir, tmpdir);
            if (0 != system(cmd)) {
                fprintf(stderr, "could not remove %s/my\n", tmpdir);
            }
        }
    }

    /* The directories of a rendezvous path the host names below the
     * tmpdir are made one at a time, and a symlink on the way is not
     * followed: the server does not start. They used to be made by name,
     * through the link, and the server started */
    {
        char elsewhere[PMIX_PATH_MAX * 2], lnk[PMIX_PATH_MAX * 2], where[PMIX_PATH_MAX * 3];

        snprintf(elsewhere, sizeof(elsewhere), "%s.elsewhere", tmpdir);
        snprintf(lnk, sizeof(lnk), "%s/lnk", tmpdir);
        if (0 != mkdir(elsewhere, 0700) || 0 != symlink(elsewhere, lnk)) {
            report("a host-named rendezvous path through a link: fixture", 0, strerror(errno));
        } else {
            snprintf(where, sizeof(where), "%s/lnk/sub/rndz", tmpdir);
            setenv("PMIX_LAUNCHER_RENDEZVOUS_FILE", where, 1);
            rc = run_child(true);
            unsetenv("PMIX_LAUNCHER_RENDEZVOUS_FILE");
            report("a host-named rendezvous path through a link below the tmpdir is refused",
                   CHILD_INITFAIL == rc, "the server started");
        }
        (void) unlink(lnk);
        snprintf(where, sizeof(where), "rm -rf '%s'", elsewhere);
        if (0 != system(where)) {
            fprintf(stderr, "could not remove %s\n", elsewhere);
        }
    }

    free(path);
    cleanup();

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
