/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Which processes a resource monitor samples, and on whose behalf.
 *
 * A process is known by a pid and read from the kernel. A PMIx process
 * named in PMIX_MONITOR_TARGET_PROCS (or covered by "every process") is
 * sampled at the pid its host recorded with PMIx_Store_internal
 * (PMIX_PROC_PID), never at one the process claimed, and is skipped when
 * there is none. A pid named in PMIX_MONITOR_TARGET_PIDS is sampled only if
 * it belongs to the requester - to the host, anything - and one that does
 * not is left out exactly as one with no process is; -1 is every process
 * with the requester's uid. Each process must still belong to the expected owner
 * when it is read. A request relayed by the host (PMIX_MONITOR_PROXY) must
 * say whom it is for, and a requester's periodic monitors end when it
 * leaves.
 *
 * This runs a real server with a stub host module. Every call into pstat
 * is made on the progress thread, where the server makes them.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/pstat/base/base.h"
#include "src/mca/pstat/pstat.h"
#include "src/common/pmix_user_worker.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_runas.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#    include <sys/prctl.h>
#endif

#define NS_MINE  "pstp-mine"  // owned by us
#define NS_OTHER "pstp-other" // owned by another uid

#include "cost.h"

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

/* ------------------------------------------------------------------ */
/* running a call on the progress thread                               */
/* ------------------------------------------------------------------ */

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    void (*fn)(void *);
    void *arg;
} shift_t;
static PMIX_CLASS_INSTANCE(shift_t, pmix_object_t, NULL, NULL);

static void shifted(int sd, short args, void *cbdata)
{
    shift_t *s = (shift_t *) cbdata;
    (void) sd;
    (void) args;
    s->fn(s->arg);
    PMIX_WAKEUP_THREAD(&s->lock);
}

static void on_progress(void (*fn)(void *), void *arg)
{
    shift_t *s = PMIX_NEW(shift_t);

    PMIX_CONSTRUCT_LOCK(&s->lock);
    s->fn = fn;
    s->arg = arg;
    PMIX_THREADSHIFT(s, shifted);
    PMIX_WAIT_THREAD(&s->lock);
    PMIX_DESTRUCT_LOCK(&s->lock);
    PMIX_RELEASE(s);
}

/* ------------------------------------------------------------------ */
/* the jobs and peers                                                  */
/* ------------------------------------------------------------------ */

static pmix_status_t reg(const char *name, uid_t uid, gid_t gid)
{
    pmix_info_t info[6];
    pmix_nspace_t ns;
    pmix_proc_t proc;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = 2, u32;
    size_t n;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0,1", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &nprocs, PMIX_UINT32);
    u32 = (uint32_t) uid;
    PMIX_INFO_LOAD(&info[4], PMIX_USERID, &u32, PMIX_UINT32);
    u32 = (uint32_t) gid;
    PMIX_INFO_LOAD(&info[5], PMIX_GRPID, &u32, PMIX_UINT32);
    free(noderegex);
    free(ppnregex);
    PMIX_LOAD_NSPACE(ns, name);
    rc = PMIx_server_register_nspace(ns, 2, info, 6, NULL, NULL);
    for (n = 0; n < 6; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        return rc;
    }
    /* both ranks are local */
    for (n = 0; n < 2; n++) {
        PMIX_LOAD_PROCID(&proc, name, (pmix_rank_t) n);
        rc = PMIx_server_register_client(&proc, uid, gid, NULL, NULL, NULL);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

/* what a launcher does once it has started a process */
static void record_pid(const char *name, pmix_rank_t rank, pid_t pid)
{
    pmix_proc_t proc;
    pmix_value_t v;

    PMIX_LOAD_PROCID(&proc, name, rank);
    PMIX_VALUE_LOAD(&v, &pid, PMIX_PID);
    (void) PMIx_Store_internal(&proc, PMIX_PROC_PID, &v);
    PMIX_VALUE_DESTRUCT(&v);
}

static pmix_namespace_t *find_ns(const char *name)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && 0 == strcmp(ns->nspace, name)) {
            return ns;
        }
    }
    return NULL;
}

/* a connected client of ours, as far as the server's tables go */
static pmix_peer_t *make_peer(const char *nsname, pmix_rank_t rank, uid_t uid, gid_t gid)
{
    pmix_namespace_t *nptr;
    pmix_peer_t *p;

    nptr = find_ns(nsname);
    if (NULL == nptr) {
        return NULL;
    }
    if (NULL == nptr->compat.bfrops) {
        memcpy(&nptr->compat, &pmix_globals.mypeer->nptr->compat, sizeof(pmix_personality_t));
    }
    p = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    p->nptr = nptr;
    memcpy(&p->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    p->info = PMIX_NEW(pmix_rank_info_t);
    p->info->pname.nspace = strdup(nsname);
    p->info->pname.rank = rank;
    p->info->uid = uid;
    p->info->gid = gid;
    /* "connected" - nothing reads from it */
    p->sd = dup(STDIN_FILENO);
    p->index = pmix_pointer_array_add(&pmix_server_globals.clients, p);
    return p;
}

static void drop_peer(pmix_peer_t *p)
{
    pmix_pointer_array_set_item(&pmix_server_globals.clients, p->index, NULL);
    PMIX_RELEASE(p); /* closes the descriptor */
}

/* ------------------------------------------------------------------ */
/* calls, made on the progress thread                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    pmix_proc_t requestor;
    pmix_info_t *dirs;
    size_t ndirs;
    pmix_list_t targets;
    pmix_status_t rc;
    /* a query */
    bool query;
    pmix_info_t *results;
    size_t nresults;
    atomic_int answered;
} call_t;

