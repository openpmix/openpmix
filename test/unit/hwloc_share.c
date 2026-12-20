/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * The file a server shares its topology in (PMIX_SERVER_SHARE_TOPOLOGY).
 *
 * A server that shares its topology in shared memory writes it to a file
 * in its session tmpdir and names that file to its clients. Two servers
 * may be given the same tmpdir. So each creates a file under a name of
 * its own - hwloc.<pid>.<random>.sm - never takes over a name that is
 * already there, and removes at finalize only the file it created. The
 * file is its owner's alone (0600): clients of the server's own user, or
 * root, open it, and any other client reads the XML instead.
 *
 * Test cases:
 *
 *   one server                    -> one file, mode 0600
 *   a second in the same tmpdir   -> a second file: the first is still
 *                                    there. There used to be one name,
 *                                    and the second server removed the
 *                                    first's file and made its own
 *   the first finalizes           -> its file goes, the second's stays
 *   the second finalizes          -> no file is left
 *   a file already at the old
 *   fixed name, hwloc.sm          -> left as it was
 *   its file renamed away, and
 *   another put at its name       -> the other is left at finalize
 *
 * and as root, which runs the servers above as another user:
 *
 *   a third user                  -> cannot open either file
 *   a server running as root      -> one file, 0600, which another
 *                                    user cannot open
 *
 * The file is made only where pmix_vmem_find_hole() can find room for it,
 * which takes /proc/self/maps: without one the test skips. With one, a
 * server that makes no file is a failure.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SKIP 77

/* ids no real account should have: the servers' when the test is root,
 * and a user who is not theirs */
#define OTHER_UID 4242
#define OTHER_GID 4343
#define THIRD_UID 4244
#define THIRD_GID 4345

/* as root, the servers run as OTHER_UID - unless this is set */
static bool server_as_root = false;

static pmix_server_module_t mymodule = {0};
static char base[64];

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

/* the topology files in base: how many, and the names of the first two */
static int topo_files(char names[2][128])
{
    DIR *dp;
    struct dirent *entry;
    int n = 0;
    size_t len;

    names[0][0] = names[1][0] = '\0';
    dp = opendir(base);
    if (NULL == dp) {
        return -1;
    }
    while (NULL != (entry = readdir(dp))) {
        len = strlen(entry->d_name);
        if (0 == strncmp(entry->d_name, "hwloc.", 6) && 3 < len &&
            0 == strcmp(entry->d_name + len - 3, ".sm") && 0 != strcmp(entry->d_name, "hwloc.sm")) {
            if (2 > n) {
                snprintf(names[n], sizeof(names[n]), "%.120s", entry->d_name);
            }
            ++n;
        }
    }
    closedir(dp);
    return n;
}

static mode_t mode_of(const char *name)
{
    char path[256];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%s", base, name);
    return (0 == lstat(path, &st)) ? (st.st_mode & 07777) : 0;
}

/* A server in base that shares its topology: it says when it is up, and
 * finalizes when told to */
typedef struct {
    pid_t pid;
    int ready;
    int go;
} server_t;

static int start_server(server_t *srv)
{
    int up[2], down[2];
    char c;

    if (0 != pipe(up) || 0 != pipe(down)) {
        return -1;
    }
    fflush(stdout);
    srv->pid = fork();
    if (0 > srv->pid) {
        return -1;
    }
    if (0 == srv->pid) {
        pmix_info_t info[3];

        close(up[0]);
        close(down[1]);
        alarm(60);
        if (0 == geteuid() && !server_as_root &&
            (0 != setgroups(0, NULL) || 0 != setgid(OTHER_GID) || 0 != setuid(OTHER_UID))) {
            _exit(1);
        }
        PMIX_INFO_LOAD(&info[0], PMIX_SERVER_TMPDIR, base, PMIX_STRING);
        PMIX_INFO_LOAD(&info[1], PMIX_SYSTEM_TMPDIR, base, PMIX_STRING);
        PMIX_INFO_LOAD(&info[2], PMIX_SERVER_SHARE_TOPOLOGY, NULL, PMIX_BOOL);
        if (PMIX_SUCCESS != PMIx_server_init(&mymodule, info, 3)) {
            _exit(1);
        }
        c = 'r';
        if (1 != write(up[1], &c, 1) || 1 != read(down[0], &c, 1)) {
            _exit(1);
        }
        PMIx_server_finalize();
        _exit(0);
    }
    close(up[1]);
    close(down[0]);
    srv->ready = up[0];
    srv->go = down[1];
    if (1 != read(srv->ready, &c, 1)) {
        return -1;
    }
    return 0;
}

static int stop_server(server_t *srv)
{
    char c = 'f';
    int status;

    if (1 != write(srv->go, &c, 1)) {
        return -1;
    }
    close(srv->go);
    close(srv->ready);
    if (srv->pid != waitpid(srv->pid, &status, 0)) {
        return -1;
    }
    return (WIFEXITED(status) && 0 == WEXITSTATUS(status)) ? 0 : -1;
}

