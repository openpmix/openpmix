/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * A session outlives the job that first described it.
 *
 * gds/shmem3 gives a session a shared-memory segment of its own, built
 * the first time a job in the session needs its segments - when the
 * job's first client connects - and handed to every later job in it.
 * When segments were files, the session's was put where that job's own
 * segments went - the job's directory, PMIX_NSDIR - and a host removes
 * that directory when the job ends. Every later job in the session was
 * then left with a segment whose file no longer existed: depending on
 * where that was found out, the server gave the job another gds module,
 * or its clients could not open the file and fell back from shmem3.
 * Segments are memfds now, in no directory, but the case stays: what a
 * later job of the session gets must not depend on the first job still
 * being there.
 *
 * Nothing about that is visible to a plain PMIx_Get: hash, which the
 * job switches to, asks the server, which has the data. It shows as every later job in
 * the session losing shmem3 - and as a modex that a fence delivered
 * through shmem3 never reaching those clients' own datastores.
 *
 * So this keeps the session alive with job H, which stays registered
 * throughout - as a host's own daemons' job does - registers job A in the
 * session and runs a client of it, deregisters A and removes its
 * directory as a host does, registers job B in the same session, and
 * starts a real client of B. Each client reports which gds module it
 * ended up with: shmem3 is the answer for both, and B's being anything
 * else when A's was shmem3 is the defect.
 *
 * A session's segment is also given to one user alone, so each user's
 * jobs in a session share a copy of the session of their own - and a
 * user's copy goes with the last of that user's jobs in it. A segment has
 * no name on disk - the server removes it as soon as it is made - so
 * what holds a copy is the server's descriptor on it: between A and B the
 * server must hold none on a session segment.
 *
 * Where the server does not have shmem3 at all (it needs fixed address
 * mapping, which not every platform gives it), there is nothing to test
 * and the case says so. That is the server's to say: a client that could
 * not map its segment switches its namespace to hash, so the client sees
 * only which module it ended up with.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/gds/gds.h"
#include "src/mca/gds/base/base.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define NSPACE_H "sesseg-h"
#define NSPACE_A "sesseg-a"
#define NSPACE_B "sesseg-b"
#define SESSION  4747
#define UNIV     4

/* exit codes the client reports with */
#define CLIENT_ON_SHMEM3   0
#define CLIENT_NOT_SHMEM3  3
#define CLIENT_ERROR       1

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

static int run_client(void)
{
    pmix_proc_t myproc;
    pmix_status_t rc;
    pmix_peer_t *srv;
    const char *mine;
    int ret;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  client: PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return CLIENT_ERROR;
    }
    /* The module this client ended up with: its namespace's, which is
     * hash if the server gave it another or it could not map its
     * segment and switched */
    srv = pmix_client_globals.myserver;
    if (NULL == srv || NULL == srv->nptr || NULL == srv->nptr->compat.gds ||
        NULL == PMIX_GDS_PEER_MODULE(srv)) {
        fprintf(stderr, "  client: no gds module recorded for the server\n");
        PMIx_Finalize(NULL, 0);
        return CLIENT_ERROR;
    }
    mine = PMIX_GDS_PEER_MODULE(srv)->name;
    fprintf(stdout, "  client: using %s\n", mine);
    if (0 != strcmp(mine, "shmem3")) {
        ret = CLIENT_NOT_SHMEM3;
    } else {
        ret = CLIENT_ON_SHMEM3;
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

static pmix_server_module_t mymodule = {0};

static pmix_status_t register_job(const char *nspace, const char *topdir, const char *nsdir)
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
    /* where a host puts the job's files, and its own */
    PMIX_INFO_LOAD(&info[4], PMIX_NSDIR, nsdir, PMIX_STRING);
    PMIX_INFO_LOAD(&info[5], PMIX_TMPDIR, topdir, PMIX_STRING);

    /* the session array: id first, then its description */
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

    PMIX_LOAD_NSPACE(ns, nspace);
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
    PMIX_LOAD_PROCID(&proc, nspace, 0);
    rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL,
                                     regcbfunc, NULL);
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