static void answered(pmix_status_t status, pmix_info_t *results, size_t nresults, void *cbdata)
{
    call_t *c = (call_t *) cbdata;

    c->rc = status;
    c->results = results;
    c->nresults = nresults;
    atomic_store(&c->answered, 1);
}

static void do_call(void *arg)
{
    call_t *c = (call_t *) arg;
    pmix_info_t monitor;
    pmix_status_t rc;

    if (!c->query) {
        c->rc = pmix_pstat_base_targets(&c->requestor, c->dirs, c->ndirs, &c->targets);
        return;
    }
    /* every field */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_PROC_RESOURCE_USAGE);
    rc = pmix_pstat.query(&c->requestor, &monitor, PMIX_SUCCESS, c->dirs, c->ndirs, answered, c);
    if (PMIX_SUCCESS != rc) {
        answered(rc, NULL, 0, c);
    }
}

static bool wait_answer(call_t *c)
{
    int n;

    for (n = 0; n < 10000 && 0 == atomic_load(&c->answered); n++) {
        usleep(1000);
    }
    return 0 != atomic_load(&c->answered);
}

/* make the call, and wait for the answer to a query */
static void run_call(call_t *c)
{
    on_progress(do_call, c);
    if (c->query && !wait_answer(c)) {
        report("a query is answered", false);
    }
}

static void call_init(call_t *c, const char *ns, pmix_rank_t rank)
{
    memset(c, 0, sizeof(*c));
    PMIX_LOAD_PROCID(&c->requestor, ns, rank);
    PMIX_CONSTRUCT(&c->targets, pmix_list_t);
}

static void call_done(call_t *c)
{
    PMIX_LIST_DESTRUCT(&c->targets);
    if (NULL != c->results) {
        PMIX_INFO_FREE(c->results, c->nresults);
    }
}

/* the requester the host is - not one of our clients or tools */
static void as_host(call_t *c)
{
    call_init(c, pmix_globals.myid.nspace, pmix_globals.myid.rank);
}

static pmix_info_t *target_procs(const char *ns, pmix_rank_t rank)
{
    pmix_info_t *dir;
    pmix_data_array_t da;
    pmix_proc_t proc;

    PMIX_LOAD_PROCID(&proc, ns, rank);
    da.type = PMIX_PROC;
    da.size = 1;
    da.array = &proc;
    PMIX_INFO_CREATE(dir, 1);
    PMIX_INFO_LOAD(&dir[0], PMIX_MONITOR_TARGET_PROCS, &da, PMIX_DATA_ARRAY);
    return dir;
}

static pmix_info_t *target_pids(const pid_t *pids, size_t n)
{
    pmix_info_t *dir;
    pmix_data_array_t da;
    pmix_node_pid_t np[2];
    size_t m;

    memset(np, 0, sizeof(np));
    for (m = 0; m < n; m++) {
        np[m].hostname = pmix_globals.hostname;
        np[m].nodeid = pmix_globals.nodeid;
        np[m].pid = pids[m];
    }
    da.type = PMIX_NODE_PID;
    da.size = n;
    da.array = np;
    PMIX_INFO_CREATE(dir, 1);
    PMIX_INFO_LOAD(&dir[0], PMIX_MONITOR_TARGET_PIDS, &da, PMIX_DATA_ARRAY);
    return dir;
}

static pmix_info_t *target_pid(pid_t pid)
{
    return target_pids(&pid, 1);
}

/* a pid no process has */
static pid_t absent_pid(void)
{
    pid_t pid;

    for (pid = 99998; 1 < pid; pid--) {
        if (0 != kill(pid, 0) && ESRCH == errno) {
            return pid;
        }
    }
    return 0;
}

static pmix_pstat_target_t *only_target(call_t *c)
{
    if (1 != pmix_list_get_size(&c->targets)) {
        return NULL;
    }
    return (pmix_pstat_target_t *) pmix_list_get_first(&c->targets);
}

/* How many processes a query's answer reports, and whether our own pid is
 * among them */
static size_t sampled(call_t *c, bool *self)
{
    size_t n, m, count = 0;
    pmix_data_array_t *da;
    pmix_info_t *fields;
    pid_t pid;

    *self = false;
    for (n = 0; NULL != c->results && n < c->nresults; n++) {
        if (!PMIx_Check_key(c->results[n].key, PMIX_PROC_RESOURCE_USAGE) ||
            PMIX_DATA_ARRAY != c->results[n].value.type) {
            continue;
        }
        ++count;
        da = c->results[n].value.data.darray;
        fields = (pmix_info_t *) da->array;
        for (m = 0; m < da->size; m++) {
            if (PMIx_Check_key(fields[m].key, PMIX_PROC_PID) &&
                PMIX_SUCCESS == PMIx_Value_get_number(&fields[m].value, &pid, PMIX_PID) &&
                getpid() == pid) {
                *self = true;
            }
        }
    }
    return count;
}

