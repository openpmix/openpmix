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
 * layout        -> the maps in an update are applied: this node's
 *                  LOCAL_PEERS and LOCAL_SIZE follow them, a node the
 *                  job grows onto is described (its peers, NUM_NODES,
 *                  NODE_LIST), a new rank is given the HOSTNAME and
 *                  LOCAL_RANK its place implies, a value the host gives
 *                  in the same update wins over the derived one, and a
 *                  node the job leaves is left with no peers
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

#define OTHERNODE "grow-other-node"

/* Read from THIS process's own datastore - PMIX_OPTIONAL keeps the
 * request here. A node's value names the node with PMIX_HOSTNAME; NULL
 * means this node. */
static pmix_value_t *read_local(pmix_rank_t rank, const char *key, const char *node)
{
    pmix_proc_t proc;
    pmix_value_t *val = NULL;
    pmix_info_t q[3];
    size_t nq = 0;
    bool flag = true;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, NSDATA, rank);
    PMIX_INFO_LOAD(&q[nq], PMIX_OPTIONAL, &flag, PMIX_BOOL);
    nq++;
    if (NULL != node) {
        PMIX_INFO_LOAD(&q[nq], PMIX_NODE_INFO, &flag, PMIX_BOOL);
        nq++;
        PMIX_INFO_LOAD(&q[nq], PMIX_HOSTNAME, node, PMIX_STRING);
        nq++;
    }
    rc = PMIx_Get(&proc, key, q, nq, &val);
    for (size_t n = 0; n < nq; n++) {
        PMIX_INFO_DESTRUCT(&q[n]);
    }
    return (PMIX_SUCCESS == rc) ? val : NULL;
}

static bool has_number(pmix_rank_t rank, const char *key, const char *node, uint32_t want)
{
    pmix_value_t *v = read_local(rank, key, node);
    uint32_t got = UINT32_MAX;
    bool ok;

    if (NULL == v) {
        return false;
    }
    ok = (PMIX_SUCCESS == PMIx_Value_get_number(v, &got, PMIX_UINT32) && want == got);
    PMIX_VALUE_RELEASE(v);
    return ok;
}

static bool has_string(pmix_rank_t rank, const char *key, const char *node, const char *want)
{
    pmix_value_t *v = read_local(rank, key, node);
    bool ok;

    if (NULL == v) {
        return false;
    }
    ok = (PMIX_STRING == v->type && NULL != v->data.string && 0 == strcmp(want, v->data.string));
    PMIX_VALUE_RELEASE(v);
    return ok;
}

/* The whole of a node's description, read with a NULL key: exactly one
 * PMIX_NODE_INFO_ARRAY - not one per place it has been published -
 * whose LOCAL_PEERS is "peers" */
static bool node_whole(const char *node, const char *peers)
{
    pmix_value_t *v = read_local(PMIX_RANK_UNDEF, NULL, node);
    pmix_info_t *outer, *iptr;
    size_t n, m, nouter, size, narrays = 0;
    bool ok = false;

    if (NULL == v) {
        return false;
    }
    if (PMIX_DATA_ARRAY == v->type && NULL != v->data.darray &&
        PMIX_INFO == v->data.darray->type) {
        outer = (pmix_info_t *) v->data.darray->array;
        nouter = v->data.darray->size;
        for (n = 0; n < nouter; n++) {
            if (!PMIX_CHECK_KEY(&outer[n], PMIX_NODE_INFO_ARRAY) ||
                PMIX_DATA_ARRAY != outer[n].value.type ||
                NULL == outer[n].value.data.darray ||
                PMIX_INFO != outer[n].value.data.darray->type) {
                continue;
            }
            narrays++;
            iptr = (pmix_info_t *) outer[n].value.data.darray->array;
            size = outer[n].value.data.darray->size;
            for (m = 0; m < size; m++) {
                if (PMIX_CHECK_KEY(&iptr[m], PMIX_LOCAL_PEERS)) {
                    ok = (PMIX_STRING == iptr[m].value.type &&
                          NULL != iptr[m].value.data.string &&
                          0 == strcmp(peers, iptr[m].value.data.string));
                }
            }
        }
    }
    PMIX_VALUE_RELEASE(v);
    return ok && 1 == narrays;
}

/* a key only rank 3 is given, and its value */
#define R3KEY "nsgrow.r3"
#define R3VAL 33

/* Everything the job holds, read for any rank with a NULL key, includes
 * "key" with the value "want" */
