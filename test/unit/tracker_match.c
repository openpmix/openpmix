/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for the collective-tracker identity machinery:
 * pmix_server_new_tracker() and pmix_server_get_tracker().
 *
 * A collective tracker is uniquely identified either by a string id, or by the
 * tuple {set of participating procs, collective type}. get_tracker() performs a
 * brute-force search of pmix_server_globals.collectives and must:
 *   - find a tracker by its id;
 *   - find a tracker by an exact proc-set + type match (order-independent);
 *   - NOT match when the type differs, the proc set differs, or the id is
 *     unknown.
 * This underpins how the fence/connect/disconnect families join contributors to
 * the right in-flight collective, so a matching regression would silently split
 * or merge collectives.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cost.h"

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

static void release_tracker(pmix_server_trkr_t *trk)
{
    /* new_tracker appended it to the collectives list; detach before
     * releasing so we do not leave a dangling entry */
    pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
    PMIX_RELEASE(trk);
}

/* a list of "n" procs, in reverse if asked */
static pmix_proc_t *make_procs(size_t n, bool reverse)
{
    pmix_proc_t *procs;
    size_t i;

    PMIX_PROC_CREATE(procs, n);
    for (i = 0; i < n; i++) {
        PMIX_LOAD_PROCID(&procs[i], "trk.ns.many", reverse ? n - 1 - i : i);
    }
    return procs;
}

/* join a collective, naming its procs in another order */
static void match_many(size_t n, void *arg)
{
    pmix_proc_t *procs = make_procs(n, false), *other = make_procs(n, true);
    pmix_server_trkr_t *trk;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    trk = pmix_server_new_tracker(NULL, procs, n, PMIX_FENCENB_CMD);
    if (trk != pmix_server_get_tracker(NULL, other, n, PMIX_FENCENB_CMD)) {
        ++nfail;
    }
    release_tracker(trk);
    PMIX_PROC_FREE(procs, n);
    PMIX_PROC_FREE(other, n);
}

/* join one by its ID, adding as many procs again */
static void add_many(size_t n, void *arg)
{
    pmix_proc_t *procs = make_procs(2 * n, false);
    pmix_server_trkr_t *trk;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    trk = pmix_server_new_tracker("trk-many", procs, n, PMIX_FENCENB_CMD);
    if (trk != pmix_server_get_tracker("trk-many", procs, 2 * n, PMIX_FENCENB_CMD) ||
        2 * n != trk->npcs) {
        ++nfail;
    }
    release_tracker(trk);
    PMIX_PROC_FREE(procs, 2 * n);
}

/* a job with as many ranks here as a collective names, and the same with
 * some of its ranks not registered yet, which are counted again for each
 * call that comes in */
static void count_many(size_t n, void *arg)
{
    pmix_proc_t *procs = make_procs(n, true);
    pmix_namespace_t *ns = PMIX_NEW(pmix_namespace_t);
    pmix_rank_info_t *info;
    pmix_server_trkr_t *trk;
    size_t i;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    ns->nspace = strdup("trk.ns.many");
    ns->nprocs = n;
    ns->nlocalprocs = n;
    for (i = 0; i < n; i++) {
        info = PMIX_NEW(pmix_rank_info_t);
        info->pname.nspace = strdup(ns->nspace);
        info->pname.rank = i;
        pmix_list_append(&ns->ranks, &info->super);
    }
    pmix_list_append(&pmix_globals.nspaces, &ns->super);
    trk = pmix_server_new_tracker(NULL, procs, n, PMIX_FENCENB_CMD);
    if (trk->def_complete) {
        ++nfail;
    }
    release_tracker(trk);
    ns->all_registered = true;
    trk = pmix_server_new_tracker(NULL, procs, n, PMIX_FENCENB_CMD);
    if (!trk->def_complete || n != trk->nlocal || !trk->local) {
        ++nfail;
    }
    release_tracker(trk);
    pmix_list_remove_item(&pmix_globals.nspaces, &ns->super);
    PMIX_RELEASE(ns);
    PMIX_PROC_FREE(procs, n);
}