/* ------------------------------------------------------------------ */

static void test_named(void)
{
    call_t c;
    pmix_pstat_target_t *t;
    bool self;

    /* rank 0 of our job was launched at our own pid; rank 1 has no
     * recorded pid */
    as_host(&c);
    c.dirs = target_procs(NS_MINE, PMIX_RANK_WILDCARD);
    c.ndirs = 1;
    run_call(&c);
    t = only_target(&c);
    report("a named job covers the processes its host recorded a pid for",
           PMIX_SUCCESS == c.rc && NULL != t && t->named && 0 == t->name.rank &&
               getpid() == t->pid && geteuid() == t->owner);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);

    as_host(&c);
    c.dirs = target_procs(NS_MINE, 1);
    c.ndirs = 1;
    run_call(&c);
    report("a named process with no recorded pid is skipped",
           PMIX_SUCCESS == c.rc && 0 == pmix_list_get_size(&c.targets));
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);

    /* sampled at the recorded pid, as the job's owner's process */
    as_host(&c);
    c.dirs = target_procs(NS_MINE, 0);
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    report("a named process is sampled at its recorded pid",
           PMIX_SUCCESS == c.rc && 1 == sampled(&c, &self) && self);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);

    /* another user's process whose recorded pid is ours: the process
     * there is not the user the host registered it as, so it is not read */
    as_host(&c);
    c.dirs = target_procs(NS_OTHER, 0);
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    report("a recorded pid whose process is not the registered user's is not sampled",
           PMIX_SUCCESS == c.rc && 0 == sampled(&c, &self));
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
}

/* Job access. The server's own user may access every job, so the
 * requester here is another user's client - a process of NS_OTHER */
static void test_jobs(pmix_peer_t *stranger)
{
    call_t c;
    pmix_pstat_target_t *t;

    call_init(&c, stranger->info->pname.nspace, stranger->info->pname.rank);
    c.dirs = target_procs(NS_MINE, PMIX_RANK_WILDCARD);
    c.ndirs = 1;
    run_call(&c);
    report("a client naming another user's job is refused", PMIX_ERR_NO_PERMISSIONS == c.rc);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);

    /* "every process" leaves it out */
    call_init(&c, stranger->info->pname.nspace, stranger->info->pname.rank);
    run_call(&c);
    t = only_target(&c);
    report("every process, for a client, is only those of jobs it may access",
           PMIX_SUCCESS == c.rc && NULL != t && 0 == strcmp(t->name.nspace, NS_OTHER));
    call_done(&c);
}

/* A list of targets with nothing in it is every process, as it is where
 * the nodes that a request is for are found */
static void test_empty_targets(void)
{
    static const struct {
        const char *what, *key;
        pmix_data_type_t type;
    } cases[] = {
        {"an empty list of processes is every process", PMIX_MONITOR_TARGET_PROCS, PMIX_PROC},
        {"so is an empty list of pids", PMIX_MONITOR_TARGET_PIDS, PMIX_NODE_PID}};
    call_t c;
    size_t n, all;

    as_host(&c);
    run_call(&c);
    all = pmix_list_get_size(&c.targets);
    call_done(&c);
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        as_host(&c);
        PMIX_INFO_CREATE(c.dirs, 1);
        c.ndirs = 1;
        PMIX_LOAD_KEY(c.dirs[0].key, cases[n].key);
        c.dirs[0].value.type = PMIX_DATA_ARRAY;
        PMIX_DATA_ARRAY_CREATE(c.dirs[0].value.data.darray, 0, cases[n].type);
        run_call(&c);
        report(cases[n].what, PMIX_SUCCESS == c.rc && 0 < all &&
                                  all == pmix_list_get_size(&c.targets));
        PMIX_INFO_FREE(c.dirs, c.ndirs);
        call_done(&c);
    }
}

/* Bare pids. These are the requester's by ownership, which the kernel
 * reports - so the requester runs as our own user */
/* one process of a job named over and over, the last the search comes to */
static void name_again(void *arg)
{
    size_t n = *(size_t *) arg, k;
    pmix_namespace_t *ns = PMIX_NEW(pmix_namespace_t);
    pmix_rank_info_t *info;
    pmix_info_t dir;
    pmix_data_array_t da;
    pmix_proc_t *procs;
    call_t c;

    ns->nspace = strdup("pstat.ut.many");
    for (k = 0; k < n; k++) {
        info = PMIX_NEW(pmix_rank_info_t);
        info->pname.nspace = strdup(ns->nspace);
        info->pname.rank = k;
        pmix_list_append(&ns->ranks, &info->super);
    }
    pmix_list_append(&pmix_globals.nspaces, &ns->super);
    PMIX_PROC_CREATE(procs, n);
    for (k = 0; k < n; k++) {
        PMIX_LOAD_PROCID(&procs[k], ns->nspace, n - 1);
    }
    da.type = PMIX_PROC;
    da.size = n;
    da.array = procs;
    PMIX_INFO_CONSTRUCT(&dir);
    PMIX_LOAD_KEY(dir.key, PMIX_MONITOR_TARGET_PROCS);
    dir.value.type = PMIX_DATA_ARRAY;
    dir.value.data.darray = &da;
    as_host(&c);
    if (PMIX_SUCCESS != pmix_pstat_base_targets(&c.requestor, &dir, 1, &c.targets)) {
        ++nfail;
    }
    call_done(&c);
    PMIX_PROC_FREE(procs, n);
    pmix_list_remove_item(&pmix_globals.nspaces, &ns->super);
    PMIX_RELEASE(ns);
}

