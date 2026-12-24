/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for the group membership the server holds for its
 * clients - src/server/pmix_server_grpmbr.c - and the places it is used.
 *
 * The clients are stand-ins with no socket, put on the server's client
 * list as connected clients are. Two jobs of four processes each are
 * registered, on this node, so a group member given by job (a wildcard
 * rank) can be counted.
 *
 * Test cases:
 *
 *   recording        -> a synchronous construct keeps the host's order, an
 *                       invited group is sorted; the same membership
 *                       recorded again, in another order, changes nothing,
 *                       and another under a held ID is PMIX_ERR_EXISTS
 *                       with the record kept
 *   expansion        -> the ID with PMIX_RANK_WILDCARD gives every member,
 *                       once; a group rank gives one, counting across a
 *                       member given by job; a group rank past the
 *                       membership, or a member job of unknown size, is
 *                       PMIX_ERR_NOT_FOUND; a name that is not a group,
 *                       and an empty one, pass through
 *   leaving          -> a member that leaves is removed, and the others
 *                       are the rest of the group - a process not in it
 *                       is PMIX_ERR_NOT_A_MEMBER; the group is dropped
 *                       once no member is a client here
 *   sweep            -> a group whose clients are gone is dropped
 *   host events      -> an announced group is recorded only if a member
 *                       is ours; a leave counts only for its own source
 *   participants     -> by rank, or by job with a wildcard, local-node or
 *                       local-peers rank; an empty namespace names nobody;
 *                       the server itself need not be named
 *   destruct         -> naming no procs, the group we hold supplies the
 *                       members and its failure policy; a group we do not
 *                       hold is PMIX_ERR_NOT_FOUND
 *   collectives      -> a construct naming a group the caller is in goes
 *                       to the host with the group's members; one naming
 *                       a group the caller is not in, or a fence, connect
 *                       or disconnect doing so, is PMIX_ERR_NOT_A_MEMBER
 *   get              -> from a member, the whole group, or a group rank
 *                       past it, refused; from a process not in the
 *                       group, any group rank is PMIX_ERR_NOT_A_MEMBER
 *   join             -> a construct still collecting here is joined by a
 *                       listed participant, by rank or by job; a process
 *                       outside the listed membership naming the ID with
 *                       a list of only itself is PMIX_ERR_NOT_A_MEMBER and
 *                       is not parked on it; a destruct naming the ID is
 *                       PMIX_ERR_BAD_PARAM
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_name_fns.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cost.h"

#define NS_A   "grpmbr-a"
#define NS_B   "grpmbr-b"
/* a job whose ranks are 0, 2 and 3 - as one that has shrunk from four,
 * losing rank 1, has them */
#define NS_C   "grpmbr-c"
#define NPROCS 4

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

static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "grpmbr-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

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

