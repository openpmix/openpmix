/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for the event notification system (src/event).
 *
 * The process is initialized as a PMIx server with a stub host
 * module. In the server role, registrations for ordinary status
 * codes never leave the process and locally generated notifications
 * drive the full local event chain, so the registration placement
 * logic, chain progression, caching, and completion protocols can
 * all be exercised in a single process. The host-module upcall for
 * environmental (system) event registrations is exercised by
 * pointing pmix_host_server.register_events at a stub.
 *
 * Test cases:
 *
 *  pmix_notify_check_affected: NULL interest/affected lists, overlap,
 *      disjoint sets, wildcard ranks.
 *  pmix_notify_check_range: UNDEF/GLOBAL, NAMESPACE, PROC_LOCAL
 *      (source must be this process), CUSTOM (listed proc, wildcard
 *      rank, unlisted proc).
 *
 *  chain order: first-overall (registered with no codes), single-code
 *      handlers positioned with BEFORE/AFTER (the AFTER registrant
 *      deliberately carries no name of its own), a multi-code handler,
 *      two default handlers (the earlier one filtered out by its
 *      affected-proc interest), and a last-overall handler must be
 *      invoked in exactly the order first -> singles -> multi ->
 *      unfiltered default -> last, and the last handler must see one
 *      accumulated result per prior handler.
 *
 *  PMIX_EVENT_ACTION_COMPLETE from a handler ends the chain.
 *  PMIX_EVENT_ONESHOT handlers fire exactly once.
 *  deregistered handlers are not invoked.
 *  a handler registered with PMIX_RANGE_PROC_LOCAL fires for locally
 *      generated events.
 *
 *  cached replay: an event notified before any handler is registered
 *      is replayed to a subsequently registered handler with the
 *      original source preserved.
 *
 *  PMIX_RANGE_RM notifications complete the caller's callback.
 *
 *  host register_events upcall: the registration callback fires
 *      exactly once whether the host returns PMIX_OPERATION_SUCCEEDED
 *      or PMIX_SUCCESS followed by its own callback.
 *
 *  enviro event handshake: a system code is activated with the host on
 *      the first registration for it and deactivated when the last one
 *      goes away, counting the server's own registrations and those of
 *      its local clients together; intervening registrations do not
 *      repeat the host call, a code is re-activated if it is registered
 *      again after deactivation, and non-system codes are never handed
 *      to the host.
 *
 *  first-overall handler with multiple codes honors its
 *      affected-proc interest list.
 *
 *  default-handler registration: a client registering with no codes is
 *      recorded against the server's PMIX_MAX_ERR_CONSTANT entry, which
 *      is created if this is the first such registration; a second one
 *      joins the same entry; and deregistration finds what registration
 *      created.
 *
 *  internal observers (openpmix#4059): a library observer records the
 *      same per-code interest a handler does, sees an event even when an
 *      application handler ends the chain with PMIX_EVENT_ACTION_COMPLETE,
 *      runs ahead of the entire chain, may deregister itself from inside
 *      its own callback, and hands its object back through the release
 *      callback the registry holds for it.
 *
 *  handler deregistered while the chain is in it: a handler that
 *      deregisters itself (alone, or together with the handler after it)
 *      from inside its callback, or that is deregistered from another
 *      thread before it completes, stays valid until the chain resumes,
 *      the chain goes on to the next handler still registered, and the
 *      handler is freed once the chain is done with it.
 *
 *  oneshot ahead of another handler: a PMIX_EVENT_ONESHOT handler that
 *      lets the chain continue fires once, is gone for the next event -
 *      including one that arrives while it is still running - and the
 *      handler after it fires for every event.
 *
 *  deregistration with a message that cannot be packed: a single-code,
 *      a multi-code and a default handler are each removed, their codes
 *      given back and the handler freed, and the pack failure returned.
 *
 *  cached replay info: a handler registered after an event was cached
 *      is replayed the same info a handler registered beforehand was
 *      given live - the event's own handler name and return object are
 *      dropped and each handler finds only its own.
 *
 *  refused registration: a registration refused before it is complete -
 *      a placement before a handler that does not exist, an affected proc
 *      of the wrong type, the first-overall slot already taken - reports
 *      no handler reference, gives no handler the cached event, and leaves
 *      the event in the cache.
 *
 *  replay to the registrant: in a server, a cached event is replayed to
 *      the handler or observer a registration made and to no other - not
 *      to a handler ahead of it that already had the event, nor to a
 *      registrant whose range does not admit the event's source - and
 *      it stays in the cache for the registrations that follow.
 *
 *  per-source share of the cache: in a server, events from one source
 *      namespace beyond its share of the cache replace that source's own
 *      oldest entries, so another source's entry stays cached; events
 *      sourced by this server are not limited.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/client/pmix_client_ops.h"
#include "src/event/pmix_event.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cost.h"

/* arbitrary test status codes - outside both the reserved system
 * event range (-230..-330) and the range of defined PMIx constants */
#define EVUT_CODE_ORDER    -9001
#define EVUT_CODE_ORDER2   -9002
#define EVUT_CODE_COMPLETE -9003
#define EVUT_CODE_ONESHOT  -9004
#define EVUT_CODE_DEREG    -9005
#define EVUT_CODE_CACHED   -9006
#define EVUT_CODE_RM       -9007
#define EVUT_CODE_FIRSTAFF -9008
#define EVUT_CODE_FIRSTAFF2 -9009
#define EVUT_CODE_PROCLOCAL -9010
#define EVUT_CODE_OBSERVER  -9011
#define EVUT_CODE_OBSERVER2 -9012
#define EVUT_CODE_MALFORMED -9013
#define EVUT_CODE_BLOCKING  -9019
#define EVUT_CODE_HDLRITEMS -9014
#define EVUT_CODE_HELD      -9015
#define EVUT_CODE_ONESHOT2  -9016
#define EVUT_CODE_ONESHOT3  -9017
#define EVUT_CODE_REPLAYINFO -9018
#define EVUT_CODE_PACKFAIL1 -9020
#define EVUT_CODE_PACKFAIL2 -9021
#define EVUT_CODE_PACKFAIL3 -9022
#define EVUT_CODE_REFUSED   -9023
#define EVUT_CODE_REFUSED2  -9024
#define EVUT_CODE_REPLAYONE  -9025
#define EVUT_CODE_REPLAYONE2 -9026
#define EVUT_CODE_SHARE      -9027

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        ++nfail;
    }
}

/* poll for a counter to reach a target value - the event chain
 * progresses asynchronously on the progress thread */
static int wait_for_count(volatile int *ctr, int target)
{
    int i;

    for (i = 0; i < 500; i++) {
        if (target <= *ctr) {
            return 1;
        }
        usleep(10000);
    }
    return target <= *ctr;
}

/* give the progress thread time to deliver anything still pending
 * before checking that a counter did NOT advance */
static void grace(void)
{
    usleep(250000);
}

/* ------------------------------------------------------------------ */
/* Event handlers                                                      */
/* ------------------------------------------------------------------ */

#define EVUT_MAX_ORDER 16

static volatile int norder = 0;
static size_t order[EVUT_MAX_ORDER];
static pmix_proc_t last_source;
static volatile int last_nresults = -1;

/* record our registration index and the event source, then let the
 * chain continue */
static void chain_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                       const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                       pmix_info_t *results, size_t nresults,
                       pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, info, ninfo, results, nresults);

    if (norder < EVUT_MAX_ORDER) {
        order[norder] = evhdlr_registration_id;
    }
    PMIX_LOAD_PROCID(&last_source, source->nspace, source->rank);
    ++norder;
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, cbdata);
    }
}

/* same as chain_hdlr, but also record how many accumulated results
 * we were handed */
static void last_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                      const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                      pmix_info_t *results, size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, source, info, ninfo, results);

    if (norder < EVUT_MAX_ORDER) {
        order[norder] = evhdlr_registration_id;
    }
    ++norder;
    last_nresults = (int) nresults;
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, cbdata);
    }
}

/* count invocations and let the chain continue */
static volatile int counted = 0;

static void count_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                       const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                       pmix_info_t *results, size_t nresults,
                       pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, info, ninfo,
                            results, nresults);

    ++counted;
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, cbdata);
    }
}

/* count invocations and terminate the chain */
static volatile int completed = 0;

static void complete_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                          const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                          pmix_info_t *results, size_t nresults,
                          pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, info, ninfo,
                            results, nresults);

    ++completed;
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/* blocking registration - the blocking form returns the handler
 * reference as the status on success */
static size_t reghdlr(pmix_status_t *codes, size_t ncodes, pmix_info_t *info,
                      size_t ninfo, pmix_notification_fn_t fn)
{
    pmix_status_t rc;

    rc = PMIx_Register_event_handler(codes, ncodes, info, ninfo, fn, NULL, NULL);
    if (0 > rc) {
        return SIZE_MAX;
    }
    return (size_t) rc;
}

static pmix_status_t notify_nocache(pmix_status_t code, pmix_info_t *xtra, size_t nxtra)
{
    pmix_info_t info[4];
    size_t n, ninfo = 0;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info[ninfo], PMIX_EVENT_DO_NOT_CACHE, NULL, PMIX_BOOL);
    ++ninfo;
    for (n = 0; NULL != xtra && n < nxtra; n++) {
        PMIX_INFO_XFER(&info[ninfo], &xtra[n]);
        ++ninfo;
    }
    rc = PMIx_Notify_event(code, &pmix_globals.myid, PMIX_RANGE_UNDEF, info, ninfo,
                           NULL, NULL);
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* PMIX_GROUP_LEFT                                                     */
/* ------------------------------------------------------------------ */

/* A member leaves a group only for itself, so the departing proc is the
 * event's source. An event naming some other proc leaves the local
 * membership alone; one naming its source (or naming nobody) removes
 * the source. */
static bool group_has(const char *grpid, const pmix_proc_t *proc)
{
    pmix_group_t *gp;
    size_t m;
    bool found = false;

    pmix_mutex_lock(&pmix_client_globals.grouplock);
    PMIX_LIST_FOREACH (gp, &pmix_client_globals.groups, pmix_group_t) {
        if (0 != strcmp(gp->grpid, grpid)) {
            continue;
        }
        for (m = 0; m < gp->nmbrs; m++) {
            if (PMIX_CHECK_NSPACE(gp->members[m].nspace, proc->nspace) &&
                gp->members[m].rank == proc->rank) {
                found = true;
            }
        }
    }
    pmix_mutex_unlock(&pmix_client_globals.grouplock);
    return found;
}

static pmix_status_t notify_left(const char *grpid, const pmix_proc_t *affected)
{
    pmix_info_t info[2];
    size_t ninfo = 0;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info[ninfo], PMIX_GROUP_ID, grpid, PMIX_STRING);
    ++ninfo;
    if (NULL != affected) {
        PMIX_INFO_LOAD(&info[ninfo], PMIX_EVENT_AFFECTED_PROC, affected, PMIX_PROC);
        ++ninfo;
    }
    rc = notify_nocache(PMIX_GROUP_LEFT, info, ninfo);
    PMIX_INFO_DESTRUCT(&info[0]);
    if (1 < ninfo) {
        PMIX_INFO_DESTRUCT(&info[1]);
    }
    return rc;
}

static void test_group_left(void)
{
    pmix_status_t code = PMIX_GROUP_LEFT;
    pmix_group_t *gp;
    pmix_proc_t other;
    size_t id;
    int before;

    fprintf(stdout, "\n-- PMIX_GROUP_LEFT changes membership only for its source --\n");

    PMIX_LOAD_PROCID(&other, "evut-other", 3);
    gp = PMIX_NEW(pmix_group_t);
    gp->grpid = strdup("evut-grp");
    PMIX_PROC_CREATE(gp->members, 2);
    gp->nmbrs = 2;
    PMIX_LOAD_PROCID(&gp->members[0], pmix_globals.myid.nspace, pmix_globals.myid.rank);
    PMIX_LOAD_PROCID(&gp->members[1], other.nspace, other.rank);
    pmix_mutex_lock(&pmix_client_globals.grouplock);
    pmix_list_append(&pmix_client_globals.groups, &gp->super);
    pmix_mutex_unlock(&pmix_client_globals.grouplock);

    counted = 0;
    id = reghdlr(&code, 1, NULL, 0, count_hdlr);
    report("registered a PMIX_GROUP_LEFT handler", SIZE_MAX != id);

    /* we are the source, and name someone else as leaving */
    before = counted;
    notify_left("evut-grp", &other);
    wait_for_count(&counted, before + 1);
    report("an event naming another member does not remove it",
           group_has("evut-grp", &other));

    /* we are the source, and name ourselves */
    before = counted;
    notify_left("evut-grp", &pmix_globals.myid);
    wait_for_count(&counted, before + 1);
    report("an event naming its source removes the source",
           !group_has("evut-grp", &pmix_globals.myid) && group_has("evut-grp", &other));

    PMIx_Deregister_event_handler(id, NULL, NULL);
    pmix_mutex_lock(&pmix_client_globals.grouplock);
    pmix_list_remove_item(&pmix_client_globals.groups, &gp->super);
    pmix_mutex_unlock(&pmix_client_globals.grouplock);
    PMIX_RELEASE(gp);
}

#define AFFECTED_MANY 512

/* ------------------------------------------------------------------ */
/* pmix_notify_check_affected                                          */
/* ------------------------------------------------------------------ */

