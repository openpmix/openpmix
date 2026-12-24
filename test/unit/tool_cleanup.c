/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * A launcher is a tool that serves jobs of its own. When it finalizes with a
 * job still registered, what was to be removed when that job ended is
 * removed, and PMIx_tool_finalize() returns after that, as
 * PMIx_server_finalize() does.
 *
 * There are enough files that a finalize which only starts the removal has
 * returned, and the process has gone, before it is over.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/include/pmix_globals.h"

#define NFILES 2000
#define JOB    "tool-cleanup-job"

static int npass = 0, nfail = 0;

static void report(const char *name, bool passed)
{
    fprintf(stdout, "  %s: %s\n", passed ? "PASS" : "FAIL", name);
    if (passed) {
        ++npass;
    } else {
        ++nfail;
    }
}

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *dir;
    bool added;
} add_t;

static void do_add(int sd, short args, void *cbdata)
{
    add_t *a = (add_t *) cbdata;
    pmix_namespace_t *ns;
    pmix_cleanup_dir_t *cd;
    (void) sd;
    (void) args;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, JOB)) {
            cd = PMIX_NEW(pmix_cleanup_dir_t);
            cd->path = strdup(a->dir);
            cd->recurse = true;
            cd->uid = geteuid();
            cd->gid = getegid();
            pmix_list_append(&ns->epilog.cleanup_dirs, &cd->super);
            a->added = true;
        }
    }
    PMIX_WAKEUP_THREAD(&a->lock);
}

int main(void)
{
    const char *tmp = getenv("TMPDIR");
    char dir[512], path[600];
    pmix_proc_t myproc;
    pmix_info_t info[2];
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t size = 1;
    struct stat st;
    add_t a;
    int n, fd;

    fprintf(stdout, "tool_cleanup: a launcher's jobs are cleaned up when it finalizes\n");
    snprintf(dir, sizeof(dir), "%s/toolcleanup.XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    for (n = 0; n < NFILES; n++) {
        snprintf(path, sizeof(path), "%s/f%d", dir, n);
        fd = open(path, O_CREAT | O_WRONLY, 0600);
        if (0 > fd) {
            perror(path);
            return 1;
        }
        close(fd);
    }

    PMIX_INFO_LOAD(&info[0], PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_LAUNCHER, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, info, 2);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    PMIX_LOAD_NSPACE(ns, JOB);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &size, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, 1, info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info[0]);
    memset(&a, 0, sizeof(a));
    PMIX_CONSTRUCT_LOCK(&a.lock);
    a.dir = dir;
    PMIX_THREADSHIFT(&a, do_add);
    PMIX_WAIT_THREAD(&a.lock);
    PMIX_DESTRUCT_LOCK(&a.lock);
    report("a job with a directory to remove",
           (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) && a.added &&
               0 == stat(dir, &st));

    rc = PMIx_tool_finalize();
    report("the directory is gone when the launcher has finalized",
           PMIX_SUCCESS == rc && 0 != stat(dir, &st));

    fprintf(stdout, "tool_cleanup: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