static bool all_has(const char *key, uint32_t want)
{
    pmix_value_t *v = read_local(PMIX_RANK_UNDEF, NULL, NULL);
    pmix_info_t *iptr;
    size_t n, size;
    uint32_t got;
    bool found = false;

    if (NULL == v) {
        return false;
    }
    if (PMIX_DATA_ARRAY == v->type && NULL != v->data.darray &&
        PMIX_INFO == v->data.darray->type) {
        iptr = (pmix_info_t *) v->data.darray->array;
        size = v->data.darray->size;
        for (n = 0; n < size && !found; n++) {
            found = (PMIX_CHECK_KEY(&iptr[n], key) &&
                     PMIX_SUCCESS == PMIx_Value_get_number(&iptr[n].value, &got,
                                                           PMIX_UINT32) &&
                     want == got);
        }
    }
    PMIX_VALUE_RELEASE(v);
    return found;
}

/* what each phase of the host's changes should leave this client
 * reading; 1 << n for the n-th check that fails */
static uint32_t phase_failures(uint32_t phase)
{
    const pmix_rank_t wc = PMIX_RANK_WILDCARD;
    uint32_t bad = 0;

    switch (phase) {
    case 2:
    case 3:
        bad |= has_number(wc, PMIX_JOB_SIZE, NULL, phase) ? 0 : 1;
        break;
    case 4:
        bad |= has_number(wc, PMIX_JOB_SIZE, NULL, 4) ? 0 : 1;
        bad |= has_string(wc, PMIX_LOCAL_PEERS, NULL, "0,1,2,3") ? 0 : 2;
        bad |= has_number(wc, PMIX_LOCAL_SIZE, NULL, 4) ? 0 : 4;
        /* described at registration and again now: one answer */
        bad |= node_whole(pmix_globals.hostname, "0,1,2,3") ? 0 : 8;
        break;
    case 6:
        bad |= has_number(wc, PMIX_JOB_SIZE, NULL, 6) ? 0 : 1;
        bad |= has_number(wc, PMIX_NUM_NODES, NULL, 2) ? 0 : 2;
        bad |= has_string(wc, PMIX_LOCAL_PEERS, OTHERNODE, "4,5") ? 0 : 4;
        bad |= has_number(wc, PMIX_LOCAL_SIZE, OTHERNODE, 2) ? 0 : 8;
        bad |= has_string(5, PMIX_HOSTNAME, NULL, OTHERNODE) ? 0 : 16;
        bad |= has_number(5, PMIX_LOCAL_RANK, NULL, 1) ? 0 : 32;
        /* the host's own word about rank 4, in the same update */
        bad |= has_number(4, PMIX_LOCAL_RANK, NULL, 7) ? 0 : 64;
        /* this node did not change */
        bad |= has_string(wc, PMIX_LOCAL_PEERS, NULL, "0,1,2,3") ? 0 : 128;
        break;
    case 7:
        bad |= has_number(wc, PMIX_JOB_SIZE, NULL, 4) ? 0 : 1;
        bad |= has_number(wc, PMIX_NUM_NODES, NULL, 1) ? 0 : 2;
        bad |= has_string(wc, PMIX_LOCAL_PEERS, OTHERNODE, "") ? 0 : 4;
        bad |= has_number(wc, PMIX_LOCAL_SIZE, OTHERNODE, 0) ? 0 : 8;
        bad |= node_whole(OTHERNODE, "") ? 0 : 16;
        break;
    case 8:
        /* rank 1 has gone and the size is 3, but rank 3 is still here */
        bad |= has_number(wc, PMIX_JOB_SIZE, NULL, 3) ? 0 : 1;
        bad |= has_string(wc, PMIX_LOCAL_PEERS, NULL, "0,2,3") ? 0 : 2;
        bad |= has_number(3, PMIX_LOCAL_RANK, NULL, 2) ? 0 : 4;
        /* found by searching for it, and in the whole of the job */
        bad |= has_number(PMIX_RANK_UNDEF, R3KEY, NULL, R3VAL) ? 0 : 8;
        bad |= all_has(R3KEY, R3VAL) ? 0 : 16;
        break;
    default:
        bad = 1u << 31;
    }
    return bad;
}

/* the release and the change travel on different channels, so poll */
static uint32_t await_phase(uint32_t phase)
{
    uint32_t bad = 0;

    for (int i = 0; i < 200; i++) {
        bad = phase_failures(phase);
        if (0 == bad) {
            return 0;
        }
        usleep(25000);
    }
    return bad;
}

/* the client that runs through every revision: the host names a phase,
 * and it reports which of that phase's checks still fail */
static int run_long_client(int readyfd, int gofd)
{
    pmix_proc_t me;
    uint32_t phase, bad;
    int rc = 0;

    if (PMIX_SUCCESS != PMIx_Init(&me, NULL, 0)) {
        return 1;
    }
    for (;;) {
        if (sizeof(phase) != read(gofd, &phase, sizeof(phase)) || 0 == phase) {
            break;
        }
        bad = await_phase(phase);
        if (0 != bad) {
            fprintf(stderr, "  client %u: phase %u checks failing: 0x%x\n",
                    (unsigned) me.rank, (unsigned) phase, (unsigned) bad);
            rc = 2;
        }
        if (sizeof(bad) != write(readyfd, &bad, sizeof(bad))) {
            break;
        }
    }
    PMIx_Finalize(NULL, 0);
    return rc;
}