static void affected_many(size_t n, void *arg)
{
    pmix_proc_t *a = (pmix_proc_t *) arg;

    /* none in common, so all of both are looked at */
    if (pmix_notify_check_affected(a, n, a + 16 * AFFECTED_MANY, n)) {
        abort();
    }
}

static void test_check_affected(void)
{
    pmix_proc_t interested[2], affected[2], *many;
    size_t n, k = 16 * AFFECTED_MANY;

    PMIX_LOAD_PROCID(&interested[0], "aff-nsp", 1);
    PMIX_LOAD_PROCID(&interested[1], "aff-nsp", 3);
    PMIX_LOAD_PROCID(&affected[0], "aff-nsp", 3);
    PMIX_LOAD_PROCID(&affected[1], "other-nsp", 3);

    report("check_affected: no interest list accepts all",
           pmix_notify_check_affected(NULL, 0, affected, 2));
    report("check_affected: no affected list accepts all",
           pmix_notify_check_affected(interested, 2, NULL, 0));
    report("check_affected: overlapping procs accepted",
           pmix_notify_check_affected(interested, 2, affected, 2));
    report("check_affected: disjoint procs rejected",
           !pmix_notify_check_affected(interested, 1, &affected[1], 1));

    /* wildcard rank in the interest list matches any rank in
     * the same nspace */
    PMIX_LOAD_PROCID(&interested[0], "aff-nsp", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&affected[0], "aff-nsp", 42);
    report("check_affected: wildcard rank matches nspace",
           pmix_notify_check_affected(interested, 1, affected, 1));

    /* many of both */
    PMIX_PROC_CREATE(many, 2 * k);
    for (n = 0; n < k; n++) {
        PMIX_LOAD_PROCID(&many[n], "aff-nsp", n);
        PMIX_LOAD_PROCID(&many[k + n], "other-nsp", n);
    }
    report("check_affected: many disjoint procs rejected",
           !pmix_notify_check_affected(many, k, &many[k], k));
    PMIX_LOAD_NSPACE(many[2 * k - 1].nspace, "aff-nsp");
    report("check_affected: one of many in common accepted",
           pmix_notify_check_affected(many, k, &many[k], k));
    many[2 * k - 1].rank = k;
    report("check_affected: the same nspace is not enough",
           !pmix_notify_check_affected(many, k, &many[k], k));
    many[0].rank = PMIX_RANK_WILDCARD;
    report("check_affected: a wildcard among many matches",
           pmix_notify_check_affected(many, k, &many[k], k));
    many[0].rank = 0;
    report("check_affected: the cost follows the number of procs",
           cost_follows_input("affected procs", affected_many, AFFECTED_MANY, many));
    PMIX_PROC_FREE(many, 2 * k);
}

/* ------------------------------------------------------------------ */
/* pmix_notify_check_range                                             */
/* ------------------------------------------------------------------ */

static void test_check_range(void)
{
    pmix_range_trkr_t rng;
    pmix_proc_t procs[2], src;

    /* undefined and global ranges accept any source */
    rng.range = PMIX_RANGE_UNDEF;
    rng.procs = NULL;
    rng.nprocs = 0;
    PMIX_LOAD_PROCID(&src, "some-nsp", 4);
    report("check_range: UNDEF accepts any source",
           pmix_notify_check_range(&rng, &src));
    rng.range = PMIX_RANGE_GLOBAL;
    report("check_range: GLOBAL accepts any source",
           pmix_notify_check_range(&rng, &src));

    /* namespace range compares nspaces */
    rng.range = PMIX_RANGE_NAMESPACE;
    rng.procs = procs;
    rng.nprocs = 1;
    PMIX_LOAD_PROCID(&procs[0], "some-nsp", PMIX_RANK_WILDCARD);
    report("check_range: NAMESPACE accepts matching nspace",
           pmix_notify_check_range(&rng, &src));
    PMIX_LOAD_PROCID(&src, "other-nsp", 4);
    report("check_range: NAMESPACE rejects other nspace",
           !pmix_notify_check_range(&rng, &src));

    /* proc-local range accepts only events generated by this
     * very process */
    rng.range = PMIX_RANGE_PROC_LOCAL;
    rng.procs = NULL;
    rng.nprocs = 0;
    report("check_range: PROC_LOCAL accepts our own process",
           pmix_notify_check_range(&rng, &pmix_globals.myid));
    PMIX_LOAD_PROCID(&src, "other-nsp", 4);
    report("check_range: PROC_LOCAL rejects other process",
           !pmix_notify_check_range(&rng, &src));

    /* custom range accepts only the listed procs */
    rng.range = PMIX_RANGE_CUSTOM;
    rng.procs = procs;
    rng.nprocs = 2;
    PMIX_LOAD_PROCID(&procs[0], "cust-nsp", 3);
    PMIX_LOAD_PROCID(&procs[1], "wild-nsp", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&src, "cust-nsp", 3);
    report("check_range: CUSTOM accepts listed proc",
           pmix_notify_check_range(&rng, &src));
    PMIX_LOAD_PROCID(&src, "cust-nsp", 4);
    report("check_range: CUSTOM rejects unlisted rank",
           !pmix_notify_check_range(&rng, &src));
    PMIX_LOAD_PROCID(&src, "wild-nsp", 123);
    report("check_range: CUSTOM wildcard rank matches nspace",
           pmix_notify_check_range(&rng, &src));
}

/* ------------------------------------------------------------------ */
/* Chain invocation order                                              */
/* ------------------------------------------------------------------ */

static void test_chain_order(void)
{
    pmix_status_t code = EVUT_CODE_ORDER;
    pmix_status_t mcodes[2] = {EVUT_CODE_ORDER, EVUT_CODE_ORDER2};
    pmix_info_t info[3];
    pmix_proc_t nomatch, affected;
    size_t idx_s1, idx_s2, idx_s3, idx_m1, idx_d1, idx_d2, idx_first, idx_last;
    size_t handlers[8];
    size_t n;
    int ordered;
    pmix_status_t rc;

    norder = 0;
    last_nresults = -1;

    /* single-code handler named S1 */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "S1", PMIX_STRING);
    idx_s1 = reghdlr(&code, 1, info, 1, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* S3 goes before S1 */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "S3", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_HDLR_BEFORE, "S1", PMIX_STRING);
    idx_s3 = reghdlr(&code, 1, info, 2, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* S2 goes after S1 and deliberately carries no name of its
     * own - registering this way must not crash and must position
     * relative to S1, not to the (absent) new name */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_AFTER, "S1", PMIX_STRING);
    idx_s2 = reghdlr(&code, 1, info, 1, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* multi-code handler */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "M1", PMIX_STRING);
    idx_m1 = reghdlr(mcodes, 2, info, 1, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* two default handlers - D1 is registered second so it sits at
     * the head of the default list, and its affected-proc interest
     * will not match the event, so the chain must skip it and still
     * reach D2 */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "D2", PMIX_STRING);
    idx_d2 = reghdlr(NULL, 0, info, 1, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);

    PMIX_LOAD_PROCID(&nomatch, "no-such-nsp", 99);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "D1", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &nomatch, PMIX_PROC);
    idx_d1 = reghdlr(NULL, 0, info, 2, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* a codeless first-overall handler - the chain must still visit
     * the single and multi code lists after it completes */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "FIRST", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_HDLR_FIRST, NULL, PMIX_BOOL);
    idx_first = reghdlr(NULL, 0, info, 2, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* a codeless last-overall handler */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "LAST", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_HDLR_LAST, NULL, PMIX_BOOL);
    idx_last = reghdlr(NULL, 0, info, 2, last_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    report("chain order: all registrations succeeded",
           SIZE_MAX != idx_s1 && SIZE_MAX != idx_s2 && SIZE_MAX != idx_s3
           && SIZE_MAX != idx_m1 && SIZE_MAX != idx_d1 && SIZE_MAX != idx_d2
           && SIZE_MAX != idx_first && SIZE_MAX != idx_last);

    /* generate the event, marking an affected proc that does not
     * match D1's interest */
    PMIX_LOAD_PROCID(&affected, "affected-nsp", 1);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, &affected, PMIX_PROC);
    rc = notify_nocache(code, info, 1);
    PMIX_INFO_DESTRUCT(&info[0]);
    report("chain order: notify succeeded", PMIX_SUCCESS == rc);

    wait_for_count(&norder, 7);
    grace();

    ordered = (7 == norder)
              && order[0] == idx_first
              && order[1] == idx_s3
              && order[2] == idx_s1
              && order[3] == idx_s2
              && order[4] == idx_m1
              && order[5] == idx_d2
              && order[6] == idx_last;
    report("chain order: first -> singles -> multi -> default -> last", ordered);
    if (!ordered) {
        fprintf(stdout, "    expected [%zu %zu %zu %zu %zu %zu %zu] got %d entries [",
                idx_first, idx_s3, idx_s1, idx_s2, idx_m1, idx_d2, idx_last,
                norder);
        for (n = 0; n < (size_t) norder && n < EVUT_MAX_ORDER; n++) {
            fprintf(stdout, " %zu", order[n]);
        }
        fprintf(stdout, " ]\n");
    }
    report("chain order: last handler saw one result per prior handler",
           6 == last_nresults);

    /* clean up every handler we registered */
    handlers[0] = idx_s1;
    handlers[1] = idx_s2;
    handlers[2] = idx_s3;
    handlers[3] = idx_m1;
    handlers[4] = idx_d1;
    handlers[5] = idx_d2;
    handlers[6] = idx_first;
    handlers[7] = idx_last;
    for (n = 0; n < 8; n++) {
        if (SIZE_MAX != handlers[n]) {
            PMIx_Deregister_event_handler(handlers[n], NULL, NULL);
        }
    }
}

/* ------------------------------------------------------------------ */
/* PMIX_EVENT_ACTION_COMPLETE terminates the chain                     */
/* ------------------------------------------------------------------ */