static void again_many(size_t n, void *arg)
{
    (void) arg;
    on_progress(name_again, &n);
}

static void test_pids(pmix_peer_t *me)
{
    call_t c;
    pmix_pstat_target_t *t;
    pmix_node_pid_t *np;
    bool self;

    /* a bare pid of its own */
    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    c.dirs = target_pid(getpid());
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    report("a client may monitor a process it owns",
           PMIX_SUCCESS == c.rc && 1 == sampled(&c, &self) && self);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);

    /* a bare pid no process has */
    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    c.dirs = target_pid(absent_pid());
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    report("a pid with no process is answered with no results",
           PMIX_SUCCESS == c.rc && 0 == c.nresults);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);

    /* a bare pid of another user's - pid 1 is root's */
    if (0 != geteuid()) {
        pid_t both[2];

        call_init(&c, me->info->pname.nspace, me->info->pname.rank);
        c.dirs = target_pid(1);
        c.ndirs = 1;
        run_call(&c);
        report("a process the client does not own is left out",
               PMIX_SUCCESS == c.rc && 0 == pmix_list_get_size(&c.targets));
        PMIX_INFO_FREE(c.dirs, c.ndirs);
        call_done(&c);

        call_init(&c, me->info->pname.nspace, me->info->pname.rank);
        c.dirs = target_pid(1);
        c.ndirs = 1;
        c.query = true;
        run_call(&c);
        report("and is answered as a pid with no process is",
               PMIX_SUCCESS == c.rc && 0 == c.nresults);
        PMIX_INFO_FREE(c.dirs, c.ndirs);
        call_done(&c);

        both[0] = getpid();
        both[1] = 1;
        call_init(&c, me->info->pname.nspace, me->info->pname.rank);
        c.dirs = target_pids(both, 2);
        c.ndirs = 1;
        c.query = true;
        run_call(&c);
        report("a request naming one of each samples the client's own",
               PMIX_SUCCESS == c.rc && 1 == sampled(&c, &self) && self);
        PMIX_INFO_FREE(c.dirs, c.ndirs);
        call_done(&c);

        as_host(&c);
        c.dirs = target_pid(1);
        c.ndirs = 1;
        run_call(&c);
        t = only_target(&c);
        report("the host may monitor any process", PMIX_SUCCESS == c.rc && NULL != t &&
                                                       1 == t->pid && 0 == t->owner);
        PMIX_INFO_FREE(c.dirs, c.ndirs);
        call_done(&c);
    }

    /* named by host alone, as most requests do: the nodeid that was not
     * given must not match the one we were not given either */
    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    c.dirs = target_pid(getpid());
    c.ndirs = 1;
    np = (pmix_node_pid_t *) c.dirs[0].value.data.darray->array;
    free(np->hostname);
    np->hostname = strdup("pstp-elsewhere");
    np->nodeid = UINT32_MAX;
    run_call(&c);
    report("a pid on another node is not ours for want of a nodeid",
           PMIX_SUCCESS == c.rc && 0 == pmix_list_get_size(&c.targets));
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);

    /* -1: every process with the requester's uid, found when sampled */
    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    c.dirs = target_pid(-1);
    c.ndirs = 1;
    run_call(&c);
    t = only_target(&c);
    report("pid -1 is every process with the requester's uid",
           PMIX_SUCCESS == c.rc && NULL != t && -1 == t->pid && geteuid() == t->owner);
    /* named twice, sampled once */
    c.rc = PMIX_ERROR;
    run_call(&c);
    report("pid -1 named twice is one target",
           PMIX_SUCCESS == c.rc && 1 == pmix_list_get_size(&c.targets));
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    c.dirs = target_pid(-1);
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    report("pid -1 samples the requester's own processes",
           PMIX_SUCCESS == c.rc && 1 <= sampled(&c, &self) && self);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
}

#if defined(__linux__)
/* A process names its own command, and that name sits in parentheses in
 * /proc/<pid>/stat - so a name that holds a ")" of its own must not cut
 * the parse short. The child renames itself; its sample must report the
 * whole name, and its own pid. */