static pmix_status_t reg_map(const char *name, const char *map, uint32_t nprocs)
{
    pmix_info_t info[4];
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL, **ranks;
    size_t n;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn(map, &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &nprocs, PMIX_UINT32);
    free(noderegex);
    free(ppnregex);
    PMIX_LOAD_NSPACE(ns, name);
    rc = PMIx_server_register_nspace(ns, (int) nprocs, info, 4, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    progress_barrier();
    for (n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    /* and its clients, so a collective knows which ranks are here */
    ranks = PMIx_Argv_split(map, ',');
    for (n = 0; PMIX_SUCCESS == rc && NULL != ranks && NULL != ranks[n]; n++) {
        pmix_proc_t p;

        PMIX_LOAD_PROCID(&p, name, (pmix_rank_t) strtoul(ranks[n], NULL, 10));
        rc = PMIx_server_register_client(&p, geteuid(), getegid(), NULL, NULL, NULL);
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            rc = PMIX_SUCCESS;
        }
    }
    PMIx_Argv_free(ranks);
    progress_barrier();
    return rc;
}

static pmix_status_t reg(const char *name)
{
    return reg_map(name, "0,1,2,3", NPROCS);
}

/* a connected client of job nsname, with no socket */
static pmix_peer_t *make_client(const char *nsname, pmix_rank_t rank)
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
    /* a connected peer gives its namespace a module when it is accepted,
     * and a get fetches through it */
    if (NULL == p->nptr->compat.gds) {
        p->nptr->compat.gds = pmix_globals.mypeer->nptr->compat.gds;
    }
    memcpy(&p->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    p->info = PMIX_NEW(pmix_rank_info_t);
    p->info->pname.nspace = strdup(nsname);
    p->info->pname.rank = rank;
    p->index = pmix_pointer_array_add(&pmix_server_globals.clients, p);
    return p;
}

static void drop_client(pmix_peer_t *p)
{
    pmix_pointer_array_set_item(&pmix_server_globals.clients, p->index, NULL);
    PMIX_RELEASE(p);
}

static bool same(const pmix_proc_t *a, const char *ns, pmix_rank_t r)
{
    return 0 == strncmp(a->nspace, ns, PMIX_MAX_NSLEN) && a->rank == r;
}

/* ------------------------------------------------------------------ */

static void test_record(void)
{
    pmix_proc_t mbrs[3];
    pmix_group_t *grp;

    PMIX_LOAD_PROCID(&mbrs[0], NS_A, 2);
    PMIX_LOAD_PROCID(&mbrs[1], NS_A, 0);
    PMIX_LOAD_PROCID(&mbrs[2], NS_A, 1);

    pmix_server_grp_record("rec-sync", mbrs, 3, 7, true, false);
    grp = pmix_server_grp_find("rec-sync");
    report("a synchronous construct keeps the host's order",
           NULL != grp && 3 == grp->nmbrs && same(&grp->members[0], NS_A, 2) &&
               same(&grp->members[1], NS_A, 0) && same(&grp->members[2], NS_A, 1) &&
               7 == grp->ctxid && grp->notterm);

    pmix_server_grp_record("rec-inv", mbrs, 3, SIZE_MAX, false, true);
    grp = pmix_server_grp_find("rec-inv");
    report("an invited group is sorted",
           NULL != grp && 3 == grp->nmbrs && same(&grp->members[0], NS_A, 0) &&
               same(&grp->members[1], NS_A, 1) && same(&grp->members[2], NS_A, 2));

    /* the invited group's sorted members, as the leader's server would
     * record them hearing its own announcement */
    report("the same membership again, in another order, changes nothing",
           PMIX_SUCCESS == pmix_server_grp_record("rec-sync", grp->members, 3, 9, false,
                                                  true) &&
               NULL != (grp = pmix_server_grp_find("rec-sync")) && 3 == grp->nmbrs &&
               same(&grp->members[0], NS_A, 2) && 7 == grp->ctxid && grp->notterm);

    report("another membership under a held ID is refused",
           PMIX_ERR_EXISTS == pmix_server_grp_record("rec-sync", mbrs, 1, 8, false, false));
    grp = pmix_server_grp_find("rec-sync");
    report("...and the group that holds it is kept",
           NULL != grp && 3 == grp->nmbrs && 7 == grp->ctxid && grp->notterm);

    pmix_server_grp_drop("rec-sync");
    pmix_server_grp_drop("rec-inv");
    report("a dropped group is gone", NULL == pmix_server_grp_find("rec-sync"));
}

static void test_expand(void)
{
    pmix_proc_t mbrs[3], in[3], *out = NULL;
    size_t nout = 0;
    pmix_status_t rc;

    /* B:1, all of A, B:3 - group ranks 0 | 1..4 | 5 */
    PMIX_LOAD_PROCID(&mbrs[0], NS_B, 1);
    PMIX_LOAD_PROCID(&mbrs[1], NS_A, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&mbrs[2], NS_B, 3);
    pmix_server_grp_record("exp", mbrs, 3, SIZE_MAX, false, false);

    PMIX_LOAD_PROCID(&in[0], "exp", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&in[1], NS_B, 1);
    rc = pmix_server_grp_expand(in, 2, &out, &nout);
    report("the ID with a wildcard gives every member, once",
           PMIX_SUCCESS == rc && 3 == nout && same(&out[0], NS_B, 1) &&
               same(&out[1], NS_A, PMIX_RANK_WILDCARD) && same(&out[2], NS_B, 3));
    PMIX_PROC_FREE(out, nout);

    PMIX_LOAD_PROCID(&in[0], "exp", 0);
    PMIX_LOAD_PROCID(&in[1], "exp", 3);
    PMIX_LOAD_PROCID(&in[2], "exp", 5);
    rc = pmix_server_grp_expand(in, 3, &out, &nout);
    report("a group rank gives one member, counting across a job",
           PMIX_SUCCESS == rc && 3 == nout && same(&out[0], NS_B, 1) &&
               same(&out[1], NS_A, 2) && same(&out[2], NS_B, 3));
    PMIX_PROC_FREE(out, nout);

    PMIX_LOAD_PROCID(&in[0], "exp", 6);
    rc = pmix_server_grp_expand(in, 1, &out, &nout);
    report("a group rank past the membership is not found", PMIX_ERR_NOT_FOUND == rc);

    PMIX_LOAD_PROCID(&in[0], NS_A, 1);
    PMIX_LOAD_PROCID(&in[1], "", PMIX_RANK_WILDCARD);
    rc = pmix_server_grp_expand(in, 2, &out, &nout);
    report("a name that is not a group, and an empty one, pass through",
           PMIX_SUCCESS == rc && 2 == nout && same(&out[0], NS_A, 1) &&
               same(&out[1], "", PMIX_RANK_WILDCARD));
    PMIX_PROC_FREE(out, nout);
    pmix_server_grp_drop("exp");

    /* all of C - ranks 0, 2 and 3 - then B:0: group ranks 0..2 | 3 */
    PMIX_LOAD_PROCID(&mbrs[0], NS_C, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&mbrs[1], NS_B, 0);
    pmix_server_grp_record("exp3", mbrs, 2, SIZE_MAX, false, false);
    PMIX_LOAD_PROCID(&in[0], "exp3", 1);
    PMIX_LOAD_PROCID(&in[1], "exp3", 2);
    PMIX_LOAD_PROCID(&in[2], "exp3", 3);
    rc = pmix_server_grp_expand(in, 3, &out, &nout);
    report("a job's group ranks are the ranks it has, not 0 through its size",
           PMIX_SUCCESS == rc && 3 == nout && same(&out[0], NS_C, 2) &&
               same(&out[1], NS_C, 3) && same(&out[2], NS_B, 0));
    PMIX_PROC_FREE(out, nout);
    pmix_server_grp_drop("exp3");

    PMIX_LOAD_PROCID(&mbrs[0], "grpmbr-unregistered", PMIX_RANK_WILDCARD);
    pmix_server_grp_record("exp2", mbrs, 1, SIZE_MAX, false, false);
    PMIX_LOAD_PROCID(&in[0], "exp2", 0);
    rc = pmix_server_grp_expand(in, 1, &out, &nout);
    report("a member job of unknown size cannot be counted", PMIX_ERR_NOT_FOUND == rc);
    pmix_server_grp_drop("exp2");
}

/* the same group named many times, and each of its members by rank */
static void expand_many(size_t n, void *arg)
{
    pmix_proc_t *mbrs, *in, *out = NULL;
    size_t i, nout = 0;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    PMIX_PROC_CREATE(mbrs, n);
    PMIX_PROC_CREATE(in, 2 * n);
    for (i = 0; i < n; i++) {
        PMIX_LOAD_PROCID(&mbrs[i], "grpmbr-elsewhere", i);
        PMIX_LOAD_PROCID(&in[i], "many", (0 == i % 2) ? PMIX_RANK_WILDCARD : i);
        PMIX_LOAD_PROCID(&in[n + i], "many", n - 1 - i);
    }
    pmix_server_grp_record("many", mbrs, n, SIZE_MAX, false, false);
    if (PMIX_SUCCESS != pmix_server_grp_expand(in, 2 * n, &out, &nout) || n != nout) {
        ++nfail;
    }
    PMIX_PROC_FREE(out, nout);
    pmix_server_grp_drop("many");
    PMIX_PROC_FREE(mbrs, n);
    PMIX_PROC_FREE(in, 2 * n);
}

/* many groups held, each looked for, and swept as their one member here
 * leaves them */
static void hold_many(size_t n, void *arg)
{
    pmix_proc_t mbrs[2];
    char id[32];
    size_t i;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    PMIX_LOAD_PROCID(&mbrs[0], NS_A, 0);
    PMIX_LOAD_PROCID(&mbrs[1], "grpmbr-elsewhere", 0);
    for (i = 0; i < n; i++) {
        snprintf(id, sizeof(id), "held-%zu", i);
        pmix_server_grp_record(id, mbrs, 2, i, false, false);
    }
    for (i = 0; i < n; i++) {
        snprintf(id, sizeof(id), "held-%zu", i);
        if (NULL == pmix_server_grp_find(id) || i != pmix_server_grp_find(id)->ctxid) {
            ++nfail;
        }
    }
    for (i = 0; i < n; i++) {
        snprintf(id, sizeof(id), "held-%zu", i);
        if (0 == i % 2) {
            pmix_server_grp_remove_member(id, &mbrs[0]);
        } else {
            pmix_server_grp_drop(id);
        }
        if (NULL != pmix_server_grp_find(id)) {
            ++nfail;
        }
    }
}

static void test_many(void)
{
    report("the cost of expanding a list follows what it names",
           cost_follows_input("expanding groups", expand_many, 256, NULL));
    report("the cost of finding groups follows how many are looked for",
           cost_follows_input("finding groups", hold_many, 512, NULL));
}

static void test_leave_sweep(pmix_peer_t *a0, pmix_peer_t *a1)
{
    pmix_proc_t mbrs[3], *others = NULL;
    size_t nothers = 0;
    pmix_group_t *grp;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&mbrs[0], NS_A, 0);
    PMIX_LOAD_PROCID(&mbrs[1], NS_A, 1);
    PMIX_LOAD_PROCID(&mbrs[2], NS_B, 2);
    pmix_server_grp_record("lv", mbrs, 3, SIZE_MAX, false, false);

    rc = pmix_server_grp_others("lv", &mbrs[0], &others, &nothers);
    report("the others are the rest of the group",
           PMIX_SUCCESS == rc && 2 == nothers && same(&others[0], NS_A, 1) &&
               same(&others[1], NS_B, 2));
    PMIX_PROC_FREE(others, nothers);
    report("a group we do not hold has no others",
           PMIX_ERR_NOT_FOUND == pmix_server_grp_others("nope", &mbrs[0], &others, &nothers));
    {
        pmix_proc_t outsider;

        PMIX_LOAD_PROCID(&outsider, NS_B, 3);
        rc = pmix_server_grp_others("lv", &outsider, &others, &nothers);
        report("a process not in the group has no others, and is told so",
               PMIX_ERR_NOT_A_MEMBER == rc && NULL == others && 0 == nothers);
    }

    pmix_server_grp_remove_member("lv", &mbrs[0]);
    grp = pmix_server_grp_find("lv");
    report("a member that leaves is removed",
           NULL != grp && 2 == grp->nmbrs && same(&grp->members[0], NS_A, 1));
    /* B:2 is not a client here - A:1 is the last local member */
    pmix_server_grp_remove_member("lv", &mbrs[1]);
    report("the group is dropped once no member is ours", NULL == pmix_server_grp_find("lv"));

    /* a group of A:0 and A:1, both ours - then both go */
    pmix_server_grp_record("sw", mbrs, 2, SIZE_MAX, false, false);
    pmix_server_grp_sweep();
    report("the sweep keeps a group with a member here", NULL != pmix_server_grp_find("sw"));
    pmix_pointer_array_set_item(&pmix_server_globals.clients, a0->index, NULL);
    pmix_pointer_array_set_item(&pmix_server_globals.clients, a1->index, NULL);
    pmix_server_grp_sweep();
    report("the sweep drops a group whose clients are gone", NULL == pmix_server_grp_find("sw"));
    pmix_pointer_array_set_item(&pmix_server_globals.clients, a0->index, a0);
    pmix_pointer_array_set_item(&pmix_server_globals.clients, a1->index, a1);
}