static void test_action_complete(void)
{
    pmix_status_t code = EVUT_CODE_COMPLETE;
    size_t idx_a, idx_b;

    counted = 0;
    completed = 0;

    /* register the continuing handler first; the terminating handler
     * is registered second and so sits at the head of the list and
     * runs first */
    idx_a = reghdlr(&code, 1, NULL, 0, count_hdlr);
    idx_b = reghdlr(&code, 1, NULL, 0, complete_hdlr);

    notify_nocache(code, NULL, 0);
    wait_for_count(&completed, 1);
    grace();

    report("action-complete: terminating handler ran",
           1 == completed);
    report("action-complete: chain stopped before later handler",
           0 == counted);

    if (SIZE_MAX != idx_a) {
        PMIx_Deregister_event_handler(idx_a, NULL, NULL);
    }
    if (SIZE_MAX != idx_b) {
        PMIx_Deregister_event_handler(idx_b, NULL, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Oneshot handlers fire exactly once                                  */
/* ------------------------------------------------------------------ */

static void test_oneshot(void)
{
    pmix_status_t code = EVUT_CODE_ONESHOT;
    pmix_info_t info[1];
    size_t idx;

    completed = 0;

    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_ONESHOT, NULL, PMIX_BOOL);
    idx = reghdlr(&code, 1, info, 1, complete_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    report("oneshot: registration succeeded", SIZE_MAX != idx);

    notify_nocache(code, NULL, 0);
    wait_for_count(&completed, 1);
    report("oneshot: handler fired on first event", 1 == completed);

    notify_nocache(code, NULL, 0);
    grace();
    report("oneshot: handler not fired again", 1 == completed);
}

/* ------------------------------------------------------------------ */
/* Deregistered handlers are not invoked                               */
/* ------------------------------------------------------------------ */

static void test_dereg(void)
{
    pmix_status_t code = EVUT_CODE_DEREG;
    size_t idx;
    pmix_status_t rc;

    counted = 0;

    idx = reghdlr(&code, 1, NULL, 0, count_hdlr);
    report("dereg: registration succeeded", SIZE_MAX != idx);

    rc = PMIx_Deregister_event_handler(idx, NULL, NULL);
    report("dereg: deregistration succeeded", PMIX_SUCCESS == rc);

    notify_nocache(code, NULL, 0);
    grace();
    report("dereg: handler not invoked after deregistration", 0 == counted);
}

/* ------------------------------------------------------------------ */
/* PROC_LOCAL registrations fire for locally generated events          */
/* ------------------------------------------------------------------ */

static void test_proc_local_registration(void)
{
    pmix_status_t code = EVUT_CODE_PROCLOCAL;
    pmix_data_range_t range = PMIX_RANGE_PROC_LOCAL;
    pmix_info_t info[1];
    size_t idx;

    counted = 0;

    PMIX_INFO_LOAD(&info[0], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    idx = reghdlr(&code, 1, info, 1, count_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    report("proc-local: registration succeeded", SIZE_MAX != idx);

    notify_nocache(code, NULL, 0);
    wait_for_count(&counted, 1);
    report("proc-local: handler fired for our own event", 1 == counted);

    if (SIZE_MAX != idx) {
        PMIx_Deregister_event_handler(idx, NULL, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Cached events replay to late registrants with source intact         */
/* ------------------------------------------------------------------ */

static void test_cached_replay(void)
{
    pmix_status_t code = EVUT_CODE_CACHED;
    pmix_proc_t src;
    size_t idx;
    pmix_status_t rc;

    norder = 0;
    memset(&last_source, 0, sizeof(last_source));

    /* notify before anyone has registered - the event must be cached */
    PMIX_LOAD_PROCID(&src, "cached-src", 7);
    rc = PMIx_Notify_event(code, &src, PMIX_RANGE_UNDEF, NULL, 0, NULL, NULL);
    report("cached replay: notify succeeded", PMIX_SUCCESS == rc);

    /* now register - the cached event must be replayed to us */
    idx = reghdlr(&code, 1, NULL, 0, chain_hdlr);
    report("cached replay: registration succeeded", SIZE_MAX != idx);

    wait_for_count(&norder, 1);
    report("cached replay: handler received the cached event", 1 == norder);
    report("cached replay: original source preserved",
           PMIX_CHECK_PROCID(&last_source, &src)
           && 0 == strcmp(last_source.nspace, "cached-src"));

    if (SIZE_MAX != idx) {
        PMIx_Deregister_event_handler(idx, NULL, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* PMIX_RANGE_RM notifications complete the caller                     */
/* ------------------------------------------------------------------ */

static volatile int rm_done = 0;

static void rm_cbfunc(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
    ++rm_done;
}

static void test_range_rm_completion(void)
{
    pmix_status_t rc;

    rm_done = 0;
    rc = PMIx_Notify_event(EVUT_CODE_RM, &pmix_globals.myid, PMIX_RANGE_RM,
                           NULL, 0, rm_cbfunc, NULL);
    report("range-rm: notify accepted",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        /* no callback will be coming */
        return;
    }
    wait_for_count(&rm_done, 1);
    report("range-rm: completion callback fired", 1 == rm_done);
}

/* ------------------------------------------------------------------ */
/* Host register_events upcall acks exactly once                       */
/* ------------------------------------------------------------------ */

static volatile int host_calls = 0;
static volatile int reg_acks = 0;
static volatile pmix_status_t reg_ack_status = PMIX_ERROR;
static volatile size_t reg_ack_ref = SIZE_MAX;

static void regev_cbfunc(pmix_status_t status, size_t refid, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(cbdata);
    reg_ack_status = status;
    reg_ack_ref = refid;
    ++reg_acks;
}

static pmix_status_t stub_regevs_opsucceeded(pmix_status_t codes[], size_t ncodes,
                                             const pmix_info_t info[], size_t ninfo,
                                             pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(codes, ncodes, info, ninfo, cbfunc, cbdata);
    ++host_calls;
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_status_t stub_regevs_async(pmix_status_t codes[], size_t ncodes,
                                       const pmix_info_t info[], size_t ninfo,
                                       pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(codes, ncodes, info, ninfo);
    ++host_calls;
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, cbdata);
    }
    return PMIX_SUCCESS;
}

static void test_host_regevents(void)
{
    pmix_status_t code;
    pmix_status_t rc;

    /* system-event codes force the server to up-call the host */

    /* host completes the request atomically */
    host_calls = 0;
    reg_acks = 0;
    pmix_host_server.register_events = stub_regevs_opsucceeded;
    code = PMIX_EVENT_NODE_DOWN;
    rc = PMIx_Register_event_handler(&code, 1, NULL, 0, count_hdlr,
                                     regev_cbfunc, NULL);
    report("host regevents: nonblocking registration accepted",
           PMIX_SUCCESS == rc);
    wait_for_count(&reg_acks, 1);
    grace();
    report("host regevents: atomic host completion acks exactly once",
           1 == reg_acks && 1 == host_calls && PMIX_SUCCESS == reg_ack_status);
    if (1 <= reg_acks && PMIX_SUCCESS == reg_ack_status) {
        PMIx_Deregister_event_handler(reg_ack_ref, NULL, NULL);
    }

    /* host defers and then invokes the provided callback */
    host_calls = 0;
    reg_acks = 0;
    reg_ack_status = PMIX_ERROR;
    pmix_host_server.register_events = stub_regevs_async;
    code = PMIX_EVENT_NODE_OFFLINE;
    rc = PMIx_Register_event_handler(&code, 1, NULL, 0, count_hdlr,
                                     regev_cbfunc, NULL);
    report("host regevents: deferred registration accepted",
           PMIX_SUCCESS == rc);
    wait_for_count(&reg_acks, 1);
    grace();
    report("host regevents: deferred host completion acks exactly once",
           1 == reg_acks && 1 == host_calls && PMIX_SUCCESS == reg_ack_status);
    if (1 <= reg_acks && PMIX_SUCCESS == reg_ack_status) {
        PMIx_Deregister_event_handler(reg_ack_ref, NULL, NULL);
    }

    pmix_host_server.register_events = NULL;
}

/* ------------------------------------------------------------------ */
/* Enviro event activation/deactivation handshake with the host        */
/* ------------------------------------------------------------------ */

#define EVUT_MAX_HSCODES 8

static volatile int hs_regs = 0;
static volatile int hs_deregs = 0;
static size_t hs_last_ncodes = 0;
static pmix_status_t hs_last_codes[EVUT_MAX_HSCODES];

static void hs_record(pmix_status_t codes[], size_t ncodes)
{
    size_t n;

    hs_last_ncodes = ncodes;
    for (n = 0; n < ncodes && n < EVUT_MAX_HSCODES; n++) {
        hs_last_codes[n] = codes[n];
    }
}

static pmix_status_t hs_regevs(pmix_status_t codes[], size_t ncodes,
                               const pmix_info_t info[], size_t ninfo,
                               pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo, cbfunc, cbdata);
    ++hs_regs;
    hs_record(codes, ncodes);
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_status_t hs_deregevs(pmix_status_t codes[], size_t ncodes,
                                 pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(cbfunc, cbdata);
    ++hs_deregs;
    hs_record(codes, ncodes);
    return PMIX_OPERATION_SUCCEEDED;
}

/* Drive the server-side handlers for a client's REGEVENTS_CMD /
 * DEREGEVENTS_CMD on the progress thread, using this process's own peer
 * to stand in for a local client. Those handlers touch
 * pmix_server_globals directly, so they must not be called from here. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_status_t *codes;
    size_t ncodes;
    pmix_status_t status;
} evut_clreq_t;

static void do_client_reg(int sd, short args, void *cbdata)
{
    evut_clreq_t *r = (evut_clreq_t *) cbdata;
    pmix_buffer_t buf;
    size_t ninfo = 0;
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->ncodes, 1, PMIX_SIZE);
    /* zero codes is a default-handler registration - the server unpacks
     * the code array only when the count is non-zero, so do not pack one */
    if (PMIX_SUCCESS == rc && 0 < r->ncodes) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, r->codes, r->ncodes, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        rc = pmix_server_register_events(pmix_globals.mypeer, &buf, NULL, NULL);
    }
    PMIX_DESTRUCT(&buf);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void do_client_dereg(int sd, short args, void *cbdata)
{
    evut_clreq_t *r = (evut_clreq_t *) cbdata;
    pmix_buffer_t buf;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    for (n = 0; n < r->ncodes && PMIX_SUCCESS == rc; n++) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->codes[n], 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        pmix_server_deregister_events(pmix_globals.mypeer, &buf);
    }
    PMIX_DESTRUCT(&buf);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t client_evreq(pmix_status_t *codes, size_t ncodes, bool dereg)
{
    evut_clreq_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.codes = codes;
    req.ncodes = ncodes;
    if (dereg) {
        PMIX_THREADSHIFT(&req, do_client_dereg);
    } else {
        PMIX_THREADSHIFT(&req, do_client_reg);
    }
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

/* Count how many peers are recorded against the server's entry for a
 * code, and say whether the entry exists at all. */
static size_t code_reg_peers(pmix_status_t code, bool *exists)
{
    pmix_regevents_info_t *reginfo;
    pmix_peer_events_info_t *pr;
    size_t n = 0;

    *exists = false;
    PMIX_LIST_FOREACH (reginfo, &pmix_server_globals.events, pmix_regevents_info_t) {
        if (code != reginfo->code) {
            continue;
        }
        *exists = true;
        PMIX_LIST_FOREACH (pr, &reginfo->peers, pmix_peer_events_info_t) {
            ++n;
        }
        break;
    }
    return n;
}

/* A client registering a DEFAULT handler - no codes at all - has to be
 * recorded in the server's dispatch list, including when it is the first
 * such registration the server has seen.
 *
 * This is the case that was broken: the handler walked the list looking
 * for an existing PMIX_MAX_ERR_CONSTANT entry and, finding none, returned
 * PMIX_OPERATION_SUCCEEDED having stored nothing. The peer was told its
 * registration succeeded and then received no default-routed event ever
 * again, which is precisely the fate of the first client or tool to
 * attach to a server - it necessarily finds the list empty.
 *
 * Run this before anything else registers, so the entry really is absent
 * to begin with. */
static void test_default_registration(void)
{
    pmix_status_t wildcard = PMIX_MAX_ERR_CONSTANT;
    size_t before, after;
    bool existed = false, exists = false;
    pmix_status_t rc;

    fprintf(stdout, "default-handler registration:\n");

    before = code_reg_peers(PMIX_MAX_ERR_CONSTANT, &existed);
    report("no default entry exists yet", !existed && 0 == before);

    rc = client_evreq(NULL, 0, false);
    report("registering with no codes succeeds",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);

    after = code_reg_peers(PMIX_MAX_ERR_CONSTANT, &exists);
    report("the default entry was created", exists);
    report("the registrant is on it", 1 == after);

    /* a second default registration joins the same entry rather than
     * making another one */
    rc = client_evreq(NULL, 0, false);
    after = code_reg_peers(PMIX_MAX_ERR_CONSTANT, &exists);
    report("a second default registration joins the same entry",
           exists && 2 == after);

    /* And deregistration finds what registration created - all of it. A
     * client drops a default handler by naming PMIX_MAX_ERR_CONSTANT
     * explicitly, not by sending an empty code list (see
     * pmix_deregister_event_hdlr), and it sends that deregistration only
     * once its _last_ handler for the code is gone. So every entry this
     * peer holds for the code is stale by then. Removing just the first
     * left one behind for the life of the connection: the server kept
     * forwarding the code to a peer with no handler for it, and the
     * entry could never be pruned, so the host was never told to stop
     * either. */
    rc = client_evreq(&wildcard, 1, true);
    after = code_reg_peers(PMIX_MAX_ERR_CONSTANT, &exists);
    report("deregistering clears every registration this peer holds",
           !exists && 0 == after);

    /* and a deregistration with nothing left to find is harmless */
    rc = client_evreq(&wildcard, 1, true);
    after = code_reg_peers(PMIX_MAX_ERR_CONSTANT, &exists);
    report("a repeated deregistration is harmless", !exists && 0 == after);
}

/* The duplicate entries above are not an artifact of the default-handler
 * case: they are how an ordinary coded registration behaves too, because
 * the client library packs a handler's whole code list whenever any code
 * in that list is new to the server. So a client that registers one
 * handler for {A} and a second for {A, B} sends both lists, and the
 * server records two registrations for A - deliberately, since each
 * carries its own PMIX_EVENT_AFFECTED_PROC filter. It then sends exactly
 * one deregistration for A, when its last handler for A goes away. */
static void test_duplicate_code_registrations(void)
{
    pmix_status_t one[1] = {EVUT_CODE_ORDER};
    pmix_status_t two[2] = {EVUT_CODE_ORDER, EVUT_CODE_ORDER2};
    bool exists = false;
    size_t n;

    fprintf(stdout, "duplicate code registrations:\n");

    client_evreq(one, 1, false);
    client_evreq(two, 2, false);
    n = code_reg_peers(EVUT_CODE_ORDER, &exists);
    report("a code named by two handlers is recorded twice",
           exists && 2 == n);
    n = code_reg_peers(EVUT_CODE_ORDER2, &exists);
    report("the code named by only one is recorded once", exists && 1 == n);

    /* the single deregistration the client sends has to clear both */
    client_evreq(one, 1, true);
    n = code_reg_peers(EVUT_CODE_ORDER, &exists);
    report("one deregistration clears both entries", !exists && 0 == n);

    client_evreq(&two[1], 1, true);
    n = code_reg_peers(EVUT_CODE_ORDER2, &exists);
    report("the untouched code deregisters normally", !exists && 0 == n);
}

static void test_enviro_handshake(void)
{
    pmix_status_t s1 = PMIX_EVENT_SYS_BASE;
    pmix_status_t s2 = PMIX_EVENT_SYS_OTHER;
    pmix_status_t mixed[2] = {EVUT_CODE_ORDER, PMIX_EVENT_SYS_OTHER};
    pmix_data_range_t local = PMIX_RANGE_PROC_LOCAL;
    pmix_info_t info;
    size_t a, b, c;
    pmix_status_t rc;

    hs_regs = 0;
    hs_deregs = 0;
    pmix_host_server.register_events = hs_regevs;
    pmix_host_server.deregister_events = hs_deregevs;

    /* the first registration for a system code activates it */
    a = reghdlr(&s1, 1, NULL, 0, count_hdlr);
    report("enviro: first registration accepted", SIZE_MAX != a);
    report("enviro: first registration activates the code",
           1 == hs_regs && 1 == hs_last_ncodes && s1 == hs_last_codes[0]);

    /* a second registration for the same code must not repeat it */
    b = reghdlr(&s1, 1, NULL, 0, count_hdlr);
    report("enviro: second registration accepted", SIZE_MAX != b);
    report("enviro: second registration does not repeat the host call",
           1 == hs_regs);

    /* a code the host is not yet forwarding is activated even when it
     * arrives alongside one that it already is - and the non-system
     * code it is bundled with is never handed to the host */
    c = reghdlr(mixed, 2, NULL, 0, count_hdlr);
    report("enviro: mixed registration accepted", SIZE_MAX != c);
    report("enviro: only the unactivated system code is sent to the host",
           2 == hs_regs && 1 == hs_last_ncodes && s2 == hs_last_codes[0]);

    /* dropping one of two registrants leaves the code active */
    if (SIZE_MAX != a) {
        PMIx_Deregister_event_handler(a, NULL, NULL);
    }
    report("enviro: code stays active while a registrant remains",
           0 == hs_deregs);

    /* dropping the last registrant for a code deactivates just it */
    if (SIZE_MAX != b) {
        PMIx_Deregister_event_handler(b, NULL, NULL);
    }
    report("enviro: last registrant deactivates the code",
           1 == hs_deregs && 1 == hs_last_ncodes && s1 == hs_last_codes[0]);

    /* registering again after deactivation re-activates the code */
    a = reghdlr(&s1, 1, NULL, 0, count_hdlr);
    report("enviro: re-registration accepted", SIZE_MAX != a);
    report("enviro: re-registration re-activates the code",
           3 == hs_regs && 1 == hs_last_ncodes && s1 == hs_last_codes[0]);

    /* a local client registering a code the server itself already holds
     * must not repeat the host call, and must not release the code when
     * it goes away while the server is still registered */
    rc = client_evreq(&s1, 1, false);
    report("enviro: client registration accepted",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    report("enviro: client does not repeat the host call for a held code",
           3 == hs_regs);
    rc = client_evreq(&s1, 1, true);
    report("enviro: client deregistration processed", PMIX_SUCCESS == rc);
    report("enviro: client departure leaves the server's code active",
           1 == hs_deregs);

    /* conversely, the server dropping its own registration must not
     * release a code a local client still wants */
    rc = client_evreq(&s1, 1, false);
    report("enviro: second client registration accepted",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    if (SIZE_MAX != a) {
        PMIx_Deregister_event_handler(a, NULL, NULL);
    }
    report("enviro: code stays active while a client wants it",
           1 == hs_deregs);
    rc = client_evreq(&s1, 1, true);
    report("enviro: last client departure deactivates the code",
           2 == hs_deregs && 1 == hs_last_ncodes && s1 == hs_last_codes[0]);

    /* a PMIX_RANGE_PROC_LOCAL registration never leaves the process, so
     * it neither activates a code nor releases anyone else's interest
     * in one when it goes away */
    PMIX_INFO_LOAD(&info, PMIX_RANGE, &local, PMIX_DATA_RANGE);
    a = reghdlr(&s1, 1, &info, 1, count_hdlr);
    PMIX_INFO_DESTRUCT(&info);
    report("enviro: proc-local registration accepted", SIZE_MAX != a);
    report("enviro: proc-local registration does not reach the host",
           3 == hs_regs);
    b = reghdlr(&s1, 1, NULL, 0, count_hdlr);
    report("enviro: registration alongside proc-local accepted", SIZE_MAX != b);
    report("enviro: registration alongside proc-local activates the code",
           4 == hs_regs && 1 == hs_last_ncodes && s1 == hs_last_codes[0]);
    if (SIZE_MAX != a) {
        PMIx_Deregister_event_handler(a, NULL, NULL);
    }
    report("enviro: proc-local departure does not release the code",
           2 == hs_deregs);
    if (SIZE_MAX != b) {
        PMIx_Deregister_event_handler(b, NULL, NULL);
    }
    report("enviro: code released once the real registrant departs",
           3 == hs_deregs && 1 == hs_last_ncodes && s1 == hs_last_codes[0]);

    /* and the mixed registration still holds the remaining code */
    if (SIZE_MAX != c) {
        PMIx_Deregister_event_handler(c, NULL, NULL);
    }
    report("enviro: final deregistration releases the remaining code",
           4 == hs_deregs && 1 == hs_last_ncodes && s2 == hs_last_codes[0]);

    pmix_host_server.register_events = NULL;
    pmix_host_server.deregister_events = NULL;
}

/* ------------------------------------------------------------------ */
/* First-overall handler honors its affected-proc interests            */
/* ------------------------------------------------------------------ */

static void test_first_affected(void)
{
    pmix_status_t codes[2] = {EVUT_CODE_FIRSTAFF, EVUT_CODE_FIRSTAFF2};
    pmix_info_t info[2];
    pmix_proc_t interest, affected;
    size_t idx;

    counted = 0;

    /* a multi-code first-overall handler interested only in events
     * affecting a specific proc */
    PMIX_LOAD_PROCID(&interest, "first-aff", 1);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_FIRST, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_AFFECTED_PROC, &interest, PMIX_PROC);
    idx = reghdlr(codes, 2, info, 2, count_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    report("first affected: registration succeeded", SIZE_MAX != idx);

    /* an event affecting some other proc must not reach the handler */
    PMIX_LOAD_PROCID(&affected, "other-proc", 2);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, &affected, PMIX_PROC);
    notify_nocache(codes[0], info, 1);
    PMIX_INFO_DESTRUCT(&info[0]);
    grace();
    report("first affected: filtered event not delivered", 0 == counted);

    /* an event affecting the proc of interest must reach it */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, &interest, PMIX_PROC);
    notify_nocache(codes[0], info, 1);
    PMIX_INFO_DESTRUCT(&info[0]);
    wait_for_count(&counted, 1);
    report("first affected: matching event delivered", 1 == counted);

    if (SIZE_MAX != idx) {
        PMIx_Deregister_event_handler(idx, NULL, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Library-internal observers (openpmix#4059)                          */
/* ------------------------------------------------------------------ */

static volatile int observed = 0;
static volatile int obs_order = -1;
static volatile int obs_released = 0;
static size_t obs_selfid = SIZE_MAX;
static volatile int obs_self_ran = 0;

/* record that we saw the event, and where in the sequence */
static void count_obs(pmix_status_t status, const pmix_proc_t *source,
                      const pmix_info_t info[], size_t ninfo,
                      const pmix_proc_t *affected, size_t naffected,
                      void *cbobject)
{
    (void) status;
    (void) source;
    (void) info;
    (void) ninfo;
    (void) affected;
    (void) naffected;
    (void) cbobject;

    obs_order = norder;
    ++observed;
}

/* an observer that removes itself the first time it fires */
static void self_dereg_obs(pmix_status_t status, const pmix_proc_t *source,
                           const pmix_info_t info[], size_t ninfo,
                           const pmix_proc_t *affected, size_t naffected,
                           void *cbobject)
{
    (void) status;
    (void) source;
    (void) info;
    (void) ninfo;
    (void) affected;
    (void) naffected;
    (void) cbobject;

    ++obs_self_ran;
    if (SIZE_MAX != obs_selfid) {
        pmix_event_deregister_observer(obs_selfid, NULL, NULL);
        obs_selfid = SIZE_MAX;
    }
}

/* release callback for an observer object owned by the registry */
static void obs_relfn(void *cbdata)
{
    free(cbdata);
    ++obs_released;
}

static void obsregcb(pmix_status_t status, size_t refid, void *cbdata)
{
    size_t *idp = (size_t *) cbdata;

    *idp = (PMIX_SUCCESS == status) ? refid : SIZE_MAX;
}

/* register an observer and wait for the registration to land - the
 * entry point is non-blocking by design */
static size_t regobs(const char *name, pmix_status_t *codes, size_t ncodes,
                     pmix_event_observer_fn_t fn, void *cbobject,
                     pmix_release_cbfunc_t relfn)
{
    volatile size_t id = SIZE_MAX - 1;
    pmix_status_t rc;
    int i;

    rc = pmix_event_register_observer(name, codes, ncodes, fn, cbobject, relfn,
                                      obsregcb, (void *) &id);
    if (PMIX_SUCCESS != rc) {
        return SIZE_MAX;
    }
    for (i = 0; i < 500 && (SIZE_MAX - 1) == id; i++) {
        usleep(10000);
    }
    return id;
}

/* count the entries in the actives list for a given code */
static size_t actives_for(pmix_status_t code)
{
    pmix_active_code_t *active;
    size_t n = 0;

    PMIX_LIST_FOREACH (active, &pmix_globals.events.actives, pmix_active_code_t) {
        if (active->code == code) {
            n += active->nregs;
        }
    }
    return n;
}

static void test_observer(void)
{
    pmix_status_t code = EVUT_CODE_OBSERVER;
    pmix_status_t code2 = EVUT_CODE_OBSERVER2;
    size_t obsid, hdlrid, hdlrid2;
    size_t nactive;
    char *owned;
    pmix_status_t rc;

    fprintf(stdout, "internal observers:\n");

    /* an observer must name at least one code, and must have a function */
    rc = pmix_event_register_observer("bad", NULL, 0, count_obs, NULL, NULL, NULL, NULL);
    report("observer: registration with no codes rejected", PMIX_ERR_BAD_PARAM == rc);
    rc = pmix_event_register_observer("bad", &code, 1, NULL, NULL, NULL, NULL, NULL);
    report("observer: registration with no callback rejected", PMIX_ERR_BAD_PARAM == rc);

    /* an observer records the same per-code interest a handler does -
     * without it, the server would never forward the code at all */
    nactive = actives_for(code);
    obsid = regobs("evut-observer", &code, 1, count_obs, NULL, NULL);
    report("observer: registration succeeded", SIZE_MAX != obsid);
    report("observer: registration recorded an active code",
           nactive + 1 == actives_for(code));

    /* THE regression: an application handler that ends the chain the
     * normal way must not be able to suppress the library's observer.
     *
     * Two application handlers, so the ordering assertion below has
     * something to measure: the terminating one is registered first and
     * so ends up behind the counting one (registration prepends), which
     * means the chain really does advance norder before it stops. */
    observed = 0;
    completed = 0;
    norder = 0;
    obs_order = -1;
    hdlrid = reghdlr(&code, 1, NULL, 0, complete_hdlr);
    hdlrid2 = reghdlr(&code, 1, NULL, 0, chain_hdlr);
    report("observer: application handlers registered",
           SIZE_MAX != hdlrid && SIZE_MAX != hdlrid2);

    notify_nocache(code, NULL, 0);
    wait_for_count(&observed, 1);
    wait_for_count(&completed, 1);
    grace();

    report("observer: application handler ran and ended the chain",
           1 == completed && 1 == norder);
    report("observer: observer saw the event anyway", 1 == observed);

    /* and it saw it first - observers run ahead of the entire chain, so
     * no handler had advanced norder by the time the observer ran */
    report("observer: observer ran before the chain", 0 == obs_order);

    if (SIZE_MAX != hdlrid) {
        PMIx_Deregister_event_handler(hdlrid, NULL, NULL);
    }
    if (SIZE_MAX != hdlrid2) {
        PMIx_Deregister_event_handler(hdlrid2, NULL, NULL);
    }

    /* deregistration removes it, and gives back the code interest */
    observed = 0;
    rc = pmix_event_deregister_observer(obsid, NULL, NULL);
    report("observer: deregistration accepted", PMIX_SUCCESS == rc);
    grace();
    report("observer: deregistration released the active code",
           nactive == actives_for(code));

    notify_nocache(code, NULL, 0);
    grace();
    report("observer: not invoked after deregistration", 0 == observed);

    /* an observer may tear itself down from inside its own callback */
    obs_self_ran = 0;
    obs_selfid = regobs("evut-self", &code2, 1, self_dereg_obs, NULL, NULL);
    report("observer: self-dereg registration succeeded", SIZE_MAX != obs_selfid);

    notify_nocache(code2, NULL, 0);
    wait_for_count(&obs_self_ran, 1);
    grace();
    report("observer: self-deregistering observer ran once", 1 == obs_self_ran);

    notify_nocache(code2, NULL, 0);
    grace();
    report("observer: self-deregistered observer did not run again",
           1 == obs_self_ran);

    /* the registry owns the observer's object when given a release fn,
     * so a subsystem does not need its own survivor list for finalize */
    obs_released = 0;
    owned = strdup("owned-by-the-registry");
    obsid = regobs("evut-owned", &code, 1, count_obs, owned, obs_relfn);
    report("observer: registration with an owned object succeeded",
           SIZE_MAX != obsid);
    pmix_event_deregister_observer(obsid, NULL, NULL);
    grace();
    report("observer: the registry released the observer's object",
           1 == obs_released);
}

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* A blocking API called from the progress thread                      */
/* ------------------------------------------------------------------ */

/* Event handlers are dispatched from the progress thread, so a handler
 * is the natural place an application reaches a blocking PMIx API from
 * the one thread that cannot service it. PMIx_Get hands its work to
 * that thread and then PMIX_WAIT_THREADs for it, so from here the work
 * is queued behind the caller and the caller never returns.
 *
 * Both entry points are checked. PMIx_Get always blocks; PMIx_Get_nb
 * blocks only under PMIX_GET_REFRESH_CACHE, which round-trips to the
 * server and waits on this thread before the get is ever posted. */

static volatile int guard_fired = 0;
static volatile pmix_status_t guard_get_status = PMIX_SUCCESS;
static volatile pmix_status_t guard_refresh_status = PMIX_SUCCESS;

static void guard_valuecb(pmix_status_t status, pmix_value_t *kv, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, kv, cbdata);
}

static void blocking_get_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                              const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                              pmix_info_t *results, size_t nresults,
                              pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    pmix_value_t *val = NULL;
    pmix_info_t refresh;
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, info, ninfo,
                            results, nresults);

    guard_get_status = PMIx_Get(&pmix_globals.myid, PMIX_JOB_SIZE, NULL, 0, &val);
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }

    PMIX_INFO_LOAD(&refresh, PMIX_GET_REFRESH_CACHE, NULL, PMIX_BOOL);
    guard_refresh_status = PMIx_Get_nb(&pmix_globals.myid, PMIX_JOB_SIZE, &refresh, 1,
                                       guard_valuecb, NULL);
    PMIX_INFO_DESTRUCT(&refresh);

    guard_fired = 1;
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, cbdata);
    }
}

static void alarm_died(int sig)
{
    PMIX_HIDE_UNUSED_PARAMS(sig);
    /* Without the guard this is where we end up: the handler is parked
     * in PMIX_WAIT_THREAD on the progress thread, waiting for an event
     * that same thread has to run. Report it rather than hanging the
     * whole suite - write(2) because we are in a signal handler. */
    static const char msg[] = "  FAIL: blocking PMIx_Get from the progress thread hung\n";
    ssize_t ignored = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void) ignored;
    _exit(1);
}

static void test_blocking_from_progress_thread(void)
{
    pmix_status_t code = EVUT_CODE_BLOCKING;
    size_t ref;
    pmix_status_t rc;

    guard_fired = 0;
    guard_get_status = PMIX_SUCCESS;
    guard_refresh_status = PMIX_SUCCESS;

    ref = reghdlr(&code, 1, NULL, 0, blocking_get_hdlr);
    if (SIZE_MAX == ref) {
        report("progress-thread guard: handler registered", false);
        return;
    }

    /* a regression here is a permanent hang, not a wrong answer */
    signal(SIGALRM, alarm_died);
    alarm(30);

    rc = notify_nocache(code, NULL, 0);
    report("progress-thread guard: notification accepted", PMIX_SUCCESS == rc);
    wait_for_count(&guard_fired, 1);
    grace();

    alarm(0);
    signal(SIGALRM, SIG_DFL);

    report("progress-thread guard: handler ran", 1 == guard_fired);
    report("progress-thread guard: blocking PMIx_Get refuses rather than hangs",
           PMIX_ERR_WOULD_BLOCK == guard_get_status);
    report("progress-thread guard: PMIx_Get_nb refresh refuses rather than hangs",
           PMIX_ERR_WOULD_BLOCK == guard_refresh_status);

    PMIx_Deregister_event_handler(ref, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* proc-valued directives of an unexpected datatype are refused      */
/* ------------------------------------------------------------------ */

/* Proc-valued event directives must have the expected datatype:
 * PMIX_EVENT_AFFECTED_PROC a PMIX_PROC, PMIX_EVENT_AFFECTED_PROCS a data
 * array of PMIX_PROC, and PMIX_EVENT_CUSTOM_RANGE either. This process is
 * a server, so PMIx_Notify_event takes the same path as an event a client
 * sends. */
static void notify_bad(const char *label, pmix_info_t *info)
{
    pmix_status_t code = EVUT_CODE_MALFORMED;
    pmix_proc_t src;
    pmix_status_t rc;
    char msg[256];

    PMIX_LOAD_PROCID(&src, "malformed-src", 0);
    rc = PMIx_Notify_event(code, &src, PMIX_RANGE_LOCAL, info, 1, NULL, NULL);
    snprintf(msg, sizeof(msg), "malformed event refused: %s", label);
    report(msg, PMIX_ERR_BAD_PARAM == rc);
}

static void test_malformed_procs(void)
{
    pmix_status_t code = EVUT_CODE_MALFORMED;
    pmix_info_t info;
    pmix_data_array_t darray;
    pmix_proc_t src, procs[2];
    pmix_event_chain_t *chain;
    uint64_t u64 = 0x4141414141414141ULL;
    uint8_t bytes[64];
    pmix_status_t rc;

    memset(bytes, 0x41, sizeof(bytes));

    /* an integer where a data array of procs is expected */
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROCS, &u64, PMIX_UINT64);
    notify_bad("AFFECTED_PROCS as an integer", &info);
    PMIX_INFO_DESTRUCT(&info);

    /* a data array whose elements are not procs */
    darray.type = PMIX_UINT8;
    darray.size = sizeof(bytes);
    darray.array = bytes;
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROCS, &darray, PMIX_DATA_ARRAY);
    notify_bad("AFFECTED_PROCS as an array of bytes", &info);
    PMIX_INFO_DESTRUCT(&info);
    PMIX_INFO_LOAD(&info, PMIX_EVENT_CUSTOM_RANGE, &darray, PMIX_DATA_ARRAY);
    notify_bad("CUSTOM_RANGE as an array of bytes", &info);
    PMIX_INFO_DESTRUCT(&info);

    /* an integer where a single proc belongs */
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROC, &u64, PMIX_UINT64);
    notify_bad("AFFECTED_PROC as an integer", &info);
    PMIX_INFO_DESTRUCT(&info);

    /* the well-formed shapes still go through */
    PMIX_LOAD_PROCID(&procs[0], "malformed-src", 1);
    PMIX_LOAD_PROCID(&procs[1], "malformed-src", 2);
    darray.type = PMIX_PROC;
    darray.size = 2;
    darray.array = procs;
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROCS, &darray, PMIX_DATA_ARRAY);
    PMIX_LOAD_PROCID(&src, "malformed-src", 0);
    rc = PMIx_Notify_event(code, &src, PMIX_RANGE_LOCAL, &info, 1, NULL, NULL);
    report("well-formed AFFECTED_PROCS is accepted", PMIX_SUCCESS == rc);
    PMIX_INFO_DESTRUCT(&info);

    /* pmix_prep_event_chain, which the client and tool receive paths
     * use, applies the same checks */
    chain = PMIX_NEW(pmix_event_chain_t);
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROCS, &darray, PMIX_DATA_ARRAY);
    rc = pmix_prep_event_chain(chain, &info, 1, false);
    report("prep reads a well-formed AFFECTED_PROCS",
           PMIX_SUCCESS == rc && 2 == chain->naffected
               && PMIX_CHECK_PROCID(&chain->affected[1], &procs[1]));
    PMIX_INFO_DESTRUCT(&info);
    PMIX_RELEASE(chain);

    darray.size = 0;
    darray.array = NULL;
    chain = PMIX_NEW(pmix_event_chain_t);
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROCS, &darray, PMIX_DATA_ARRAY);
    rc = pmix_prep_event_chain(chain, &info, 1, false);
    report("prep accepts an empty AFFECTED_PROCS as naming nobody",
           PMIX_SUCCESS == rc && 0 == chain->naffected);
    PMIX_INFO_DESTRUCT(&info);
    PMIX_RELEASE(chain);

    chain = PMIX_NEW(pmix_event_chain_t);
    PMIX_INFO_LOAD(&info, PMIX_EVENT_AFFECTED_PROCS, &u64, PMIX_UINT64);
    rc = pmix_prep_event_chain(chain, &info, 1, false);
    report("prep refuses AFFECTED_PROCS as an integer", PMIX_ERR_BAD_PARAM == rc);
    PMIX_INFO_DESTRUCT(&info);
    PMIX_RELEASE(chain);

    darray.type = PMIX_UINT8;
    darray.size = sizeof(bytes);
    darray.array = bytes;
    chain = PMIX_NEW(pmix_event_chain_t);
    PMIX_INFO_LOAD(&info, PMIX_EVENT_CUSTOM_RANGE, &darray, PMIX_DATA_ARRAY);
    rc = pmix_prep_event_chain(chain, &info, 1, false);
    report("prep refuses CUSTOM_RANGE as an array of bytes", PMIX_ERR_BAD_PARAM == rc);
    PMIX_INFO_DESTRUCT(&info);
    PMIX_RELEASE(chain);
}

/* ------------------------------------------------------------------ */
/* the handler's own name and return object                            */
/* ------------------------------------------------------------------ */

/* A handler finds its name and return object in the info it is given,
 * taking the first of each. They are added for it after the event's own
 * info - so an event that brings either key of its own must not have it
 * reach the handler, or it would be found first. */
static void *hi_seen_obj = NULL;
static char *hi_seen_name = NULL;
static volatile bool hi_fired = false;

static void hdlritems_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                           const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                           pmix_info_t *results, size_t nresults,
                           pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    size_t n;
    bool gotobj = false, gotname = false;
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, results, nresults);

    for (n = 0; n < ninfo; n++) {
        if (!gotobj && PMIX_CHECK_KEY(&info[n], PMIX_EVENT_RETURN_OBJECT)) {
            hi_seen_obj = info[n].value.data.ptr;
            gotobj = true;
        } else if (!gotname && PMIX_CHECK_KEY(&info[n], PMIX_EVENT_HDLR_NAME)) {
            free(hi_seen_name);
            hi_seen_name = strdup(info[n].value.data.string);
            gotname = true;
        }
    }
    hi_fired = true;
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

static void test_handler_items(void)
{
    pmix_status_t code = EVUT_CODE_HDLRITEMS;
    pmix_info_t reginfo[2], xtra[2], *arr;
    pmix_event_chain_t *chain;
    int mine = 1, bogus = 2;
    size_t id;
    int tries;

    PMIX_INFO_LOAD(&reginfo[0], PMIX_EVENT_RETURN_OBJECT, &mine, PMIX_POINTER);
    PMIX_INFO_LOAD(&reginfo[1], PMIX_EVENT_HDLR_NAME, "evut-own", PMIX_STRING);
    id = reghdlr(&code, 1, reginfo, 2, hdlritems_hdlr);
    PMIX_INFO_DESTRUCT(&reginfo[1]);
    if (SIZE_MAX == id) {
        report("handler items: registration", 0);
        return;
    }
    PMIX_INFO_LOAD(&xtra[0], PMIX_EVENT_RETURN_OBJECT, &bogus, PMIX_POINTER);
    PMIX_INFO_LOAD(&xtra[1], PMIX_EVENT_HDLR_NAME, "evut-impostor", PMIX_STRING);
    hi_fired = false;
    (void) notify_nocache(code, xtra, 2);
    PMIX_INFO_DESTRUCT(&xtra[1]);
    for (tries = 0; !hi_fired && tries < 500; tries++) {
        usleep(10000);
    }
    report("an event's own return object does not reach the handler",
           hi_fired && &mine == hi_seen_obj);
    report("an event's own handler name does not reach the handler",
           hi_fired && NULL != hi_seen_name && 0 == strcmp(hi_seen_name, "evut-own"));
    PMIx_Deregister_event_handler(id, NULL, NULL);
    free(hi_seen_name);
    hi_seen_name = NULL;

    /* the receive paths prepare the chain in place: the entries close up
     * and the two slots for the handler's items stay at the end */
    chain = PMIX_NEW(pmix_event_chain_t);
    chain->nallocated = 6;
    PMIX_INFO_CREATE(chain->info, chain->nallocated);
    arr = chain->info;
    PMIX_INFO_LOAD(&arr[0], "evut.a", "a", PMIX_STRING);
    PMIX_INFO_LOAD(&arr[1], PMIX_EVENT_RETURN_OBJECT, &bogus, PMIX_POINTER);
    PMIX_INFO_LOAD(&arr[2], PMIX_EVENT_HDLR_NAME, "evut-impostor", PMIX_STRING);
    PMIX_INFO_LOAD(&arr[3], "evut.b", "b", PMIX_STRING);
    report("prep drops received handler items in place",
           PMIX_SUCCESS == pmix_prep_event_chain(chain, chain->info, 4, false) &&
               2 == chain->ninfo && 4 == chain->nallocated &&
               PMIX_CHECK_KEY(&chain->info[0], "evut.a") &&
               PMIX_CHECK_KEY(&chain->info[1], "evut.b"));
    PMIX_RELEASE(chain);
}

/* ------------------------------------------------------------------ */
/* A handler deregistered while the chain is in it                     */
/* ------------------------------------------------------------------ */

/* The handler under test is registered with this as its return object.
 * Its callback points the handler object's release function at it, so the
 * test can see exactly when the handler object is freed. */
typedef struct {
    volatile int freed;
} evut_tracker_t;

static void evut_track_release(void *obj)
{
    ((evut_tracker_t *) obj)->freed++;
}

#define EVUT_HELD_SELF  0 // the handler deregisters itself
#define EVUT_HELD_PAIR  1 // ... and the handler after it
#define EVUT_HELD_ASYNC 2 // the main thread deregisters it before it completes

static int held_mode = EVUT_HELD_SELF;
static size_t held_self = SIZE_MAX;
static size_t held_other = SIZE_MAX;
static evut_tracker_t held_tracker;
static volatile int held_ran = 0;
static volatile int held_freed_at_resume = -1;
static pmix_event_notification_cbfunc_fn_t held_cbfunc = NULL;
static void *held_cbdata = NULL;

/* runs on the progress thread once the deregistration has been
 * processed - let the chain go on from here */
static void held_continue(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
    held_freed_at_resume = held_tracker.freed;
    held_cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, held_cbdata);
}

static void held_other_done(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
    PMIx_Deregister_event_handler(held_self, held_continue, NULL);
}

static void held_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                      const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                      pmix_info_t *results, size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    pmix_event_chain_t *chain = (pmix_event_chain_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(status, source, info, ninfo, results, nresults);

    if (norder < EVUT_MAX_ORDER) {
        order[norder] = evhdlr_registration_id;
    }
    ++norder;
    /* the chain is the notification cbdata - have the handler object it
     * is invoking report when it is freed */
    chain->evhdlr->relfn = evut_track_release;
    held_cbfunc = cbfunc;
    held_cbdata = cbdata;
    ++held_ran;
    if (EVUT_HELD_ASYNC == held_mode) {
        /* the main thread deregisters us and then completes us */
        return;
    }
    if (EVUT_HELD_PAIR == held_mode) {
        PMIx_Deregister_event_handler(held_other, held_other_done, NULL);
    } else {
        PMIx_Deregister_event_handler(held_self, held_continue, NULL);
    }
}

static void run_held(const char *label, int mode)
{
    pmix_status_t code = EVUT_CODE_HELD;
    pmix_info_t info[2];
    size_t idx_a, idx_b, idx_c;
    size_t expect[3];
    int nexpect, n, ok;
    char msg[256];

    norder = 0;
    held_mode = mode;
    held_ran = 0;
    held_freed_at_resume = -1;
    held_tracker.freed = 0;
    held_cbfunc = NULL;
    held_cbdata = NULL;

    /* registration prepends, so the chain runs A, B, C */
    idx_c = reghdlr(&code, 1, NULL, 0, chain_hdlr);
    idx_b = reghdlr(&code, 1, NULL, 0, chain_hdlr);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_NAME, "evut-held", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_RETURN_OBJECT, &held_tracker, PMIX_POINTER);
    idx_a = reghdlr(&code, 1, info, 2, held_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    snprintf(msg, sizeof(msg), "%s: registrations succeeded", label);
    report(msg, SIZE_MAX != idx_a && SIZE_MAX != idx_b && SIZE_MAX != idx_c);
    if (SIZE_MAX == idx_a || SIZE_MAX == idx_b || SIZE_MAX == idx_c) {
        return;
    }
    held_self = idx_a;
    held_other = idx_b;

    notify_nocache(code, NULL, 0);
    if (EVUT_HELD_ASYNC == mode) {
        wait_for_count(&held_ran, 1);
        /* deregister it from here while the chain is still in it */
        PMIx_Deregister_event_handler(idx_a, NULL, NULL);
        held_freed_at_resume = held_tracker.freed;
        if (NULL != held_cbfunc) {
            held_cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, held_cbdata);
        }
    }

    expect[0] = idx_a;
    if (EVUT_HELD_PAIR == mode) {
        expect[1] = idx_c;
        nexpect = 2;
    } else {
        expect[1] = idx_b;
        expect[2] = idx_c;
        nexpect = 3;
    }
    wait_for_count(&norder, nexpect);
    grace();

    snprintf(msg, sizeof(msg), "%s: handler still valid when the chain resumes", label);
    report(msg, 0 == held_freed_at_resume);
    ok = (nexpect == norder);
    for (n = 0; ok && n < nexpect; n++) {
        ok = (order[n] == expect[n]);
    }
    snprintf(msg, sizeof(msg), "%s: chain went on to the next registered handler", label);
    report(msg, ok);
    if (!ok) {
        fprintf(stdout, "    expected %d entries got %d [", nexpect, norder);
        for (n = 0; n < norder && n < EVUT_MAX_ORDER; n++) {
            fprintf(stdout, " %zu", order[n]);
        }
        fprintf(stdout, " ]\n");
    }
    snprintf(msg, sizeof(msg), "%s: handler freed once the chain was done with it", label);
    report(msg, 1 == held_tracker.freed);

    /* a second event reaches only what is still registered */
    norder = 0;
    notify_nocache(code, NULL, 0);
    wait_for_count(&norder, nexpect - 1);
    grace();
    ok = (nexpect - 1 == norder);
    for (n = 1; ok && n < nexpect; n++) {
        ok = (order[n - 1] == expect[n]);
    }
    snprintf(msg, sizeof(msg), "%s: next event reaches only the handlers still registered",
             label);
    report(msg, ok && 1 == held_ran);

    if (EVUT_HELD_PAIR != mode) {
        PMIx_Deregister_event_handler(idx_b, NULL, NULL);
    }
    PMIx_Deregister_event_handler(idx_c, NULL, NULL);
}

