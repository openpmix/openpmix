/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * What a client can do with the gds/shmem3 segments it is given.
 *
 * The server creates each segment as a memfd, seals it against writing
 * once it is built, and hands a client a read-only descriptor on it over
 * the local socket. The client maps the segment from that descriptor and
 * closes it. So a client of the job, once it has its segments:
 *
 *   - finds each one is a memfd, with no name anyone can open;
 *   - has each one mapped read-only, and cannot make the mapping
 *     writable;
 *   - holds no descriptor on any of them;
 *   - cannot write one even through a descriptor that may write: root
 *     can reopen a mapping's memfd that way, and the seal still refuses
 *     every write, writable mapping and resize;
 *
 * and nothing by a segment's name is in the server's directories.
 *
 * The client puts a value and fences, so the segments a fence delivers
 * are checked as well as the ones PMIx_Init delivers.
 *
 * The checks read /proc, which gds/shmem3 needs anyway. Where the server
 * does not have shmem3, there is nothing to test and the case says so.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/gds/gds.h"
#include "src/mca/gds/base/base.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define NSPACE  "segaccess"
#define SESSION 4848
#define UNIV    4

/* what names a gds/shmem3 segment - see get_shmem3_backing_path() */
#define SEGMENT_TAG "-gds-shmem3."

/* exit codes the client reports with */
#define CLIENT_OK         0
#define CLIENT_ERROR      1
#define CLIENT_CHECK_FAIL 2
#define CLIENT_NOT_SHMEM3 3

static int npass = 0, nfail = 0, nskip = 0;

static void report(const char *what, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        npass++;
    } else {
        nfail++;
    }
}

/* ------------------------------------------------------------------ */
/* the client                                                          */
/* ------------------------------------------------------------------ */