static void announce(const char *grpid, const pmix_proc_t *mbrs, size_t n,
                     const pmix_proc_t *source)
{
    pmix_info_t info[2];
    pmix_data_array_t darray;

    darray.type = PMIX_PROC;
    darray.array = (void *) mbrs;
    darray.size = n;
    PMIX_INFO_LOAD(&info[0], PMIX_GROUP_ID, grpid, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_GROUP_MEMBERSHIP, &darray, PMIX_DATA_ARRAY);
    pmix_server_grp_host_event(PMIX_GROUP_CONSTRUCT_COMPLETE, source, info, 2);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
}

static void test_host_events(void)
{
    pmix_proc_t mbrs[2], src, other;
    pmix_info_t info[2];
    pmix_group_t *grp;

    PMIX_LOAD_PROCID(&src, NS_B, 3);
    PMIX_LOAD_PROCID(&mbrs[0], NS_B, 3);
    PMIX_LOAD_PROCID(&mbrs[1], NS_B, 2);
    announce("ev-none", mbrs, 2, &src);
    report("an announced group with no member here is not recorded",
           NULL == pmix_server_grp_find("ev-none"));

    PMIX_LOAD_PROCID(&mbrs[1], NS_A, 1);
    announce("ev-ours", mbrs, 2, &src);
    grp = pmix_server_grp_find("ev-ours");
    report("an announced group with a member here is recorded, sorted",
           NULL != grp && 2 == grp->nmbrs && same(&grp->members[0], NS_A, 1) &&
               same(&grp->members[1], NS_B, 3));

    /* a leave naming someone other than its source changes nothing */
    PMIX_LOAD_PROCID(&other, NS_B, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_GROUP_ID, "ev-ours", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &other, PMIX_PROC);
    PMIX_LOAD_PROCID(&src, NS_A, 1);
    pmix_server_grp_host_event(PMIX_GROUP_LEFT, &src, info, 2);
    grp = pmix_server_grp_find("ev-ours");
    report("a leave counts only for its own source", NULL != grp && 2 == grp->nmbrs);
    PMIX_INFO_DESTRUCT(&info[1]);

    PMIX_LOAD_PROCID(&src, NS_B, 3);
    pmix_server_grp_host_event(PMIX_GROUP_LEFT, &src, info, 1);
    grp = pmix_server_grp_find("ev-ours");
    report("a leave removes its source", NULL != grp && 1 == grp->nmbrs &&
                                              same(&grp->members[0], NS_A, 1));
    PMIX_INFO_DESTRUCT(&info[0]);
    pmix_server_grp_drop("ev-ours");
}

