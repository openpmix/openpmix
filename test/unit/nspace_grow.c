/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * A host changes the size of a running job on this node.
 *
 * Nothing new is needed to do that: the host revises the job's values
 * with PMIx_server_register_nspace() (an update, or the job described
 * again), registers each new process with PMIx_server_register_client()
 * and starts it the usual way, and the process joins with PMIx_Init()
 * as any other would. This checks that each of those steps leaves the
 * server and its clients agreeing on the result.
 *
 * data          -> a running client sees a revised JOB_SIZE in its own
 *                  datastore; a client that starts after the revision
 *                  sees the revised value, not the one the first client
 *                  of the job was given; and a client still running
 *                  when the host describes the whole job again sees
 *                  what that description changed
 * added rank    -> registering a rank past the namespace's count of
 *                  local procs raises the count
 * re-registered -> registering the namespace again with a larger count
 *                  raises it once, and the ranks that follow fill it
 *                  rather than raising it again
 * collectives   -> one counted before a rank was added does not wait
 *                  for it, but lists it so it is counted if it calls;
 *                  one counted after includes it
 *
 * The data reads use PMIX_OPTIONAL so the client answers from its own
 * datastore. Without it the server would answer from its copy, and the
 * check would pass whether or not the change reached the client.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define NSDATA "grow.data"
#define NSCOLL "grow.coll"

static int npass = 0, nfail = 0;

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
/* the clients                                                         */
/* ------------------------------------------------------------------ */

static int read_size(uint32_t *out)
{
    pmix_proc_t proc;
    pmix_value_t *val = NULL;
    pmix_info_t opt;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, NSDATA, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&opt, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    rc = PMIx_Get(&proc, PMIX_JOB_SIZE, &opt, 1, &val);
    PMIX_INFO_DESTRUCT(&opt);
    if (PMIX_SUCCESS != rc || NULL == val) {
        return -1;
    }
    rc = PMIx_Value_get_number(val, out, PMIX_UINT32);
    PMIX_VALUE_RELEASE(val);
    return (PMIX_SUCCESS == rc) ? 0 : -1;
}

/* the release and the change travel on different channels, so poll */
static int await_size(uint32_t want, uint32_t *got)
{
    for (int i = 0; i < 200; i++) {
        if (0 == read_size(got) && want == *got) {
            return 0;
        }
        usleep(25000);
    }
    return -1;
}

/* the client that runs through every revision: reads the size it
 * started with, then each one the host announces over the pipe */
static int run_long_client(int readyfd, int gofd)
{
    pmix_proc_t me;
    uint32_t v = 0, want;
    int rc = 0;

    if (PMIX_SUCCESS != PMIx_Init(&me, NULL, 0)) {
        return 1;
    }
    for (;;) {
        if (sizeof(want) != read(gofd, &want, sizeof(want))) {
            break;
        }
        if (0 == want) {
            break;
        }
        if (0 != await_size(want, &v)) {
            fprintf(stderr, "  client %u: wanted size %u, read %u\n",
                    (unsigned) me.rank, (unsigned) want, (unsigned) v);
            rc = 2;
            v = 0;
        }
        if (sizeof(v) != write(readyfd, &v, sizeof(v))) {
            break;
        }
    }
    PMIx_Finalize(NULL, 0);
    return rc;
}

/* a client that starts, reads the size once, and reports it as its
 * exit status */
static int run_short_client(void)
{
    pmix_proc_t me;
    uint32_t v = 0;

    if (PMIX_SUCCESS != PMIx_Init(&me, NULL, 0)) {
        return 255;
    }
    if (0 != read_size(&v)) {
        v = 254;
    }
    PMIx_Finalize(NULL, 0);
    return (int) v;
}

/* ------------------------------------------------------------------ */
/* the host                                                            */
/* ------------------------------------------------------------------ */

static pmix_server_module_t mymodule = {0};

static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "nsgrow-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

/* describe the job: nlocal < 0 revises only its size; otherwise the
 * whole description, with every rank on this node */
