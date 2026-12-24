/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * White-box tests of what the leader's server counts toward a pending
 * invitation.
 *
 * The server runs an invite/join construct for the leader: it raises
 * PMIX_GROUP_INVITED, counts the members' answers, and raises
 * PMIX_GROUP_CONSTRUCT_COMPLETE - carrying every acceptor's endpoint
 * contribution - once everyone has answered. The test drives an invitation
 * with the server's own peer as leader, answers it with events raised
 * locally under chosen sources, and watches for the completion through the
 * host's notify_event up-call. What is pinned down:
 *
 *   an answer counts only for the group it names
 *      An acceptance naming another group, or no group, is not an answer
 *      to this invitation.
 *
 *   a contribution counts only for its contributor
 *      Every member stores a contribution under the process it names, so
 *      one naming anyone but the accepting member is dropped.
 *
 *   a termination counts only from the terminated process's host
 *      The host reports a loss with the lost process as the source; one
 *      raised by some other process naming it is not a loss.
 *
 *   an ID a group holds here is refused
 *      A group keeps its ID until it is destructed: an invitation under
 *      the ID of one that completed is refused at once, and one whose ID a
 *      group took while it was out is aborted rather than announced - the
 *      group that holds the ID is kept.
 *
 *   an empty group id is refused
 *      A zero-length string unpacks as NULL with success, and the handler
 *      uses the id as a string - strdup'd into the invitation, and
 *      strcmp'd against every one already pending. Checked with no
 *      invitation pending and with one pending, which reach the two
 *      separately. Against an unfixed library either case segfaults.
 *
 *   a member names one process, or one job's every process
 *      A member with an empty namespace, or a special rank other than
 *      PMIX_RANK_WILDCARD, is refused. An empty namespace used to be
 *      taken as a wildcard, so a membership naming {"", rank} passed the
 *      check that the leader is a member without naming it.
 *
 *   a proc named twice is one member
 *      Each answer is counted against the first entry naming its sender,
 *      so a second entry for the same proc was never answered and the
 *      invitation never resolved.
 *
 *   an invitation goes with its leader
 *      A leader that finalizes or loses its connection with invitations
 *      unresolved has them aborted - its members told
 *      PMIX_GROUP_CONSTRUCT_ABORT - and their IDs are free again. They
 *      used to stay until every member answered, which with no timeout
 *      was never, and to keep the ID for the life of the server.
 *
 *   an event raised for a process carries that process's identity
 *      The invitation and its outcome name the leader's user, group and
 *      pid, and an answer those of the process that answered. They used
 *      to carry the server's own user, which decides whom an event may
 *      reach.
 *
 *   a connection leads only so many invitations at once
 *      pmix_server_max_invites_per_peer: past it, an invitation is
 *      refused with PMIX_ERR_OUT_OF_RESOURCE. The limit is per
 *      connection.
 *
 * Separately, a client may not raise the group events only servers raise:
 * that is covered in test/unit/server_events.c.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_string_copy.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cost.h"

#define INVNS "srvinv-x"
/* a job whose ranks are 0, 2 and 3 - as one that has shrunk from four,
 * losing rank 1, has them */
#define HOLENS "srvinv-holes"
#define BIGNS  "srvinv-big"
#define BIGNP  2000

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    fprintf(stdout, "  %s: %s\n", passed ? "PASS" : "FAIL", name);
    fflush(stdout);
    if (!passed) {
        ++nfail;
    } else {
        ++npass;
    }
}

/* ---- the host: what completed, and whose contributions it carried ---- */