static void test_participants(pmix_peer_t *a1)
{
    pmix_proc_t procs[2];
    pmix_peer_t *me;

    PMIX_LOAD_PROCID(&procs[0], NS_B, 0);
    PMIX_LOAD_PROCID(&procs[1], NS_A, 1);
    report("a participant by rank", pmix_server_grp_is_participant(a1, procs, 2));
    PMIX_LOAD_PROCID(&procs[1], NS_A, PMIX_RANK_WILDCARD);
    report("a participant by its job", pmix_server_grp_is_participant(a1, procs, 2));
    PMIX_LOAD_PROCID(&procs[1], NS_A, PMIX_RANK_LOCAL_NODE);
    report("a participant by its job on this node", pmix_server_grp_is_participant(a1, procs, 2));
    PMIX_LOAD_PROCID(&procs[1], NS_A, PMIX_RANK_LOCAL_PEERS);
    report("a participant by its local peers", pmix_server_grp_is_participant(a1, procs, 2));
    PMIX_LOAD_PROCID(&procs[1], NS_A, 2);
    report("a process not named is not", !pmix_server_grp_is_participant(a1, procs, 2));
    PMIX_LOAD_PROCID(&procs[1], "", PMIX_RANK_WILDCARD);
    report("an empty namespace names nobody", !pmix_server_grp_is_participant(a1, procs, 2));

    me = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(pmix_globals.mypeer->info);
    me->info = pmix_globals.mypeer->info;
    report("the server itself need not be named", pmix_server_grp_is_participant(me, procs, 2));
    PMIX_RELEASE(me);
}