/* Remove a directory and what is in it, as a host does when a job ends.
 * Nothing below it is a directory. */
static void remove_dir(const char *dir)
{
    DIR *d;
    struct dirent *ent;
    char path[PMIX_PATH_MAX];

    d = opendir(dir);
    if (NULL != d) {
        while (NULL != (ent = readdir(d))) {
            if (0 == strcmp(ent->d_name, ".") || 0 == strcmp(ent->d_name, "..")) {
                continue;
            }
            snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
            (void) unlink(path);
        }
        closedir(d);
    }
    (void) rmdir(dir);
}

/* How many descriptors this process holds on a session segment, which
 * is what keeps one alive - see /proc/self/fd. -1 if it cannot tell. */
static int count_session_segments(void)
{
    DIR *d;
    struct dirent *ent;
    char target[PMIX_PATH_MAX];
    ssize_t len;
    int n = 0;

    d = opendir("/proc/self/fd");
    if (NULL == d) {
        return -1;
    }
    while (NULL != (ent = readdir(d))) {
        if ('.' == ent->d_name[0]) {
            continue;
        }
        len = readlinkat(dirfd(d), ent->d_name, target, sizeof(target) - 1);
        if (0 >= len) {
            continue;
        }
        target[len] = '\0';
        if (NULL != strstr(target, "-gds-shmem3.") &&
            NULL != strstr(target, ".session.")) {
            n++;
        }
    }
    closedir(d);
    return n;
}

/* Start a real client of rank 0 of nspace, wait for it, and return its
 * wait status - or -1 if it could not be started */