static void test_dereg_while_held(void)
{
    run_held("deregistered in its own callback", EVUT_HELD_SELF);
    run_held("deregistered with its successor", EVUT_HELD_PAIR);
    run_held("deregistered from another thread", EVUT_HELD_ASYNC);
}

/* ------------------------------------------------------------------ */
/* A oneshot handler that lets the chain continue                      */
/* ------------------------------------------------------------------ */

static bool registered(size_t idx)
{
    pmix_event_hdlr_t *hdlr;

    PMIX_LIST_FOREACH (hdlr, &pmix_globals.events.single_events, pmix_event_hdlr_t) {
        if (hdlr->index == idx) {
            return true;
        }
    }
    return false;
}

/* records itself like chain_hdlr, but completes only when told to */
static volatile int hold_ran = 0;
static pmix_event_notification_cbfunc_fn_t hold_cbfunc[2] = {NULL, NULL};
static void *hold_cbdata[2] = {NULL, NULL};

static void hold_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                      const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                      pmix_info_t *results, size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, info, ninfo,
                            results, nresults);
    if (hold_ran < 2) {
        hold_cbfunc[hold_ran] = cbfunc;
        hold_cbdata[hold_ran] = cbdata;
    } else if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, cbdata);
    }
    ++hold_ran;
}