/* ------------------------------------------------------------------ */
/* the collectives                                                     */
/* ------------------------------------------------------------------ */

static bool host_called = false;
static size_t host_nprocs = 0;
static pmix_proc_t host_proc0;
static bool host_notterm = false;

static pmix_status_t stub_group(pmix_group_operation_t op, char grp[], const pmix_proc_t procs[],
                                size_t nprocs, const pmix_info_t directives[], size_t ndirs,
                                pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;

    (void) op;
    (void) grp;
    (void) cbfunc;
    (void) cbdata;
    host_called = true;
    host_nprocs = nprocs;
    if (0 < nprocs) {
        memcpy(&host_proc0, &procs[0], sizeof(pmix_proc_t));
    }
    host_notterm = false;
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], PMIX_GROUP_NOTIFY_TERMINATION)) {
            host_notterm = true;
        }
    }
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_server_caddy_t *make_caddy(pmix_peer_t *peer)
{
    pmix_server_caddy_t *cd;

    cd = PMIX_NEW(pmix_server_caddy_t);
    PMIX_RETAIN(peer);
    cd->peer = peer;
    cd->hdr.tag = 0;
    return cd;
}

/* drop whatever a handler queued to a peer */
static void drain(pmix_peer_t *peer)
{
    pmix_ptl_send_t *snd;

    if (NULL != peer->send_msg) {
        PMIX_RELEASE(peer->send_msg);
        peer->send_msg = NULL;
    }
    while (NULL != (snd = (pmix_ptl_send_t *) pmix_list_remove_first(&peer->send_queue))) {
        PMIX_RELEASE(snd);
    }
}

/* a group construct or destruct naming procs[0..nprocs) */
static pmix_status_t do_group(pmix_peer_t *peer, pmix_group_operation_t op, const char *grpid,
                              const pmix_proc_t *procs, size_t nprocs)
{
    pmix_server_caddy_t *cd;
    pmix_buffer_t *buf;
    pmix_status_t rc;
    size_t zero = 0;
    char *id = (char *) grpid;

    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &id, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nprocs, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < nprocs) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, procs, nprocs, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &zero, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    host_called = false;
    cd = make_caddy(peer);
    rc = pmix_server_group(cd, buf, op);
    PMIX_RELEASE(buf);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    progress_barrier();
    drain(peer);
    return rc;
}