/* as root: can a user who is not the server's open name for reading? */
static int third_user_reads(const char *name)
{
    char path[256];
    pid_t pid;
    int status;

    snprintf(path, sizeof(path), "%s/%s", base, name);
    pid = fork();
    if (0 == pid) {
        int fd;

        if (0 != setgroups(0, NULL) || 0 != setgid(THIRD_GID) || 0 != setuid(THIRD_UID)) {
            _exit(2);
        }
        fd = open(path, O_RDONLY);
        _exit((0 <= fd) ? 0 : 1);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        return 0;
    }
    return WIFEXITED(status) && 0 == WEXITSTATUS(status);
}

int main(void)
{
    server_t a, b;
    char names[2][128], first[128], second[128], old[128], cmd[128];
    FILE *fp;
    int n;

    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stdout, "\n=== the file a server shares its topology in ===\n\n");
    if (0 != access("/proc/self/maps", R_OK)) {
        fprintf(stdout, "  SKIP: no /proc/self/maps, so no server shares its topology here\n");
        return SKIP;
    }
    snprintf(base, sizeof(base), "/tmp/hwshare.XXXXXX");
    if (NULL == mkdtemp(base) || 0 != chmod(base, 0755) ||
        (0 == geteuid() && 0 != chown(base, OTHER_UID, OTHER_GID))) {
        fprintf(stdout, "no scratch directory - skipping\n");
        return SKIP;
    }
    setenv("PMIX_MCA_mca_base_param_files", "none", 1);

    /* a file at the name every server once used */
    snprintf(old, sizeof(old), "%s/hwloc.sm", base);
    fp = fopen(old, "w");
    if (NULL != fp) {
        fprintf(fp, "not a topology\n");
        fclose(fp);
    }

    if (0 != start_server(&a)) {
        report("a server that shares its topology starts", 0, "it did not");
        goto out;
    }
    n = topo_files(names);
    report("one server makes one topology file", 1 == n, "a different number");
    if (1 != n) {
        (void) stop_server(&a);
        goto out;
    }
    memcpy(first, names[0], sizeof(first));
    report("...readable and writable by its owner only", 0600 == mode_of(first),
           "another mode");

    if (0 != start_server(&b)) {
        report("a second server in the same tmpdir starts", 0, "it did not");
        (void) stop_server(&a);
        goto out;
    }
    n = topo_files(names);
    report("a second server in the same tmpdir makes a file of its own", 2 == n,
           "not two files");
    memcpy(second, (0 == strcmp(names[0], first)) ? names[1] : names[0], sizeof(second));
    report("...and the first's is still there", 0600 == mode_of(first), "it is gone");
    report("...and the second's is 0600 too", 0600 == mode_of(second), "another mode");

    if (0 == geteuid()) {
        report("a user who is not the servers' can open neither file",
               !third_user_reads(first) && !third_user_reads(second), "one was opened");
    } else {
        fprintf(stdout, "  SKIP: another user opening the files - not running as root\n");
    }

    report("the first server finalizes", 0 == stop_server(&a), "it failed");
    n = topo_files(names);
    report("...its file goes and the second's stays",
           1 == n && 0 == strcmp(names[0], second), "not so");
    report("the second server finalizes", 0 == stop_server(&b), "it failed");
    report("...and no topology file is left", 0 == topo_files(names), "one is left");

    /* a file renamed away within the tmpdir, and another put at its name:
     * finalize removes neither */
    if (0 != start_server(&a)) {
        report("a third server starts", 0, "it did not");
        goto out;
    }
    if (1 != topo_files(names)) {
        report("a third server makes one topology file", 0, "a different number");
        (void) stop_server(&a);
        goto out;
    }
    {
        char from[256], to[256];
        struct stat st;

        snprintf(from, sizeof(from), "%s/%s", base, names[0]);
        snprintf(to, sizeof(to), "%s/%s.away", base, names[0]);
        if (0 != rename(from, to)) {
            report("the third server's file is renamed", 0, strerror(errno));
            (void) stop_server(&a);
            goto out;
        }
        fp = fopen(from, "w");
        if (NULL != fp) {
            fprintf(fp, "planted\n");
            fclose(fp);
        }
        report("the third server finalizes", 0 == stop_server(&a), "it failed");
        report("...leaving the file now at its file's name",
               0 == lstat(from, &st) && S_ISREG(st.st_mode) && 8 == st.st_size, "it was removed");
        (void) unlink(from);
        (void) unlink(to);
    }

    /* a root server's file is root's alone */
    if (0 == geteuid()) {
        server_as_root = true;
        if (0 != start_server(&a)) {
            report("a root server starts", 0, "it did not");
            goto out;
        }
        n = topo_files(names);
        report("a root server makes one topology file, 0600",
               1 == n && 0600 == mode_of(names[0]), "not so");
        report("...which another user cannot open", 1 == n && !third_user_reads(names[0]),
               "it was opened");
        report("...and finalizes", 0 == stop_server(&a), "it failed");
        server_as_root = false;
    } else {
        fprintf(stdout, "  SKIP: a root server - not running as root\n");
    }

out:
    {
        struct stat st;

        report("a file at the old fixed name is left as it was",
               0 == lstat(old, &st) && S_ISREG(st.st_mode) && 15 == st.st_size, "it changed");
    }
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
    if (0 != system(cmd)) {
        fprintf(stderr, "could not remove %s\n", base);
    }
    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