static void test_oneshot_continues(void)
{
    pmix_status_t code = EVUT_CODE_ONESHOT2;
    pmix_status_t code3 = EVUT_CODE_ONESHOT3;
    pmix_info_t info[1];
    size_t idx_o, idx_n;
    int n;

    /* the oneshot is registered second, so it runs ahead of the other */
    norder = 0;
    idx_n = reghdlr(&code, 1, NULL, 0, chain_hdlr);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_ONESHOT, NULL, PMIX_BOOL);
    idx_o = reghdlr(&code, 1, info, 1, chain_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    report("oneshot ahead of another handler: registrations succeeded",
           SIZE_MAX != idx_o && SIZE_MAX != idx_n);

    notify_nocache(code, NULL, 0);
    wait_for_count(&norder, 2);
    grace();
    report("oneshot ahead of another handler: both fire on the first event",
           2 == norder && idx_o == order[0] && idx_n == order[1]);
    report("oneshot ahead of another handler: oneshot deregistered after it ran",
           !registered(idx_o) && registered(idx_n));

    notify_nocache(code, NULL, 0);
    wait_for_count(&norder, 3);
    grace();
    report("oneshot ahead of another handler: only the other fires on the next event",
           3 == norder && idx_n == order[2]);
    if (registered(idx_o)) {
        PMIx_Deregister_event_handler(idx_o, NULL, NULL);
    }
    PMIx_Deregister_event_handler(idx_n, NULL, NULL);

    /* a second event arriving while the oneshot is still running */
    norder = 0;
    hold_ran = 0;
    idx_n = reghdlr(&code3, 1, NULL, 0, chain_hdlr);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_ONESHOT, NULL, PMIX_BOOL);
    idx_o = reghdlr(&code3, 1, info, 1, hold_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    notify_nocache(code3, NULL, 0);
    wait_for_count(&hold_ran, 1);
    notify_nocache(code3, NULL, 0);
    wait_for_count(&norder, 1);
    grace();
    report("oneshot still running: next event does not reach it",
           1 == hold_ran && 1 == norder && idx_n == order[0]);
    for (n = 0; n < 2; n++) {
        if (NULL != hold_cbfunc[n]) {
            hold_cbfunc[n](PMIX_SUCCESS, NULL, 0, NULL, NULL, hold_cbdata[n]);
            hold_cbfunc[n] = NULL;
        }
    }
    wait_for_count(&norder, 2);
    grace();
    report("oneshot still running: its own chain goes on to the next handler once it completes",
           2 == norder && idx_n == order[1]);
    if (registered(idx_o)) {
        PMIx_Deregister_event_handler(idx_o, NULL, NULL);
    }
    PMIx_Deregister_event_handler(idx_n, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* A replayed event carries the info live delivery gives               */
/* ------------------------------------------------------------------ */

#define EVUT_MAX_SEEN 16

typedef struct {
    volatile bool fired;
    size_t ninfo;
    pmix_info_t info[EVUT_MAX_SEEN];
} evut_seen_t;

static evut_seen_t seen_live, seen_replay;

/* keep a copy of the info the handler is given; its return object
 * says where */
static void seen_hdlr(size_t evhdlr_registration_id, pmix_status_t status,
                      const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                      pmix_info_t *results, size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    evut_seen_t *seen = NULL;
    size_t n;
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, source, results, nresults);

    /* the handler's own object is added as the last of the info, and that
     * is the one to go by here - whether any other copy of the key
     * reached the handler is what the test checks */
    if (0 < ninfo && PMIX_CHECK_KEY(&info[ninfo - 1], PMIX_EVENT_RETURN_OBJECT)) {
        seen = (evut_seen_t *) info[ninfo - 1].value.data.ptr;
    }
    if (NULL != seen && (&seen_live == seen || &seen_replay == seen) && !seen->fired) {
        for (n = 0; n < ninfo && n < EVUT_MAX_SEEN; n++) {
            PMIX_INFO_XFER(&seen->info[n], &info[n]);
        }
        seen->ninfo = ninfo;
        seen->fired = true;
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, NULL, 0, NULL, NULL, cbdata);
    }
}