static pmix_status_t do_fence(pmix_peer_t *peer, const pmix_proc_t *procs, size_t nprocs)
{
    pmix_server_caddy_t *cd;
    pmix_buffer_t *buf;
    pmix_status_t rc;
    size_t zero = 0;

    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, procs, nprocs, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &zero, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    cd = make_caddy(peer);
    rc = pmix_server_fence(cd, buf, pmix_server_modex_cbfunc);
    PMIX_RELEASE(buf);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    return rc;
}

static void op_cbfunc(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
}

/* a connect or disconnect naming procs[0..nprocs) */
static pmix_status_t do_connect(pmix_peer_t *peer, bool connect, const pmix_proc_t *procs,
                                size_t nprocs)
{
    pmix_server_caddy_t *cd;
    pmix_buffer_t *buf;
    pmix_status_t rc;
    size_t zero = 0;

    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, procs, nprocs, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &zero, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    cd = make_caddy(peer);
    if (connect) {
        rc = pmix_server_connect(cd, buf, op_cbfunc);
    } else {
        rc = pmix_server_disconnect(cd, buf, op_cbfunc);
    }
    PMIX_RELEASE(buf);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    return rc;
}

static pmix_status_t do_get(pmix_peer_t *peer, const char *nspace, pmix_rank_t rank)
{
    pmix_server_caddy_t *cd;
    pmix_buffer_t *buf;
    pmix_info_t info;
    pmix_status_t rc;
    size_t one = 1;
    char *cptr = (char *) nspace;

    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &cptr, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &rank, 1, PMIX_PROC_RANK);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &one, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_INFO_LOAD(&info, PMIX_IMMEDIATE, NULL, PMIX_BOOL);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &info, 1, PMIX_INFO);
        PMIX_INFO_DESTRUCT(&info);
    }
    if (PMIX_SUCCESS == rc) {
        cptr = (char *) "grpmbr.key";
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &cptr, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    cd = make_caddy(peer);
    rc = pmix_server_get(buf, pmix_server_get_cbfunc, cd);
    PMIX_RELEASE(buf);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    progress_barrier();
    drain(peer);
    return rc;
}

static void test_collectives(pmix_peer_t *a1)
{
    pmix_proc_t mbrs[2], proc;
    pmix_status_t rc;

    /* a group of A:1 alone, constructed asking for termination notice */
    PMIX_LOAD_PROCID(&mbrs[0], NS_A, 1);
    pmix_server_grp_record("coll", mbrs, 1, SIZE_MAX, true, false);

    rc = do_group(a1, PMIX_GROUP_DESTRUCT, "coll", NULL, 0);
    report("a destruct naming no procs is given the group's members",
           PMIX_SUCCESS == rc && host_called && 1 == host_nprocs &&
               same(&host_proc0, NS_A, 1));
    report("and the failure policy it was constructed with", host_notterm);

    rc = do_group(a1, PMIX_GROUP_DESTRUCT, "coll-unknown", NULL, 0);
    report("a destruct of a group we do not hold is not found", PMIX_ERR_NOT_FOUND == rc);

    /* the destruct above ended the group, whatever the host answered, as
     * it does for each member */
    report("a destruct drops the group", NULL == pmix_server_grp_find("coll"));

    /* a construct naming, by its ID, a group the caller is in */
    PMIX_LOAD_PROCID(&mbrs[0], NS_A, 1);
    pmix_server_grp_record("coll", mbrs, 1, SIZE_MAX, false, false);
    PMIX_LOAD_PROCID(&proc, "coll", PMIX_RANK_WILDCARD);
    rc = do_group(a1, PMIX_GROUP_CONSTRUCT, "coll-new", &proc, 1);
    report("a construct naming a group is given its members",
           PMIX_SUCCESS == rc && host_called && 1 == host_nprocs &&
               same(&host_proc0, NS_A, 1));

    /* a group without A:1 */
    PMIX_LOAD_PROCID(&mbrs[0], NS_A, 2);
    PMIX_LOAD_PROCID(&mbrs[1], NS_A, 3);
    pmix_server_grp_record("coll-other", mbrs, 2, SIZE_MAX, false, false);
    PMIX_LOAD_PROCID(&proc, "coll-other", PMIX_RANK_WILDCARD);
    rc = do_group(a1, PMIX_GROUP_CONSTRUCT, "coll-new2", &proc, 1);
    report("a construct naming a group the caller is not in is refused",
           PMIX_ERR_NOT_A_MEMBER == rc && !host_called);
    rc = do_fence(a1, &proc, 1);
    report("so is a fence", PMIX_ERR_NOT_A_MEMBER == rc);
    rc = do_connect(a1, true, &proc, 1);
    report("so is a connect", PMIX_ERR_NOT_A_MEMBER == rc);
    rc = do_connect(a1, false, &proc, 1);
    report("so is a disconnect", PMIX_ERR_NOT_A_MEMBER == rc);

    /* a member of "coll" */
    rc = do_get(a1, "coll", PMIX_RANK_WILDCARD);
    report("a get of a whole group is refused", PMIX_ERR_BAD_PARAM == rc);
    rc = do_get(a1, "coll", 2);
    report("a get past the group is not found", PMIX_ERR_NOT_FOUND == rc);
    /* not a member of "coll-other": every rank is answered the same, in
     * the group or past it */
    rc = do_get(a1, "coll-other", 0);
    report("a get by group rank from a process not in the group is refused",
           PMIX_ERR_NOT_A_MEMBER == rc);
    rc = do_get(a1, "coll-other", 2);
    report("...a rank past the group the same way", PMIX_ERR_NOT_A_MEMBER == rc);
    rc = do_get(a1, "coll-other", PMIX_RANK_WILDCARD);
    report("...and the whole group the same way", PMIX_ERR_NOT_A_MEMBER == rc);
    pmix_server_grp_drop("coll-other");
    pmix_server_grp_drop("coll");
}