static pthread_mutex_t hostlock = PTHREAD_MUTEX_INITIALIZER;
static char completed_grp[PMIX_MAX_KEYLEN + 1];
static bool completed = false;
/* any outcome - completion, abort or failure - and the group it names */
static char resolved_grp[PMIX_MAX_KEYLEN + 1];
static bool resolved = false;
static pmix_proc_t contributors[8];
static size_t ncontributors = 0;
/* whose event the host was last handed, by code */
typedef struct {
    pmix_status_t code;
    int nuid;
    int ngid;
    uint32_t uid;
    uint32_t gid;
} whose_t;
static whose_t whose[] = {
    {.code = PMIX_GROUP_INVITED},
    {.code = PMIX_GROUP_CONSTRUCT_COMPLETE},
    {.code = PMIX_GROUP_CONSTRUCT_ABORT},
    {.code = PMIX_GROUP_INVITE_FAILED},
    {.code = PMIX_GROUP_INVITE_DECLINED}
};
#define NWHOSE (sizeof(whose) / sizeof(whose[0]))

static void note_whose(pmix_status_t code, const pmix_info_t *info, size_t ninfo)
{
    size_t n, k;

    for (k = 0; k < NWHOSE; k++) {
        if (code != whose[k].code) {
            continue;
        }
        pthread_mutex_lock(&hostlock);
        whose[k].nuid = 0;
        whose[k].ngid = 0;
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
                ++whose[k].nuid;
                whose[k].uid = info[n].value.data.uint32;
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_GRPID)) {
                ++whose[k].ngid;
                whose[k].gid = info[n].value.data.uint32;
            }
        }
        pthread_mutex_unlock(&hostlock);
    }
}

/* was the event of this code raised as that user and group, waiting up to
 * about two seconds for it? */
static bool raised_as(pmix_status_t code, uint32_t uid, uint32_t gid)
{
    size_t k;
    int i;
    bool ok = false;

    for (i = 0; i < 40 && !ok; i++) {
        pthread_mutex_lock(&hostlock);
        for (k = 0; k < NWHOSE; k++) {
            if (code == whose[k].code) {
                ok = (1 == whose[k].nuid && 1 == whose[k].ngid && uid == whose[k].uid &&
                      gid == whose[k].gid);
            }
        }
        pthread_mutex_unlock(&hostlock);
        if (!ok) {
            usleep(50000);
        }
    }
    return ok;
}

static pmix_status_t notify_event_fn(pmix_status_t code, const pmix_proc_t *source,
                                     pmix_data_range_t range, pmix_info_t info[],
                                     size_t ninfo, pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;
    pmix_info_t *iptr;
    PMIX_HIDE_UNUSED_PARAMS(source, range, cbfunc, cbdata);

    note_whose(code, info, ninfo);
    if (PMIX_GROUP_CONSTRUCT_ABORT == code || PMIX_GROUP_INVITE_FAILED == code) {
        pthread_mutex_lock(&hostlock);
        resolved = true;
        resolved_grp[0] = '\0';
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID) && PMIX_STRING == info[n].value.type) {
                pmix_strncpy(resolved_grp, info[n].value.data.string, PMIX_MAX_KEYLEN);
            }
        }
        pthread_mutex_unlock(&hostlock);
        return PMIX_OPERATION_SUCCEEDED;
    }
    if (PMIX_GROUP_CONSTRUCT_COMPLETE != code) {
        return PMIX_OPERATION_SUCCEEDED;
    }
    pthread_mutex_lock(&hostlock);
    completed = true;
    completed_grp[0] = '\0';
    ncontributors = 0;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID) && PMIX_STRING == info[n].value.type) {
            pmix_strncpy(completed_grp, info[n].value.data.string, PMIX_MAX_KEYLEN);
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY) &&
                   PMIX_DATA_ARRAY == info[n].value.type &&
                   NULL != info[n].value.data.darray &&
                   0 < info[n].value.data.darray->size && 8 > ncontributors) {
            iptr = (pmix_info_t *) info[n].value.data.darray->array;
            if (PMIX_PROC == iptr[0].value.type) {
                memcpy(&contributors[ncontributors], iptr[0].value.data.proc,
                       sizeof(pmix_proc_t));
                ++ncontributors;
            }
        }
    }
    pthread_mutex_unlock(&hostlock);
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_server_module_t mymodule = {
    .notify_event = notify_event_fn
};