static void test_paren_command(pmix_peer_t *me)
{
    static const char name[] = "pp) 9 Z";
    char path[64], comm[64] = {0};
    call_t c;
    pmix_data_array_t *da;
    pmix_info_t *fields;
    bool gotname = false, gotpid = false;
    pid_t child, pid;
    FILE *fp;
    size_t n, m;
    int tries, status;

    child = fork();
    if (0 > child) {
        report("paren command: fork", 0);
        return;
    }
    if (0 == child) {
        (void) prctl(PR_SET_NAME, name, 0, 0, 0);
        pause();
        _exit(0);
    }
    /* wait for the rename to take */
    snprintf(path, sizeof(path), "/proc/%d/comm", (int) child);
    for (tries = 0; tries < 500; tries++) {
        if (NULL != (fp = fopen(path, "r"))) {
            if (NULL != fgets(comm, sizeof(comm), fp)) {
                comm[strcspn(comm, "\n")] = '\0';
            }
            fclose(fp);
            if (0 == strcmp(comm, name)) {
                break;
            }
        }
        usleep(10000);
    }

    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    c.dirs = target_pid(child);
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    for (n = 0; NULL != c.results && n < c.nresults; n++) {
        if (!PMIx_Check_key(c.results[n].key, PMIX_PROC_RESOURCE_USAGE) ||
            PMIX_DATA_ARRAY != c.results[n].value.type) {
            continue;
        }
        da = c.results[n].value.data.darray;
        fields = (pmix_info_t *) da->array;
        for (m = 0; m < da->size; m++) {
            if (PMIx_Check_key(fields[m].key, PMIX_CMD_LINE) &&
                PMIX_STRING == fields[m].value.type &&
                0 == strcmp(fields[m].value.data.string, name)) {
                gotname = true;
            } else if (PMIx_Check_key(fields[m].key, PMIX_PROC_PID) &&
                       PMIX_SUCCESS == PMIx_Value_get_number(&fields[m].value, &pid, PMIX_PID) &&
                       child == pid) {
                gotpid = true;
            }
        }
    }
    report("a command name holding \")\" is read whole", PMIX_SUCCESS == c.rc && gotname);
    report("and the sample is the process's own", PMIX_SUCCESS == c.rc && gotpid);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
    kill(child, SIGKILL);
    (void) waitpid(child, &status, 0);
}
#endif

static void test_relay(void)
{
    call_t c;
    pmix_proc_t remote;
    pmix_info_t *dirs;
    /* a user who owns neither job */
    uint32_t uid = (uint32_t) geteuid() + 2;

    /* relayed, but not saying for whom: not the host's own */
    PMIX_LOAD_PROCID(&remote, "pstp-remote", 0);
    call_init(&c, "pstp-remote", 0);
    PMIX_INFO_CREATE(dirs, 1);
    PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_PROXY, &remote, PMIX_PROC);
    c.dirs = dirs;
    c.ndirs = 1;
    run_call(&c);
    report("a relayed request that does not say for whom is refused",
           PMIX_ERR_NO_PERMISSIONS == c.rc);
    PMIX_INFO_FREE(dirs, 1);
    call_done(&c);

    /* relayed for another user: our job is not theirs */
    call_init(&c, "pstp-remote", 0);
    PMIX_INFO_CREATE(dirs, 2);
    PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_PROXY, &remote, PMIX_PROC);
    PMIX_INFO_LOAD(&dirs[1], PMIX_USERID, &uid, PMIX_UINT32);
    c.dirs = dirs;
    c.ndirs = 2;
    run_call(&c);
    report("a relayed request is held to the user it is for",
           PMIX_SUCCESS == c.rc && 0 == pmix_list_get_size(&c.targets));
    PMIX_INFO_FREE(dirs, 2);
    call_done(&c);
}

static void lost(void *arg)
{
    pmix_pstat_base_peer_lost((struct pmix_peer_t *) arg);
}

static void start_monitor(pmix_peer_t *me)
{
    call_t c;
    uint32_t rate = 3600;

    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    PMIX_INFO_CREATE(c.dirs, 2);
    PMIX_INFO_LOAD(&c.dirs[0], PMIX_MONITOR_RESOURCE_RATE, &rate, PMIX_UINT32);
    PMIX_INFO_LOAD(&c.dirs[1], PMIX_MONITOR_ID, "pstp-mon", PMIX_STRING);
    c.ndirs = 2;
    c.query = true;
    run_call(&c);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
}

/* Start a periodic monitor for requester; returns the query's status */
static pmix_status_t start_periodic(const pmix_proc_t *requester)
{
    call_t c;
    uint32_t rate = 3600;
    pmix_status_t rc;

    call_init(&c, requester->nspace, requester->rank);
    PMIX_INFO_CREATE(c.dirs, 1);
    PMIX_INFO_LOAD(&c.dirs[0], PMIX_MONITOR_RESOURCE_RATE, &rate, PMIX_UINT32);
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    rc = c.rc;
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
    return rc;
}

/* Each periodic monitor is a timer this server services until it ends,
 * so one requester may hold only pstat_base_max_monitors_per_peer of
 * them. The host is not limited. */