/* how many entries carry the key, and the first of them */
static size_t seen_count(evut_seen_t *seen, const char *key, pmix_info_t **first)
{
    size_t n, cnt = 0;

    *first = NULL;
    for (n = 0; n < seen->ninfo && n < EVUT_MAX_SEEN; n++) {
        if (PMIX_CHECK_KEY(&seen->info[n], key)) {
            if (0 == cnt) {
                *first = &seen->info[n];
            }
            ++cnt;
        }
    }
    return cnt;
}

static bool seen_own_items(evut_seen_t *seen, const char *name)
{
    pmix_info_t *nm, *obj;

    return 1 == seen_count(seen, PMIX_EVENT_HDLR_NAME, &nm) &&
           1 == seen_count(seen, PMIX_EVENT_RETURN_OBJECT, &obj) &&
           PMIX_STRING == nm->value.type && 0 == strcmp(nm->value.data.string, name) &&
           PMIX_POINTER == obj->value.type && seen == obj->value.data.ptr;
}

/* the event's own entries, in order, with the handler's items left out */
static bool seen_same_event_info(evut_seen_t *a, evut_seen_t *b)
{
    size_t i = 0, j = 0;

    for (;;) {
        while (i < a->ninfo && (PMIX_CHECK_KEY(&a->info[i], PMIX_EVENT_HDLR_NAME) ||
                                PMIX_CHECK_KEY(&a->info[i], PMIX_EVENT_RETURN_OBJECT))) {
            ++i;
        }
        while (j < b->ninfo && (PMIX_CHECK_KEY(&b->info[j], PMIX_EVENT_HDLR_NAME) ||
                                PMIX_CHECK_KEY(&b->info[j], PMIX_EVENT_RETURN_OBJECT))) {
            ++j;
        }
        if (i == a->ninfo || j == b->ninfo) {
            return i == a->ninfo && j == b->ninfo;
        }
        if (!PMIX_CHECK_KEY(&a->info[i], b->info[j].key) ||
            PMIX_EQUAL != PMIx_Value_compare(&a->info[i].value, &b->info[j].value)) {
            return false;
        }
        ++i;
        ++j;
    }
}

static void seen_clear(evut_seen_t *seen)
{
    size_t n;

    for (n = 0; n < seen->ninfo && n < EVUT_MAX_SEEN; n++) {
        PMIX_INFO_DESTRUCT(&seen->info[n]);
    }
    seen->ninfo = 0;
    seen->fired = false;
}