static pmix_status_t describe(const char *nspace, int nlocal, uint32_t size)
{
    pmix_info_t info[3];
    char *nreg = NULL, *preg = NULL, ppn[256];
    pmix_status_t rc;
    pmix_nspace_t ns;
    size_t n = 0, i;

    if (0 <= nlocal) {
        ppn[0] = '\0';
        for (i = 0; i < size; i++) {
            snprintf(ppn + strlen(ppn), sizeof(ppn) - strlen(ppn), "%s%u",
                     (0 == i) ? "" : ",", (unsigned) i);
        }
        PMIx_generate_regex(pmix_globals.hostname, &nreg);
        PMIx_generate_ppn(ppn, &preg);
        PMIX_INFO_LOAD(&info[n], PMIX_NODE_MAP, nreg, PMIX_REGEX);
        n++;
        PMIX_INFO_LOAD(&info[n], PMIX_PROC_MAP, preg, PMIX_REGEX);
        n++;
    }
    PMIX_INFO_LOAD(&info[n], PMIX_JOB_SIZE, &size, PMIX_UINT32);
    n++;
    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, nlocal, info, n, NULL, NULL);
    for (i = 0; i < n; i++) {
        PMIX_INFO_DESTRUCT(&info[i]);
    }
    free(nreg);
    free(preg);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

static pmix_status_t add_rank(const char *nspace, pmix_rank_t rank)
{
    pmix_proc_t p;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&p, nspace, rank);
    rc = PMIx_server_register_client(&p, geteuid(), getegid(), NULL, NULL, NULL);
    progress_barrier();
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

static pid_t start(pmix_rank_t rank, char *argv0, int readyfd, int gofd)
{
    pmix_proc_t p;
    char **env = PMIx_Argv_copy(environ);
    char *av[5], rbuf[32], gbuf[32];
    pid_t pid;

    PMIX_LOAD_PROCID(&p, NSDATA, rank);
    if (PMIX_SUCCESS != PMIx_server_setup_fork(&p, &env)) {
        PMIx_Argv_free(env);
        return -1;
    }
    av[0] = argv0;
    if (0 <= readyfd) {
        snprintf(rbuf, sizeof(rbuf), "%d", readyfd);
        snprintf(gbuf, sizeof(gbuf), "%d", gofd);
        av[1] = (char *) "long";
        av[2] = rbuf;
        av[3] = gbuf;
        av[4] = NULL;
    } else {
        av[1] = (char *) "short";
        av[2] = NULL;
    }
    pid = fork();
    if (0 == pid) {
        execve(argv0, av, env);
        _exit(127);
    }
    PMIx_Argv_free(env);
    return pid;
}

/* tell the running client the size to expect, and hear what it read */
static uint32_t ask(int gofd, int readyfd, uint32_t want)
{
    uint32_t got = 0;

    if (sizeof(want) != write(gofd, &want, sizeof(want)) ||
        sizeof(got) != read(readyfd, &got, sizeof(got))) {
        return 0;
    }
    return got;
}

static int run_short(pmix_rank_t rank, char *argv0)
{
    int status = 0;
    pid_t pid = start(rank, argv0, -1, -1);

    if (0 > pid || pid != waitpid(pid, &status, 0) || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

/* --- the server's view, read on the progress thread ------------------- */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *nspace;
    size_t nlocalprocs;
    bool all_registered;
    /* trackers to make or read */
    pmix_server_trkr_t *make;
    pmix_server_trkr_t *read;
    size_t nlocal;
    bool excluded[8];
} probe_t;

static pmix_namespace_t *find_ns(const char *name)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, name)) {
            return ns;
        }
    }
    return NULL;
}