static void reset_host(void)
{
    pthread_mutex_lock(&hostlock);
    completed = false;
    completed_grp[0] = '\0';
    resolved = false;
    resolved_grp[0] = '\0';
    ncontributors = 0;
    for (size_t k = 0; k < NWHOSE; k++) {
        whose[k].nuid = 0;
        whose[k].ngid = 0;
    }
    pthread_mutex_unlock(&hostlock);
}

/* did the invitation for grp resolve at all - completed, aborted or
 * failed? */
static bool saw_outcome(const char *grp, int tries)
{
    bool done = false;
    int i;

    for (i = 0; i < tries && !done; i++) {
        pthread_mutex_lock(&hostlock);
        done = (completed && 0 == strcmp(completed_grp, grp)) ||
               (resolved && 0 == strcmp(resolved_grp, grp));
        pthread_mutex_unlock(&hostlock);
        if (!done) {
            usleep(50000);
        }
    }
    return done;
}

/* did the invitation for grp complete, waiting up to about a second? */
static bool saw_complete(const char *grp, int tries)
{
    bool done = false;
    int i;

    for (i = 0; i < tries && !done; i++) {
        pthread_mutex_lock(&hostlock);
        done = completed && 0 == strcmp(completed_grp, grp);
        pthread_mutex_unlock(&hostlock);
        if (!done) {
            usleep(50000);
        }
    }
    return done;
}

static bool contributed(const pmix_proc_t *proc)
{
    size_t n;
    bool found = false;

    pthread_mutex_lock(&hostlock);
    for (n = 0; n < ncontributors; n++) {
        if (0 == strncmp(contributors[n].nspace, proc->nspace, PMIX_MAX_NSLEN) &&
            contributors[n].rank == proc->rank) {
            found = true;
        }
    }
    pthread_mutex_unlock(&hostlock);
    return found;
}

/* ---- starting an invitation, on the progress thread ---- */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *grp;
    pmix_proc_t *procs;
    size_t nprocs;
    pmix_peer_t *peer;
    pmix_status_t status;
} invreq_t;

/* the handler answers through this before it returns */
static pmix_status_t invite_status = PMIX_ERROR;

static void invite_done_cb(pmix_status_t status, void *cbdata)
{
    pmix_server_caddy_t *cd = (pmix_server_caddy_t *) cbdata;

    invite_status = status;
    PMIX_RELEASE(cd);
}

static void do_invite(int sd, short args, void *cbdata)
{
    invreq_t *r = (invreq_t *) cbdata;
    pmix_server_caddy_t *cd;
    pmix_buffer_t buf;
    uint32_t timeout = 0;
    bool no = false;
    pmix_status_t rc;
    char *grp = (char *) r->grp;

    (void) sd;
    (void) args;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(pmix_globals.mypeer, &buf);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &grp, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->nprocs, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, r->procs, r->nprocs, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &timeout, 1, PMIX_UINT32);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &no, 1, PMIX_BOOL);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &no, 1, PMIX_BOOL);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&buf);
        r->status = rc;
        PMIX_WAKEUP_THREAD(&r->lock);
        return;
    }
    cd = PMIX_NEW(pmix_server_caddy_t);
    cd->peer = (NULL != r->peer) ? r->peer : pmix_globals.mypeer;
    PMIX_RETAIN(cd->peer);
    invite_status = PMIX_ERROR;
    pmix_server_group_invite(cd, &buf, invite_done_cb);
    r->status = invite_status;
    PMIX_DESTRUCT(&buf);
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t invite_as(pmix_peer_t *peer, const char *grp, pmix_proc_t *procs,
                               size_t nprocs)
{
    invreq_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.grp = grp;
    r.procs = procs;
    r.nprocs = nprocs;
    r.peer = peer;
    r.status = PMIX_ERROR;
    PMIX_THREADSHIFT(&r, do_invite);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
    return r.status;
}

static pmix_status_t invite(const char *grp, pmix_proc_t *procs, size_t nprocs)
{
    return invite_as(NULL, grp, procs, nprocs);
}

/* ---- answering one, on the progress thread ---- */