static int run_one_client(const char *argv0, const char *nspace)
{
    pmix_proc_t proc;
    pmix_status_t rc;
    char **client_env;
    char *client_argv[3];
    pid_t child;
    int status = 0;

    PMIX_LOAD_PROCID(&proc, nspace, 0);
    /* Seed the child's environment with our own first - see the note in
     * event_forward.c: without it the child runs against the INSTALLED
     * PMIx rather than the one under test. */
    client_env = PMIx_Argv_copy(environ);
    rc = PMIx_server_setup_fork(&proc, &client_env);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_setup_fork for %s failed: %s\n", nspace,
                PMIx_Error_string(rc));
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
    char topdir[PMIX_PATH_MAX], dirh[PMIX_PATH_MAX], dira[PMIX_PATH_MAX], dirb[PMIX_PATH_MAX];
    const char *tmp;
    int status = 0;
    bool flag = true, completed = false;

    setvbuf(stdout, NULL, _IOLBF, 0);

    if (1 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client();
    }

    fprintf(stdout, "=== a later job in a session can map the session's segment ===\n");

    tmp = getenv("TMPDIR");
    snprintf(topdir, sizeof(topdir), "%s/pmix-sesseg-XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(topdir)) {
        fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }
    if (sizeof(dirh) <= (size_t) snprintf(dirh, sizeof(dirh), "%s/h", topdir) ||
        sizeof(dira) <= (size_t) snprintf(dira, sizeof(dira), "%s/a", topdir) ||
        sizeof(dirb) <= (size_t) snprintf(dirb, sizeof(dirb), "%s/b", topdir)) {
        fprintf(stderr, "temporary directory name too long\n");
        return 1;
    }
    if (0 != mkdir(dirh, 0700) || 0 != mkdir(dira, 0700) || 0 != mkdir(dirb, 0700)) {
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

    /* Job H holds the session for the whole run. It is registered but never
     * runs a client here, as a host's own daemons' job does not, so it
     * builds no segments: gds/shmem3 builds a job's segments - and the
     * session's, the first time - when the job's first client connects. */
    rc = register_job(NSPACE_H, topdir, dirh);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not register job H: %s\n", PMIx_Error_string(rc));
        goto done;
    }

    /* Job A runs a client, which is what puts the session's segment
     * wherever A's segments go. Then A ends: deregistered, and its
     * directory removed as a host removes it. */
    rc = register_job(NSPACE_A, topdir, dira);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not register job A: %s\n", PMIx_Error_string(rc));
        goto done;
    }
    status = run_one_client(argv[0], NSPACE_A);
    if (0 > status || !WIFEXITED(status)) {
        report("a client of the first job ran", false);
        goto done;
    }
    report("a client of the first job in the session is on shmem3",
           CLIENT_ON_SHMEM3 == WEXITSTATUS(status));
    /* and the server holds a copy of the session for it - which is what
     * makes the check below that the copy has gone a check at all */
    if (0 <= count_session_segments()) {
        report("the server holds the session's copy while the job is there",
               0 < count_session_segments());
    }
    PMIX_LOAD_PROCID(&proc, NSPACE_A, 0);
    PMIx_server_deregister_client(&proc, NULL, NULL);
    PMIx_server_deregister_nspace(proc.nspace, NULL, NULL);
    remove_dir(dira);

    /* A's user has no job left in the session, so nothing of theirs is
     * either: the copy of the session A's client read was that user's, and
     * goes with the last of the user's jobs in it. The deregistration is
     * carried out on the progress thread, so give it a moment. */
    {
        int left = 0;

        for (int i = 0; i < 100; i++) {
            left = count_session_segments();
            if (0 == left) {
                break;
            }
            usleep(20000);
        }
        if (0 > left) {
            fprintf(stdout, "  SKIP: cannot read /proc/self/fd here\n");
            nskip++;
        } else {
            report("the session's copy went with the last job of its user", 0 == left);
        }
    }

    /* job B joins the same session, and runs a client */
    rc = register_job(NSPACE_B, topdir, dirb);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not register job B: %s\n", PMIx_Error_string(rc));
        goto done;
    }
    status = run_one_client(argv[0], NSPACE_B);
    if (0 > status || !WIFEXITED(status)) {
        report("a client of the later job ran", false);
    } else {
        report("a client of a later job in the session stays on shmem3",
               CLIENT_ON_SHMEM3 == WEXITSTATUS(status));
        if (CLIENT_NOT_SHMEM3 == WEXITSTATUS(status)) {
            /* the first job's client was on shmem3, so either the server
             * gave this one another module, or it could not map its
             * session's segment and switched to hash */
            fprintf(stdout, "        (it is not on shmem3: the server did not give it "
                            "its session's segment, or it could not map it)\n");
        } else if (CLIENT_ON_SHMEM3 != WEXITSTATUS(status)) {
            fprintf(stdout, "        (client exited %d)\n", WEXITSTATUS(status));
        }
    }
    completed = true;

done:
    if (!completed) {
        /* an early exit has asserted nothing - see session_update.c */
        report("the case ran to completion", false);
    }
    PMIX_LOAD_PROCID(&proc, NSPACE_B, 0);
    PMIx_server_deregister_client(&proc, NULL, NULL);
    PMIx_server_deregister_nspace(proc.nspace, NULL, NULL);
    PMIX_LOAD_PROCID(&proc, NSPACE_H, 0);
    PMIx_server_deregister_client(&proc, NULL, NULL);
    PMIx_server_deregister_nspace(proc.nspace, NULL, NULL);
    PMIx_server_finalize();
    remove_dir(dirh);
    remove_dir(dirb);
    remove_dir(dira);
    (void) rmdir(topdir);
    fprintf(stdout, "\n=== %d passed, %d failed, %d skipped ===\n", npass, nfail, nskip);
    if (0 < nfail) {
        return 1;
    }
    /* automake's "skipped" */
    return (0 < nskip && 0 == npass) ? 77 : 0;
}