/* has the server queued anything for this peer? */
static bool has_reply(pmix_peer_t *peer)
{
    return NULL != peer->send_msg || 0 < pmix_list_get_size(&peer->send_queue);
}

/* A call naming the ID of a construct still collecting here joins that
 * block only for an operation of the same kind and - when the call that
 * made the block listed every participant - only as one of them. The
 * stub host declines, so the block is torn down and every participant
 * on it answered the moment it goes up: a refused caller that had been
 * parked on it would be answered too. */
static void test_join(pmix_peer_t *a0, pmix_peer_t *a1, pmix_peer_t *a2, pmix_peer_t *a3,
                      pmix_peer_t *b0)
{
    pmix_proc_t mbrs[2], self;
    size_t base;
    pmix_status_t rc;

    progress_barrier();
    base = pmix_list_get_size(&pmix_server_globals.grp_collectives);

    /* by rank: A:1 and A:2, both local, so A:1 alone leaves it collecting */
    PMIX_LOAD_PROCID(&mbrs[0], NS_A, 1);
    PMIX_LOAD_PROCID(&mbrs[1], NS_A, 2);
    rc = do_group(a1, PMIX_GROUP_CONSTRUCT, "join", mbrs, 2);
    report("a construct waits here for its other local participant",
           PMIX_SUCCESS == rc && !host_called &&
               base + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives));

    /* A:3 is not in the listed membership, and names the ID with a list
     * of only itself */
    PMIX_LOAD_PROCID(&self, NS_A, 3);
    rc = do_group(a3, PMIX_GROUP_CONSTRUCT, "join", &self, 1);
    report("a process outside the listed membership may not join it",
           PMIX_ERR_NOT_A_MEMBER == rc && !host_called);
    report("...and the construct is still waiting, on the same block",
           base + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives));

    /* a participant asking to destruct an ID still being constructed */
    rc = do_group(a2, PMIX_GROUP_DESTRUCT, "join", mbrs, 2);
    report("a destruct of an ID still being constructed is refused",
           PMIX_ERR_BAD_PARAM == rc && !host_called);
    report("...and the construct is still waiting",
           base + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives));

    /* the other listed participant, with the same membership */
    rc = do_group(a2, PMIX_GROUP_CONSTRUCT, "join", mbrs, 2);
    report("the other listed participant joins and the construct goes up",
           PMIX_SUCCESS == rc && host_called && 2 == host_nprocs);
    report("...and leaves no block behind",
           base == pmix_list_get_size(&pmix_server_globals.grp_collectives));
    report("...the participant that started it is answered", has_reply(a1));
    report("...and the refused process was never parked on it", !has_reply(a3));
    drain(a1);
    drain(a3);

    /* by job: every rank of A, so a joiner is matched by its job */
    PMIX_LOAD_PROCID(&mbrs[0], NS_A, PMIX_RANK_WILDCARD);
    rc = do_group(a1, PMIX_GROUP_CONSTRUCT, "join-job", mbrs, 1);
    report("a construct over a whole job waits for the job's local ranks",
           PMIX_SUCCESS == rc && !host_called &&
               base + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives));
    PMIX_LOAD_PROCID(&self, NS_B, 0);
    rc = do_group(b0, PMIX_GROUP_CONSTRUCT, "join-job", &self, 1);
    report("a process of another job may not join it",
           PMIX_ERR_NOT_A_MEMBER == rc && !host_called);
    rc = do_group(a2, PMIX_GROUP_CONSTRUCT, "join-job", mbrs, 1);
    report("a rank of the job joins it", PMIX_SUCCESS == rc && !host_called);
    rc = do_group(a3, PMIX_GROUP_CONSTRUCT, "join-job", mbrs, 1);
    report("so does another", PMIX_SUCCESS == rc && !host_called);
    rc = do_group(a0, PMIX_GROUP_CONSTRUCT, "join-job", mbrs, 1);
    report("the last local rank completes it",
           PMIX_SUCCESS == rc && host_called &&
               base == pmix_list_get_size(&pmix_server_globals.grp_collectives));
    report("...each joined rank is answered",
           has_reply(a1) && has_reply(a2) && has_reply(a3));
    report("...and the process of another job is not", !has_reply(b0));
    drain(a1);
    drain(a2);
    drain(a3);
    drain(b0);
}