static void do_decline(int sd, short args, void *cbdata)
{
    invreq_t *r = (invreq_t *) cbdata;
    pmix_server_caddy_t *cd;
    pmix_buffer_t buf;
    pmix_status_t rc, code = PMIX_GROUP_INVITE_DECLINED;
    bool yes = true;
    char *grp = (char *) r->grp;

    (void) sd;
    (void) args;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(pmix_globals.mypeer, &buf);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &grp, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &code, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &yes, 1, PMIX_BOOL);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, r->procs, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        cd = PMIX_NEW(pmix_server_caddy_t);
        cd->peer = r->peer;
        PMIX_RETAIN(cd->peer);
        invite_status = PMIX_ERROR;
        rc = pmix_server_group_join(cd, &buf, invite_done_cb);
        if (PMIX_SUCCESS == rc) {
            rc = invite_status;
        }
    }
    r->status = rc;
    PMIX_DESTRUCT(&buf);
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t decline_as(pmix_peer_t *peer, const char *grp, pmix_proc_t *leader)
{
    invreq_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.grp = grp;
    r.procs = leader;
    r.nprocs = 1;
    r.peer = peer;
    r.status = PMIX_ERROR;
    PMIX_THREADSHIFT(&r, do_decline);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
    return r.status;
}

/* ---- a leader other than the server's own peer ---- */

/* A connection of the server's own name, as a second connection of a
 * rank is: it shares the rank's namespace and rank objects */
static pmix_peer_t *standin_peer = NULL;

static pmix_peer_t *standin(void)
{
    if (NULL == standin_peer) {
        standin_peer = PMIX_NEW(pmix_peer_t);
        PMIX_RETAIN(pmix_globals.mypeer->nptr);
        standin_peer->nptr = pmix_globals.mypeer->nptr;
        PMIX_RETAIN(pmix_globals.mypeer->info);
        standin_peer->info = pmix_globals.mypeer->info;
        memcpy(&standin_peer->proc_type, &pmix_globals.mypeer->proc_type,
               sizeof(pmix_proc_type_t));
    }
    return standin_peer;
}

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *peer;
} purgereq_t;

static void do_purge(int sd, short args, void *cbdata)
{
    purgereq_t *r = (purgereq_t *) cbdata;

    (void) sd;
    (void) args;
    pmix_server_purge_events(r->peer, NULL, PMIX_ERR_LOST_CONNECTION);
    PMIX_WAKEUP_THREAD(&r->lock);
}

/* what the server does when a connection drops */
static void departed(pmix_peer_t *peer)
{
    purgereq_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.peer = peer;
    PMIX_THREADSHIFT(&r, do_purge);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
}

/* ---- the group records, on the progress thread ---- */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *grp;
    const pmix_proc_t *members;
    size_t nmembers;
    pmix_status_t status;
    size_t held;
    bool has_first;
} recreq_t;