/* a list may name a proc more than once, in any order */
static void test_repeats(void)
{
    pmix_proc_t a[3], b[3];
    pmix_server_trkr_t *trk;

    PMIX_LOAD_PROCID(&a[0], "trk.ns.r", 0);
    PMIX_LOAD_PROCID(&a[1], "trk.ns.r", 1);
    PMIX_LOAD_PROCID(&a[2], "trk.ns.r", 0);
    trk = pmix_server_new_tracker(NULL, a, 3, PMIX_CONNECTNB_CMD);

    PMIX_LOAD_PROCID(&b[0], "trk.ns.r", 1);
    PMIX_LOAD_PROCID(&b[1], "trk.ns.r", 1);
    PMIX_LOAD_PROCID(&b[2], "trk.ns.r", 0);
    report("get_tracker finds the same procs repeated otherwise",
           trk == pmix_server_get_tracker(NULL, b, 3, PMIX_CONNECTNB_CMD));
    b[2].rank = 1;
    report("get_tracker rejects a list that names only some of them",
           NULL == pmix_server_get_tracker(NULL, b, 3, PMIX_CONNECTNB_CMD));
    b[2].rank = 2;
    report("get_tracker rejects a list that names another",
           NULL == pmix_server_get_tracker(NULL, b, 3, PMIX_CONNECTNB_CMD));
    release_tracker(trk);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    static pmix_server_module_t mymodule = {0};
    pmix_server_trkr_t *t1, *t2, *found;
    pmix_proc_t procsA[1];
    pmix_proc_t procsB[2];
    pmix_proc_t procsB_rev[2];
    pmix_proc_t procsC[1];
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    fprintf(stdout, "\n=== collective tracker matching unit tests ===\n\n");

    PMIX_LOAD_PROCID(&procsA[0], "trk.ns.a", 0);

    PMIX_LOAD_PROCID(&procsB[0], "trk.ns.b", 0);
    PMIX_LOAD_PROCID(&procsB[1], "trk.ns.b", 1);
    /* same set as procsB but in reversed order - matching must be
     * order-independent */
    PMIX_LOAD_PROCID(&procsB_rev[0], "trk.ns.b", 1);
    PMIX_LOAD_PROCID(&procsB_rev[1], "trk.ns.b", 0);

    PMIX_LOAD_PROCID(&procsC[0], "trk.ns.c", 0);

    /* an id-identified tracker (as group collectives use) */
    t1 = pmix_server_new_tracker("trk-collective-A", procsA, 1, PMIX_FENCENB_CMD);
    report("new_tracker(id) returns a tracker", NULL != t1);

    /* a proc-set/type-identified tracker (as fence/connect use) */
    t2 = pmix_server_new_tracker(NULL, procsB, 2, PMIX_CONNECTNB_CMD);
    report("new_tracker(procs) returns a tracker", NULL != t2);

    /* found by id */
    found = pmix_server_get_tracker("trk-collective-A", NULL, 0, PMIX_FENCENB_CMD);
    report("get_tracker finds by id", found == t1);

    /* found by exact proc set + type, regardless of proc order */
    found = pmix_server_get_tracker(NULL, procsB_rev, 2, PMIX_CONNECTNB_CMD);
    report("get_tracker finds by proc set (order-independent)", found == t2);

    /* same proc set but a different collective type must NOT match */
    found = pmix_server_get_tracker(NULL, procsB, 2, PMIX_DISCONNECTNB_CMD);
    report("get_tracker rejects a type mismatch", NULL == found);

    /* a proc set that no tracker holds must NOT match */
    found = pmix_server_get_tracker(NULL, procsC, 1, PMIX_CONNECTNB_CMD);
    report("get_tracker rejects an unknown proc set", NULL == found);

    /* an unknown id must NOT match */
    found = pmix_server_get_tracker("no-such-collective", NULL, 0, PMIX_FENCENB_CMD);
    report("get_tracker rejects an unknown id", NULL == found);

    /* A tracker whose completion has been driven is on its way out: the
     * completion thread-shifts, and when it runs it answers everyone on
     * local_cbs, unlinks the tracker and releases it. Until then it is
     * still on the collectives list, so get_tracker can still see it - and
     * must refuse it. Handing it to a new collective would append a caddy
     * that gets freed with the tracker without ever being answered, hanging
     * a client whose only mistake was to call the next collective quickly.
     * Both identity routes have to refuse it, since either can reach a
     * tracker in that state. */
    t1->completion_fired = true;
    found = pmix_server_get_tracker("trk-collective-A", NULL, 0, PMIX_FENCENB_CMD);
    report("get_tracker refuses a fired tracker (by id)", NULL == found);

    t2->completion_fired = true;
    found = pmix_server_get_tracker(NULL, procsB, 2, PMIX_CONNECTNB_CMD);
    report("get_tracker refuses a fired tracker (by proc set)", NULL == found);

    release_tracker(t1);
    release_tracker(t2);

    test_repeats();
    report("the cost of finding a tracker follows the number of procs",
           cost_follows_input("matching procs", match_many, 512, NULL));
    report("the cost of adding procs to a tracker follows their number",
           cost_follows_input("adding procs", add_many, 512, NULL));
    report("the cost of counting local participants follows their number",
           cost_follows_input("counting procs", count_many, 512, NULL));

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    PMIx_server_finalize();

    return (nfail > 0) ? 1 : 0;
}