/* A client that starts, reads one value, and reports it as its exit
 * status: the job's size, or with "lrank" its own LOCAL_RANK */
static int run_short_client(bool lrank)
{
    pmix_proc_t me;
    uint32_t v = 254;
    pmix_value_t *val;

    if (PMIX_SUCCESS != PMIx_Init(&me, NULL, 0)) {
        return 255;
    }
    val = read_local(lrank ? me.rank : PMIX_RANK_WILDCARD,
                     lrank ? PMIX_LOCAL_RANK : PMIX_JOB_SIZE, NULL);
    if (NULL != val) {
        if (PMIX_SUCCESS != PMIx_Value_get_number(val, &v, PMIX_UINT32)) {
            v = 253;
        }
        PMIX_VALUE_RELEASE(val);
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

/* Describe the job: nlocal < 0 revises only its size, unless a layout
 * is given; otherwise the whole description. The layout is the proc map
 * - "0,1;2,3" - for this node and, if it has a second node's ranks,
 * OTHERNODE; NULL puts every rank on this node. Any extra entries ride
 * along. */
static pmix_status_t describe_with(const char *nspace, int nlocal, uint32_t size,
                                   const char *layout, pmix_info_t *extra, size_t nextra)
{
    pmix_info_t info[8];
    char *nreg = NULL, *preg = NULL, ppn[256], nodes[512];
    pmix_status_t rc;
    pmix_nspace_t ns;
    size_t n = 0, i;

    if (0 <= nlocal || NULL != layout) {
        if (NULL == layout) {
            ppn[0] = '\0';
            for (i = 0; i < size; i++) {
                snprintf(ppn + strlen(ppn), sizeof(ppn) - strlen(ppn), "%s%u",
                         (0 == i) ? "" : ",", (unsigned) i);
            }
            layout = ppn;
        }
        if (NULL != strchr(layout, ';')) {
            snprintf(nodes, sizeof(nodes), "%s,%s", pmix_globals.hostname, OTHERNODE);
        } else {
            snprintf(nodes, sizeof(nodes), "%s", pmix_globals.hostname);
        }
        PMIx_generate_regex(nodes, &nreg);
        PMIx_generate_ppn(layout, &preg);
        PMIX_INFO_LOAD(&info[n], PMIX_NODE_MAP, nreg, PMIX_REGEX);
        n++;
        PMIX_INFO_LOAD(&info[n], PMIX_PROC_MAP, preg, PMIX_REGEX);
        n++;
    }
    PMIX_INFO_LOAD(&info[n], PMIX_JOB_SIZE, &size, PMIX_UINT32);
    n++;
    for (i = 0; i < nextra && n < 8; i++) {
        /* shallow: the caller owns them */
        memcpy(&info[n], &extra[i], sizeof(pmix_info_t));
        n++;
    }
    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, nlocal, info, n, NULL, NULL);
    for (i = 0; i < n - nextra; i++) {
        PMIX_INFO_DESTRUCT(&info[i]);
    }
    free(nreg);
    free(preg);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

static pmix_status_t describe(const char *nspace, int nlocal, uint32_t size)
{
    return describe_with(nspace, nlocal, size, NULL, NULL, 0);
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

static pid_t start(pmix_rank_t rank, char *argv0, int readyfd, int gofd, const char *mode)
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
        av[1] = (char *) mode;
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

/* tell the running client which phase to check, and hear which of its
 * checks failed - 0 for none */
static uint32_t ask(int gofd, int readyfd, uint32_t phase)
{
    uint32_t bad = UINT32_MAX;

    if (sizeof(phase) != write(gofd, &phase, sizeof(phase)) ||
        sizeof(bad) != read(readyfd, &bad, sizeof(bad))) {
        return UINT32_MAX;
    }
    return bad;
}

static int run_short(pmix_rank_t rank, char *argv0, const char *mode)
{
    int status = 0;
    pid_t pid = start(rank, argv0, -1, -1, mode);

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

    longpid = start(0, argv0, readyp[1], gop[0], NULL);
    close(readyp[1]);
    close(gop[0]);
    report("rank 0 starts and reads size 2", 0 == ask(gop[1], readyp[0], 2));

    report("the host revises the size to 3", PMIX_SUCCESS == describe(NSDATA, -1, 3));
    report("rank 0, running, reads size 3", 0 == ask(gop[1], readyp[0], 3));
    report("rank 1, started after the revision, reads size 3", 3 == run_short(1, argv0, "short"));

    report("the host adds rank 2", PMIX_SUCCESS == add_rank(NSDATA, 2));
    p = look(NSDATA, NULL);
    report("the job's local count rises to 3", 3 == p.nlocalprocs);
    report("rank 2 reads size 3", 3 == run_short(2, argv0, "short"));

    report("the host describes the job again: 4 local, size 4",
           PMIX_SUCCESS == describe(NSDATA, 4, 4));
    report("rank 0, running, reads size 4 and this node's new peers",
           0 == ask(gop[1], readyp[0], 4));
    p = look(NSDATA, NULL);
    report("the job's local count is 4", 4 == p.nlocalprocs);
    report("the host adds rank 3", PMIX_SUCCESS == add_rank(NSDATA, 3));
    p = look(NSDATA, NULL);
    report("rank 3 fills the count rather than raising it",
           4 == p.nlocalprocs && p.all_registered);
    report("rank 3 reads size 4", 4 == run_short(3, argv0, "short"));
    report("rank 3 reads the LOCAL_RANK its place gives it", 3 == run_short(3, argv0, "lrank"));

    fprintf(stdout, "--- layout ---\n");
    {
        pmix_info_t extra;
        pmix_data_array_t *da;
        pmix_info_t *iptr;
        pmix_rank_t r4 = 4;
        uint16_t lr = 7;

        /* the host's own word about rank 4, in the update that adds it */
        da = PMIx_Data_array_create(2, PMIX_INFO);
        iptr = (pmix_info_t *) da->array;
        PMIX_INFO_LOAD(&iptr[0], PMIX_RANK, &r4, PMIX_PROC_RANK);
        PMIX_INFO_LOAD(&iptr[1], PMIX_LOCAL_RANK, &lr, PMIX_UINT16);
        PMIX_INFO_CONSTRUCT(&extra);
        PMIX_LOAD_KEY(extra.key, PMIX_PROC_INFO_ARRAY);
        extra.value.type = PMIX_DATA_ARRAY;
        extra.value.data.darray = da;
        report("the host grows the job onto a second node: size 6",
               PMIX_SUCCESS == describe_with(NSDATA, -1, 6, "0,1,2,3;4,5", &extra, 1));
        PMIX_INFO_DESTRUCT(&extra);
    }
    report("rank 0, running, reads the second node, the new ranks and the host's value",
           0 == ask(gop[1], readyp[0], 6));
    report("restating that description changes nothing",
           PMIX_SUCCESS == describe_with(NSDATA, -1, 6, "0,1,2,3;4,5", NULL, 0) &&
           0 == ask(gop[1], readyp[0], 6));
    report("the host shrinks the job back off the second node: size 4",
           PMIX_SUCCESS == describe_with(NSDATA, -1, 4, "0,1,2,3", NULL, 0));
    report("rank 0, running, reads the second node with no peers",
           0 == ask(gop[1], readyp[0], 7));

    /* A shrink does not renumber the ranks that remain, so a live rank
     * can sit at or above the job's new size */
    fprintf(stdout, "--- a rank leaves from the middle ---\n");
    {
        pmix_proc_t gone;

        PMIX_LOAD_PROCID(&gone, NSDATA, 1);
        PMIx_server_deregister_client(&gone, NULL, NULL);
        progress_barrier();
    }
    {
        pmix_info_t extra;
        pmix_data_array_t *da;
        pmix_info_t *iptr;
        pmix_rank_t r3 = 3;
        uint32_t r3val = R3VAL;

        da = PMIx_Data_array_create(2, PMIX_INFO);
        iptr = (pmix_info_t *) da->array;
        PMIX_INFO_LOAD(&iptr[0], PMIX_RANK, &r3, PMIX_PROC_RANK);
        PMIX_INFO_LOAD(&iptr[1], R3KEY, &r3val, PMIX_UINT32);
        PMIX_INFO_CONSTRUCT(&extra);
        PMIX_LOAD_KEY(extra.key, PMIX_PROC_INFO_ARRAY);
        extra.value.type = PMIX_DATA_ARRAY;
        extra.value.data.darray = da;
        report("the host removes rank 1: size 3, ranks 0,2,3",
               PMIX_SUCCESS == describe_with(NSDATA, -1, 3, "0,2,3", &extra, 1));
        PMIX_INFO_DESTRUCT(&extra);
    }
    report("rank 0, running, reads the new size and rank 3's place",
           0 == ask(gop[1], readyp[0], 8));
    report("rank 3, started after the change, reads the LOCAL_RANK its place gives it",
           2 == run_short(3, argv0, "lrank"));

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
        return run_short_client(false);
    }
    if (1 < argc && 0 == strcmp(argv[1], "lrank")) {
        return run_short_client(true);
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