/* Whether a segment opened for writing still refuses every write */
static void check_sealed(int fd, const char *what, int *bad)
{
    const long pagesize = sysconf(_SC_PAGESIZE);
    void *w = mmap(NULL, (size_t) pagesize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char c = 'x';

    if (MAP_FAILED != w) {
        fprintf(stdout, "  client: FAIL: %s, it maps writable\n", what);
        munmap(w, (size_t) pagesize);
        ++*bad;
    }
    if (0 <= pwrite(fd, &c, 1, 0)) {
        fprintf(stdout, "  client: FAIL: %s, it can be written\n", what);
        ++*bad;
    }
    if (0 == ftruncate(fd, 0)) {
        fprintf(stdout, "  client: FAIL: %s, it can be resized\n", what);
        ++*bad;
    }
}

/* Check every segment this process has mapped. Returns the number of
 * segments found; *bad counts the checks that failed, *reopened the
 * segments this process could reopen for writing (root can) */
static int check_mappings(int *bad, int *reopened)
{
    FILE *fp;
    char line[2 * PMIX_PATH_MAX];
    int nseg = 0;
    const long pagesize = sysconf(_SC_PAGESIZE);

    fp = fopen("/proc/self/maps", "r");
    if (NULL == fp) {
        fprintf(stdout, "  client: FAIL: cannot read /proc/self/maps\n");
        ++*bad;
        return 0;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        unsigned long start, end;
        char perms[8], *path, *nl, *del;
        char mf[128];
        struct stat sb;
        int fd;

        if (NULL == strstr(line, SEGMENT_TAG)) {
            continue;
        }
        if (3 != sscanf(line, "%lx-%lx %7s", &start, &end, perms)) {
            continue;
        }
        path = strchr(line, '/');
        if (NULL == path) {
            continue;
        }
        if (NULL != (nl = strchr(path, '\n'))) {
            *nl = '\0';
        }
        if (NULL != (del = strstr(path, " (deleted)"))) {
            *del = '\0';
        }
        ++nseg;
        fprintf(stdout, "  client: segment %s\n", path);

        if (0 != strncmp(path, "/memfd:", strlen("/memfd:"))) {
            fprintf(stdout, "  client: FAIL: not a memfd\n");
            ++*bad;
        }
        if (NULL != strchr(perms, 'w')) {
            fprintf(stdout, "  client: FAIL: mapped writable (%s)\n", perms);
            ++*bad;
        }
        if (0 == stat(path, &sb) || ENOENT != errno) {
            fprintf(stdout, "  client: FAIL: its name still leads to a file\n");
            ++*bad;
        }
        fd = open(path, O_RDONLY);
        if (0 <= fd) {
            fprintf(stdout, "  client: FAIL: opened by name\n");
            close(fd);
            ++*bad;
        }
        if (0 == mprotect((void *) start, (size_t) pagesize, PROT_READ | PROT_WRITE)) {
            fprintf(stdout, "  client: FAIL: its mapping could be made writable\n");
            ++*bad;
        }
        /* Reopening the mapping's memfd for writing, through /proc: the
         * kernel refuses it to a process without CAP_SYS_ADMIN, and lets
         * root do it. Either way the seal is what has to hold: through a
         * descriptor that can write, the segment still cannot be written,
         * mapped writable or resized. */
        snprintf(mf, sizeof(mf), "/proc/self/map_files/%lx-%lx", start, end);
        fd = open(mf, O_RDWR);
        if (0 <= fd) {
            ++*reopened;
            check_sealed(fd, "reopened", bad);
            close(fd);
        }
    }
    fclose(fp);
    return nseg;
}

/* Open, for writing, every segment the server holds a descriptor on, as
 * any process the kernel lets look into the server can - one of its own
 * user, where nothing restricts that. The seal is what has to hold.
 * Returns how many could be opened */
static int check_server_segments(int *bad)
{
    char dir[64], target[PMIX_PATH_MAX];
    struct dirent *ent;
    ssize_t n;
    int fd, opened = 0;
    DIR *d;

    snprintf(dir, sizeof(dir), "/proc/%d/fd", (int) getppid());
    d = opendir(dir);
    if (NULL == d) {
        return 0;
    }
    while (NULL != (ent = readdir(d))) {
        if ('.' == ent->d_name[0]) {
            continue;
        }
        n = readlinkat(dirfd(d), ent->d_name, target, sizeof(target) - 1);
        if (0 >= n) {
            continue;
        }
        target[n] = '\0';
        if (NULL == strstr(target, SEGMENT_TAG)) {
            continue;
        }
        fd = openat(dirfd(d), ent->d_name, O_RDWR);
        if (0 > fd) {
            continue;
        }
        ++opened;
        check_sealed(fd, "the server's, reopened", bad);
        close(fd);
    }
    closedir(d);
    return opened;
}

/* How many descriptors this process holds on a segment */
static int count_segment_fds(void)
{
    DIR *d;
    struct dirent *ent;
    char target[PMIX_PATH_MAX];
    ssize_t n;
    int count = 0;

    d = opendir("/proc/self/fd");
    if (NULL == d) {
        return -1;
    }
    while (NULL != (ent = readdir(d))) {
        if ('.' == ent->d_name[0]) {
            continue;
        }
        n = readlinkat(dirfd(d), ent->d_name, target, sizeof(target) - 1);
        if (0 < n) {
            target[n] = '\0';
            if (NULL != strstr(target, SEGMENT_TAG)) {
                ++count;
            }
        }
    }
    closedir(d);
    return count;
}

static int run_client(void)
{
    pmix_proc_t myproc, wild;
    pmix_status_t rc;
    pmix_peer_t *srv;
    pmix_value_t val;
    pmix_info_t info;
    bool flag = true;
    int bad = 0, reopened = 0, nseg, nfds, ret = CLIENT_OK;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  client: PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return CLIENT_ERROR;
    }
    srv = pmix_client_globals.myserver;
    if (NULL == srv || NULL == srv->nptr || NULL == PMIX_GDS_PEER_MODULE(srv) ||
        0 != strcmp(PMIX_GDS_PEER_MODULE(srv)->name, "shmem3")) {
        PMIx_Finalize(NULL, 0);
        return CLIENT_NOT_SHMEM3;
    }

    /* something for a fence to deliver, local and remote */
    PMIX_VALUE_LOAD(&val, "segment-access", PMIX_STRING);
    rc = PMIx_Put(PMIX_GLOBAL, "segaccess.key", &val);
    PMIX_VALUE_DESTRUCT(&val);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Commit();
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_LOAD_PROCID(&wild, myproc.nspace, PMIX_RANK_WILDCARD);
        PMIX_INFO_LOAD(&info, PMIX_COLLECT_DATA, &flag, PMIX_BOOL);
        rc = PMIx_Fence(&wild, 1, &info, 1);
        PMIX_INFO_DESTRUCT(&info);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  client: put/commit/fence failed: %s\n", PMIx_Error_string(rc));
        PMIx_Finalize(NULL, 0);
        return CLIENT_ERROR;
    }

    nseg = check_mappings(&bad, &reopened);
    reopened += check_server_segments(&bad);
    fprintf(stdout, "  client: %d segments could be opened for writing%s\n",
            reopened, (0 == reopened) ? "" : " - and the seal held on each");
    /* the job's segment from PMIx_Init, and the local generation the
     * fence built from what we committed, at the least */
    if (2 > nseg) {
        fprintf(stdout, "  client: FAIL: found %d segments, expected at least 2\n", nseg);
        ++bad;
    }
    nfds = count_segment_fds();
    if (0 != nfds) {
        fprintf(stdout, "  client: FAIL: holds %d descriptors on segments\n", nfds);
        ++bad;
    }
    if (0 < bad) {
        ret = CLIENT_CHECK_FAIL;
    }
    PMIx_Finalize(NULL, 0);
    return ret;
}