static void test_limit(pmix_peer_t *me)
{
    int saved = pmix_pstat_base.max_per_peer;
    size_t before = pmix_list_get_size(&pmix_pstat_base.ops);
    pmix_proc_t mine;
    bool ok = true;
    int n;

    PMIX_LOAD_PROCID(&mine, me->info->pname.nspace, me->info->pname.rank);

    pmix_pstat_base.max_per_peer = 3;
    for (n = 0; n < 3; n++) {
        ok = ok && (PMIX_SUCCESS == start_periodic(&mine));
    }
    report("a requester may hold monitors up to the limit",
           ok && before + 3 == pmix_list_get_size(&pmix_pstat_base.ops));
    report("one more is refused",
           PMIX_ERR_OUT_OF_RESOURCE == start_periodic(&mine) &&
               before + 3 == pmix_list_get_size(&pmix_pstat_base.ops));
    report("the host is not limited",
           PMIX_SUCCESS == start_periodic(&pmix_globals.myid) &&
               before + 4 == pmix_list_get_size(&pmix_pstat_base.ops));
    on_progress(lost, me);
    report("the requester's monitors end with it",
           before + 1 == pmix_list_get_size(&pmix_pstat_base.ops));
    pmix_pstat_base.max_per_peer = saved;
}

static pmix_status_t start_as(const pmix_peer_t *peer)
{
    pmix_proc_t name;

    PMIX_LOAD_PROCID(&name, peer->info->pname.nspace, peer->info->pname.rank);
    return start_periodic(&name);
}

static void test_departure(pmix_peer_t *me)
{
    pmix_peer_t *clone;

    start_monitor(me);
    report("a periodic monitor is kept", 1 == pmix_list_get_size(&pmix_pstat_base.ops));

    /* a fork/exec'd clone shares the requester's name: the monitor is the
     * name's until the last of them leaves */
    clone = make_peer(NS_MINE, me->info->pname.rank, me->info->uid, me->info->gid);
    on_progress(lost, me);
    report("a monitor outlives its requester while a clone is connected",
           1 == pmix_list_get_size(&pmix_pstat_base.ops));
    drop_peer(clone);
    on_progress(lost, me);
    report("a monitor ends when its requester leaves",
           0 == pmix_list_get_size(&pmix_pstat_base.ops));

    /* a request looked at only after its requester left */
    me->closed = true;
    report("a requester whose connection has closed is refused",
           PMIX_ERR_LOST_CONNECTION == start_as(me));
    clone = make_peer(NS_MINE, me->info->pname.rank, me->info->uid, me->info->gid);
    report("...but not while a clone is connected", PMIX_SUCCESS == start_as(me));
    drop_peer(clone);
    on_progress(lost, me);
    me->closed = false;
    report("and nothing is left of either", 0 == pmix_list_get_size(&pmix_pstat_base.ops));
}

/* A periodic monitor whose first sample finds nothing is still a
 * monitor: the request succeeds with no results, and the monitor runs */
static void test_empty_periodic(pmix_peer_t *me)
{
    call_t c;
    uint32_t rate = 3600;
    size_t before = pmix_list_get_size(&pmix_pstat_base.ops);
    pmix_info_t *dirs;

    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    dirs = target_pid(absent_pid());
    PMIX_INFO_CREATE(c.dirs, 2);
    PMIX_INFO_XFER(&c.dirs[0], &dirs[0]);
    PMIX_INFO_FREE(dirs, 1);
    PMIX_INFO_LOAD(&c.dirs[1], PMIX_MONITOR_RESOURCE_RATE, &rate, PMIX_UINT32);
    c.ndirs = 2;
    c.query = true;
    run_call(&c);
    report("a periodic monitor that finds nothing at first answers with no results",
           PMIX_SUCCESS == c.rc && 0 == c.nresults);
    report("and is kept", before + 1 == pmix_list_get_size(&pmix_pstat_base.ops));
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
    on_progress(lost, me);
}

/* ---- samples are taken on the requester's thread ---- */

static atomic_int holding, held;

static void hold_work(void *arg)
{
    (void) arg;
    atomic_fetch_add(&held, 1);
    while (0 != atomic_load(&holding)) {
        usleep(2000);
    }
    atomic_fetch_sub(&held, 1);
}

static bool hold(uid_t uid)
{
    int n;

    atomic_store(&holding, 1);
    (void) pmix_user_worker_submit(uid, PMIX_USER_WORKER_SAMPLES, hold_work, NULL, NULL, NULL);
    for (n = 0; n < 5000 && 0 == atomic_load(&held); n++) {
        usleep(1000);
    }
    return 0 != atomic_load(&held);
}

static void let_go(void)
{
    atomic_store(&holding, 0);
}

static void nothing(void *arg)
{
    (void) arg;
}

static size_t nwaiting;
static void count_waiting(void *arg)
{
    pmix_pstat_user_t *user;
    (void) arg;

    nwaiting = 0;
    PMIX_LIST_FOREACH (user, &pmix_pstat_base.users, pmix_pstat_user_t) {
        nwaiting += pmix_list_get_size(&user->waiting) + (NULL != user->running ? 1 : 0);
    }
}

/* ask for our own process, and do not wait */
static void ask_own(call_t *c, pmix_peer_t *me)
{
    call_init(c, me->info->pname.nspace, me->info->pname.rank);
    c->dirs = target_pid(getpid());
    c->ndirs = 1;
    c->query = true;
    on_progress(do_call, c);
}