static void test_cached_replay_info(void)
{
    pmix_status_t code = EVUT_CODE_REPLAYINFO;
    pmix_info_t reginfo[2], evinfo[3];
    int other = 3;
    size_t idx_live, idx_replay, n;
    int tries;
    pmix_status_t rc;

    memset(&seen_live, 0, sizeof(seen_live));
    memset(&seen_replay, 0, sizeof(seen_replay));

    PMIX_INFO_LOAD(&reginfo[0], PMIX_EVENT_HDLR_NAME, "evut-live", PMIX_STRING);
    PMIX_INFO_LOAD(&reginfo[1], PMIX_EVENT_RETURN_OBJECT, &seen_live, PMIX_POINTER);
    idx_live = reghdlr(&code, 1, reginfo, 2, seen_hdlr);
    PMIX_INFO_DESTRUCT(&reginfo[0]);
    report("cached replay info: live handler registered", SIZE_MAX != idx_live);

    /* the event brings a handler name and return object of its own; it
     * is left cacheable, so it is both delivered now and kept */
    PMIX_INFO_LOAD(&evinfo[0], "evut.replay.key", "evut-value", PMIX_STRING);
    PMIX_INFO_LOAD(&evinfo[1], PMIX_EVENT_HDLR_NAME, "evut-from-event", PMIX_STRING);
    PMIX_INFO_LOAD(&evinfo[2], PMIX_EVENT_RETURN_OBJECT, &other, PMIX_POINTER);
    rc = PMIx_Notify_event(code, &pmix_globals.myid, PMIX_RANGE_UNDEF, evinfo, 3, NULL, NULL);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&evinfo[n]);
    }
    report("cached replay info: notify succeeded", PMIX_SUCCESS == rc);
    for (tries = 0; !seen_live.fired && tries < 500; tries++) {
        usleep(10000);
    }
    report("cached replay info: live handler received the event", seen_live.fired);
    if (SIZE_MAX != idx_live) {
        PMIx_Deregister_event_handler(idx_live, NULL, NULL);
    }

    /* a handler registered now is replayed the cached event */
    PMIX_INFO_LOAD(&reginfo[0], PMIX_EVENT_HDLR_NAME, "evut-replay", PMIX_STRING);
    PMIX_INFO_LOAD(&reginfo[1], PMIX_EVENT_RETURN_OBJECT, &seen_replay, PMIX_POINTER);
    idx_replay = reghdlr(&code, 1, reginfo, 2, seen_hdlr);
    PMIX_INFO_DESTRUCT(&reginfo[0]);
    for (tries = 0; !seen_replay.fired && tries < 500; tries++) {
        usleep(10000);
    }
    report("cached replay info: late handler was replayed the event", seen_replay.fired);

    report("cached replay info: live handler found only its own name and object",
           seen_live.fired && seen_own_items(&seen_live, "evut-live"));
    report("cached replay info: replayed handler found only its own name and object",
           seen_replay.fired && seen_own_items(&seen_replay, "evut-replay"));
    report("cached replay info: replay carries the same number of entries as live delivery",
           seen_live.fired && seen_replay.fired && seen_live.ninfo == seen_replay.ninfo);
    report("cached replay info: replay carries the same event info as live delivery",
           seen_live.fired && seen_replay.fired && seen_same_event_info(&seen_live, &seen_replay));
    if (seen_live.ninfo != seen_replay.ninfo) {
        fprintf(stdout, "    live handler got %zu entries, replayed handler got %zu\n",
                seen_live.ninfo, seen_replay.ninfo);
    }

    if (SIZE_MAX != idx_replay) {
        PMIx_Deregister_event_handler(idx_replay, NULL, NULL);
    }
    seen_clear(&seen_live);
    seen_clear(&seen_replay);
}

/* ------------------------------------------------------------------ */
/* Deregistration whose server message cannot be packed                */
/* ------------------------------------------------------------------ */

/* pmix_deregister_event_hdlr packs into the caller's message the codes the
 * server should drop. Here the message is a buffer of the other
 * description type than the one this process packs with, so every pack
 * into it fails; the handler must still be removed in full. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    size_t ref;
    pmix_buffer_t *msg;
    evut_tracker_t *tracker;
    pmix_status_t status;
} evut_dereq_t;

static pmix_event_hdlr_t *find_hdlr(size_t idx)
{
    pmix_list_t *lists[3] = {&pmix_globals.events.single_events,
                             &pmix_globals.events.multi_events,
                             &pmix_globals.events.default_events};
    pmix_event_hdlr_t *hdlr;
    int n;

    for (n = 0; n < 3; n++) {
        PMIX_LIST_FOREACH (hdlr, lists[n], pmix_event_hdlr_t) {
            if (hdlr->index == idx) {
                return hdlr;
            }
        }
    }
    return NULL;
}

static void do_dereg_with_msg(int sd, short args, void *cbdata)
{
    evut_dereq_t *r = (evut_dereq_t *) cbdata;
    pmix_event_hdlr_t *hdlr;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    hdlr = find_hdlr(r->ref);
    if (NULL == hdlr) {
        r->status = PMIX_ERR_NOT_FOUND;
    } else {
        /* have the handler object report when it is freed */
        hdlr->relfn = evut_track_release;
        r->status = pmix_deregister_event_hdlr(r->ref, r->msg);
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void dereg_packfail(const char *label, pmix_status_t *codes, size_t ncodes)
{
    pmix_info_t info;
    evut_tracker_t tracker = {0};
    evut_dereq_t r;
    size_t idx, n;
    bool given_back;
    char msg[256];

    PMIX_INFO_LOAD(&info, PMIX_EVENT_RETURN_OBJECT, &tracker, PMIX_POINTER);
    idx = reghdlr(codes, ncodes, &info, 1, count_hdlr);
    snprintf(msg, sizeof(msg), "%s: registration succeeded", label);
    report(msg, SIZE_MAX != idx);
    if (SIZE_MAX == idx) {
        return;
    }

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.ref = idx;
    r.tracker = &tracker;
    r.msg = PMIX_NEW(pmix_buffer_t);
    if (PMIX_BFROP_BUFFER_FULLY_DESC == pmix_client_globals.myserver->nptr->compat.type) {
        r.msg->type = PMIX_BFROP_BUFFER_NON_DESC;
    } else {
        r.msg->type = PMIX_BFROP_BUFFER_FULLY_DESC;
    }
    PMIX_THREADSHIFT(&r, do_dereg_with_msg);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
    PMIX_RELEASE(r.msg);

    snprintf(msg, sizeof(msg), "%s: the pack failure is returned", label);
    report(msg, PMIX_SUCCESS != r.status && PMIX_ERR_NOT_FOUND != r.status);
    snprintf(msg, sizeof(msg), "%s: handler removed and freed", label);
    report(msg, NULL == find_hdlr(idx) && 1 == tracker.freed);
    given_back = true;
    for (n = 0; n < ncodes; n++) {
        if (0 != actives_for(codes[n])) {
            given_back = false;
        }
    }
    snprintf(msg, sizeof(msg), "%s: every code given back", label);
    report(msg, given_back);
}

static void test_dereg_packfail(void)
{
    pmix_status_t single = EVUT_CODE_PACKFAIL1;
    pmix_status_t multi[2] = {EVUT_CODE_PACKFAIL2, EVUT_CODE_PACKFAIL3};

    dereg_packfail("unpackable dereg, single-code handler", &single, 1);
    dereg_packfail("unpackable dereg, multi-code handler", multi, 2);
    dereg_packfail("unpackable dereg, default handler", NULL, 0);
}

/* ------------------------------------------------------------------ */
/* A refused registration leaves the cache alone                      */
/* ------------------------------------------------------------------ */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_status_t code;
    size_t n;
} evut_cachecount_t;