static void do_probe(int sd, short args, void *cbdata)
{
    probe_t *p = (probe_t *) cbdata;
    pmix_namespace_t *ns = find_ns(p->nspace);
    pmix_proclist_t *pl;
    pmix_proc_t wc;

    (void) sd;
    (void) args;
    if (NULL != ns) {
        p->nlocalprocs = ns->nlocalprocs;
        p->all_registered = ns->all_registered;
    }
    if (NULL != p->make) {
        /* a collective over the whole job, as PMIx_Fence(NULL) makes */
        PMIX_LOAD_PROCID(&wc, p->nspace, PMIX_RANK_WILDCARD);
        p->make = pmix_server_new_tracker(NULL, &wc, 1, PMIX_FENCENB_CMD);
        p->read = p->make;
    }
    if (NULL != p->read) {
        p->nlocal = p->read->nlocal;
        memset(p->excluded, 0, sizeof(p->excluded));
        PMIX_LIST_FOREACH (pl, &p->read->excluded, pmix_proclist_t) {
            if (pl->proc.rank < 8) {
                p->excluded[pl->proc.rank] = true;
            }
        }
    }
    PMIX_WAKEUP_THREAD(&p->lock);
}

static void probe(probe_t *p)
{
    PMIX_CONSTRUCT_LOCK(&p->lock);
    PMIX_THREADSHIFT(p, do_probe);
    PMIX_WAIT_THREAD(&p->lock);
    PMIX_DESTRUCT_LOCK(&p->lock);
}

static pmix_server_trkr_t *new_fence(const char *nspace)
{
    probe_t p;

    memset(&p, 0, sizeof(p));
    p.nspace = nspace;
    p.make = (pmix_server_trkr_t *) 1; // ask for one
    probe(&p);
    return p.make;
}

static probe_t look(const char *nspace, pmix_server_trkr_t *trk)
{
    probe_t p;

    memset(&p, 0, sizeof(p));
    p.nspace = nspace;
    p.read = trk;
    probe(&p);
    return p;
}

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
} drop_t;

static void do_drop(int sd, short args, void *cbdata)
{
    drop_t *d = (drop_t *) cbdata;
    pmix_server_trkr_t *trk, *nxt;

    (void) sd;
    (void) args;
    /* the trackers here never had a contributor; take them down so
     * finalize does not wait on them */
    PMIX_LIST_FOREACH_SAFE (trk, nxt, &pmix_server_globals.collectives, pmix_server_trkr_t) {
        pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
        PMIX_RELEASE(trk);
    }
    PMIX_WAKEUP_THREAD(&d->lock);
}

static void drop_trackers(void)
{
    drop_t d;

    memset(&d, 0, sizeof(d));
    PMIX_CONSTRUCT_LOCK(&d.lock);
    PMIX_THREADSHIFT(&d, do_drop);
    PMIX_WAIT_THREAD(&d.lock);
    PMIX_DESTRUCT_LOCK(&d.lock);
}

/* ------------------------------------------------------------------ */

static void data_cases(char *argv0)
{
    int readyp[2], gop[2], status = 0;
    pid_t longpid;
    uint32_t zero = 0;
    probe_t p;

    fprintf(stdout, "--- data ---\n");
    if (0 != pipe(readyp) || 0 != pipe(gop)) {
        report("pipes", false);
        return;
    }
    report("register a job of 2 local procs, size 2",
           PMIX_SUCCESS == describe(NSDATA, 2, 2) &&
           PMIX_SUCCESS == add_rank(NSDATA, 0) &&
           PMIX_SUCCESS == add_rank(NSDATA, 1));

    longpid = start(0, argv0, readyp[1], gop[0]);
    close(readyp[1]);
    close(gop[0]);
    report("rank 0 starts and reads size 2", 2 == ask(gop[1], readyp[0], 2));

    report("the host revises the size to 3", PMIX_SUCCESS == describe(NSDATA, -1, 3));
    report("rank 0, running, reads size 3", 3 == ask(gop[1], readyp[0], 3));
    report("rank 1, started after the revision, reads size 3", 3 == run_short(1, argv0));

    report("the host adds rank 2", PMIX_SUCCESS == add_rank(NSDATA, 2));
    p = look(NSDATA, NULL);
    report("the job's local count rises to 3", 3 == p.nlocalprocs);
    report("rank 2 reads size 3", 3 == run_short(2, argv0));

    report("the host describes the job again: 4 local, size 4",
           PMIX_SUCCESS == describe(NSDATA, 4, 4));
    report("rank 0, running, reads size 4", 4 == ask(gop[1], readyp[0], 4));
    p = look(NSDATA, NULL);
    report("the job's local count is 4", 4 == p.nlocalprocs);
    report("the host adds rank 3", PMIX_SUCCESS == add_rank(NSDATA, 3));
    p = look(NSDATA, NULL);
    report("rank 3 fills the count rather than raising it",
           4 == p.nlocalprocs && p.all_registered);
    report("rank 3 reads size 4", 4 == run_short(3, argv0));

    if (sizeof(zero) != write(gop[1], &zero, sizeof(zero))) {
        report("release rank 0", false);
    }
    waitpid(longpid, &status, 0);
    report("rank 0 finishes cleanly", WIFEXITED(status) && 0 == WEXITSTATUS(status));
    close(gop[1]);
    close(readyp[0]);
}