/* ------------------------------------------------------------------ */
/* the server                                                          */
/* ------------------------------------------------------------------ */

static volatile bool regdone = false;
static void regcbfunc(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
    regdone = true;
}

static pmix_status_t fence_nb(const pmix_proc_t procs[], size_t nprocs, const pmix_info_t info[],
                              size_t ninfo, char *data, size_t ndata,
                              pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(procs, nprocs, info, ninfo, data, ndata);

    /* every participant is ours, so there is nothing to collect */
    cbfunc(PMIX_SUCCESS, NULL, 0, cbdata, NULL, NULL);
    return PMIX_SUCCESS;
}

static pmix_server_module_t mymodule = {
    .fence_nb = fence_nb
};

static pmix_status_t register_job(const char *topdir, const char *nsdir)
{
    pmix_info_t info[7], *sptr;
    pmix_data_array_t *array;
    pmix_proc_t proc;
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = 1, univ = UNIV, sid = SESSION;
    int i;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_MAX_PROCS, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[4], PMIX_NSDIR, nsdir, PMIX_STRING);
    PMIX_INFO_LOAD(&info[5], PMIX_TMPDIR, topdir, PMIX_STRING);

    /* a session, so the client is given a session segment too */
    PMIX_INFO_CREATE(sptr, 2);
    PMIX_INFO_LOAD(&sptr[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_INFO_LOAD(&sptr[1], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    PMIX_DATA_ARRAY_CREATE(array, 2, PMIX_INFO);
    memcpy(array->array, sptr, 2 * sizeof(pmix_info_t));
    free(sptr);
    PMIX_INFO_CONSTRUCT(&info[6]);
    PMIX_LOAD_KEY(info[6].key, PMIX_SESSION_INFO_ARRAY);
    info[6].value.type = PMIX_DATA_ARRAY;
    info[6].value.data.darray = array;

    PMIX_LOAD_NSPACE(ns, NSPACE);
    rc = PMIx_server_register_nspace(ns, 1, info, 7, NULL, NULL);
    for (i = 0; i < 7; i++) {
        PMIX_INFO_DESTRUCT(&info[i]);
    }
    free(noderegex);
    free(ppnregex);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    regdone = false;
    PMIX_LOAD_PROCID(&proc, NSPACE, 0);
    rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, regcbfunc, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    for (i = 0; i < 400 && !regdone; i++) {
        usleep(50000);
    }
    return PMIX_SUCCESS;
}

/* How many files named as segments are in dir, or below it one level */
static int count_segment_files(const char *dir, int depth)
{
    DIR *d;
    struct dirent *ent;
    char path[PMIX_PATH_MAX];
    struct stat sb;
    int n = 0;

    d = opendir(dir);
    if (NULL == d) {
        return 0;
    }
    while (NULL != (ent = readdir(d))) {
        if (0 == strcmp(ent->d_name, ".") || 0 == strcmp(ent->d_name, "..")) {
            continue;
        }
        if (NULL != strstr(ent->d_name, SEGMENT_TAG)) {
            n++;
            continue;
        }
        if (sizeof(path) <= (size_t) snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name)) {
            continue;
        }
        if (0 < depth && 0 == lstat(path, &sb) && S_ISDIR(sb.st_mode)) {
            n += count_segment_files(path, depth - 1);
        }
    }
    closedir(d);
    return n;
}

static void remove_dir(const char *dir)
{
    DIR *d;
    struct dirent *ent;

    d = opendir(dir);
    if (NULL != d) {
        while (NULL != (ent = readdir(d))) {
            if (0 == strcmp(ent->d_name, ".") || 0 == strcmp(ent->d_name, "..")) {
                continue;
            }
            (void) unlinkat(dirfd(d), ent->d_name, 0);
        }
        closedir(d);
    }
    (void) rmdir(dir);
}

static int run_one_client(const char *argv0)
{
    pmix_proc_t proc;
    pmix_status_t rc;
    char **client_env;
    char *client_argv[3];
    pid_t child;
    int status = 0;

    PMIX_LOAD_PROCID(&proc, NSPACE, 0);
    /* our own environment first - see the note in event_forward.c */
    client_env = PMIx_Argv_copy(environ);
    rc = PMIx_server_setup_fork(&proc, &client_env);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_setup_fork failed: %s\n", PMIx_Error_string(rc));
        PMIx_Argv_free(client_env);
        return -1;
    }
    child = fork();
    if (0 > child) {
        fprintf(stderr, "fork() failed\n");
        PMIx_Argv_free(client_env);
        return -1;
    }
    if (0 == child) {
        /* exec rather than run in the fork: this process has an
         * initialized PMIx server in it */
        client_argv[0] = (char *) argv0;
        client_argv[1] = (char *) "client";
        client_argv[2] = NULL;
        execve(argv0, client_argv, client_env);
        fprintf(stderr, "exec of %s failed\n", argv0);
        _exit(127);
    }
    PMIx_Argv_free(client_env);
    waitpid(child, &status, 0);
    return status;
}