static void own_done(call_t *c)
{
    PMIX_INFO_FREE(c->dirs, c->ndirs);
    call_done(c);
}

static void test_held(pmix_peer_t *me, pmix_peer_t *stranger)
{
    static call_t c[3], other;
    bool self, waited, ok = true;
    int n;

    report("fixture: the requester's thread is held", hold(me->info->uid));
    for (n = 0; n < 3; n++) {
        ask_own(&c[n], me);
    }
    /* each of these is run by the progress thread */
    on_progress(nothing, NULL);
    waited = true;
    for (n = 0; n < 3; n++) {
        waited = waited && 0 == atomic_load(&c[n].answered);
    }
    report("the progress thread does not take the sample itself", waited);

    /* somebody else's request is not behind them */
    call_init(&other, stranger->info->pname.nspace, stranger->info->pname.rank);
    other.dirs = target_pid(absent_pid());
    other.ndirs = 1;
    other.query = true;
    on_progress(do_call, &other);
    report("another user's sample is taken meanwhile",
           wait_answer(&other) && PMIX_SUCCESS == other.rc && 0 == atomic_load(&c[0].answered));
    PMIX_INFO_FREE(other.dirs, other.ndirs);
    call_done(&other);

    let_go();
    for (n = 0; n < 3; n++) {
        ok = wait_answer(&c[n]) && PMIX_SUCCESS == c[n].rc && 1 == sampled(&c[n], &self) &&
             self && ok;
        own_done(&c[n]);
    }
    report("and all of them are answered once it is let go", ok);
    on_progress(count_waiting, NULL);
    report("a user with nothing waiting is forgotten", 0 == nwaiting);
}

/* A repeating monitor whose last sample is not over skips its turn */
static void test_skip(pmix_peer_t *me)
{
    call_t c;
    uint32_t rate = 1;
    size_t most = 0, before = pmix_list_get_size(&pmix_pstat_base.ops);
    int n;

    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    PMIX_INFO_CREATE(c.dirs, 1);
    PMIX_INFO_LOAD(&c.dirs[0], PMIX_MONITOR_RESOURCE_RATE, &rate, PMIX_UINT32);
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    (void) hold(me->info->uid);
    for (n = 0; n < 32; n++) {
        usleep(100000);
        on_progress(count_waiting, NULL);
        most = (most < nwaiting) ? nwaiting : most;
    }
    report("a repeating monitor has one sample outstanding, not one per turn", 1 == most);
    /* it ends while that one is still to come */
    on_progress(lost, me);
    report("a monitor can end with a sample under way",
           before == pmix_list_get_size(&pmix_pstat_base.ops));
    let_go();
    for (n = 0; n < 5000 && 0 < pmix_user_worker_count(true); n++) {
        usleep(1000);
    }
    on_progress(count_waiting, NULL);
    report("and the sample is then dropped", 0 == nwaiting);
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
}

/* A repeating monitor that ends while its first sample is being taken says
 * so with the sample: the caller must not go on to start it elsewhere */
static void test_over(pmix_peer_t *me)
{
    static call_t c;
    uint32_t rate = 3600;
    size_t before = pmix_list_get_size(&pmix_pstat_base.ops);

    (void) hold(me->info->uid);
    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    PMIX_INFO_CREATE(c.dirs, 1);
    PMIX_INFO_LOAD(&c.dirs[0], PMIX_MONITOR_RESOURCE_RATE, &rate, PMIX_UINT32);
    c.ndirs = 1;
    c.query = true;
    on_progress(do_call, &c);
    on_progress(lost, me);
    let_go();
    report("a monitor that ended during its first sample says it is over",
           wait_answer(&c) && PMIX_OPERATION_SUCCEEDED == c.rc &&
               before == pmix_list_get_size(&pmix_pstat_base.ops));
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
}

/* A request still waiting for its turn when its requester leaves */
static void test_gone(pmix_peer_t *me)
{
    static call_t c[2];
    int n;

    (void) hold(me->info->uid);
    ask_own(&c[0], me);
    ask_own(&c[1], me);
    on_progress(lost, me);
    report("a waiting request ends with its requester",
           0 == atomic_load(&c[0].answered) && 0 != atomic_load(&c[1].answered) &&
               PMIX_ERR_LOST_CONNECTION == c[1].rc);
    let_go();
    report("and one the thread has is answered when it is over", wait_answer(&c[0]));
    for (n = 0; n < 2; n++) {
        own_done(&c[n]);
    }
}

/* a sample that is not over until we say so */
static atomic_int stuck;
static call_t stuck_call;

static pmix_status_t stuck_sample(pmix_pstat_op_t *op, void *answer)
{
    (void) op;
    (void) answer;
    atomic_store(&stuck, 1);
    while (0 != atomic_load(&holding)) {
        usleep(2000);
    }
    return PMIX_SUCCESS;
}

static void start_stuck(void *arg)
{
    pmix_peer_t *p = (pmix_peer_t *) arg;
    pmix_pstat_op_t *op = PMIX_NEW(pmix_pstat_op_t);

    PMIX_LOAD_PROCID(&op->requestor, p->info->pname.nspace, p->info->pname.rank);
    (void) pmix_pstat_base_start(op, stuck_sample, NULL, 0, answered, &stuck_call);
}