static void collective_cases(void)
{
    pmix_server_trkr_t *t1, *t2, *t3;
    probe_t p;

    fprintf(stdout, "--- collectives ---\n");
    report("register a job of 2 local procs",
           PMIX_SUCCESS == describe(NSCOLL, 2, 2) &&
           PMIX_SUCCESS == add_rank(NSCOLL, 0) &&
           PMIX_SUCCESS == add_rank(NSCOLL, 1));

    t1 = new_fence(NSCOLL);
    p = look(NSCOLL, t1);
    report("a fence over the job counts 2", NULL != t1 && 2 == p.nlocal);

    /* grown by registering a rank */
    add_rank(NSCOLL, 2);
    p = look(NSCOLL, t1);
    report("adding rank 2: the earlier fence still counts 2", 2 == p.nlocal);
    report("adding rank 2: the earlier fence counts it only if it calls",
           p.excluded[2] && !p.excluded[0] && !p.excluded[1]);
    t2 = new_fence(NSCOLL);
    p = look(NSCOLL, t2);
    report("a fence made after counts 3", NULL != t2 && 3 == p.nlocal && !p.excluded[2]);

    /* grown by registering the job again */
    report("describe the job again: 5 local", PMIX_SUCCESS == describe(NSCOLL, 5, 5));
    p = look(NSCOLL, NULL);
    report("the local count is 5, and the job waits for its new ranks",
           5 == p.nlocalprocs && !p.all_registered);
    t3 = new_fence(NSCOLL);
    p = look(NSCOLL, t3);
    report("a fence made now counts 5", NULL != t3 && 5 == p.nlocal);

    add_rank(NSCOLL, 3);
    add_rank(NSCOLL, 4);
    p = look(NSCOLL, NULL);
    report("ranks 3 and 4 fill the count", 5 == p.nlocalprocs && p.all_registered);
    p = look(NSCOLL, t1);
    report("the first fence counts 3 and 4 only if they call",
           2 == p.nlocal && p.excluded[3] && p.excluded[4]);
    p = look(NSCOLL, t2);
    report("so does the second", 3 == p.nlocal && p.excluded[3] && p.excluded[4]);
    p = look(NSCOLL, t3);
    report("the third, counted with them, waits for them",
           5 == p.nlocal && !p.excluded[3] && !p.excluded[4]);

    drop_trackers();
}

int main(int argc, char **argv)
{
    pmix_status_t rc;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (3 < argc && 0 == strcmp(argv[1], "long")) {
        return run_long_client(atoi(argv[2]), atoi(argv[3]));
    }
    if (1 < argc && 0 == strcmp(argv[1], "short")) {
        return run_short_client();
    }

    fprintf(stdout, "=== a job changes size on this node ===\n");
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    data_cases(argv[0]);
    collective_cases();

    PMIx_server_finalize();
    fprintf(stdout, "\n=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail && 0 < npass) ? 0 : 1;
}