int main(int argc, char **argv)
{
    pmix_info_t sinfo;
    pmix_proc_t proc;
    pmix_status_t rc;
    char topdir[PMIX_PATH_MAX], nsdir[PMIX_PATH_MAX];
    const char *tmp;
    int status = 0;
    bool flag = true, completed = false;

    setvbuf(stdout, NULL, _IOLBF, 0);

    if (1 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client();
    }

    fprintf(stdout, "=== a client can read its shmem3 segments and nothing more ===\n");

    tmp = getenv("TMPDIR");
    snprintf(topdir, sizeof(topdir), "%s/pmix-segacc-XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(topdir)) {
        fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }
    if (sizeof(nsdir) <= (size_t) snprintf(nsdir, sizeof(nsdir), "%s/job", topdir)) {
        fprintf(stderr, "temporary directory name too long\n");
        return 1;
    }
    if (0 != mkdir(nsdir, 0700)) {
        fprintf(stderr, "mkdir failed\n");
        return 1;
    }

    PMIX_INFO_LOAD(&sinfo, PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    rc = PMIx_server_init(&mymodule, &sinfo, 1);
    PMIX_INFO_DESTRUCT(&sinfo);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    {
        char *mods = pmix_gds_base_get_available_modules();
        bool have = false;

        if (NULL != mods) {
            char **list = PMIx_Argv_split(mods, ',');

            for (int i = 0; NULL != list && NULL != list[i]; i++) {
                if (0 == strcmp(list[i], "shmem3")) {
                    have = true;
                }
            }
            PMIx_Argv_free(list);
            free(mods);
        }
        if (!have) {
            fprintf(stdout, "  SKIP: the server does not have gds/shmem3 here\n");
            nskip++;
            completed = true;
            goto done;
        }
    }

    rc = register_job(topdir, nsdir);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not register the job: %s\n", PMIx_Error_string(rc));
        goto done;
    }
    status = run_one_client(argv[0]);
    if (0 > status || !WIFEXITED(status)) {
        report("the client ran", false);
        goto done;
    }
    switch (WEXITSTATUS(status)) {
    case CLIENT_OK:
        report("the client can read its segments and nothing more", true);
        break;
    case CLIENT_CHECK_FAIL:
        report("the client can read its segments and nothing more", false);
        break;
    case CLIENT_NOT_SHMEM3:
        report("the client is on shmem3", false);
        break;
    default:
        fprintf(stdout, "        (client exited %d)\n", WEXITSTATUS(status));
        report("the client ran to completion", false);
        break;
    }
    /* the segments are still held - by this server, at least - and
     * nothing by their names is anywhere a host put the job's files */
    report("no segment has a name on disk", 0 == count_segment_files(topdir, 2));
    completed = true;

done:
    if (!completed) {
        /* an early exit has asserted nothing */
        report("the case ran to completion", false);
    }
    PMIX_LOAD_PROCID(&proc, NSPACE, 0);
    PMIx_server_deregister_client(&proc, NULL, NULL);
    PMIx_server_deregister_nspace(proc.nspace, NULL, NULL);
    PMIx_server_finalize();
    remove_dir(nsdir);
    (void) rmdir(topdir);
    fprintf(stdout, "\n=== %d passed, %d failed, %d skipped ===\n", npass, nfail, nskip);
    if (0 < nfail) {
        return 1;
    }
    /* automake's "skipped" */
    return (0 < nskip && 0 == npass) ? 77 : 0;
}