static void do_cache_count(int sd, short args, void *cbdata)
{
    evut_cachecount_t *r = (evut_cachecount_t *) cbdata;
    pmix_notify_caddy_t *ncd;
    int j;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    r->n = 0;
    for (j = 0; j < pmix_globals.max_events; j++) {
        pmix_hotel_knock(&pmix_globals.notifications, j, (void **) &ncd);
        if (NULL != ncd && r->code == ncd->status) {
            ++r->n;
        }
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

/* how many events with this code the notification cache holds - read
 * on the progress thread, which owns the cache */
static size_t cached_count(pmix_status_t code)
{
    evut_cachecount_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.code = code;
    PMIX_THREADSHIFT(&r, do_cache_count);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
    return r.n;
}

static void refused_reg(const char *label, pmix_status_t code, pmix_info_t *info)
{
    char msg[256];
    pmix_status_t rc;

    reg_acks = 0;
    reg_ack_status = PMIX_SUCCESS;
    reg_ack_ref = 0;
    rc = PMIx_Register_event_handler(&code, 1, info, 1, count_hdlr, regev_cbfunc, NULL);
    if (PMIX_SUCCESS == rc) {
        wait_for_count(&reg_acks, 1);
    }
    grace();
    snprintf(msg, sizeof(msg), "%s: refused with no handler reference", label);
    report(msg, PMIX_SUCCESS == rc && 1 == reg_acks && PMIX_SUCCESS != reg_ack_status &&
                SIZE_MAX == reg_ack_ref);
    snprintf(msg, sizeof(msg), "%s: no handler is given the cached event", label);
    report(msg, 1 == counted);
    snprintf(msg, sizeof(msg), "%s: the event stays cached", label);
    report(msg, 1 == cached_count(code));
}

static void test_refused_registration(void)
{
    pmix_status_t code = EVUT_CODE_REFUSED;
    pmix_status_t other = EVUT_CODE_REFUSED2;
    pmix_info_t info[1];
    pmix_proc_t src;
    size_t idx, firstidx;
    pmix_status_t rc;

    counted = 0;
    idx = reghdlr(&code, 1, NULL, 0, count_hdlr);
    report("refused registration: handler registered", SIZE_MAX != idx);
    PMIX_LOAD_PROCID(&src, "refused-src", 3);
    rc = PMIx_Notify_event(code, &src, PMIX_RANGE_UNDEF, NULL, 0, NULL, NULL);
    wait_for_count(&counted, 1);
    grace();
    report("refused registration: the event is delivered and cached",
           PMIX_SUCCESS == rc && 1 == counted && 1 == cached_count(code));

    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_BEFORE, "evut-no-such-handler", PMIX_STRING);
    refused_reg("refused registration, before a missing handler", code, info);
    PMIX_INFO_DESTRUCT(&info[0]);

    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, "evut-not-a-proc", PMIX_STRING);
    refused_reg("refused registration, affected proc of the wrong type", code, info);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* take the first-overall slot, for another code - if it is taken
     * already, that registration is refused and the slot is still taken */
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_FIRST, NULL, PMIX_BOOL);
    firstidx = reghdlr(&other, 1, info, 1, count_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_HDLR_FIRST, NULL, PMIX_BOOL);
    refused_reg("refused registration, first-overall slot taken", code, info);
    PMIX_INFO_DESTRUCT(&info[0]);

    if (SIZE_MAX != firstidx) {
        PMIx_Deregister_event_handler(firstidx, NULL, NULL);
    }
    if (SIZE_MAX != idx) {
        PMIx_Deregister_event_handler(idx, NULL, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* A server replays a cached event to the new registrant only         */
/* ------------------------------------------------------------------ */

static void test_replay_to_registrant(void)
{
    pmix_status_t code = EVUT_CODE_REPLAYONE;
    pmix_status_t codes[2] = {EVUT_CODE_REPLAYONE, EVUT_CODE_REPLAYONE2};
    pmix_data_range_t range = PMIX_RANGE_PROC_LOCAL;
    pmix_info_t info[1];
    pmix_proc_t src;
    size_t a, b, d, e, obs;
    pmix_status_t rc;

    norder = 0;
    counted = 0;
    observed = 0;
    memset(order, 0, sizeof(order));

    /* a single-code handler, which every later registration for the code
     * finds ahead of it in the walk, is given the event live */
    a = reghdlr(&code, 1, NULL, 0, chain_hdlr);
    PMIX_LOAD_PROCID(&src, "replay-src", 5);
    rc = PMIx_Notify_event(code, &src, PMIX_RANGE_UNDEF, NULL, 0, NULL, NULL);
    wait_for_count(&norder, 1);
    grace();
    report("replay to registrant: the event is delivered and cached",
           SIZE_MAX != a && PMIX_SUCCESS == rc && 1 == norder && a == order[0] &&
           1 == cached_count(code));

    /* a multi-code handler registers: it alone is given the event */
    b = reghdlr(codes, 2, NULL, 0, chain_hdlr);
    wait_for_count(&norder, 2);
    grace();
    report("replay to registrant: a new handler is given the cached event",
           SIZE_MAX != b && 2 <= norder && b == order[1]);
    report("replay to registrant: the handler ahead of it is not given it again",
           2 == norder);
    report("replay to registrant: the event stays cached", 1 == cached_count(code));

    /* an observer registers: it alone is given the event */
    obs = regobs("evut-replay-obs", &code, 1, count_obs, NULL, NULL);
    wait_for_count(&observed, 1);
    grace();
    report("replay to registrant: a new observer is given the cached event",
           SIZE_MAX != obs && 1 == observed);
    report("replay to registrant: no handler is given it again for an observer",
           2 == norder);
    report("replay to registrant: the event stays cached after an observer",
           1 == cached_count(code));

    /* a handler whose range does not admit the source is given nothing,
     * and nobody else is given it either */
    PMIX_INFO_LOAD(&info[0], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    d = reghdlr(&code, 1, info, 1, count_hdlr);
    PMIX_INFO_DESTRUCT(&info[0]);
    grace();
    report("replay to registrant: a handler outside the range is not given it",
           SIZE_MAX != d && 0 == counted && 2 == norder && 1 == observed);
    report("replay to registrant: the event stays cached after that",
           1 == cached_count(code));

    /* and a later registrant is still given it */
    e = reghdlr(&code, 1, NULL, 0, chain_hdlr);
    wait_for_count(&norder, 3);
    grace();
    report("replay to registrant: a later handler is given it too",
           SIZE_MAX != e && 3 == norder && e == order[2] && 0 == counted &&
           1 == observed);

    if (SIZE_MAX != obs) {
        pmix_event_deregister_observer(obs, NULL, NULL);
    }
    if (SIZE_MAX != e) {
        PMIx_Deregister_event_handler(e, NULL, NULL);
    }
    if (SIZE_MAX != d) {
        PMIx_Deregister_event_handler(d, NULL, NULL);
    }
    if (SIZE_MAX != b) {
        PMIx_Deregister_event_handler(b, NULL, NULL);
    }
    if (SIZE_MAX != a) {
        PMIx_Deregister_event_handler(a, NULL, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Each source namespace holds at most its share of the cache         */
/* ------------------------------------------------------------------ */

#define EVUT_SHARE_OWN  200

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_status_t rc;
    int share;
    int nloud;
    int quiet;
    int loud;
    int loud_oldest;
    int own;
} evut_share_t;

/* one event more in the cache. The rank of its source says which it is */
static pmix_status_t share_add(const char *nspace, pmix_rank_t which)
{
    pmix_notify_caddy_t *cd;
    pmix_status_t rc;

    cd = PMIX_NEW(pmix_notify_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->status = EVUT_CODE_SHARE;
    PMIX_LOAD_PROCID(&cd->source, nspace, which);
    cd->range = PMIX_RANGE_LOCAL;
    rc = pmix_notify_event_cache(cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    return rc;
}

static void do_share(int sd, short args, void *cbdata)
{
    evut_share_t *r = (evut_share_t *) cbdata;
    pmix_notify_caddy_t *ncd;
    int j, n;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    r->rc = PMIX_SUCCESS;
    r->share = pmix_globals.max_events / 4;
    /* enough to cycle the whole cache twice over */
    r->nloud = 2 * pmix_globals.max_events;
    r->loud_oldest = -1;

    /* one entry from a quiet source, older than everything after it */
    if (PMIX_SUCCESS != (r->rc = share_add("evut-quiet", 0))) {
        goto done;
    }
    /* a stream from one other source */
    for (n = 1; n <= r->nloud; n++) {
        if (PMIX_SUCCESS != (r->rc = share_add("evut-loud", n))) {
            goto done;
        }
    }
    /* entries sourced by this server */
    for (n = 1; n <= EVUT_SHARE_OWN; n++) {
        if (PMIX_SUCCESS != (r->rc = share_add(pmix_globals.myid.nspace, n))) {
            goto done;
        }
    }

    for (j = 0; j < pmix_globals.max_events; j++) {
        pmix_hotel_knock(&pmix_globals.notifications, j, (void **) &ncd);
        if (NULL == ncd || EVUT_CODE_SHARE != ncd->status) {
            continue;
        }
        if (0 == strcmp(ncd->source.nspace, "evut-quiet")) {
            ++r->quiet;
        } else if (0 == strcmp(ncd->source.nspace, "evut-loud")) {
            ++r->loud;
            n = (int) ncd->source.rank;
            if (0 > r->loud_oldest || n < r->loud_oldest) {
                r->loud_oldest = n;
            }
        } else {
            ++r->own;
        }
    }

done:
    /* take every entry this test made back out */
    for (j = 0; j < pmix_globals.max_events; j++) {
        pmix_hotel_knock(&pmix_globals.notifications, j, (void **) &ncd);
        if (NULL != ncd && EVUT_CODE_SHARE == ncd->status) {
            pmix_hotel_checkout_and_return_occupant(&pmix_globals.notifications, j,
                                                    (void **) &ncd);
            PMIX_RELEASE(ncd);
        }
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void test_source_share(void)
{
    evut_share_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    PMIX_THREADSHIFT(&r, do_share);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);

    report("source share: every entry is cached", PMIX_SUCCESS == r.rc);
    report("source share: one source holds no more than its share",
           r.share == r.loud);
    report("source share: it keeps its newest entries",
           r.nloud - r.share + 1 == r.loud_oldest);
    report("source share: another source's older entry stays cached", 1 == r.quiet);
    report("source share: entries this server sourced are not limited",
           EVUT_SHARE_OWN == r.own);
}

/* ------------------------------------------------------------------ */
/* The memory cached events hold is limited, and so is one user's part */
/* ------------------------------------------------------------------ */

#define EVUT_MB (1024 * 1024)

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    int bad;            // entries that were not cached and should have been
    int early;          // the first user's one entry, after the second's many
    int many;           // entries the second user is left with
    int many_oldest;
    pmix_status_t toobig;
    pmix_status_t toobig_values;
    int after_toobig;   // the second user's again
    int own;            // this server's, after more than the cache takes
    int own_oldest;
    int others;         // what is left of the users' then
} evut_bytes_t;

/* cache an event of this size, raised by this user in a job of its own */
static pmix_status_t bytes_add(const char *nspace, uint32_t uid, pmix_rank_t which, size_t size)
{
    pmix_notify_caddy_t *cd = PMIX_NEW(pmix_notify_caddy_t);
    pmix_byte_object_t bo;
    pmix_status_t rc;

    bo.bytes = (char *) calloc(1, size);
    bo.size = size;
    cd->status = EVUT_CODE_SHARE;
    PMIX_LOAD_PROCID(&cd->source, nspace, which);
    cd->range = PMIX_RANGE_LOCAL;
    PMIX_INFO_CREATE(cd->info, 2);
    cd->ninfo = 2;
    PMIX_INFO_LOAD(&cd->info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&cd->info[1], "evut.bytes", &bo, PMIX_BYTE_OBJECT);
    free(bo.bytes);
    rc = pmix_notify_event_cache(cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    return rc;
}

/* the same, but in a value inside an array of values */
static pmix_status_t values_add(const char *nspace, uint32_t uid, size_t size)
{
    pmix_notify_caddy_t *cd = PMIX_NEW(pmix_notify_caddy_t);
    pmix_data_array_t *da = PMIx_Data_array_create(1, PMIX_VALUE);
    pmix_value_t *val = (pmix_value_t *) da->array;
    pmix_status_t rc;

    val->type = PMIX_BYTE_OBJECT;
    val->data.bo.bytes = (char *) calloc(1, size);
    val->data.bo.size = size;
    cd->status = EVUT_CODE_SHARE;
    PMIX_LOAD_PROCID(&cd->source, nspace, 0);
    cd->range = PMIX_RANGE_LOCAL;
    PMIX_INFO_CREATE(cd->info, 2);
    cd->ninfo = 2;
    PMIX_INFO_LOAD(&cd->info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_LOAD_KEY(cd->info[1].key, "evut.values");
    cd->info[1].value.type = PMIX_DATA_ARRAY;
    cd->info[1].value.data.darray = da;
    rc = pmix_notify_event_cache(cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    return rc;
}

/* how many this source holds, and the oldest */
static int bytes_held(const char *prefix, int *oldest)
{
    pmix_notify_caddy_t *ncd;
    int j, count = 0;

    *oldest = INT_MAX;
    for (j = 0; j < pmix_globals.max_events; j++) {
        pmix_hotel_knock(&pmix_globals.notifications, j, (void **) &ncd);
        if (NULL != ncd && EVUT_CODE_SHARE == ncd->status &&
            0 == strncmp(ncd->source.nspace, prefix, strlen(prefix))) {
            ++count;
            if ((int) ncd->source.rank < *oldest) {
                *oldest = (int) ncd->source.rank;
            }
        }
    }
    return count;
}

static void do_bytes(int sd, short args, void *cbdata)
{
    evut_bytes_t *r = (evut_bytes_t *) cbdata;
    pmix_notify_caddy_t *ncd;
    char nspace[32];
    int n, x;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    r->bad += (PMIX_SUCCESS != bytes_add("evut-early", 70001, 0, EVUT_MB));
    /* one user, a different job each time */
    for (n = 0; n < 10; n++) {
        snprintf(nspace, sizeof(nspace), "evut-many-%d", n);
        r->bad += (PMIX_SUCCESS != bytes_add(nspace, 70002, n, EVUT_MB));
    }
    r->early = bytes_held("evut-early", &x);
    r->many = bytes_held("evut-many-", &r->many_oldest);
    r->toobig = bytes_add("evut-many-0", 70002, 99, 5 * EVUT_MB);
    r->toobig_values = values_add("evut-many-0", 70002, 5 * EVUT_MB);
    r->after_toobig = bytes_held("evut-many-", &x);

    for (n = 0; n < 20; n++) {
        r->bad += (PMIX_SUCCESS != bytes_add(pmix_globals.myid.nspace, geteuid(), n, EVUT_MB));
    }
    r->own = bytes_held(pmix_globals.myid.nspace, &r->own_oldest);
    r->others = bytes_held("evut-", &x);

    for (n = 0; n < pmix_globals.max_events; n++) {
        pmix_hotel_knock(&pmix_globals.notifications, n, (void **) &ncd);
        if (NULL != ncd && EVUT_CODE_SHARE == ncd->status) {
            pmix_hotel_checkout(&pmix_globals.notifications, n);
            PMIX_RELEASE(ncd);
        }
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void test_cache_bytes(void)
{
    evut_bytes_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    PMIX_THREADSHIFT(&r, do_bytes);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);

    report("cache bytes: every event that fits is cached", 0 == r.bad);
    report("cache bytes: one user's jobs together hold no more than its part", 3 == r.many);
    report("cache bytes: that user's newest events are the ones kept", 7 == r.many_oldest);
    report("cache bytes: another user's older event stays cached", 1 == r.early);
    report("cache bytes: an event larger than that is not cached",
           PMIX_ERR_OUT_OF_RESOURCE == r.toobig);
    report("cache bytes: nor one that is large in an array of values",
           PMIX_ERR_OUT_OF_RESOURCE == r.toobig_values);
    report("cache bytes: and pushes nothing out", 3 == r.after_toobig);
    report("cache bytes: all of them hold no more than the limit", 15 == r.own);
    report("cache bytes: the oldest of all go first", 5 == r.own_oldest && 0 == r.others);
}

/* ------------------------------------------------------------------ */
/* Losses that keep coming are reported while they do                  */
/* ------------------------------------------------------------------ */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *peer;
} evut_loss_t;

static volatile int loss_events = 0;
static volatile int loss_procs = 0;

static void loss_hdlr(size_t id, pmix_status_t status, const pmix_proc_t *source,
                      pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    size_t n;

    PMIX_HIDE_UNUSED_PARAMS(id, status, source, results, nresults);

    /* the first is the source, and any that joined are in the info */
    ++loss_procs;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_PROCID)) {
            ++loss_procs;
        }
    }
    ++loss_events;
    cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
}

static void loss_done(pmix_status_t status, void *cbdata)
{
    pmix_event_chain_t *chain = (pmix_event_chain_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(status);
    PMIX_RELEASE(chain);
}

static void do_loss(int sd, short args, void *cbdata)
{
    evut_loss_t *r = (evut_loss_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_REPORT_EVENT(PMIX_ERR_LOST_CONNECTION, r->peer, PMIX_RANGE_PROC_LOCAL, loss_done);
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void test_loss_window(void)
{
    struct timeval saved = pmix_globals.event_window;
    pmix_status_t code = PMIX_ERR_LOST_CONNECTION;
    evut_loss_t r;
    size_t id;
    int n;

    id = reghdlr(&code, 1, NULL, 0, loss_hdlr);
    memset(&r, 0, sizeof(r));
    r.peer = pmix_globals.mypeer;
    pmix_globals.event_window.tv_sec = 0;
    pmix_globals.event_window.tv_usec = 400000;

    /* one loss after the other, each well within the window */
    for (n = 0; n < 400 && 0 == loss_events; n++) {
        PMIX_CONSTRUCT_LOCK(&r.lock);
        PMIX_THREADSHIFT(&r, do_loss);
        PMIX_WAIT_THREAD(&r.lock);
        PMIX_DESTRUCT_LOCK(&r.lock);
        usleep(25000);
    }
    report("loss window: losses that keep coming are reported while they do",
           SIZE_MAX != id && 0 < loss_events);
    /* those since the last report are in the next */
    for (int k = 0; k < 1000 && loss_procs < n; k++) {
        usleep(10000);
    }
    report("loss window: every one of them is named once", n == loss_procs);
    pmix_globals.event_window = saved;
    PMIx_Deregister_event_handler(id, NULL, NULL);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    static pmix_server_module_t mymodule = {0};
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    fprintf(stdout, "\n=== Event notification unit tests ===\n\n");

    /* pure predicate checks */
    test_check_affected();
    test_group_left();
    test_check_range();

    /* must run before anything registers, so the default entry really is
     * absent when we ask for one */
    test_default_registration();
    test_duplicate_code_registrations();

    /* registration placement and chain progression */
    test_chain_order();
    test_action_complete();
    test_oneshot();
    test_dereg();
    test_proc_local_registration();

    /* caching and completion protocols */
    test_cached_replay();
    test_range_rm_completion();
    test_host_regevents();
    test_enviro_handshake();
    test_first_affected();

    /* a blocking API reached from the progress thread */
    test_blocking_from_progress_thread();

    /* library-internal observers */
    test_observer();

    /* events carrying proc directives of an unexpected datatype */
    test_malformed_procs();
    test_handler_items();

    /* replay of a cached event hands over the info live delivery does */
    test_cached_replay_info();

    /* a oneshot handler that is not the last one in the chain */
    test_oneshot_continues();

    /* a handler deregistered while the chain is in it */
    test_dereg_while_held();

    /* deregistration whose server message cannot be packed */
    test_dereg_packfail();

    /* a registration refused before it is complete */
    test_refused_registration();

    /* a server's replay of a cached event to a new registration */
    test_replay_to_registrant();

    /* each source namespace holds at most its share of the cache */
    test_source_share();

    /* and their memory is limited */
    test_cache_bytes();

    /* lost connections, held for others to join, are not held for good */
    test_loss_window();

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    PMIx_server_finalize();

    return (nfail > 0) ? 1 : 0;
}