/* One answer reports so many processes and no more, and says so */
static void test_most_procs(pmix_peer_t *me)
{
    size_t saved = pmix_pstat_base.max_procs;
    bool self;
    call_t c;

    pmix_pstat_base.max_procs = 1;
    call_init(&c, me->info->pname.nspace, me->info->pname.rank);
    c.dirs = target_pid(-1);
    c.ndirs = 1;
    c.query = true;
    run_call(&c);
    report("a sample stops at the most processes it may report",
           PMIX_ERR_PARTIAL_SUCCESS == c.rc && 1 == sampled(&c, &self));
    PMIX_INFO_FREE(c.dirs, c.ndirs);
    call_done(&c);
    ask_own(&c, me);
    report("a sample that is complete at that number says so",
           wait_answer(&c) && PMIX_SUCCESS == c.rc && 1 == sampled(&c, &self) && self);
    own_done(&c);
    pmix_pstat_base.max_procs = saved;
}

#if defined(__linux__)
/* The proportional set size is the sum of the "Pss" lines of smaps, and
 * not of the lines that break it down */
static void test_pss(pmix_peer_t *me)
{
    char line[512];
    pmix_data_array_t *da;
    pmix_info_t *f;
    float got = -1.0;
    double want = 0.0, kb;
    size_t n;
    call_t c;
    FILE *fp;

    fp = fopen("/proc/self/smaps", "r");
    while (NULL != fp && NULL != fgets(line, sizeof(line), fp)) {
        if (1 == sscanf(line, "Pss: %lf", &kb)) {
            want += kb;
        }
    }
    if (NULL != fp) {
        fclose(fp);
    }
    want /= 1024.0;
    ask_own(&c, me);
    if (wait_answer(&c) && 0 < c.nresults) {
        da = c.results[0].value.data.darray;
        f = (pmix_info_t *) da->array;
        for (n = 0; n < da->size; n++) {
            if (PMIx_Check_key(f[n].key, PMIX_PROC_PSS)) {
                got = f[n].value.data.fval;
            }
        }
    }
    report("the proportional set size is counted once",
           0.0 < want && 0.8 * want < got && got < 1.2 * want);
    own_done(&c);
}
#endif

/* what is still waiting when the server goes is answered */
static call_t late[2];

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_peer_t *me, *stranger;
    pmix_status_t rc;
    int n;

    (void) argc;
    (void) argv;

    fprintf(stdout, "pstat_peers: which processes a monitor samples\n");

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    if (PMIX_SUCCESS != reg(NS_MINE, geteuid(), getegid()) ||
        PMIX_SUCCESS != reg(NS_OTHER, geteuid() + 1, getegid() + 1)) {
        fprintf(stderr, "could not register the jobs\n");
        PMIx_server_finalize();
        return 1;
    }
    record_pid(NS_MINE, 0, getpid());
    record_pid(NS_OTHER, 0, getpid());

    me = make_peer(NS_MINE, 0, geteuid(), getegid());
    stranger = make_peer(NS_OTHER, 1, geteuid() + 1, getegid() + 1);
    if (NULL == me || NULL == stranger) {
        fprintf(stderr, "could not create the requester\n");
        PMIx_server_finalize();
        return 1;
    }

    test_named();
    test_jobs(stranger);
    test_empty_targets();
    test_pids(me);
    report("the cost of naming a process again does not depend on its job",
           cost_follows_input("targets named again", again_many, 512, NULL));
#if defined(__linux__)
    test_paren_command(me);
#endif
    test_relay();
    test_departure(me);
    test_empty_periodic(me);
    test_limit(me);
    test_held(me, stranger);
    test_skip(me);
    test_most_procs(me);
#if defined(__linux__)
    test_pss(me);
#endif

    test_gone(me);
    test_over(me);

    /* three requests outstanding when the server goes: the sample of one is
     * being taken, one is with the thread, behind what holds it, and the
     * other waits for its turn */
    atomic_store(&holding, 1);
    on_progress(start_stuck, stranger);
    for (n = 0; n < 5000 && 0 == atomic_load(&stuck); n++) {
        usleep(1000);
    }
    (void) hold(me->info->uid);
    ask_own(&late[0], me);
    ask_own(&late[1], me);
    on_progress(nothing, NULL);
    drop_peer(stranger);
    drop_peer(me);
    pmix_util_runas_timeout = 1;
    PMIx_server_finalize();
    report("requests outstanding when the server goes are answered",
           0 != atomic_load(&late[0].answered) && 0 != atomic_load(&late[1].answered) &&
               PMIX_ERR_NOT_AVAILABLE == late[0].rc && PMIX_ERR_NOT_AVAILABLE == late[1].rc);
    report("and so is one whose sample was not over",
           0 != atomic_load(&stuck) && 0 != atomic_load(&stuck_call.answered) &&
               PMIX_ERR_NOT_AVAILABLE == stuck_call.rc);
    own_done(&late[0]);
    own_done(&late[1]);
    let_go();

    fprintf(stdout, "pstat_peers: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