/* a process may be in only so many groups */
static void test_group_limit(pmix_peer_t *a0)
{
    pmix_proc_t mbrs[2];
    size_t before = a0->info->ngroups;
    pmix_status_t rc1, rc2, rc3;

    PMIX_LOAD_PROCID(&mbrs[0], "grpmbr-elsewhere", 0);
    PMIX_LOAD_PROCID(&mbrs[1], NS_A, 0);
    pmix_server_globals.count_limit = before + 2;
    rc1 = pmix_server_grp_record("lim-0", mbrs, 2, SIZE_MAX, false, false);
    rc2 = pmix_server_grp_record("lim-1", mbrs, 2, SIZE_MAX, false, false);
    rc3 = pmix_server_grp_record("lim-2", mbrs, 2, SIZE_MAX, false, false);
    report("groups within the limit are held, and counted for a member here",
           PMIX_SUCCESS == rc1 && PMIX_SUCCESS == rc2 && before + 2 == a0->info->ngroups);
    report("a group past it is not",
           PMIX_ERR_OUT_OF_RESOURCE == rc3 && NULL == pmix_server_grp_find("lim-2"));
    report("a group already held is not counted again",
           PMIX_SUCCESS == pmix_server_grp_record("lim-0", mbrs, 2, 5, false, false) &&
           before + 2 == a0->info->ngroups);
    report("a construct by that member is refused",
           PMIX_ERR_OUT_OF_RESOURCE == do_group(a0, PMIX_GROUP_CONSTRUCT, "lim-3", &mbrs[1], 1) &&
           !host_called);
    pmix_server_grp_drop("lim-0");
    report("a group that is gone is not counted", before + 1 == a0->info->ngroups);
    pmix_server_grp_remove_member("lim-1", &mbrs[1]);
    report("nor one its last member here has left", before == a0->info->ngroups);
    pmix_server_globals.count_limit = PMIX_COUNT_LIMIT;
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_peer_t *a0, *a1, *a2, *a3, *b0;
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_group_members: the group membership a server holds\n");

    mymodule.group = stub_group;
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    if (PMIX_SUCCESS != reg(NS_A) || PMIX_SUCCESS != reg(NS_B) ||
        PMIX_SUCCESS != reg_map(NS_C, "0,2,3", 3)) {
        fprintf(stderr, "could not register the jobs\n");
        PMIx_server_finalize();
        return 1;
    }
    a0 = make_client(NS_A, 0);
    a1 = make_client(NS_A, 1);
    if (NULL == a0 || NULL == a1) {
        fprintf(stderr, "could not create the clients\n");
        PMIx_server_finalize();
        return 1;
    }

    test_record();
    test_expand();
    test_many();
    test_leave_sweep(a0, a1);
    test_host_events();
    test_participants(a1);
    test_collectives(a1);
    test_group_limit(a0);

    a2 = make_client(NS_A, 2);
    a3 = make_client(NS_A, 3);
    b0 = make_client(NS_B, 0);
    if (NULL == a2 || NULL == a3 || NULL == b0) {
        report("the clients for the join cases were created", 0);
    } else {
        test_join(a0, a1, a2, a3, b0);
    }
    if (NULL != a2) {
        drop_client(a2);
    }
    if (NULL != a3) {
        drop_client(a3);
    }
    if (NULL != b0) {
        drop_client(b0);
    }

    drop_client(a0);
    drop_client(a1);
    PMIx_server_finalize();

    fprintf(stdout, "server_group_members: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