static void do_record(int sd, short args, void *cbdata)
{
    recreq_t *r = (recreq_t *) cbdata;
    pmix_group_t *g;
    size_t n;

    (void) sd;
    (void) args;
    if (0 < r->nmembers) {
        r->status = pmix_server_grp_record(r->grp, r->members, r->nmembers, SIZE_MAX, false,
                                           true);
    }
    g = pmix_server_grp_find(r->grp);
    r->held = (NULL == g) ? 0 : g->nmbrs;
    for (n = 0; NULL != g && NULL != r->members && n < g->nmbrs; n++) {
        if (0 == strncmp(g->members[n].nspace, r->members[0].nspace, PMIX_MAX_NSLEN) &&
            g->members[n].rank == r->members[0].rank) {
            r->has_first = true;
        }
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

/* record a group of these members (none: only look), and say how many it
 * then holds and whether the first given is among them */
static pmix_status_t record(const char *grp, const pmix_proc_t *members, size_t n,
                            bool look_only, size_t *held, bool *has_first)
{
    recreq_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.grp = grp;
    r.members = members;
    r.nmembers = look_only ? 0 : n;
    PMIX_THREADSHIFT(&r, do_record);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
    *held = r.held;
    *has_first = r.has_first;
    return r.status;
}

/* ---- answers, raised locally under a chosen source ---- */

/* a contribution naming "who", carrying one value */
static void load_contribution(pmix_info_t *dst, const pmix_proc_t *who)
{
    pmix_data_array_t darray;
    pmix_info_t *iptr;

    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 2, PMIX_INFO);
    iptr = (pmix_info_t *) darray.array;
    PMIX_INFO_LOAD(&iptr[0], PMIX_PROCID, who, PMIX_PROC);
    PMIX_INFO_LOAD(&iptr[1], "srvinv.endpt", "addr", PMIX_STRING);
    PMIX_INFO_LOAD(dst, PMIX_PROC_INFO_ARRAY, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
}

/* Answers are raised do-not-cache: a cached event is replayed to every
 * observer registered after it, so a later invitation would otherwise see
 * an earlier case's answers too. */
static void answer(pmix_status_t code, const pmix_proc_t *source, const char *grp,
                   const pmix_proc_t *contributor)
{
    pmix_info_t info[3];
    size_t n = 0;

    PMIX_INFO_LOAD(&info[n], PMIX_EVENT_DO_NOT_CACHE, NULL, PMIX_BOOL);
    ++n;

    if (NULL != grp) {
        PMIX_INFO_LOAD(&info[n], PMIX_GROUP_ID, grp, PMIX_STRING);
        ++n;
    }
    if (NULL != contributor) {
        load_contribution(&info[n], contributor);
        ++n;
    }
    PMIx_Notify_event(code, source, PMIX_RANGE_LOCAL, info, n, NULL, NULL);
    while (0 < n) {
        --n;
        PMIX_INFO_DESTRUCT(&info[n]);
    }
}

static void terminated(const pmix_proc_t *source, const pmix_proc_t *lost)
{
    pmix_info_t info[2];

    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_DO_NOT_CACHE, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, lost, PMIX_PROC);
    PMIx_Notify_event(PMIX_PROC_TERMINATED, source, PMIX_RANGE_LOCAL, info, 2, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
}

/* register a job of three procs on this node, ranks 0, 2 and 3 */
static pmix_status_t reg_holes(void)
{
    pmix_info_t info[3];
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = 3;
    size_t n;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0,2,3", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    free(noderegex);
    free(ppnregex);
    PMIX_LOAD_NSPACE(ns, HOLENS);
    rc = PMIx_server_register_nspace(ns, 3, info, 3, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return rc;
}

/* Invite that job by its wildcard, n * n / 16 times over in one invitation -
 * from a process that is not in it, so that nothing is started. If each time
 * costs another expansion of the job, one invitation of 64 costs 16 times
 * what 16 of 4 do; if they are found to be the same, less than one of them */
static void invite_repeats(size_t n, void *arg)
{
    pmix_proc_t *whole = (pmix_proc_t *) arg;

    (void) invite("srvinv-big1", whole, n * n / 16);
}

int main(int argc, char **argv)
{
    pmix_proc_t procs[3], p1, p2;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== what a pending invitation counts ===\n\n");
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    PMIX_LOAD_PROCID(&procs[0], pmix_globals.myid.nspace, pmix_globals.myid.rank);
    PMIX_LOAD_PROCID(&p1, INVNS, 1);
    PMIX_LOAD_PROCID(&p2, INVNS, 2);
    memcpy(&procs[1], &p1, sizeof(pmix_proc_t));
    memcpy(&procs[2], &p2, sizeof(pmix_proc_t));

    /* --- an empty group id is refused --- *
     * the client screens only a NULL pointer, so PMIx_Group_invite("")
     * reaches the server, where the id unpacks as NULL */
    rc = invite(NULL, procs, 2);
    report("an empty group id is refused", PMIX_ERR_BAD_PARAM == rc);

    /* --- a member names one process, or one job's every process --- */
    {
        pmix_proc_t bad[2];

        reset_host();
        PMIX_LOAD_PROCID(&bad[0], NULL, pmix_globals.myid.rank);
        memcpy(&bad[1], &p1, sizeof(pmix_proc_t));
        rc = invite("srvinv-f1", bad, 2);
        report("a member with an empty namespace is refused", PMIX_ERR_BAD_PARAM == rc);
        report("...and invites nobody", !saw_outcome("srvinv-f1", 6));

        memcpy(&bad[0], &procs[0], sizeof(pmix_proc_t));
        PMIX_LOAD_PROCID(&bad[1], INVNS, PMIX_RANK_LOCAL_PEERS);
        rc = invite("srvinv-f2", bad, 2);
        report("a member with a special rank other than the wildcard is refused",
               PMIX_ERR_BAD_PARAM == rc);
        PMIX_LOAD_PROCID(&bad[1], INVNS, PMIX_RANK_UNDEF);
        rc = invite("srvinv-f3", bad, 2);
        report("...PMIX_RANK_UNDEF too", PMIX_ERR_BAD_PARAM == rc);
    }

    /* --- a proc named twice is one member --- */
    {
        pmix_proc_t twice[3];

        reset_host();
        memcpy(&twice[0], &procs[0], sizeof(pmix_proc_t));
        memcpy(&twice[1], &p1, sizeof(pmix_proc_t));
        memcpy(&twice[2], &p1, sizeof(pmix_proc_t));
        rc = invite("srvinv-d1", twice, 3);
        report("an invitation naming a member twice starts", PMIX_SUCCESS == rc);
        answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-d1", NULL);
        report("...and that member's one acceptance completes it",
               saw_complete("srvinv-d1", 40));

        reset_host();
        memcpy(&twice[1], &procs[0], sizeof(pmix_proc_t));
        rc = invite("srvinv-d2", twice, 2);
        report("an invitation naming only the leader, twice, is resolved at once",
               PMIX_SUCCESS == rc && saw_complete("srvinv-d2", 40));
    }

    /* --- a job's wildcard is the ranks the job has --- */
    {
        pmix_proc_t whole[2], h0, h2, h3;

        report("a job with ranks 0, 2 and 3 is registered", PMIX_SUCCESS == reg_holes());
        PMIX_LOAD_PROCID(&h0, HOLENS, 0);
        PMIX_LOAD_PROCID(&h2, HOLENS, 2);
        PMIX_LOAD_PROCID(&h3, HOLENS, 3);
        reset_host();
        memcpy(&whole[0], &procs[0], sizeof(pmix_proc_t));
        PMIX_LOAD_PROCID(&whole[1], HOLENS, PMIX_RANK_WILDCARD);
        rc = invite("srvinv-w1", whole, 2);
        report("an invitation naming that job by its wildcard starts", PMIX_SUCCESS == rc);
        answer(PMIX_GROUP_INVITE_ACCEPTED, &h0, "srvinv-w1", NULL);
        answer(PMIX_GROUP_INVITE_ACCEPTED, &h2, "srvinv-w1", NULL);
        report("...waits for rank 3", !saw_outcome("srvinv-w1", 6));
        answer(PMIX_GROUP_INVITE_ACCEPTED, &h3, "srvinv-w1", NULL);
        report("...and ranks 0, 2 and 3 accepting completes it",
               saw_complete("srvinv-w1", 40));
    }

    /* --- the same wildcard over and over is one --- */
    {
        pmix_proc_t *whole;
        pmix_info_t info;
        pmix_nspace_t ns;
        uint32_t np = BIGNP;
        size_t n, nwhole = (COST_FACTOR * 4) * (COST_FACTOR * 4) / 16;

        PMIX_INFO_LOAD(&info, PMIX_JOB_SIZE, &np, PMIX_UINT32);
        PMIX_LOAD_NSPACE(ns, BIGNS);
        rc = PMIx_server_register_nspace(ns, 0, &info, 1, NULL, NULL);
        report("a large job is registered", PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
        PMIX_PROC_CREATE(whole, nwhole);
        for (n = 0; n < nwhole; n++) {
            PMIX_LOAD_PROCID(&whole[n], BIGNS, PMIX_RANK_WILDCARD);
        }
        rc = invite("srvinv-big1", whole, nwhole);
        report("an invitation without its leader is refused", PMIX_ERR_NOT_A_MEMBER == rc);
        report("a wildcard given again and again is expanded once",
               cost_follows_input("a job named repeatedly", invite_repeats, 4, whole));
        PMIX_PROC_FREE(whole, nwhole);
    }

    /* --- an invitation goes with its leader --- */
    reset_host();
    rc = invite_as(standin(), "srvinv-l1", procs, 2);
    report("an invitation led by another connection starts", PMIX_SUCCESS == rc);
    report("...and is pending", !saw_outcome("srvinv-l1", 6));
    departed(standin());
    report("when its leader's connection goes, the invitation is aborted",
           saw_outcome("srvinv-l1", 40) && !saw_complete("srvinv-l1", 2));
    reset_host();
    rc = invite_as(standin(), "srvinv-l1", procs, 2);
    report("...and its ID is free again", PMIX_SUCCESS == rc);

    departed(standin());

    /* --- an event raised for a process carries that process's identity --- */
    {
        pmix_peer_t *lead = PMIX_NEW(pmix_peer_t);
        uint32_t uid = (uint32_t) geteuid() + 1, gid = (uint32_t) getegid() + 1;

        PMIX_RETAIN(pmix_globals.mypeer->nptr);
        lead->nptr = pmix_globals.mypeer->nptr;
        lead->info = PMIX_NEW(pmix_rank_info_t);
        lead->info->pname.nspace = strdup(pmix_globals.myid.nspace);
        lead->info->pname.rank = pmix_globals.myid.rank;
        lead->info->uid = uid;
        lead->info->gid = gid;
        memcpy(&lead->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));

        reset_host();
        rc = invite_as(lead, "srvinv-i1", procs, 2);
        report("an invitation is raised as its leader's user and group",
               PMIX_SUCCESS == rc && raised_as(PMIX_GROUP_INVITED, uid, gid));
        answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-i1", NULL);
        report("...and so is its completion",
               raised_as(PMIX_GROUP_CONSTRUCT_COMPLETE, uid, gid));

        reset_host();
        rc = invite_as(lead, "srvinv-i2", procs, 2);
        answer(PMIX_GROUP_INVITE_DECLINED, &p1, "srvinv-i2", NULL);
        report("...or its abort",
               PMIX_SUCCESS == rc && raised_as(PMIX_GROUP_CONSTRUCT_ABORT, uid, gid));

        reset_host();
        rc = decline_as(lead, "srvinv-i3", &p1);
        report("an answer is raised as the user and group of who answered",
               PMIX_SUCCESS == rc && raised_as(PMIX_GROUP_INVITE_DECLINED, uid, gid));
        PMIX_RELEASE(lead);
    }

    /* --- a connection leads only so many invitations at once --- */
    reset_host();
    rc = invite_as(standin(), "srvinv-l1", procs, 2);
    report("an invitation under the freed ID starts", PMIX_SUCCESS == rc);
    {
        size_t keep = pmix_server_globals.max_invites_per_peer;

        pmix_server_globals.max_invites_per_peer = 2;
        rc = invite_as(standin(), "srvinv-l2", procs, 2);
        report("a connection's second invitation starts", PMIX_SUCCESS == rc);
        rc = invite_as(standin(), "srvinv-l3", procs, 2);
        report("its third, past the limit of two, is refused",
               PMIX_ERR_OUT_OF_RESOURCE == rc);
        rc = invite("srvinv-l3", procs, 2);
        report("...while another connection's invitation still starts", PMIX_SUCCESS == rc);
        answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-l3", NULL);
        report("...and completes", saw_complete("srvinv-l3", 40));
        reset_host();
        departed(standin());
        report("the departed leader's two invitations are aborted",
               saw_outcome("srvinv-l2", 40) || saw_outcome("srvinv-l1", 2));
        rc = invite_as(standin(), "srvinv-l2", procs, 2);
        report("...and the connection may lead again", PMIX_SUCCESS == rc);
        departed(standin());
        pmix_server_globals.max_invites_per_peer = keep;
    }

    /* --- an answer counts only for the group it names --- */
    reset_host();
    rc = invite("srvinv-g1", procs, 2);
    report("an invitation starts", PMIX_SUCCESS == rc);
    answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-other", NULL);
    answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, NULL, NULL);
    report("an acceptance naming another group, or none, is not counted",
           !saw_outcome("srvinv-g1", 6));
    answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-g1", NULL);
    report("an acceptance naming the group completes it", saw_complete("srvinv-g1", 40));

    /* --- an ID a group holds here is refused --- *
     * srvinv-g1 completed above and is recorded: its ID is in use until
     * it is destructed */
    {
        pmix_proc_t others[2];
        size_t held = 0;
        bool kept = false;

        reset_host();
        rc = invite("srvinv-g1", procs, 2);
        report("an invitation under the ID of a group held here is refused",
               PMIX_ERR_EXISTS == rc);
        report("...and invites nobody", !saw_outcome("srvinv-g1", 6));

        /* nor may it take the name of a job the server knows */
        reset_host();
        rc = invite(pmix_globals.myid.nspace, procs, 2);
        report("an invitation under the server's own namespace is refused",
               PMIX_ERR_EXISTS == rc);
        report("...and invites nobody", !saw_outcome(pmix_globals.myid.nspace, 6));

        /* a group takes the ID while the invitation is out */
        reset_host();
        rc = invite("srvinv-g5", procs, 2);
        report("an invitation under a free ID starts", PMIX_SUCCESS == rc);
        PMIX_LOAD_PROCID(&others[0], INVNS, 6);
        PMIX_LOAD_PROCID(&others[1], INVNS, 7);
        rc = record("srvinv-g5", others, 2, false, &held, &kept);
        report("a group is recorded under its ID meanwhile", PMIX_SUCCESS == rc);
        answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-g5", NULL);
        report("the invitation is resolved", saw_outcome("srvinv-g5", 40));
        report("...by an abort, not a second group under the ID",
               !saw_complete("srvinv-g5", 2));
        (void) record("srvinv-g5", others, 2, true, &held, &kept);
        report("...and the group that holds the ID is kept", 2 == held && kept);
    }

    /* --- a contribution counts only for its contributor --- */
    reset_host();
    rc = invite("srvinv-g2", procs, 2);
    report("a second invitation starts", PMIX_SUCCESS == rc);
    answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-g2", &p2);
    report("an acceptance still completes the group", saw_complete("srvinv-g2", 40));
    report("a contribution naming another process is dropped", !contributed(&p2));

    reset_host();
    rc = invite("srvinv-g3", procs, 2);
    answer(PMIX_GROUP_INVITE_ACCEPTED, &p1, "srvinv-g3", &p1);
    report("the accepting member's own contribution is kept",
           saw_complete("srvinv-g3", 40) && contributed(&p1));

    /* --- a termination counts only from the terminated process's host --- */
    reset_host();
    rc = invite("srvinv-g4", procs, 3);
    report("a third invitation starts", PMIX_SUCCESS == rc);
    answer(PMIX_GROUP_INVITE_ACCEPTED, &p2, "srvinv-g4", NULL);
    terminated(&p2, &p1);
    report("a loss raised by another process is not counted",
           !saw_outcome("srvinv-g4", 6));
    /* g4 is still pending, so this one is compared against it */
    rc = invite(NULL, procs, 2);
    report("an empty group id is refused while an invitation is pending",
           PMIX_ERR_BAD_PARAM == rc);
    /* the lost member never accepted, so counting its loss resolves the
     * invitation - as a failure, the membership being incomplete */
    terminated(&p1, &p1);
    report("a loss raised for the lost process is counted", saw_outcome("srvinv-g4", 40));

    if (NULL != standin_peer) {
        PMIX_RELEASE(standin_peer);
    }
    PMIx_server_finalize();
    fprintf(stdout, "\nserver_invite: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
