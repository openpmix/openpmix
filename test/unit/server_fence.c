/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for pmix_server_fence(), driven exactly as the
 * switchyard drives it - a wire buffer packed by hand and a peer - so no
 * DVM, no client, and no second process is involved.
 *
 * What is pinned down here:
 *
 *   the counts that arrive off the wire
 *      A fence message carries a proc count and an info count, both as a
 *      size_t, and both are then consumed through the int32_t that
 *      PMIX_BFROPS_UNPACK takes. Most handlers in src/server survive a
 *      count that does not fit, because their only use of it is to size
 *      an allocation the unpack immediately guards - and the unpack
 *      screens a NULL destination. This handler is not that, twice over:
 *
 *        - the info count is used to *index* the array before anything
 *          has been unpacked into it. Two slots are seeded, at info[ninf]
 *          and info[ninf+1], so a count near SIZE_MAX wraps "ninf + 2"
 *          down to a one-element array and writes the seeds far outside
 *          it. That is an out-of-bounds write driven straight off the
 *          wire by a local client.
 *        - the proc count is multiplied by sizeof(pmix_proc_t) to size
 *          the proc array, and it is that size_t - not the int32_t the
 *          unpack consumed - which the qsort and the free below walk.
 *
 *      Both must now be rejected before they reach an allocator. The
 *      info case *crashes* an unfixed library rather than failing, the
 *      same bargain test/unit/server_control.c and test/unit/iof_output.c
 *      make; the proc case answers PMIX_ERR_NOMEM there instead, so it
 *      fails rather than crashes.
 *
 *   the screen must not cost the handler its job
 *      A well-formed fence still has to build its tracker and reach the
 *      host with the seeded slots intact and in order: the caller's
 *      directives first, then PMIX_SORTED_PROC_ARRAY, then
 *      PMIX_LOCAL_COLLECTIVE_STATUS last. pmix_server_fence reads that
 *      last slot *positionally* - trk->info[trk->ninfo-1] - on two of its
 *      completion arms, so the layout is load-bearing rather than
 *      incidental, and a suite made only of malformed-count cases would
 *      not notice a screen that rejected everything.
 *
 *   the completion answers every participant, with the right status
 *      pmix_server_modex_cbfunc is the other half of this handler: it is
 *      what the host calls when the fence resolves, and it owes a reply
 *      to each caddy the tracker collected. Two things about that loop
 *      are invisible with a single participant, which is all the cases
 *      above build:
 *
 *        - the status packed for each client is the collective's own,
 *          held in a local across the whole loop, and
 *          PMIX_GDS_MARK_MODEX_COMPLETE *assigns* the variable it is
 *          given. Writing it into that local reported a failed fence as
 *          PMIX_SUCCESS to every participant after the first - and the
 *          gds/hash entry point is a no-op returning PMIX_SUCCESS, so it
 *          did so on every ordinary server.
 *        - a failure serving one participant used to leave the loop, and
 *          the tracker release at the foot of the function then frees the
 *          remaining caddies without a reply. Nothing else ever answers
 *          them, so those clients sit in PMIx_Fence forever.
 *
 *      The case below drives the completion directly with a failing
 *      status over a two-participant tracker and reads back what was
 *      actually queued for each. Queueing works here because a peer
 *      whose sd is negative never has its send event armed, so the
 *      messages come to rest on send_msg and send_queue - the same idiom
 *      test/unit/server_control.c uses to inspect a reply.
 *
 *   a namespace registration updates each pending tracker on its own
 *      A collective that arrives before its namespaces are registered
 *      parks, and _register_nspace is what later finishes defining it.
 *      Two things there are invisible with a single tracker over a single
 *      namespace, which is all any single-node functional test builds:
 *
 *        - the local count for a PMIX_RANK_WILDCARD participant was
 *          *assigned* rather than accumulated, so a fence naming two
 *          wildcard namespaces kept only the last-registered one's count.
 *          It then went up to the host as soon as that many local procs
 *          had contributed, and the rest of its participants arrived to
 *          find the tracker gone.
 *        - "are all this tracker's namespaces registered" was computed in
 *          a variable hoisted above the tracker loop, so one tracker
 *          naming a namespace we have not been told about left every
 *          tracker behind it in the list marked incomplete. Whether a
 *          collective completed depended on its position in the list.
 *
 *      The case below builds three trackers in a known order and reads
 *      back what a registration did to each.
 *
 *   a commit carries only keys a process may put
 *      pmix_server_commit drops any "pmix" key other than
 *      PMIX_QUALIFIED_VALUE - the rule PMIx_Put applies, through the same
 *      pmix_key_may_be_put - and stores the rest of the commit: the
 *      reserved key reaches neither the store nor the modex log, and the
 *      ordinary keys around it, in its own block and others, are stored
 *      as if it had not been there. A commit of ordinary keys and a
 *      qualified value is stored as before.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/gds.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/pcompress/pcompress.h"
#include "src/mca/ptl/ptl_types.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* PMIX_JOB_SIZE = n, for a registration. Each size is kept in static
 * storage, loaded once, so it outlives a non-blocking call; a uint32 value
 * holds no allocation, so nothing needs to be destructed */
static pmix_info_t *js_info(int n)
{
    static pmix_info_t cache[8];
    static bool loaded[8] = {false};
    uint32_t sz = (uint32_t) n;

    if (!loaded[n]) {
        PMIX_INFO_LOAD(&cache[n], PMIX_JOB_SIZE, &sz, PMIX_UINT32);
        loaded[n] = true;
    }
    return &cache[n];
}

/* A stand-in for a connected client that has no socket. The server's
 * handlers are driven with it as the requesting peer, so a reply queued to
 * it comes to rest on its send_msg, where the cases read it back. It
 * cannot be pmix_globals.mypeer itself: a reply the server queues to its
 * own peer is the answer to a request it sent itself, and is delivered
 * straight back through the loopback rather than queued. It shares the
 * server's namespace and rank objects, so it packs and identifies itself
 * exactly as that peer does. */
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

static void release_standin(void)
{
    if (NULL != standin_peer) {
        PMIX_RELEASE(standin_peer);
    }
}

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

/* what the host's fence_nb entry point was handed */
static bool fence_fired = false;
static size_t fence_nprocs = 0;
static size_t fence_ninfo = 0;
/* the host was given a PMIX_LOCAL_PARTICIPANTS naming this server's own
 * proc - the caller every drive_fence() uses */
static bool fence_part_self = false;
/* the PMIX_LOCAL_COLLECTIVE_STATUS the host was given */
static pmix_status_t fence_local_status = PMIX_SUCCESS;
static bool fence_status_last = false;
static bool fence_sorted_next_to_last = false;
/* whether the host was handed a PMIX_USERID or PMIX_GRPID, and whether
 * do_fence adds both to the directives it packs */
static bool fence_has_id = false;
/* how many PMIX_LOCAL_COLLECTIVE_STATUS entries the host was handed */
static size_t fence_nstatus = 0;
static bool pack_ids = false;
/* the in-flight cases below need a host that ACCEPTS the operation, so
 * the tracker is left with the host owning it - that is the state the
 * double-hand-off case is about. Counted, with the cbdata recorded, so a
 * second hand-off of the same tracker is visible. */
static bool fence_accept = false;
static int fence_calls = 0;
static void *fence_cbdata = NULL;
static pmix_modex_cbfunc_t fence_answer = NULL;
/* with fence_collect the handler is asked to collect, and an accepting
 * stub keeps the bucket it is handed - it is the host's on the call */
static bool fence_collect = false;
static char *fence_data = NULL;
static size_t fence_ndata = 0;

static pmix_status_t stub_fence_nb(const pmix_proc_t procs[], size_t nprocs,
                                   const pmix_info_t info[], size_t ninfo,
                                   char *data, size_t ndata,
                                   pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    (void) procs;

    fence_fired = true;
    fence_nprocs = nprocs;
    fence_ninfo = ninfo;
    fence_status_last = false;
    fence_sorted_next_to_last = false;
    if (NULL != info && 2 <= ninfo) {
        fence_status_last = PMIX_CHECK_KEY(&info[ninfo - 1], PMIX_LOCAL_COLLECTIVE_STATUS);
        fence_sorted_next_to_last = PMIX_CHECK_KEY(&info[ninfo - 2], PMIX_SORTED_PROC_ARRAY);
    }
    fence_has_id = false;
    fence_nstatus = 0;
    fence_part_self = false;
    fence_local_status = PMIX_SUCCESS;
    for (size_t k = 0; NULL != info && k < ninfo; k++) {
        if (PMIX_CHECK_KEY(&info[k], PMIX_LOCAL_COLLECTIVE_STATUS) &&
            PMIX_STATUS == info[k].value.type) {
            fence_local_status = info[k].value.data.status;
        }
        if (PMIX_CHECK_KEY(&info[k], PMIX_LOCAL_COLLECTIVE_STATUS)) {
            ++fence_nstatus;
        }
        if (PMIX_CHECK_KEY(&info[k], PMIX_USERID) || PMIX_CHECK_KEY(&info[k], PMIX_GRPID)) {
            fence_has_id = true;
        }
        if (PMIX_CHECK_KEY(&info[k], PMIX_LOCAL_PARTICIPANTS) &&
            PMIX_DATA_ARRAY == info[k].value.type && NULL != info[k].value.data.darray &&
            PMIX_PROC == info[k].value.data.darray->type &&
            1 == info[k].value.data.darray->size) {
            fence_part_self = PMIX_CHECK_PROCID((pmix_proc_t *) info[k].value.data.darray->array,
                                                &pmix_globals.myid);
        }
    }
    ++fence_calls;
    fence_cbdata = cbdata;
    fence_answer = cbfunc;
    /* the blob is ours from this call on, whatever we answer (see
     * pmix_server_fencenb_fn_t): keep it, or free it */
    if (fence_accept && fence_collect) {
        free(fence_data);
        fence_data = data;
        fence_ndata = ndata;
    } else {
        free(data);
    }
    if (fence_accept) {
        /* take the operation and say nothing more: the tracker is now
         * ours, and the handler must not offer it to us again */
        return PMIX_SUCCESS;
    }
    /* decline, so the handler takes its host-error arm: it detaches our
     * caddy from the tracker and drives the completion, which tears the
     * tracker down. Accepting would instead leave the completion to us,
     * and queueing a reply to a peer with no socket is not something this
     * program can do. */
    return PMIX_ERR_NOT_SUPPORTED;
}

/* carrier for driving pmix_server_fence on the progress thread - it
 * touches pmix_server_globals.collectives, so it must not be called from
 * main(). The pmix_event_t is the thread-shift member required of every
 * caddy. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    size_t nprocs;      /* the count to put on the wire */
    size_t nprocs_real; /* how many procs actually to pack */
    size_t ninf;        /* the count to put on the wire */
    size_t ninf_real;   /* how many info structs actually to pack */
    pmix_status_t status;
} fut_req_t;

static void do_fence(int sd, short args, void *cbdata)
{
    fut_req_t *r = (fut_req_t *) cbdata;
    pmix_buffer_t buf;
    pmix_server_caddy_t *cd;
    pmix_proc_t *procs = NULL;
    pmix_info_t dir;
    pmix_status_t rc;
    size_t n;
    bool collect = fence_collect;

    (void) sd;
    (void) args;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(pmix_globals.mypeer, &buf);

    /* the proc count, then the procs. The two may disagree on purpose:
     * that is the whole point of the malformed-count cases. The procs go
     * out in one pack, as a client sends them: packing them one at a time
     * puts that many one-element arrays on the wire, and the handler
     * rightly refuses the first as an array shorter than its count - so
     * any case naming more than one proc would fail for the harness's
     * sake rather than the handler's. */
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc && 0 < r->nprocs_real) {
        PMIX_PROC_CREATE(procs, r->nprocs_real);
        if (NULL == procs) {
            rc = PMIX_ERR_NOMEM;
        }
        for (n = 0; PMIX_SUCCESS == rc && n < r->nprocs_real; n++) {
            /* a namespace this server has never been told about:
             * new_tracker then marks the tracker non-local and
             * definition-complete, so a well-formed request completes on
             * this one contribution */
            PMIX_LOAD_PROCID(&procs[n], "fence.ut.ns", (pmix_rank_t) n);
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, procs, r->nprocs_real, PMIX_PROC);
        }
        PMIX_PROC_FREE(procs, r->nprocs_real);
    }
    /* the info count, then the info structs */
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->ninf, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && pack_ids) {
        /* the directive, an identity the participant claims and a
         * collective status of its own, in one pack - separate packs are
         * that many one-element arrays */
        pmix_info_t dirs[4];
        uint32_t id = 4242;

        PMIX_INFO_LOAD(&dirs[0], PMIX_COLLECT_DATA, &collect, PMIX_BOOL);
        PMIX_INFO_LOAD(&dirs[1], PMIX_USERID, &id, PMIX_UINT32);
        PMIX_INFO_LOAD(&dirs[2], PMIX_GRPID, &id, PMIX_UINT32);
        PMIX_INFO_LOAD(&dirs[3], PMIX_LOCAL_COLLECTIVE_STATUS, "mine", PMIX_STRING);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, dirs, 4, PMIX_INFO);
        for (n = 0; n < 4; n++) {
            PMIX_INFO_DESTRUCT(&dirs[n]);
        }
    }
    for (n = 0; !pack_ids && PMIX_SUCCESS == rc && n < r->ninf_real; n++) {
        PMIX_INFO_LOAD(&dir, PMIX_COLLECT_DATA, &collect, PMIX_BOOL);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &dir, 1, PMIX_INFO);
        PMIX_INFO_DESTRUCT(&dir);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&buf);
        r->status = rc;
        PMIX_WAKEUP_THREAD(&r->lock);
        return;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_DESTRUCT(&buf);
        r->status = PMIX_ERR_NOMEM;
        PMIX_WAKEUP_THREAD(&r->lock);
        return;
    }
    cd->peer = standin();
    PMIX_RETAIN(cd->peer);
    cd->hdr.tag = 0;

    rc = pmix_server_fence(cd, &buf, pmix_server_modex_cbfunc);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_DESTRUCT(&buf);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t drive_fence(size_t nprocs, size_t nprocs_real,
                                 size_t ninf, size_t ninf_real)
{
    fut_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.nprocs = nprocs;
    req.nprocs_real = nprocs_real;
    req.ninf = ninf;
    req.ninf_real = ninf_real;
    PMIX_THREADSHIFT(&req, do_fence);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

/* --- driving pmix_server_modex_cbfunc over a two-participant tracker ---
 *
 * The tracker and its caddies touch pmix_server_globals.collectives, so
 * they are built on the progress thread like everything else here. The
 * completion itself is called from main(), which is exactly how a host
 * calls it - it does nothing but thread-shift. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    size_t nparticipants;
    pmix_server_trkr_t *trk;
} trkbuild_t;

/* A datastore that cannot describe the collected data to anyone */
static pmix_status_t fail_mark_modex_complete(struct pmix_peer_t *peer, pmix_list_t *nslist,
                                              pmix_buffer_t *buff)
{
    PMIX_HIDE_UNUSED_PARAMS(peer, nslist, buff);
    return PMIX_ERR_OUT_OF_RESOURCE;
}

static void build_tracker(int sd, short args, void *cbdata)
{
    trkbuild_t *b = (trkbuild_t *) cbdata;
    pmix_server_trkr_t *trk;
    pmix_server_caddy_t *cd;
    size_t n;

    (void) sd;
    (void) args;

    trk = PMIX_NEW(pmix_server_trkr_t);
    if (NULL == trk) {
        b->trk = NULL;
        PMIX_WAKEUP_THREAD(&b->lock);
        return;
    }
    trk->type = PMIX_FENCENB_CMD;
    trk->collect_type = PMIX_COLLECT_NO;
    trk->nlocal = (uint32_t) b->nparticipants;
    trk->def_complete = true;
    trk->host_called = true;
    for (n = 0; n < b->nparticipants; n++) {
        cd = PMIX_NEW(pmix_server_caddy_t);
        cd->peer = standin();
        PMIX_RETAIN(cd->peer);
        cd->hdr.tag = (uint32_t) (100 + n);
        pmix_list_append(&trk->local_cbs, &cd->super);
    }
    /* the completion unlinks it from here, so it has to be on the list */
    pmix_list_append(&pmix_server_globals.collectives, &trk->super);
    b->trk = trk;
    PMIX_WAKEUP_THREAD(&b->lock);
}

/* A fence over fence.ut.ns ranks 0 and 1, both local, that only our own
 * stand-in has called - still collecting, as one is while it waits for a
 * slow member */
static void build_partial_fence(int sd, short args, void *cbdata)
{
    trkbuild_t *b = (trkbuild_t *) cbdata;
    pmix_server_trkr_t *trk;
    pmix_server_caddy_t *cd;
    pmix_status_t st = PMIX_SUCCESS;

    (void) sd;
    (void) args;

    trk = PMIX_NEW(pmix_server_trkr_t);
    trk->type = PMIX_FENCENB_CMD;
    trk->collect_type = PMIX_COLLECT_NO;
    trk->modexcbfunc = pmix_server_modex_cbfunc;
    trk->local = false;
    trk->nlocal = 2;
    trk->def_complete = true;
    PMIX_PROC_CREATE(trk->pcs, 2);
    PMIX_LOAD_PROCID(&trk->pcs[0], "fence.ut.ns", 0);
    PMIX_LOAD_PROCID(&trk->pcs[1], "fence.ut.ns", 1);
    trk->npcs = 2;
    PMIX_INFO_CREATE(trk->info, 2);
    trk->ninfo = 2;
    PMIX_INFO_LOAD(&trk->info[0], PMIX_SORTED_PROC_ARRAY, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&trk->info[1], PMIX_LOCAL_COLLECTIVE_STATUS, &st, PMIX_STATUS);
    cd = PMIX_NEW(pmix_server_caddy_t);
    cd->peer = standin();
    PMIX_RETAIN(cd->peer);
    cd->hdr.tag = 300;
    pmix_list_append(&trk->local_cbs, &cd->super);
    pmix_list_append(&pmix_server_globals.collectives, &trk->super);
    b->trk = trk;
    PMIX_WAKEUP_THREAD(&b->lock);
}

/* Take the next reply the server queued for our own peer. With no socket
 * the send event is never armed, so the first lands on send_msg and the
 * rest accumulate on send_queue. */
static pmix_buffer_t *take_queued_reply(void)
{
    pmix_peer_t *peer = standin();
    pmix_ptl_send_t *snd = peer->send_msg;
    pmix_buffer_t *buf;

    if (NULL != snd) {
        peer->send_msg = NULL;
    } else {
        snd = (pmix_ptl_send_t *) pmix_list_remove_first(&peer->send_queue);
        if (NULL == snd) {
            return NULL;
        }
    }
    buf = snd->data;
    /* the buffer is ours now - the send's destructor would release it */
    snd->data = NULL;
    PMIX_RELEASE(snd);
    return buf;
}

/* unpack the status a queued reply leads with; PMIX_ERR_NOT_FOUND if
 * there was no reply at all */
static pmix_status_t next_reply_status(void)
{
    pmix_buffer_t *reply;
    pmix_status_t st, rc;
    int32_t cnt = 1;

    reply = take_queued_reply();
    if (NULL == reply) {
        return PMIX_ERR_NOT_FOUND;
    }
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, reply, &st, &cnt, PMIX_STATUS);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    return st;
}

/* The fence completion thread-shifts, so let anything queued behind us
 * run before we look at the results or finalize. PMIx_Store_internal
 * blocks on the progress thread, so anything queued ahead of it has run
 * by the time it returns. */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "server-fence-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

/* Three trackers built in a known list order, so a registration can be
 * observed acting on each of them separately. new_tracker touches
 * pmix_server_globals.collectives, so it runs on the progress thread. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_server_trkr_t *acc;
    pmix_server_trkr_t *bad;
    pmix_server_trkr_t *carry;
} regtrk_t;

static void build_reg_trackers(int sd, short args, void *cbdata)
{
    regtrk_t *r = (regtrk_t *) cbdata;
    pmix_proc_t procs[2];

    (void) sd;
    (void) args;

    PMIX_LOAD_PROCID(&procs[0], "regnsA", PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&procs[1], "regnsB", PMIX_RANK_WILDCARD);
    r->acc = pmix_server_new_tracker(NULL, procs, 2, PMIX_FENCENB_CMD);

    PMIX_LOAD_PROCID(&procs[0], "regnsC", PMIX_RANK_WILDCARD);
    r->bad = pmix_server_new_tracker(NULL, procs, 1, PMIX_FENCENB_CMD);

    PMIX_LOAD_PROCID(&procs[0], "regnsB", PMIX_RANK_WILDCARD);
    r->carry = pmix_server_new_tracker(NULL, procs, 1, PMIX_FENCENB_CMD);

    PMIX_WAKEUP_THREAD(&r->lock);
}

/* A participating namespace this server has not heard of yet.
 *
 * pmix_server_new_tracker cannot tell "this namespace has no local
 * procs" from "this namespace has not registered yet". It assumes the
 * former: it counts nothing for it and leaves def_complete set. When the
 * assumption is wrong the tracker's nlocal names fewer participants than
 * will actually call in, and since pmix_server_trk_complete compares a
 * COUNT of contributions against it, a contribution from the uncounted
 * namespace fills a slot meant for a rank that has not called yet - so
 * the collective goes to the host short, and the straggler's data never
 * reaches the exchange. Neither registration path repairs it, because
 * both skip a tracker whose def_complete is already set.
 *
 * pmix_server_trk_join closes it from the other side: the contribution
 * itself proves the namespace is now known, so it is counted then. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_server_trkr_t *trk;
    uint32_t nlocal_before;
    uint32_t nlocal_after;
    bool def_complete_before;
    pmix_peer_t *latepeer;
} latens_t;

static void build_late_tracker(int sd, short args, void *cbdata)
{
    latens_t *l = (latens_t *) cbdata;
    pmix_proc_t procs[2];

    (void) sd;
    (void) args;

    /* lateA is registered; lateB is not known to us at all */
    PMIX_LOAD_PROCID(&procs[0], "lateA", 0);
    PMIX_LOAD_PROCID(&procs[1], "lateB", 0);
    l->trk = pmix_server_new_tracker(NULL, procs, 2, PMIX_FENCENB_CMD);
    if (NULL != l->trk) {
        l->nlocal_before = l->trk->nlocal;
        l->def_complete_before = l->trk->def_complete;
    }
    PMIX_WAKEUP_THREAD(&l->lock);
}

static void join_late_tracker(int sd, short args, void *cbdata)
{
    latens_t *l = (latens_t *) cbdata;
    pmix_namespace_t *ns, *nptr = NULL;

    (void) sd;
    (void) args;

    /* stand in for the contributing client of the late namespace */
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, "lateB")) {
            nptr = ns;
            break;
        }
    }
    if (NULL != nptr && NULL != l->trk) {
        l->latepeer = PMIX_NEW(pmix_peer_t);
        PMIX_RETAIN(nptr);
        l->latepeer->nptr = nptr;
        pmix_server_trk_join(l->trk, l->latepeer);
        l->nlocal_after = l->trk->nlocal;
    }
    PMIX_WAKEUP_THREAD(&l->lock);
}

static void drop_late_tracker(int sd, short args, void *cbdata)
{
    latens_t *l = (latens_t *) cbdata;

    (void) sd;
    (void) args;

    if (NULL != l->trk) {
        pmix_list_remove_item(&pmix_server_globals.collectives, &l->trk->super);
        PMIX_RELEASE(l->trk);
    }
    if (NULL != l->latepeer) {
        PMIX_RELEASE(l->latepeer);
    }
    PMIX_WAKEUP_THREAD(&l->lock);
}

/* A participant list that names a member more than once.
 *
 * Every participant hands the server the same list, and each local proc
 * contributes once - so the number of contributions to wait for is the
 * number of local procs the list names, not the number of entries that
 * name them. Counting entries set a target a repeated list could never
 * reach, and the collective never left the server: an MPI disconnecting
 * an intracommunicator names its group once as local and again as
 * remote, and hung there. A wildcard alongside a rank of the same
 * namespace is the same repeat in another form. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_proc_t *procs;
    size_t nprocs;
    uint32_t nlocal;
    bool def_complete;
    bool built;
} duptrk_t;

static void build_dup_tracker(int sd, short args, void *cbdata)
{
    duptrk_t *d = (duptrk_t *) cbdata;
    pmix_server_trkr_t *trk;

    (void) sd;
    (void) args;

    trk = pmix_server_new_tracker(NULL, d->procs, d->nprocs, PMIX_FENCENB_CMD);
    if (NULL != trk) {
        d->built = true;
        d->nlocal = trk->nlocal;
        d->def_complete = trk->def_complete;
        pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
        PMIX_RELEASE(trk);
    }
    PMIX_WAKEUP_THREAD(&d->lock);
}

static bool dup_tracker_counts(pmix_proc_t *procs, size_t nprocs, uint32_t expected)
{
    duptrk_t d;

    memset(&d, 0, sizeof(d));
    d.procs = procs;
    d.nprocs = nprocs;
    PMIX_CONSTRUCT_LOCK(&d.lock);
    PMIX_THREADSHIFT(&d, build_dup_tracker);
    PMIX_WAIT_THREAD(&d.lock);
    PMIX_DESTRUCT_LOCK(&d.lock);
    return d.built && d.def_complete && expected == d.nlocal;
}

static void drop_reg_trackers(int sd, short args, void *cbdata)
{
    regtrk_t *r = (regtrk_t *) cbdata;

    (void) sd;
    (void) args;

    /* unlink before releasing - being on the list is not a reference */
    pmix_list_remove_item(&pmix_server_globals.collectives, &r->acc->super);
    PMIX_RELEASE(r->acc);
    pmix_list_remove_item(&pmix_server_globals.collectives, &r->bad->super);
    PMIX_RELEASE(r->bad);
    pmix_list_remove_item(&pmix_server_globals.collectives, &r->carry->super);
    PMIX_RELEASE(r->carry);

    PMIX_WAKEUP_THREAD(&r->lock);
}

/* A tracker released with its collective timeout still armed.
 *
 * PMIX_TIMEOUT arms a timer on the tracker itself, and every ordinary
 * completion path deletes it before letting go. The teardown path does
 * not: PMIx_server_finalize runs PMIX_LIST_DESTRUCT over
 * pmix_server_globals.collectives without completing what is on it, and
 * the event base is not freed until pmix_rte_finalize() runs, well
 * afterwards. So a tracker freed with its timer still in libevent's heap
 * leaves that heap holding a pointer into freed memory, and
 * event_base_free() walks the heap calling event_del() on what it finds.
 * The tracker destructor has to delete the event itself.
 *
 * This is observed through libevent's own accounting rather than by
 * reading the freed object: the count of added events must fall by one
 * across the release. Against a destructor that does not delete, the
 * count is unchanged and this fails - deterministically, without needing
 * a sanitizer to notice the dangling entry. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    int added_before;
    int added_after;
    bool armed;
} timerdrop_t;

static void never_fires(int sd, short args, void *cbdata)
{
    (void) sd;
    (void) args;
    (void) cbdata;
}

static void drop_armed_tracker(int sd, short args, void *cbdata)
{
    timerdrop_t *t = (timerdrop_t *) cbdata;
    pmix_server_trkr_t *trk;

    (void) sd;
    (void) args;

    trk = PMIX_NEW(pmix_server_trkr_t);
    if (NULL == trk) {
        PMIX_WAKEUP_THREAD(&t->lock);
        return;
    }
    trk->type = PMIX_FENCENB_CMD;
    trk->def_complete = true;
    pmix_list_append(&pmix_server_globals.collectives, &trk->super);

    /* arm a timeout far enough out that it cannot fire under us, exactly
     * as pmix_server_fence does for PMIX_TIMEOUT */
    PMIX_THREADSHIFT_DELAY(trk, never_fires, 3600);
    trk->event_active = true;
    t->armed = (0 != event_pending(&trk->ev, EV_TIMEOUT, NULL));

    t->added_before = event_base_get_num_events(pmix_globals.evbase,
                                                EVENT_BASE_COUNT_ADDED);
    /* the teardown shape: unlink and release, with no completion in
     * between to cancel the timer */
    pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
    PMIX_RELEASE(trk);
    t->added_after = event_base_get_num_events(pmix_globals.evbase,
                                               EVENT_BASE_COUNT_ADDED);

    PMIX_WAKEUP_THREAD(&t->lock);
}

/* --------------------------------------------------------------------
 * A rank whose remote data is gone still has to announce the deletion.
 *
 * The modex is additive, so a contribution that merely stops carrying a
 * key removes nothing at the far end - the deletion has to be stated, as
 * an entry whose value is PMIX_UNDEF. It is appended to the rank's modex
 * log as a tombstone, exactly as an ordinary put is, and reaches a
 * participant set whenever that set's mark is behind it.
 *
 * This drives the collection directly, on the progress thread, and takes
 * the bucket apart far enough to see the rank blob and the PMIX_UNDEF
 * entry inside it. */
#define DELNS "fence-delete-ns"
#define DELKEY "fence-ut.doomed"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_status_t status;
    int nblobs;
    bool saw_deletion;
    const char *key;   /* when set, also look for this key in any blob */
    bool saw_key;
    int nkey;          /* how many entries carry it, across every blob */
    bool last_undef;   /* the last of them is a tombstone */
    char lastval[64];  /* the last of them, when it is a string */
    uint8_t flags;     /* every blob's PMIX_GDS_MODEX_* flags, OR'd */
} delchk_t;

/* unpack one rank blob and look for a key in it: any value when
 * "tombstone" is false, only a PMIX_UNDEF one when it is true */
static bool blob_has_key(pmix_byte_object_t *bo, const char *key, bool tombstone)
{
    char *bytes;
    size_t size;
    pmix_buffer_t blob;
    pmix_proc_t p;
    pmix_kval_t *kv;
    pmix_status_t rc;
    int32_t cnt;
    uint8_t bflags;
    bool found = false;

    /* load through copies of the pointer and size: PMIX_LOAD_BUFFER clears
     * the variables it is handed, and the caller's byte object has to
     * survive for the next search of the same blob */
    bytes = bo->bytes;
    size = bo->size;
    PMIX_CONSTRUCT(&blob, pmix_buffer_t);
    PMIX_LOAD_BUFFER(pmix_globals.mypeer, &blob, bytes, size);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, &p, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS == rc) {
        /* the blob's flags (PMIX_GDS_MODEX_COMPLETE) */
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, &bflags, &cnt, PMIX_UINT8);
    }
    if (PMIX_SUCCESS != rc) {
        blob.base_ptr = NULL;
        PMIX_DESTRUCT(&blob);
        return false;
    }
    kv = PMIX_NEW(pmix_kval_t);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, kv, &cnt, PMIX_KVAL);
    while (PMIX_SUCCESS == rc) {
        if (NULL != kv->key && 0 == strcmp(kv->key, key) && NULL != kv->value
            && (!tombstone || PMIX_UNDEF == kv->value->type)) {
            found = true;
        }
        PMIX_RELEASE(kv);
        kv = PMIX_NEW(pmix_kval_t);
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, kv, &cnt, PMIX_KVAL);
    }
    PMIX_RELEASE(kv);
    /* the payload belongs to the caller's byte object */
    blob.base_ptr = NULL;
    PMIX_DESTRUCT(&blob);
    return found;
}

/* count the entries in one rank blob that carry a key, remembering the
 * last of them */
static void blob_count_key(pmix_byte_object_t *bo, delchk_t *d)
{
    pmix_buffer_t blob;
    pmix_proc_t p;
    pmix_kval_t *kv;
    pmix_status_t rc;
    int32_t cnt;
    uint8_t bflags = 0;
    char *bytes = bo->bytes;
    size_t size = bo->size;

    PMIX_CONSTRUCT(&blob, pmix_buffer_t);
    PMIX_LOAD_BUFFER(pmix_globals.mypeer, &blob, bytes, size);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, &p, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS == rc) {
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, &bflags, &cnt, PMIX_UINT8);
        d->flags |= bflags;
    }
    if (PMIX_SUCCESS == rc) {
        kv = PMIX_NEW(pmix_kval_t);
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, kv, &cnt, PMIX_KVAL);
        while (PMIX_SUCCESS == rc) {
            if (NULL != kv->key && 0 == strcmp(kv->key, d->key) && NULL != kv->value) {
                ++d->nkey;
                d->last_undef = (PMIX_UNDEF == kv->value->type);
                d->lastval[0] = '\0';
                if (PMIX_STRING == kv->value->type && NULL != kv->value->data.string) {
                    snprintf(d->lastval, sizeof(d->lastval), "%s", kv->value->data.string);
                }
            }
            PMIX_RELEASE(kv);
            kv = PMIX_NEW(pmix_kval_t);
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &blob, kv, &cnt, PMIX_KVAL);
        }
        PMIX_RELEASE(kv);
    }
    blob.base_ptr = NULL;
    PMIX_DESTRUCT(&blob);
}

/* take the bucket apart: one byte object holding [compressed][payload],
 * whose payload is [flag byte][rank blob]... */
static void inspect_bucket(pmix_buffer_t *buf, delchk_t *d)
{
    pmix_buffer_t outer, inner;
    pmix_byte_object_t bo, payload;
    pmix_status_t rc;
    int32_t cnt;
    bool compressed;
    uint8_t flag;
    uint8_t *plain = NULL;
    size_t plainlen = 0;

    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, buf, &bo, &cnt, PMIX_BYTE_OBJECT);
    if (PMIX_SUCCESS != rc) {
        return;
    }
    PMIX_CONSTRUCT(&outer, pmix_buffer_t);
    PMIX_LOAD_BUFFER(pmix_globals.mypeer, &outer, bo.bytes, bo.size);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &outer, &compressed, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&outer);
        return;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &outer, &payload, &cnt, PMIX_BYTE_OBJECT);
    PMIX_DESTRUCT(&outer);
    if (PMIX_SUCCESS != rc) {
        return;
    }
    if (compressed) {
        if (!pmix_compress.decompress(&plain, &plainlen,
                                      (uint8_t *) payload.bytes, payload.size)) {
            PMIX_BYTE_OBJECT_DESTRUCT(&payload);
            return;
        }
        PMIX_BYTE_OBJECT_DESTRUCT(&payload);
        payload.bytes = (char *) plain;
        payload.size = plainlen;
    }
    PMIX_CONSTRUCT(&inner, pmix_buffer_t);
    PMIX_LOAD_BUFFER(pmix_globals.mypeer, &inner, payload.bytes, payload.size);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &inner, &flag, &cnt, PMIX_BYTE);
    while (PMIX_SUCCESS == rc) {
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &inner, &bo, &cnt, PMIX_BYTE_OBJECT);
        if (PMIX_SUCCESS != rc) {
            break;
        }
        ++d->nblobs;
        if (blob_has_key(&bo, DELKEY, true)) {
            d->saw_deletion = true;
        }
        if (NULL != d->key && blob_has_key(&bo, d->key, false)) {
            d->saw_key = true;
        }
        if (NULL != d->key) {
            blob_count_key(&bo, d);
        }
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    }
    PMIX_DESTRUCT(&inner);
}

static void check_deletion(int sd, short args, void *cbdata)
{
    delchk_t *d = (delchk_t *) cbdata;
    pmix_namespace_t *nptr, *ns;
    pmix_rank_info_t *rinfo;
    pmix_peer_t *peer = NULL;
    pmix_server_trkr_t *trk = NULL;
    pmix_server_caddy_t *cd;
    pmix_kval_t kvs;
    pmix_modex_entry_t *ment;
    pmix_value_t v;
    pmix_proc_t p;
    pmix_buffer_t buf;
    pmix_status_t rc;

    (void) sd;
    (void) args;

    d->status = PMIX_ERR_NOT_FOUND;

    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, DELNS)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || 0 == pmix_list_get_size(&nptr->ranks)) {
        goto done;
    }
    rinfo = (pmix_rank_info_t *) pmix_list_get_first(&nptr->ranks);

    /* publish a remote key for this rank, then delete it - which is what
     * pmix_server_commit does for a PMIX_DEL_REMOTE contribution */
    PMIX_LOAD_PROCID(&p, DELNS, rinfo->pname.rank);
    PMIX_VALUE_LOAD(&v, "doomed", PMIX_STRING);
    kvs.key = DELKEY;
    kvs.value = &v;
    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &p, PMIX_REMOTE, &kvs);
    if (PMIX_SUCCESS != rc) {
        PMIX_VALUE_DESTRUCT(&v);
        goto done;
    }
    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &p, PMIX_DEL_REMOTE, &kvs);
    PMIX_VALUE_DESTRUCT(&v);
    if (PMIX_SUCCESS != rc) {
        goto done;
    }
    /* and record the deletion on the rank's log, as pmix_server_commit
     * does - a tombstone: the key, marked deleted */
    ment = PMIX_NEW(pmix_modex_entry_t);
    ment->key = strdup(DELKEY);
    ment->deleted = true;
    ment->id = ++rinfo->modex_next_id;
    pmix_list_append(&rinfo->modex_log, &ment->super);
    ++rinfo->modex_ntomb;

    /* a peer for that rank, and a collecting tracker holding it */
    peer = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    PMIX_RETAIN(rinfo);
    peer->info = rinfo;

    trk = PMIX_NEW(pmix_server_trkr_t);
    trk->type = PMIX_FENCENB_CMD;
    trk->collect_type = PMIX_COLLECT_YES;
    trk->nlocal = 1;
    trk->def_complete = true;
    cd = PMIX_NEW(pmix_server_caddy_t);
    PMIX_RETAIN(peer);
    cd->peer = peer;
    pmix_list_append(&trk->local_cbs, &cd->super);

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    d->status = pmix_server_collect_data(trk, &buf);
    if (PMIX_SUCCESS == d->status) {
        inspect_bucket(&buf, d);
    }
    PMIX_DESTRUCT(&buf);

done:
    if (NULL != trk) {
        PMIX_RELEASE(trk);
    }
    if (NULL != peer) {
        PMIX_RELEASE(peer);
    }
    PMIX_WAKEUP_THREAD(&d->lock);
}

/* --------------------------------------------------------------------
 * A fence the host accepted but then failed must not count as sent.
 *
 * A collecting fence contributes only what each rank committed above its
 * mark for the participant set. The mark used to move as soon as the
 * host accepted the bucket - but a host can still end the collective
 * without delivering anything (PRRTE does, on a PMIX_TIMEOUT or a lost
 * participant), and then every later fence over the set skipped data
 * that no one ever received. The mark may move only on a successful
 * completion.
 *
 * Driven through pmix_server_fence with an accepting stub that keeps the
 * bucket, so it exercises the real call sites rather than the helper. */
#define MARKKEY1 "fence-ut.mark.first"
#define MARKKEY2 "fence-ut.mark.second"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *key;
    bool ok;
} logadd_t;

/* commit a value for our own rank as pmix_server_commit does: stored in
 * our datastore's remote table, and its key appended to the rank's modex
 * log */
static void add_log_entry(int sd, short args, void *cbdata)
{
    logadd_t *l = (logadd_t *) cbdata;
    pmix_rank_info_t *rinfo = pmix_globals.mypeer->info;
    pmix_modex_entry_t *ment;
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_status_t rc;
    uint32_t v = 42;

    (void) sd;
    (void) args;

    l->ok = false;
    if (NULL != rinfo) {
        PMIX_VALUE_LOAD(&val, &v, PMIX_UINT32);
        kv.key = (char *) l->key;
        kv.value = &val;
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, PMIX_REMOTE, &kv);
        if (PMIX_SUCCESS == rc) {
            ment = PMIX_NEW(pmix_modex_entry_t);
            ment->key = strdup(l->key);
            ment->id = ++rinfo->modex_next_id;
            pmix_list_append(&rinfo->modex_log, &ment->super);
            l->ok = true;
        }
    }
    PMIX_WAKEUP_THREAD(&l->lock);
}

static bool log_add(const char *key)
{
    logadd_t l;

    memset(&l, 0, sizeof(l));
    PMIX_CONSTRUCT_LOCK(&l.lock);
    l.key = key;
    PMIX_THREADSHIFT(&l, add_log_entry);
    PMIX_WAIT_THREAD(&l.lock);
    PMIX_DESTRUCT_LOCK(&l.lock);
    return l.ok;
}

/* does the bucket the stub last kept carry this key? */
static bool kept_bucket_has(const char *key)
{
    pmix_buffer_t buf;
    delchk_t d;
    char *copy;
    size_t n = fence_ndata;

    if (NULL == fence_data || 0 == n) {
        return false;
    }
    copy = (char *) malloc(n);
    if (NULL == copy) {
        return false;
    }
    memcpy(copy, fence_data, n);
    memset(&d, 0, sizeof(d));
    d.key = key;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    /* through a local: PMIX_LOAD_BUFFER clears the size it is handed */
    PMIX_LOAD_BUFFER(pmix_globals.mypeer, &buf, copy, n);
    inspect_bucket(&buf, &d);
    PMIX_DESTRUCT(&buf);
    return d.saw_key;
}

/* --------------------------------------------------------------------
 * A commit carries only keys a process may put.
 *
 * PMIx_Put drops the "pmix" prefix except for PMIX_QUALIFIED_VALUE
 * (pmix_key_may_be_put), and pmix_server_commit drops any other such key
 * a commit carries - from the store and from the modex log - while
 * storing the ordinary keys around it, in its own scope block and in
 * the others.
 *
 * The buffers are packed the way _commitfn packs them - per scope, the
 * scope and then a buffer of kvals - and handed to pmix_server_commit,
 * on the progress thread, with a peer for a registered rank. */
#define CMTNS "fence-commit-ns"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_buffer_t *buf;   /* the commit; NULL to only probe */
    const char **probe;   /* NULL-terminated keys to look for afterwards */
    pmix_status_t status;
    bool found[8];        /* each probe key: in the store */
    bool logged[8];       /*                 on the rank's modex log */
    int nlogged[8];       /*                 ...and how many times */
    size_t nlog;
    int ncommit;
    bool recvd;
} commitrun_t;

static pmix_peer_t *commit_peer = NULL;

static pmix_peer_t *get_commit_peer(void)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *rinfo;

    if (NULL != commit_peer) {
        return commit_peer;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, CMTNS)) {
            if (0 == pmix_list_get_size(&ns->ranks)) {
                return NULL;
            }
            /* a client that has not connected has no modules yet */
            if (NULL == ns->compat.bfrops) {
                memcpy(&ns->compat, &pmix_globals.mypeer->nptr->compat,
                       sizeof(pmix_personality_t));
            }
            rinfo = (pmix_rank_info_t *) pmix_list_get_first(&ns->ranks);
            commit_peer = PMIX_NEW(pmix_peer_t);
            PMIX_RETAIN(ns);
            commit_peer->nptr = ns;
            PMIX_RETAIN(rinfo);
            commit_peer->info = rinfo;
            memcpy(&commit_peer->proc_type, &pmix_globals.mypeer->proc_type,
                   sizeof(pmix_proc_type_t));
            return commit_peer;
        }
    }
    return NULL;
}

static void run_commit(int sd, short args, void *cbdata)
{
    commitrun_t *c = (commitrun_t *) cbdata;
    pmix_peer_t *peer;
    pmix_modex_entry_t *ment;
    pmix_proc_t p;
    pmix_cb_t cb;
    pmix_status_t rc;
    size_t n;

    (void) sd;
    (void) args;

    peer = get_commit_peer();
    if (NULL == peer) {
        c->status = PMIX_ERR_NOT_FOUND;
        PMIX_WAKEUP_THREAD(&c->lock);
        return;
    }
    if (NULL != c->buf) {
        c->status = pmix_server_commit(peer, c->buf);
    }
    PMIX_LOAD_PROCID(&p, CMTNS, peer->info->pname.rank);
    for (n = 0; NULL != c->probe && NULL != c->probe[n] && n < 8; n++) {
        PMIX_CONSTRUCT(&cb, pmix_cb_t);
        cb.proc = &p;
        cb.key = (char *) c->probe[n];
        cb.scope = PMIX_SCOPE_UNDEF;
        cb.copy = true;
        PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
        c->found[n] = (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
        cb.key = NULL;
        cb.proc = NULL;
        PMIX_DESTRUCT(&cb);
        PMIX_LIST_FOREACH (ment, &peer->info->modex_log, pmix_modex_entry_t) {
            /* a key, or a qualified value under PMIX_QUALIFIED_VALUE */
            const char *lk = (NULL != ment->key) ? ment->key
                             : (NULL != ment->kv) ? ment->kv->key : NULL;
            if (NULL != lk && 0 == strcmp(lk, c->probe[n])) {
                c->logged[n] = true;
                ++c->nlogged[n];
            }
        }
    }
    c->nlog = pmix_list_get_size(&peer->info->modex_log);
    c->ncommit = peer->commit_cnt;
    c->recvd = peer->info->modex_recvd;
    PMIX_WAKEUP_THREAD(&c->lock);
}

static void commit_run(commitrun_t *c, pmix_buffer_t *buf, const char **probe)
{
    memset(c, 0, sizeof(*c));
    c->buf = buf;
    c->probe = probe;
    PMIX_CONSTRUCT_LOCK(&c->lock);
    PMIX_THREADSHIFT(c, run_commit);
    PMIX_WAIT_THREAD(&c->lock);
    PMIX_DESTRUCT_LOCK(&c->lock);
}

/* append one scope block, as pack_commit_scope does */
static bool commit_block(pmix_buffer_t *msg, pmix_scope_t scope, pmix_kval_t *kvs, size_t n)
{
    pmix_buffer_t bkt;
    pmix_status_t rc;
    size_t i;

    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, msg, &scope, 1, PMIX_SCOPE);
    if (PMIX_SUCCESS != rc) {
        return false;
    }
    PMIX_CONSTRUCT(&bkt, pmix_buffer_t);
    for (i = 0; i < n; i++) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &bkt, &kvs[i], 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&bkt);
            return false;
        }
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, msg, &bkt, 1, PMIX_BUFFER);
    PMIX_DESTRUCT(&bkt);
    return PMIX_SUCCESS == rc;
}

/* --------------------------------------------------------------------
 * A key committed again replaces its log entry rather than adding one.
 *
 * Every commit used to append to the rank's modex log and nothing was
 * ever reclaimed, so a client re-committing one key grew this server
 * without limit. The log now keeps one entry per key - a commit, or a
 * delete, takes the key's old entry off and appends the new one - and
 * that has to stay sound for every participant set at once: a set that
 * was sent the old value and one that has never been sent anything must
 * both end up with the newest, and each fence carries the key once.
 *
 * Qualified values all travel under PMIX_QUALIFIED_VALUE, but each is a
 * value of its own, so two that differ must both stay on the log.
 *
 * Driven through pmix_server_commit and pmix_server_collect_data for the
 * committing rank, with trackers built on the progress thread. */
#define REPKEY "commit-ut.repeat"
#define OTHERNS "fence-commit-other"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    int width;          /* how many OTHERNS ranks the participant set adds */
    bool advance;       /* count the contribution as delivered */
    pmix_status_t status;
    delchk_t d;         /* what the bucket carried for REPKEY */
    bool have_data;     /* the connect/group contribution is not empty */
    char procval[64];   /* ...and REPKEY's value in it, if any */
    size_t nmarks;      /* participant-set marks the rank holds afterwards */
    const char *key;    /* the key to look for; NULL for REPKEY */
    size_t nlog;        /* entries on the rank's log afterwards */
    size_t ntomb;       /* ...of them tombstones */
    bool dropped;       /* the rank has dropped a tombstone */
    bool novalues;      /* no entry for a plain key holds a value, and
                         * every qualified value's entry does */
} collrun_t;

static void run_collect(int sd, short args, void *cbdata)
{
    collrun_t *c = (collrun_t *) cbdata;
    pmix_peer_t *peer;
    pmix_server_trkr_t *trk;
    pmix_server_caddy_t *cd;
    pmix_buffer_t buf;
    pmix_info_t xfer, *iptr;
    pmix_data_array_t *darray;
    size_t n;
    int w;

    (void) sd;
    (void) args;

    peer = get_commit_peer();
    if (NULL == peer) {
        c->status = PMIX_ERR_NOT_FOUND;
        PMIX_WAKEUP_THREAD(&c->lock);
        return;
    }
    trk = PMIX_NEW(pmix_server_trkr_t);
    trk->type = PMIX_FENCENB_CMD;
    trk->collect_type = PMIX_COLLECT_YES;
    trk->nlocal = 1;
    trk->def_complete = true;
    trk->npcs = 1 + c->width;
    trk->pcs = (pmix_proc_t *) calloc(trk->npcs, sizeof(pmix_proc_t));
    PMIX_LOAD_PROCID(&trk->pcs[0], CMTNS, 0);
    for (w = 0; w < c->width; w++) {
        PMIX_LOAD_PROCID(&trk->pcs[1 + w], OTHERNS, w);
    }
    cd = PMIX_NEW(pmix_server_caddy_t);
    PMIX_RETAIN(peer);
    cd->peer = peer;
    pmix_list_append(&trk->local_cbs, &cd->super);

    c->d.key = (NULL == c->key) ? REPKEY : c->key;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    c->status = pmix_server_collect_data(trk, &buf);
    if (PMIX_SUCCESS == c->status) {
        inspect_bucket(&buf, &c->d);
        if (c->advance) {
            pmix_server_modex_contributed(trk);
        }
    }
    PMIX_DESTRUCT(&buf);
    PMIX_RELEASE(trk);
    c->nmarks = pmix_list_get_size(&peer->info->modex_marks);
    c->nlog = pmix_list_get_size(&peer->info->modex_log);
    c->ntomb = peer->info->modex_ntomb;
    c->dropped = peer->info->modex_dropped;
    c->novalues = true;
    {
        pmix_modex_entry_t *e;
        PMIX_LIST_FOREACH (e, &peer->info->modex_log, pmix_modex_entry_t) {
            if ((NULL != e->key && NULL != e->kv) || (NULL == e->key && NULL == e->kv)) {
                c->novalues = false;
            }
        }
    }

    /* and what a connect would be handed for this rank */
    PMIX_INFO_CONSTRUCT(&xfer);
    if (PMIX_SUCCESS == pmix_server_build_proc_info(peer->info, false, &xfer, &c->have_data)
        && c->have_data && PMIX_DATA_ARRAY == xfer.value.type) {
        darray = xfer.value.data.darray;
        iptr = (pmix_info_t *) darray->array;
        for (n = 0; n < darray->size; n++) {
            if (PMIX_CHECK_KEY(&iptr[n], REPKEY) && PMIX_STRING == iptr[n].value.type) {
                snprintf(c->procval, sizeof(c->procval), "%s", iptr[n].value.data.string);
            }
        }
    }
    PMIX_INFO_DESTRUCT(&xfer);
    PMIX_WAKEUP_THREAD(&c->lock);
}

/* width 0 is the committing rank alone, and each step up is a different
 * participant set */
static void collect_run_key(collrun_t *c, int width, bool advance, const char *key)
{
    memset(c, 0, sizeof(*c));
    c->key = key;
    c->width = width;
    c->advance = advance;
    PMIX_CONSTRUCT_LOCK(&c->lock);
    PMIX_THREADSHIFT(c, run_collect);
    PMIX_WAIT_THREAD(&c->lock);
    PMIX_DESTRUCT_LOCK(&c->lock);
}

/* A fence over one set is packed, its mark is then pushed out by another
 * set before the fence completes, and only then does it complete. The
 * completion must not bring the mark back: the tombstones it held may
 * have gone with it, so the set has to start again from nothing. */
static pmix_server_trkr_t *collect_trk(pmix_peer_t *peer, int width)
{
    pmix_server_trkr_t *trk;
    pmix_server_caddy_t *cd;
    int w;

    trk = PMIX_NEW(pmix_server_trkr_t);
    trk->type = PMIX_FENCENB_CMD;
    trk->collect_type = PMIX_COLLECT_YES;
    trk->nlocal = 1;
    trk->def_complete = true;
    trk->npcs = 1 + width;
    trk->pcs = (pmix_proc_t *) calloc(trk->npcs, sizeof(pmix_proc_t));
    PMIX_LOAD_PROCID(&trk->pcs[0], CMTNS, 0);
    for (w = 0; w < width; w++) {
        PMIX_LOAD_PROCID(&trk->pcs[1 + w], OTHERNS, w);
    }
    cd = PMIX_NEW(pmix_server_caddy_t);
    PMIX_RETAIN(peer);
    cd->peer = peer;
    pmix_list_append(&trk->local_cbs, &cd->super);
    return trk;
}

static void run_evict_inflight(int sd, short args, void *cbdata)
{
    collrun_t *c = (collrun_t *) cbdata;
    pmix_server_trkr_t *first, *second;
    pmix_peer_t *peer;
    pmix_buffer_t buf;
    size_t cap0 = pmix_server_globals.max_modex_marks;

    (void) sd;
    (void) args;

    peer = get_commit_peer();
    if (NULL == peer) {
        c->status = PMIX_ERR_NOT_FOUND;
        PMIX_WAKEUP_THREAD(&c->lock);
        return;
    }
    first = collect_trk(peer, c->width);
    second = collect_trk(peer, c->width + 1);
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    c->status = pmix_server_collect_data(first, &buf);
    PMIX_DESTRUCT(&buf);
    /* the second set's mark pushes the first one's out */
    pmix_server_globals.max_modex_marks = 1;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    if (PMIX_SUCCESS == c->status) {
        c->status = pmix_server_collect_data(second, &buf);
    }
    PMIX_DESTRUCT(&buf);
    pmix_server_globals.max_modex_marks = cap0;
    /* and now the first fence completes */
    if (PMIX_SUCCESS == c->status) {
        pmix_server_modex_contributed(first);
    }
    PMIX_RELEASE(first);
    PMIX_RELEASE(second);
    PMIX_WAKEUP_THREAD(&c->lock);
}

static void evict_inflight_run(collrun_t *c, int width)
{
    memset(c, 0, sizeof(*c));
    c->width = width;
    PMIX_CONSTRUCT_LOCK(&c->lock);
    PMIX_THREADSHIFT(c, run_evict_inflight);
    PMIX_WAIT_THREAD(&c->lock);
    PMIX_DESTRUCT_LOCK(&c->lock);
}

/* the commit rank's tombstone count and log length; "clear" first drops
 * every mark it holds, as a rank that has never fenced would have none */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    bool clear;
    size_t ntomb;
    size_t nlog;
    size_t nmarks;
    bool dropped;
} rankstate_t;

static void run_rank_state(int sd, short args, void *cbdata)
{
    rankstate_t *r = (rankstate_t *) cbdata;
    pmix_peer_t *peer = get_commit_peer();

    (void) sd;
    (void) args;
    if (NULL != peer) {
        if (r->clear) {
            PMIX_LIST_DESTRUCT(&peer->info->modex_marks);
            PMIX_CONSTRUCT(&peer->info->modex_marks, pmix_list_t);
        }
        r->ntomb = peer->info->modex_ntomb;
        r->nlog = pmix_list_get_size(&peer->info->modex_log);
        r->nmarks = pmix_list_get_size(&peer->info->modex_marks);
        r->dropped = peer->info->modex_dropped;
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void rank_state(rankstate_t *r, bool clear)
{
    memset(r, 0, sizeof(*r));
    r->clear = clear;
    PMIX_CONSTRUCT_LOCK(&r->lock);
    PMIX_THREADSHIFT(r, run_rank_state);
    PMIX_WAIT_THREAD(&r->lock);
    PMIX_DESTRUCT_LOCK(&r->lock);
}

static void collect_run(collrun_t *c, int width, bool advance)
{
    collect_run_key(c, width, advance, NULL);
}

/* commit one key: a string value at PMIX_REMOTE, or - for a NULL value -
 * its deletion at PMIX_DEL_REMOTE, the way pack_delete_scope sends one */
static void commit_one(commitrun_t *c, const char *key, const char *val, const char **probe)
{
    pmix_buffer_t *msg;
    pmix_kval_t kv;
    pmix_value_t v;

    msg = PMIX_NEW(pmix_buffer_t);
    PMIX_VALUE_CONSTRUCT(&v);
    if (NULL != val) {
        PMIX_VALUE_LOAD(&v, val, PMIX_STRING);
    }
    kv.key = (char *) key;
    kv.value = &v;
    if (!commit_block(msg, (NULL == val) ? PMIX_DEL_REMOTE : PMIX_REMOTE, &kv, 1)) {
        memset(c, 0, sizeof(*c));
        c->status = PMIX_ERR_PACK_FAILURE;
    } else {
        commit_run(c, msg, probe);
    }
    PMIX_VALUE_DESTRUCT(&v);
    PMIX_RELEASE(msg);
}

/* commit one qualified value: "commit-ut.qv" = val, qualified by a
 * hostname */
static void commit_qualified(commitrun_t *c, const char *val, const char *host,
                             const char **probe)
{
    pmix_buffer_t *msg;
    pmix_kval_t kv;
    pmix_value_t v;
    pmix_info_t qual[2];
    pmix_data_array_t qarr;

    msg = PMIX_NEW(pmix_buffer_t);
    PMIX_INFO_LOAD(&qual[0], "commit-ut.qv", val, PMIX_STRING);
    PMIX_INFO_LOAD(&qual[1], PMIX_HOSTNAME, host, PMIX_STRING);
    PMIX_INFO_SET_QUALIFIER(&qual[1]);
    qarr.type = PMIX_INFO;
    qarr.size = 2;
    qarr.array = qual;
    PMIX_VALUE_CONSTRUCT(&v);
    v.type = PMIX_DATA_ARRAY;
    v.data.darray = &qarr;
    kv.key = PMIX_QUALIFIED_VALUE;
    kv.value = &v;
    if (!commit_block(msg, PMIX_REMOTE, &kv, 1)) {
        memset(c, 0, sizeof(*c));
        c->status = PMIX_ERR_PACK_FAILURE;
    } else {
        commit_run(c, msg, probe);
    }
    PMIX_INFO_DESTRUCT(&qual[0]);
    PMIX_INFO_DESTRUCT(&qual[1]);
    PMIX_RELEASE(msg);
}

/* one collecting fence over the same participant set each time, completed
 * by "the host" with the given status; returns the handler's status */
static pmix_status_t collecting_fence(pmix_status_t completion, bool *reached)
{
    pmix_buffer_t *reply;
    pmix_status_t rc;

    fence_calls = 0;
    fence_cbdata = NULL;
    rc = drive_fence(1, 1, 1, 1);
    progress_barrier();
    *reached = (PMIX_SUCCESS == rc && 1 == fence_calls && NULL != fence_cbdata);
    if (NULL != fence_cbdata) {
        fence_answer(completion, NULL, 0, fence_cbdata, NULL, NULL);
        progress_barrier();
    }
    while (NULL != (reply = take_queued_reply())) {
        PMIX_RELEASE(reply);
    }
    return rc;
}

/* --------------------------------------------------------------------
 * How a server stores a fence result (gds/hash).
 *
 * A result is built here exactly as pmix_server_collect_data builds a
 * contribution - [compressed][ [collect byte][rank blob]... ], each blob
 * [proc][flags][kval]... - and stored through our own module's
 * store_modex, on the progress thread. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_buffer_t *buf;
    const char *nspace;
    pmix_proc_t proc;     /* to read back */
    const char *key;
    pmix_status_t status;
    bool found;
    char val[64];
} storerun_t;

static bool build_result(pmix_buffer_t *out, const pmix_proc_t *proc, uint8_t flags,
                         const char **keys, const char **vals, size_t n)
{
    pmix_buffer_t blob, ranklevel, serverlevel;
    pmix_byte_object_t bo;
    pmix_kval_t kv;
    pmix_value_t v;
    pmix_proc_t p;
    pmix_status_t rc;
    uint8_t collect = PMIX_COLLECT_YES;
    bool compressed = false;
    size_t i;

    memcpy(&p, proc, sizeof(p));
    PMIX_CONSTRUCT(&blob, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &blob, &p, 1, PMIX_PROC);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &blob, &flags, 1, PMIX_UINT8);
    }
    for (i = 0; PMIX_SUCCESS == rc && i < n; i++) {
        if ('?' == keys[i][0]) {
            /* "?key": a qualified value under "key", PMIX_HOSTNAME = "hostR" */
            pmix_info_t q[2];
            pmix_data_array_t qa;

            PMIX_INFO_LOAD(&q[0], keys[i] + 1, vals[i], PMIX_STRING);
            PMIX_INFO_LOAD(&q[1], PMIX_HOSTNAME, "hostR", PMIX_STRING);
            PMIX_INFO_SET_QUALIFIER(&q[1]);
            qa.type = PMIX_INFO;
            qa.size = 2;
            qa.array = q;
            PMIX_VALUE_CONSTRUCT(&v);
            v.type = PMIX_DATA_ARRAY;
            v.data.darray = &qa;
            kv.key = PMIX_QUALIFIED_VALUE;
            kv.value = &v;
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &blob, &kv, 1, PMIX_KVAL);
            PMIX_INFO_DESTRUCT(&q[0]);
            PMIX_INFO_DESTRUCT(&q[1]);
            continue;
        }
        /* a NULL value is a tombstone */
        if (NULL == vals[i]) {
            PMIX_VALUE_CONSTRUCT(&v);
        } else {
            PMIX_VALUE_LOAD(&v, vals[i], PMIX_STRING);
        }
        kv.key = (char *) keys[i];
        kv.value = &v;
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &blob, &kv, 1, PMIX_KVAL);
        PMIX_VALUE_DESTRUCT(&v);
    }
    PMIX_CONSTRUCT(&ranklevel, pmix_buffer_t);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &collect, 1, PMIX_BYTE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_UNLOAD_BUFFER(&blob, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    }
    PMIX_DESTRUCT(&blob);
    PMIX_CONSTRUCT(&serverlevel, pmix_buffer_t);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &compressed, 1, PMIX_BOOL);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_UNLOAD_BUFFER(&ranklevel, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    }
    PMIX_DESTRUCT(&ranklevel);
    if (PMIX_SUCCESS == rc) {
        PMIX_UNLOAD_BUFFER(&serverlevel, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, out, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    }
    PMIX_DESTRUCT(&serverlevel);
    return PMIX_SUCCESS == rc;
}

static void run_store(int sd, short args, void *cbdata)
{
    storerun_t *s = (storerun_t *) cbdata;
    pmix_server_trkr_t *trk;
    pmix_kval_t *kv;
    pmix_cb_t cb;
    pmix_status_t rc;

    (void) sd;
    (void) args;

    if (NULL != s->buf) {
        trk = PMIX_NEW(pmix_server_trkr_t);
        trk->collect_type = PMIX_COLLECT_YES;
        PMIX_GDS_STORE_MODEX(s->status, pmix_globals.mypeer, s->nspace, s->buf, trk);
        PMIX_RELEASE(trk);
    }
    /* and read the key back from our own remote table */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &s->proc;
    cb.key = (char *) s->key;
    cb.scope = PMIX_REMOTE;
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    s->found = false;
    s->val[0] = '\0';
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
            if (NULL != kv->value && PMIX_STRING == kv->value->type) {
                s->found = true;
                snprintf(s->val, sizeof(s->val), "%s", kv->value->data.string);
            }
        }
    }
    cb.proc = NULL;
    cb.key = NULL;
    PMIX_DESTRUCT(&cb);
    PMIX_WAKEUP_THREAD(&s->lock);
}

/* store "n" keys for "proc" as one fence result with "flags" (NULL keys:
 * store nothing), then read "key" back */
static void store_result(storerun_t *s, const pmix_proc_t *proc, uint8_t flags,
                         const char **keys, const char **vals, size_t n, const char *key)
{
    pmix_buffer_t *buf = NULL;

    memset(s, 0, sizeof(*s));
    if (NULL != keys) {
        buf = PMIX_NEW(pmix_buffer_t);
        if (!build_result(buf, proc, flags, keys, vals, n)) {
            PMIX_RELEASE(buf);
            s->status = PMIX_ERR_PACK_FAILURE;
            return;
        }
    }
    s->buf = buf;
    s->nspace = proc->nspace;
    memcpy(&s->proc, proc, sizeof(s->proc));
    s->key = key;
    PMIX_CONSTRUCT_LOCK(&s->lock);
    PMIX_THREADSHIFT(s, run_store);
    PMIX_WAIT_THREAD(&s->lock);
    PMIX_DESTRUCT_LOCK(&s->lock);
    if (NULL != buf) {
        PMIX_RELEASE(buf);
    }
}

/* Put one value for a process straight into our own datastore's remote
 * table, or read one back - plain, or qualified by PMIX_HOSTNAME = "host" */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_proc_t proc;
    const char *key;
    const char *val;   /* NULL: read */
    const char *host;  /* NULL: unqualified */
    pmix_status_t status;
    bool found;
    char got[64];
} kvrun_t;

static void run_kv(int sd, short args, void *cbdata)
{
    kvrun_t *k = (kvrun_t *) cbdata;
    pmix_info_t qual[2];
    pmix_data_array_t qarr;
    pmix_value_t v;
    pmix_kval_t kv, *kp;
    pmix_cb_t cb;

    (void) sd;
    (void) args;

    if (NULL != k->val) {
        if (NULL == k->host) {
            PMIX_VALUE_LOAD(&v, k->val, PMIX_STRING);
            kv.key = (char *) k->key;
            kv.value = &v;
            PMIX_GDS_STORE_KV(k->status, pmix_globals.mypeer, &k->proc, PMIX_REMOTE, &kv);
            PMIX_VALUE_DESTRUCT(&v);
        } else {
            PMIX_INFO_LOAD(&qual[0], k->key, k->val, PMIX_STRING);
            PMIX_INFO_LOAD(&qual[1], PMIX_HOSTNAME, k->host, PMIX_STRING);
            PMIX_INFO_SET_QUALIFIER(&qual[1]);
            qarr.type = PMIX_INFO;
            qarr.size = 2;
            qarr.array = qual;
            PMIX_VALUE_CONSTRUCT(&v);
            v.type = PMIX_DATA_ARRAY;
            v.data.darray = &qarr;
            kv.key = PMIX_QUALIFIED_VALUE;
            kv.value = &v;
            PMIX_GDS_STORE_KV(k->status, pmix_globals.mypeer, &k->proc, PMIX_REMOTE, &kv);
            PMIX_INFO_DESTRUCT(&qual[0]);
            PMIX_INFO_DESTRUCT(&qual[1]);
        }
        PMIX_WAKEUP_THREAD(&k->lock);
        return;
    }
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &k->proc;
    cb.key = (char *) k->key;
    cb.scope = PMIX_REMOTE;
    cb.copy = true;
    if (NULL != k->host) {
        PMIX_INFO_LOAD(&qual[0], PMIX_HOSTNAME, k->host, PMIX_STRING);
        PMIX_INFO_SET_QUALIFIER(&qual[0]);
        cb.info = qual;
        cb.ninfo = 1;
    }
    PMIX_GDS_FETCH_KV(k->status, pmix_globals.mypeer, &cb);
    k->found = false;
    if (PMIX_SUCCESS == k->status) {
        PMIX_LIST_FOREACH (kp, &cb.kvs, pmix_kval_t) {
            pmix_value_t *vp = kp->value;
            /* a qualified value comes back as PMIX_QUALIFIED_VALUE, the
             * value itself first in its array */
            if (NULL != vp && PMIX_DATA_ARRAY == vp->type && NULL != vp->data.darray &&
                PMIX_INFO == vp->data.darray->type && 0 < vp->data.darray->size) {
                vp = &((pmix_info_t *) vp->data.darray->array)[0].value;
            }
            if (NULL != vp && PMIX_STRING == vp->type) {
                k->found = true;
                snprintf(k->got, sizeof(k->got), "%s", vp->data.string);
            }
        }
    }
    if (NULL != k->host) {
        PMIX_INFO_DESTRUCT(&qual[0]);
    }
    cb.info = NULL;
    cb.ninfo = 0;
    cb.proc = NULL;
    cb.key = NULL;
    PMIX_DESTRUCT(&cb);
    PMIX_WAKEUP_THREAD(&k->lock);
}

static void kv_run(kvrun_t *k, const pmix_proc_t *proc, const char *key, const char *val,
                   const char *host)
{
    memset(k, 0, sizeof(*k));
    memcpy(&k->proc, proc, sizeof(k->proc));
    k->key = key;
    k->val = val;
    k->host = host;
    PMIX_CONSTRUCT_LOCK(&k->lock);
    PMIX_THREADSHIFT(k, run_kv);
    PMIX_WAIT_THREAD(&k->lock);
    PMIX_DESTRUCT_LOCK(&k->lock);
}

/* --------------------------------------------------------------------
 * A contribution sends a value the local chain holds alone.
 *
 * For a namespace served by gds/shmem3, a fence publishes what its local
 * clients committed at PMIX_LOCAL and PMIX_GLOBAL into a local generation
 * and drops it from our own store, which reads it from the chain from
 * then on. A contribution to the next fence, connect or group reads a
 * rank's values for other nodes - its PMIX_REMOTE and PMIX_GLOBAL ones -
 * and must still find the PMIX_GLOBAL ones; one it could not find would
 * be sent as deleted.
 *
 * Driven through pmix_server_commit, PMIX_GDS_BUILD_LOCAL and
 * pmix_server_collect_data, on the progress thread. Linux only: shmem3
 * is not built elsewhere.
 * -------------------------------------------------------------------- */
#define SHNS "fence-shmem3-ns"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    int step;             /* 0: set up and commit; 1: collect */
    int nbulk;            /* step 0: how many more PMIX_GLOBAL keys */
    const char *dkey;     /* step 0: delete this key instead */
    pmix_scope_t dscope;  /* ...at this scope */
    const char *key;      /* step 1: the key to look for */
    bool skip;
    pmix_status_t status;
    bool hash_global;     /* step 0: our store still holds sh.g at PMIX_GLOBAL */
    delchk_t d;
} shrun_t;

static pmix_peer_t *sh_peer = NULL;

static void run_shmem3(int sd, short args, void *cbdata)
{
    shrun_t *c = (shrun_t *) cbdata;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_rank_info_t *rinfo;
    pmix_info_t dir;
    pmix_gds_base_module_t *mod;
    pmix_buffer_t *msg, *reply, buf;
    pmix_kval_t kvs[3];
    pmix_value_t v[3];
    pmix_proc_t p;
    pmix_cb_t cb;
    char key[64];
    int i;

    (void) sd;
    (void) args;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, SHNS)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || 0 == pmix_list_get_size(&nptr->ranks)) {
        c->status = PMIX_ERR_NOT_FOUND;
        goto done;
    }
    PMIX_LOAD_PROCID(&p, SHNS, 0);

    if (0 == c->step) {
        if (NULL == sh_peer) {
            PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
            mod = pmix_gds_base_assign_module(&dir, 1);
            PMIX_INFO_DESTRUCT(&dir);
            if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
                c->skip = true;
                goto done;
            }
            /* what a client's connection would have given the namespace */
            memcpy(&nptr->compat, &pmix_globals.mypeer->nptr->compat,
                   sizeof(pmix_personality_t));
            nptr->compat.gds = mod;
            rinfo = (pmix_rank_info_t *) pmix_list_get_first(&nptr->ranks);
            sh_peer = PMIX_NEW(pmix_peer_t);
            PMIX_RETAIN(nptr);
            sh_peer->nptr = nptr;
            PMIX_RETAIN(rinfo);
            sh_peer->info = rinfo;
            memcpy(&sh_peer->proc_type, &pmix_globals.mypeer->proc_type,
                   sizeof(pmix_proc_type_t));
            reply = PMIX_NEW(pmix_buffer_t);
            PMIX_GDS_REGISTER_JOB_INFO(c->status, sh_peer, reply);
            PMIX_RELEASE(reply);
            if (PMIX_SUCCESS != c->status) {
                goto done;
            }
        }
        msg = PMIX_NEW(pmix_buffer_t);
        if (NULL != c->dkey) {
            /* a delete carries an empty value, as pack_delete_scope
             * sends it */
            PMIX_VALUE_CONSTRUCT(&v[0]);
            kvs[0].key = (char *) c->dkey;
            kvs[0].value = &v[0];
            if (!commit_block(msg, c->dscope, &kvs[0], 1)) {
                c->status = PMIX_ERR_PACK_FAILURE;
            }
        } else if (0 == c->nbulk) {
            PMIX_VALUE_LOAD(&v[0], "gv", PMIX_STRING);
            kvs[0].key = (char *) "sh.g";
            kvs[0].value = &v[0];
            PMIX_VALUE_LOAD(&v[1], "lv", PMIX_STRING);
            kvs[1].key = (char *) "sh.l";
            kvs[1].value = &v[1];
            PMIX_VALUE_LOAD(&v[2], "rv", PMIX_STRING);
            kvs[2].key = (char *) "sh.r";
            kvs[2].value = &v[2];
            if (!commit_block(msg, PMIX_GLOBAL, &kvs[0], 1) ||
                !commit_block(msg, PMIX_LOCAL, &kvs[1], 1) ||
                !commit_block(msg, PMIX_REMOTE, &kvs[2], 1)) {
                c->status = PMIX_ERR_PACK_FAILURE;
            }
            for (i = 0; i < 3; i++) {
                PMIX_VALUE_DESTRUCT(&v[i]);
            }
        } else {
            for (i = 0; i < c->nbulk && PMIX_SUCCESS == c->status; i++) {
                snprintf(key, sizeof(key), "sh.b%d", i);
                PMIX_VALUE_LOAD(&v[0], key, PMIX_STRING);
                kvs[0].key = key;
                kvs[0].value = &v[0];
                if (!commit_block(msg, PMIX_GLOBAL, &kvs[0], 1)) {
                    c->status = PMIX_ERR_PACK_FAILURE;
                }
                PMIX_VALUE_DESTRUCT(&v[0]);
            }
        }
        if (PMIX_SUCCESS == c->status) {
            c->status = pmix_server_commit(sh_peer, msg);
        }
        PMIX_RELEASE(msg);
        if (PMIX_SUCCESS == c->status) {
            PMIX_GDS_BUILD_LOCAL(c->status, nptr);
        }
        PMIX_CONSTRUCT(&cb, pmix_cb_t);
        cb.proc = &p;
        cb.key = (char *) "sh.g";
        cb.scope = PMIX_GLOBAL;
        cb.scope_exact = true;
        cb.copy = true;
        PMIX_GDS_FETCH_KV(c->d.status, pmix_globals.mypeer, &cb);
        c->hash_global = (PMIX_SUCCESS == c->d.status && 0 < pmix_list_get_size(&cb.kvs));
        cb.key = NULL;
        cb.proc = NULL;
        PMIX_DESTRUCT(&cb);
        goto done;
    }

    /* a fence whose participants include a rank on another node */
    {
        pmix_server_trkr_t *trk;
        pmix_server_caddy_t *cd;

        trk = PMIX_NEW(pmix_server_trkr_t);
        trk->type = PMIX_FENCENB_CMD;
        trk->collect_type = PMIX_COLLECT_YES;
        trk->nlocal = 1;
        trk->def_complete = true;
        trk->npcs = 2;
        trk->pcs = (pmix_proc_t *) calloc(trk->npcs, sizeof(pmix_proc_t));
        PMIX_LOAD_PROCID(&trk->pcs[0], SHNS, 0);
        PMIX_LOAD_PROCID(&trk->pcs[1], OTHERNS, 0);
        cd = PMIX_NEW(pmix_server_caddy_t);
        PMIX_RETAIN(sh_peer);
        cd->peer = sh_peer;
        pmix_list_append(&trk->local_cbs, &cd->super);
        c->d.key = c->key;
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        c->status = pmix_server_collect_data(trk, &buf);
        if (PMIX_SUCCESS == c->status) {
            inspect_bucket(&buf, &c->d);
        }
        PMIX_DESTRUCT(&buf);
        PMIX_RELEASE(trk);
    }

done:
    PMIX_WAKEUP_THREAD(&c->lock);
}

static void shmem3_delete(shrun_t *c, const char *key, pmix_scope_t scope)
{
    memset(c, 0, sizeof(*c));
    c->dkey = key;
    c->dscope = scope;
    PMIX_CONSTRUCT_LOCK(&c->lock);
    PMIX_THREADSHIFT(c, run_shmem3);
    PMIX_WAIT_THREAD(&c->lock);
    PMIX_DESTRUCT_LOCK(&c->lock);
}

static void shmem3_run(shrun_t *c, int step, int nbulk, const char *key)
{
    memset(c, 0, sizeof(*c));
    c->step = step;
    c->nbulk = nbulk;
    c->key = key;
    PMIX_CONSTRUCT_LOCK(&c->lock);
    PMIX_THREADSHIFT(c, run_shmem3);
    PMIX_WAIT_THREAD(&c->lock);
    PMIX_DESTRUCT_LOCK(&c->lock);
}

static void test_shmem3_contribution(void)
{
    pmix_proc_t pr;
    pmix_nspace_t ns;
    pmix_info_t info[3];
    uint32_t one = 1;
    char *nodemap = NULL;
    shrun_t c;

    fprintf(stdout, "\n-- a contribution sends a value the local chain holds alone --\n");

    if (0 > asprintf(&nodemap, "%s", pmix_globals.hostname)) {
        return;
    }
    PMIX_LOAD_PROCID(&pr, SHNS, 0);
    PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &one, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, "0", PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, SHNS);
    PMIx_server_register_nspace(ns, 1, info, 3, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    free(nodemap);
    progress_barrier();

    shmem3_run(&c, 0, 0, NULL);
    if (c.skip) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        goto cleanup;
    }
    report("a commit to a shmem3 namespace is published", PMIX_SUCCESS == c.status);
    report("...and its PMIX_GLOBAL value leaves our own store", !c.hash_global);

    shmem3_run(&c, 1, 0, "sh.g");
    report("a contribution sends the PMIX_GLOBAL value, not a deletion",
           PMIX_SUCCESS == c.status && 1 == c.d.nkey && !c.d.last_undef &&
           0 == strcmp(c.d.lastval, "gv"));
    shmem3_run(&c, 1, 0, "sh.r");
    report("...and the PMIX_REMOTE one",
           PMIX_SUCCESS == c.status && 1 == c.d.nkey && 0 == strcmp(c.d.lastval, "rv"));
    shmem3_run(&c, 1, 0, "sh.l");
    report("...and not the PMIX_LOCAL one", PMIX_SUCCESS == c.status && 0 == c.d.nkey);

    /* enough entries that the contribution reads them in one fetch */
    shmem3_run(&c, 0, 20, NULL);
    report("twenty more PMIX_GLOBAL values are published", PMIX_SUCCESS == c.status);
    shmem3_run(&c, 1, 0, "sh.b7");
    report("a contribution read in one fetch sends a published PMIX_GLOBAL value",
           PMIX_SUCCESS == c.status && 1 == c.d.nkey && !c.d.last_undef &&
           0 == strcmp(c.d.lastval, "sh.b7"));

    /* deletes, as a client sends them, of published PMIX_GLOBAL values */
    shmem3_delete(&c, "sh.b3", PMIX_DEL_LOCAL);
    report("a PMIX_DEL_LOCAL of a published PMIX_GLOBAL value commits", PMIX_SUCCESS == c.status);
    shmem3_run(&c, 1, 0, "sh.b3");
    report("...and a contribution still sends the value, which other nodes keep",
           PMIX_SUCCESS == c.status && 1 == c.d.nkey && !c.d.last_undef &&
           0 == strcmp(c.d.lastval, "sh.b3"));
    shmem3_delete(&c, "sh.b4", PMIX_DEL_REMOTE);
    report("a PMIX_DEL_REMOTE of a published PMIX_GLOBAL value commits", PMIX_SUCCESS == c.status);
    shmem3_run(&c, 1, 0, "sh.b4");
    report("...and a contribution sends it as deleted",
           PMIX_SUCCESS == c.status && 1 == c.d.nkey && c.d.last_undef);

cleanup:
    if (NULL != sh_peer) {
        PMIX_RELEASE(sh_peer);
        sh_peer = NULL;
    }
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    progress_barrier();
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_fence: server-side fence handler unit tests\n");

    mymodule.fence_nb = stub_fence_nb;

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* --- an info count that cannot survive the round trip --- *
     * SIZE_MAX wraps "ninf + 2" to 1: the array is allocated with room
     * for one element and the seeds are then written at info[0] and
     * info[SIZE_MAX]. Against an unfixed library this is where the
     * program dies. */
    rc = drive_fence(1, 1, SIZE_MAX, 0);
    report("fence rejects an info count of SIZE_MAX", PMIX_ERR_BAD_PARAM == rc);

    /* the same class one step away from the wrap: a count that truncates
     * to a negative int32_t, which is what the sibling handlers screen */
    rc = drive_fence(1, 1, (size_t) 0x80000000ULL, 0);
    report("fence rejects an info count that truncates negative",
           PMIX_ERR_BAD_PARAM == rc);

    /* --- a proc count that cannot survive the round trip --- */
    rc = drive_fence((size_t) 1 << 40, 1, 0, 0);
    report("fence rejects an oversized proc count", PMIX_ERR_BAD_PARAM == rc);

    /* zero procs was always refused - the client has to name at least
     * its own namespace */
    rc = drive_fence(0, 0, 0, 0);
    report("fence rejects a zero proc count", PMIX_ERR_BAD_PARAM == rc);

    /* --- arrays shorter than the counts that introduced them --- *
     * The unpack refuses a count that differs from the one packed, so a
     * trailing proc left as PMIX_PROC_CREATE made it - an empty nspace,
     * which PMIX_CHECK_NSPACE reads as a wildcard - never reaches the
     * tracker. The handler used to read the count back to catch this. */
    fence_fired = false;
    rc = drive_fence(3, 1, 0, 0);
    progress_barrier();
    report("fence rejects a proc array shorter than its count",
           PMIX_ERR_UNPACK_FAILURE == rc && !fence_fired);
    rc = drive_fence(1, 1, 3, 1);
    progress_barrier();
    report("fence rejects an info array shorter than its count",
           PMIX_ERR_UNPACK_FAILURE == rc && !fence_fired);

    progress_barrier();

    /* --- a well-formed fence still reaches the host --- *
     * one proc, one directive. The handler seeds two more slots, and the
     * order of those two is what its own completion arms read back
     * positionally. */
    fence_fired = false;
    rc = drive_fence(1, 1, 1, 1);
    progress_barrier();
    report("well-formed fence reaches the host", fence_fired);
    report("host is handed the caller's procs", 1 == fence_nprocs);
    /* the directive, the participants (pmix_server_set_participants), then
     * the two seeded slots */
    report("host is handed the directives, the participants and two seeded slots",
           4 == fence_ninfo);
    report("...the participants naming the one caller", fence_part_self);
    report("PMIX_LOCAL_COLLECTIVE_STATUS is the last slot", fence_status_last);
    report("PMIX_SORTED_PROC_ARRAY sits just ahead of it", fence_sorted_next_to_last);
    /* the stub declined, so the handler must have handed the caddy back
     * to the switchyard rather than keeping it */
    report("a declining host leaves the caddy to the switchyard",
           PMIX_ERR_NOT_SUPPORTED == rc);

    /* nothing may be left parked on the collectives list */
    report("no tracker is left behind",
           0 == pmix_list_get_size(&pmix_server_globals.collectives));

    /* --- a fence names no requester --- *
     * a PMIX_USERID or PMIX_GRPID a participant sends is not passed up,
     * and the seeded slots still close the array */
    fence_fired = false;
    fence_ninfo = 0;
    fence_status_last = false;
    fence_has_id = true;
    pack_ids = true;
    rc = drive_fence(1, 1, 4, 4);
    pack_ids = false;
    progress_barrier();
    report("a fence carrying an identity reaches the host", fence_fired);
    report("the participant's PMIX_USERID and PMIX_GRPID are not passed up", !fence_has_id);
    report("nor its PMIX_LOCAL_COLLECTIVE_STATUS, only the server's", 1 == fence_nstatus);
    report("the rest of its directives, the participants and the two seeded slots are",
           4 == fence_ninfo);
    report("PMIX_LOCAL_COLLECTIVE_STATUS is still the last slot",
           fence_status_last && fence_sorted_next_to_last);
    report("no tracker is left behind",
           0 == pmix_list_get_size(&pmix_server_globals.collectives));

    /* --- the completion answers every participant with the collective's
     *     own status --- *
     * Two participants, and a fence the host failed. Against an unfixed
     * library the first reply carries PMIX_ERR_TIMEOUT and the second
     * carries PMIX_SUCCESS, because PMIX_GDS_MARK_MODEX_COMPLETE
     * overwrote the status local after the first was packed. */
    {
        trkbuild_t b;
        pmix_status_t st1, st2;

        memset(&b, 0, sizeof(b));
        PMIX_CONSTRUCT_LOCK(&b.lock);
        b.nparticipants = 2;
        PMIX_THREADSHIFT(&b, build_tracker);
        PMIX_WAIT_THREAD(&b.lock);
        PMIX_DESTRUCT_LOCK(&b.lock);

        report("a two-participant tracker was built", NULL != b.trk);
        if (NULL != b.trk) {
            /* drain anything an earlier case may have left queued */
            while (NULL != take_queued_reply()) {
                continue;
            }
            pmix_server_modex_cbfunc(PMIX_ERR_TIMEOUT, NULL, 0, b.trk, NULL, NULL);
            progress_barrier();

            st1 = next_reply_status();
            st2 = next_reply_status();
            report("the first participant is told the fence failed",
                   PMIX_ERR_TIMEOUT == st1);
            report("the second participant is told the same thing",
                   PMIX_ERR_TIMEOUT == st2);
            report("the completion leaves no tracker behind",
                   0 == pmix_list_get_size(&pmix_server_globals.collectives));
        }
    }

    /* --- a participant whose result cannot be described is told so --- *
     * The datastore fails to add what a participant needs to read the
     * collected data (gds/shmem3 does when it cannot duplicate a segment's
     * descriptor). Each participant is still answered - with that error -
     * rather than left waiting in PMIx_Fence for good. */
    {
        trkbuild_t b;
        pmix_status_t st1, st2;
        pmix_gds_base_module_t *orig = standin()->nptr->compat.gds, *failing;

        failing = (pmix_gds_base_module_t *) malloc(sizeof(*failing));
        memcpy(failing, orig, sizeof(*failing));
        failing->mark_modex_complete = fail_mark_modex_complete;
        standin()->nptr->compat.gds = failing;

        memset(&b, 0, sizeof(b));
        PMIX_CONSTRUCT_LOCK(&b.lock);
        b.nparticipants = 2;
        PMIX_THREADSHIFT(&b, build_tracker);
        PMIX_WAIT_THREAD(&b.lock);
        PMIX_DESTRUCT_LOCK(&b.lock);

        report("a two-participant tracker was built", NULL != b.trk);
        if (NULL != b.trk) {
            while (NULL != take_queued_reply()) {
                continue;
            }
            pmix_server_modex_cbfunc(PMIX_SUCCESS, NULL, 0, b.trk, NULL, NULL);
            progress_barrier();

            st1 = next_reply_status();
            st2 = next_reply_status();
            report("a participant the datastore cannot describe the data to is told why",
                   PMIX_ERR_OUT_OF_RESOURCE == st1);
            report("...and so is the next", PMIX_ERR_OUT_OF_RESOURCE == st2);
        }
        standin()->nptr->compat.gds = orig;
        free(failing);
    }

    /* --- a registration updates each pending tracker independently --- *
     * Three namespaces: A fully registered up front, B registered only
     * after the trackers exist, and C known (a client was registered for
     * it) but whose nspace never is. Three trackers, in list order:
     *
     *   acc   {A wildcard, B wildcard} - new_tracker counts A only
     *   bad   {C wildcard}             - can never be fully defined
     *   carry {B wildcard}             - defined the moment B registers
     *
     * Registering B must take acc's count to A+B rather than replacing it
     * with B, and must judge carry on carry's own namespaces rather than
     * on the flag bad just cleared. */
    {
        regtrk_t r;
        pmix_proc_t pr;
        pmix_nspace_t ns;

        PMIX_LOAD_PROCID(&pr, "regnsA", 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_PROCID(&pr, "regnsA", 1);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_NSPACE(ns, "regnsA");
        PMIx_server_register_nspace(ns, 2, js_info(2), 1, NULL, NULL);

        PMIX_LOAD_PROCID(&pr, "regnsB", 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_PROCID(&pr, "regnsB", 1);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_PROCID(&pr, "regnsC", 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);

        memset(&r, 0, sizeof(r));
        PMIX_CONSTRUCT_LOCK(&r.lock);
        PMIX_THREADSHIFT(&r, build_reg_trackers);
        PMIX_WAIT_THREAD(&r.lock);
        PMIX_DESTRUCT_LOCK(&r.lock);

        report("three pending trackers were built",
               NULL != r.acc && NULL != r.bad && NULL != r.carry);
        if (NULL != r.acc && NULL != r.bad && NULL != r.carry) {
            report("only the registered namespace is counted to start",
                   2 == r.acc->nlocal);

            PMIX_LOAD_NSPACE(ns, "regnsB");
            PMIx_server_register_nspace(ns, 2, js_info(2), 1, NULL, NULL);
            progress_barrier();

            report("registering the second namespace adds to the count",
                   4 == r.acc->nlocal);
            report("a tracker naming an unregistered namespace stays undefined",
                   !r.bad->def_complete);
            report("a later tracker is judged on its own namespaces",
                   r.carry->def_complete);

            PMIX_CONSTRUCT_LOCK(&r.lock);
            PMIX_THREADSHIFT(&r, drop_reg_trackers);
            PMIX_WAIT_THREAD(&r.lock);
            PMIX_DESTRUCT_LOCK(&r.lock);
        }
    }

    /* --- a member named twice is still one contribution --- *
     * regnsA has two local procs, ranks 0 and 1, both registered above. */
    {
        pmix_proc_t pr[4];

        PMIX_LOAD_PROCID(&pr[0], "regnsA", 0);
        PMIX_LOAD_PROCID(&pr[1], "regnsA", 0);
        PMIX_LOAD_PROCID(&pr[2], "regnsA", 1);
        PMIX_LOAD_PROCID(&pr[3], "regnsA", 1);
        report("each member listed twice is counted once",
               dup_tracker_counts(pr, 4, 2));
        report("one member listed twice is one participant",
               dup_tracker_counts(pr, 2, 1));

        PMIX_LOAD_PROCID(&pr[0], "regnsA", 1);
        PMIX_LOAD_PROCID(&pr[1], "regnsA", PMIX_RANK_WILDCARD);
        report("a rank named beside its namespace's wildcard adds nothing",
               dup_tracker_counts(pr, 2, 2));
        report("no tracker is left behind by the repeated lists",
               0 == pmix_list_get_size(&pmix_server_globals.collectives));
    }

    /* the collective timeout must not outlive its tracker */
    {
        timerdrop_t t;

        memset(&t, 0, sizeof(t));
        PMIX_CONSTRUCT_LOCK(&t.lock);
        PMIX_THREADSHIFT(&t, drop_armed_tracker);
        PMIX_WAIT_THREAD(&t.lock);
        PMIX_DESTRUCT_LOCK(&t.lock);

        report("a collective timeout is armed on the tracker", t.armed);
        report("releasing the tracker deletes its armed timeout",
               t.armed && t.added_after == t.added_before - 1);
    }

    /* --- a deletion is announced even when nothing else is left --- */
    {
        delchk_t d;
        pmix_proc_t pr;
        pmix_nspace_t ns;

        PMIX_LOAD_PROCID(&pr, DELNS, 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_NSPACE(ns, DELNS);
        PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
        progress_barrier();

        memset(&d, 0, sizeof(d));
        PMIX_CONSTRUCT_LOCK(&d.lock);
        PMIX_THREADSHIFT(&d, check_deletion);
        PMIX_WAIT_THREAD(&d.lock);
        PMIX_DESTRUCT_LOCK(&d.lock);

        report("the collection succeeds with only a deletion to report",
               PMIX_SUCCESS == d.status);
        report("a rank with only a deletion still contributes a blob",
               1 == d.nblobs);
        report("the blob carries the deletion",
               d.saw_deletion);
    }

    /* --- a tracker the host already owns is not handed up twice ---
     *
     * pmix_server_get_tracker matches on the participant set, so a second
     * contribution over the same set - a fork/exec'd clone of a rank that
     * already called in, or a second PMIx_Fence_nb issued before the
     * first resolved - is given the tracker that is still in flight.
     * pmix_server_trk_complete says "complete" again, and the handler
     * used to hand the host that same tracker pointer a second time. The
     * host then holds two operations against one cbdata: the first
     * completion answers every participant, unlinks the tracker and frees
     * it, and the second runs pmix_server_modex_cbfunc on freed memory.
     *
     * The accepting stub is what makes the state reachable - a declining
     * host tears the tracker down on the spot. */
    {
        pmix_status_t rc2;
        pmix_buffer_t *reply;

        fence_accept = true;
        fence_calls = 0;
        fence_cbdata = NULL;

        rc = drive_fence(1, 1, 1, 1);
        progress_barrier();
        report("a fence the host accepts reaches it once",
               PMIX_SUCCESS == rc && 1 == fence_calls);

        /* the same participant set again, while the host still owns it */
        rc2 = drive_fence(1, 1, 1, 1);
        progress_barrier();
        report("a second contribution does not hand the host the tracker again",
               1 == fence_calls);
        report("the late contribution is accepted and parked",
               PMIX_SUCCESS == rc2);

        /* resolve it once, which is all the host was ever asked for, and
         * let the completion answer both caddies and free the tracker */
        if (NULL != fence_cbdata) {
            fence_answer(PMIX_SUCCESS, NULL, 0, fence_cbdata, NULL, NULL);
            progress_barrier();
        }
        /* drain what the completion queued for our socket-less peer */
        while (NULL != (reply = take_queued_reply())) {
            PMIX_RELEASE(reply);
        }
        fence_accept = false;
    }

    /* --- expiring a fence still collecting --- *
     * PMIx_server_collective_expire hands a fence that is still waiting for
     * a local member to the host now, as though it had timed out: the host
     * gets PMIX_ERR_TIMEOUT as the local status and the members that had
     * called. A member calling afterwards missed the deadline and is
     * answered that, not added. */
    {
        trkbuild_t b;
        pmix_proc_t fprocs[2];
        pmix_buffer_t *reply;

        fence_accept = true;
        fence_calls = 0;
        fence_cbdata = NULL;
        memset(&b, 0, sizeof(b));
        PMIX_CONSTRUCT_LOCK(&b.lock);
        PMIX_THREADSHIFT(&b, build_partial_fence);
        PMIX_WAIT_THREAD(&b.lock);
        PMIX_DESTRUCT_LOCK(&b.lock);

        PMIX_LOAD_PROCID(&fprocs[0], "fence.ut.ns", 0);
        PMIX_LOAD_PROCID(&fprocs[1], "fence.ut.ns", 1);
        rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_FENCE, NULL, fprocs, 2, NULL, 0, NULL,
                                           NULL);
        progress_barrier();
        report("expiring a fence still collecting hands it to the host",
               PMIX_OPERATION_SUCCEEDED == rc && 1 == fence_calls);
        report("...as timed out", PMIX_ERR_TIMEOUT == fence_local_status);
        report("...naming the member that had called", fence_part_self);
        report("...with the seeded slots still last", fence_status_last && fence_sorted_next_to_last);

        rc = drive_fence(2, 2, 1, 1);
        progress_barrier();
        report("a member calling the fence after that is answered PMIX_ERR_TIMEOUT",
               PMIX_ERR_TIMEOUT == rc && 1 == fence_calls);
        rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_FENCE, NULL, fprocs, 2, NULL, 0, NULL,
                                           NULL);
        report("a fence already with the host is not expired again", PMIX_ERR_NOT_FOUND == rc);

        if (NULL != fence_cbdata) {
            fence_answer(PMIX_ERR_TIMEOUT, NULL, 0, fence_cbdata, NULL, NULL);
            progress_barrier();
        }
        report("the host's completion answers the member that called",
               PMIX_ERR_TIMEOUT == next_reply_status());
        while (NULL != (reply = take_queued_reply())) {
            PMIX_RELEASE(reply);
        }
        report("...and leaves no tracker behind",
               0 == pmix_list_get_size(&pmix_server_globals.collectives));
        fence_accept = false;
    }

    /* --- a participating namespace we have not heard of yet --- */
    {
        latens_t l;
        pmix_proc_t pr;
        pmix_nspace_t ns;

        /* lateA fully registered, one local proc */
        PMIX_LOAD_PROCID(&pr, "lateA", 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_NSPACE(ns, "lateA");
        PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
        progress_barrier();

        memset(&l, 0, sizeof(l));
        PMIX_CONSTRUCT_LOCK(&l.lock);
        PMIX_THREADSHIFT(&l, build_late_tracker);
        PMIX_WAIT_THREAD(&l.lock);
        PMIX_DESTRUCT_LOCK(&l.lock);

        report("a tracker over a late namespace was built", NULL != l.trk);
        /* this is the state that causes the early completion: the
         * unknown namespace contributes nothing to nlocal, yet the
         * tracker still calls itself definition-complete */
        report("the unknown namespace counts for nothing",
               NULL != l.trk && 1 == l.nlocal_before);
        report("the tracker is nonetheless definition-complete",
               NULL != l.trk && l.def_complete_before);

        /* now the late namespace arrives and one of its procs contributes */
        PMIX_LOAD_PROCID(&pr, "lateB", 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_NSPACE(ns, "lateB");
        PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
        progress_barrier();

        PMIX_CONSTRUCT_LOCK(&l.lock);
        PMIX_THREADSHIFT(&l, join_late_tracker);
        PMIX_WAIT_THREAD(&l.lock);
        PMIX_DESTRUCT_LOCK(&l.lock);

        report("a contribution from the late namespace is counted",
               NULL != l.trk && 2 == l.nlocal_after);

        PMIX_CONSTRUCT_LOCK(&l.lock);
        PMIX_THREADSHIFT(&l, drop_late_tracker);
        PMIX_WAIT_THREAD(&l.lock);
        PMIX_DESTRUCT_LOCK(&l.lock);
    }

    /* --- a failed fence does not move the mark; a successful one does --- */
    {
        bool reached;

        fence_accept = true;
        fence_collect = true;

        report("our own rank has a modex log to contribute from", log_add(MARKKEY1));

        /* the host takes the bucket, then ends the collective on a timeout */
        collecting_fence(PMIX_ERR_TIMEOUT, &reached);
        report("a collecting fence reaches the host", reached);
        report("...carrying the committed value", kept_bucket_has(MARKKEY1));

        /* the next fence over the same set must send it again */
        log_add(MARKKEY2);
        collecting_fence(PMIX_SUCCESS, &reached);
        report("the fence after a failed one reaches the host", reached);
        report("...and resends what the failed fence never delivered",
               kept_bucket_has(MARKKEY1));
        report("...along with what was committed since", kept_bucket_has(MARKKEY2));

        /* that one succeeded, so the next carries neither */
        collecting_fence(PMIX_SUCCESS, &reached);
        report("the fence after a successful one reaches the host", reached);
        report("...and does not resend what was delivered",
               !kept_bucket_has(MARKKEY1) && !kept_bucket_has(MARKKEY2));

        free(fence_data);
        fence_data = NULL;
        fence_ndata = 0;
        fence_collect = false;
        fence_accept = false;
    }

    /* --- a reserved key is dropped from a commit, and only it --- */
    {
        static const char *r1keys[] = {"commit-ut.r1.local", "commit-ut.r1.remote",
                                       PMIX_SESSION_INFO_ARRAY, NULL};
        static const char *r2keys[] = {"commit-ut.r2.global", "pmix.foo", NULL};
        static const char *okkeys[] = {"commit-ut.ok.local", "commit-ut.ok.remote",
                                       PMIX_QUALIFIED_VALUE, NULL};
        commitrun_t c;
        pmix_proc_t pr;
        pmix_nspace_t ns;
        pmix_buffer_t *msg;
        pmix_kval_t kvs[2];
        pmix_value_t v[2];
        pmix_info_t ssn, qual[2];
        pmix_data_array_t sarr, qarr;
        uint32_t sid = 4242;
        size_t nlog0;
        int ncommit0;
        bool packed;

        PMIX_LOAD_PROCID(&pr, CMTNS, 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_NSPACE(ns, CMTNS);
        PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
        progress_barrier();

        commit_run(&c, NULL, NULL);
        report("a rank to commit for was registered", PMIX_SUCCESS == c.status);
        nlog0 = c.nlog;
        ncommit0 = c.ncommit;

        /* an ordinary block, then a block whose second key is
         * PMIX_SESSION_INFO_ARRAY */
        msg = PMIX_NEW(pmix_buffer_t);
        PMIX_VALUE_LOAD(&v[0], "l", PMIX_STRING);
        kvs[0].key = (char *) r1keys[0];
        kvs[0].value = &v[0];
        packed = commit_block(msg, PMIX_LOCAL, kvs, 1);
        PMIX_VALUE_DESTRUCT(&v[0]);
        PMIX_INFO_LOAD(&ssn, PMIX_SESSION_ID, &sid, PMIX_UINT32);
        sarr.type = PMIX_INFO;
        sarr.size = 1;
        sarr.array = &ssn;
        PMIX_VALUE_LOAD(&v[0], "r", PMIX_STRING);
        kvs[0].key = (char *) r1keys[1];
        kvs[0].value = &v[0];
        PMIX_VALUE_CONSTRUCT(&v[1]);
        v[1].type = PMIX_DATA_ARRAY;
        v[1].data.darray = &sarr;
        kvs[1].key = PMIX_SESSION_INFO_ARRAY;
        kvs[1].value = &v[1];
        packed = packed && commit_block(msg, PMIX_REMOTE, kvs, 2);
        PMIX_VALUE_DESTRUCT(&v[0]);
        PMIX_INFO_DESTRUCT(&ssn);
        report("a commit naming PMIX_SESSION_INFO_ARRAY was packed", packed);
        commit_run(&c, msg, r1keys);
        PMIX_RELEASE(msg);
        report("a commit naming PMIX_SESSION_INFO_ARRAY is accepted",
               PMIX_SUCCESS == c.status);
        report("...an ordinary key in an earlier block is stored", c.found[0]);
        report("...as is the one ahead of it in its own block, and it is logged",
               c.found[1] && c.logged[1]);
        report("...the reserved key is not logged", !c.logged[2]);
        report("...the log grows by the one remote key", nlog0 + 1 == c.nlog);
        report("...and it counts as a commit", ncommit0 + 1 == c.ncommit && c.recvd);
        nlog0 = c.nlog;
        ncommit0 = c.ncommit;

        /* any other "pmix" key, in a single global block */
        msg = PMIX_NEW(pmix_buffer_t);
        PMIX_VALUE_LOAD(&v[0], "g", PMIX_STRING);
        PMIX_VALUE_LOAD(&v[1], "x", PMIX_STRING);
        kvs[0].key = (char *) r2keys[0];
        kvs[0].value = &v[0];
        kvs[1].key = (char *) r2keys[1];
        kvs[1].value = &v[1];
        packed = commit_block(msg, PMIX_GLOBAL, kvs, 2);
        PMIX_VALUE_DESTRUCT(&v[0]);
        PMIX_VALUE_DESTRUCT(&v[1]);
        report("a commit naming pmix.foo was packed", packed);
        commit_run(&c, msg, r2keys);
        PMIX_RELEASE(msg);
        report("a commit naming any other pmix-prefixed key is accepted",
               PMIX_SUCCESS == c.status);
        report("...its ordinary key is stored and logged", c.found[0] && c.logged[0]);
        report("...the reserved key is neither stored nor logged",
               !c.found[1] && !c.logged[1]);
        report("...the log grows by the ordinary key alone, and it counts as a commit",
               nlog0 + 1 == c.nlog && ncommit0 + 1 == c.ncommit);
        nlog0 = c.nlog;
        ncommit0 = c.ncommit;

        /* ordinary keys and a qualified value are what a commit is for */
        msg = PMIX_NEW(pmix_buffer_t);
        PMIX_VALUE_LOAD(&v[0], "l", PMIX_STRING);
        kvs[0].key = (char *) okkeys[0];
        kvs[0].value = &v[0];
        packed = commit_block(msg, PMIX_LOCAL, kvs, 1);
        PMIX_VALUE_DESTRUCT(&v[0]);
        PMIX_INFO_LOAD(&qual[0], "commit-ut.ok.qualified", "q", PMIX_STRING);
        PMIX_INFO_LOAD(&qual[1], PMIX_HOSTNAME, "somehost", PMIX_STRING);
        PMIX_INFO_SET_QUALIFIER(&qual[1]);
        qarr.type = PMIX_INFO;
        qarr.size = 2;
        qarr.array = qual;
        PMIX_VALUE_LOAD(&v[0], "r", PMIX_STRING);
        kvs[0].key = (char *) okkeys[1];
        kvs[0].value = &v[0];
        PMIX_VALUE_CONSTRUCT(&v[1]);
        v[1].type = PMIX_DATA_ARRAY;
        v[1].data.darray = &qarr;
        kvs[1].key = PMIX_QUALIFIED_VALUE;
        kvs[1].value = &v[1];
        packed = packed && commit_block(msg, PMIX_REMOTE, kvs, 2);
        PMIX_VALUE_DESTRUCT(&v[0]);
        PMIX_INFO_DESTRUCT(&qual[0]);
        PMIX_INFO_DESTRUCT(&qual[1]);
        report("a commit of ordinary keys and a qualified value was packed", packed);
        commit_run(&c, msg, okkeys);
        PMIX_RELEASE(msg);
        report("a commit of ordinary keys and PMIX_QUALIFIED_VALUE is accepted",
               PMIX_SUCCESS == c.status);
        report("...its local key is stored", c.found[0]);
        report("...its remote key is stored and logged", c.found[1] && c.logged[1]);
        report("...the qualified value is logged", c.logged[2]);
        report("...and it counts as a commit",
               nlog0 + 2 == c.nlog && ncommit0 + 1 == c.ncommit && c.recvd);
        nlog0 = c.nlog;
        ncommit0 = c.ncommit;

        /* a qualified value is stored under its first element's key, so a
         * reserved key there is dropped like any other - with an ordinary
         * key beside it still stored */
        {
            static const char *qrkeys[] = {"pmix.ut.planted", "commit-ut.qr.ok", NULL};
            /* (the first is the inner key; probed only so the order of
             * found[] and logged[] matches the commit) */

            msg = PMIX_NEW(pmix_buffer_t);
            PMIX_INFO_LOAD(&qual[0], qrkeys[0], "planted", PMIX_STRING);
            PMIX_INFO_LOAD(&qual[1], "commit-ut.qr.qualifier", "q", PMIX_STRING);
            PMIX_INFO_SET_QUALIFIER(&qual[1]);
            qarr.type = PMIX_INFO;
            qarr.size = 2;
            qarr.array = qual;
            PMIX_VALUE_CONSTRUCT(&v[0]);
            v[0].type = PMIX_DATA_ARRAY;
            v[0].data.darray = &qarr;
            kvs[0].key = PMIX_QUALIFIED_VALUE;
            kvs[0].value = &v[0];
            PMIX_VALUE_LOAD(&v[1], "ok", PMIX_STRING);
            kvs[1].key = (char *) qrkeys[1];
            kvs[1].value = &v[1];
            packed = commit_block(msg, PMIX_REMOTE, kvs, 2);
            PMIX_VALUE_DESTRUCT(&v[1]);
            PMIX_INFO_DESTRUCT(&qual[0]);
            PMIX_INFO_DESTRUCT(&qual[1]);
            report("a commit of a qualified reserved key was packed", packed);
            commit_run(&c, msg, qrkeys);
            PMIX_RELEASE(msg);
            report("a commit carrying a qualified reserved key is accepted",
                   PMIX_SUCCESS == c.status);
            report("...the ordinary key beside it is stored and logged",
                   c.found[1] && c.logged[1]);
            /* a qualified entry is not found by an unqualified fetch, nor
             * logged under its inner key, so the log's length is what says
             * the reserved one was dropped: the commit stores and logs a
             * value together, and drops one before either */
            report("...the qualified reserved key is dropped: the log grows by one",
                   nlog0 + 1 == c.nlog && ncommit0 + 1 == c.ncommit);
        }
    }

    /* --- a key committed again replaces its log entry --- */
    {
        static const char *repkeys[] = {REPKEY, NULL};
        static const char *qkeys[] = {PMIX_QUALIFIED_VALUE, NULL};
        commitrun_t c;
        collrun_t r;
        size_t nlog0;
        int nqual0;
        bool held;

        commit_one(&c, REPKEY, "v1", repkeys);
        report("a remote key is committed and logged once",
               PMIX_SUCCESS == c.status && 1 == c.nlogged[0]);
        nlog0 = c.nlog;

        /* a set that is sent the first value, and takes delivery */
        collect_run(&r, 0, true);
        report("a fence carries the committed value",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "v1"));
        report("...not flagged complete, as no tombstone has been dropped",
               !r.dropped && 0 == (r.d.flags & PMIX_GDS_MODEX_COMPLETE));

        commit_one(&c, REPKEY, "v2", repkeys);
        held = (PMIX_SUCCESS == c.status && 1 == c.nlogged[0] && nlog0 == c.nlog);
        commit_one(&c, REPKEY, "v3", repkeys);
        report("committing the key again replaces its entry rather than adding one",
               held && PMIX_SUCCESS == c.status && 1 == c.nlogged[0] && nlog0 == c.nlog);

        collect_run(&r, 0, true);
        report("the set already sent the key is sent the newest value, once",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "v3"));
        collect_run(&r, 1, false);
        report("a set never sent anything is sent the newest value, once",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "v3"));
        report("a connect is handed the newest value",
               r.have_data && 0 == strcmp(r.procval, "v3"));

        /* deleting it replaces the value with a tombstone */
        commit_one(&c, REPKEY, NULL, repkeys);
        report("deleting the key leaves one entry for it, and no more entries",
               PMIX_SUCCESS == c.status && 1 == c.nlogged[0] && nlog0 == c.nlog);
        collect_run(&r, 0, true);
        report("the set that was sent the key is sent the tombstone",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && r.d.last_undef);
        collect_run(&r, 1, false);
        report("a set never sent the key is sent only the tombstone",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && r.d.last_undef);
        report("a connect is not handed the deleted key", '\0' == r.procval[0]);

        /* and committing it again brings it back */
        commit_one(&c, REPKEY, "v4", repkeys);
        report("committing a deleted key replaces its tombstone",
               PMIX_SUCCESS == c.status && 1 == c.nlogged[0] && nlog0 == c.nlog);
        collect_run(&r, 0, true);
        report("...and the set that was sent the tombstone is sent the value",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && !r.d.last_undef
                   && 0 == strcmp(r.d.lastval, "v4"));

        /* qualified values are each their own entry */
        commit_run(&c, NULL, qkeys);
        nqual0 = c.nlogged[0];
        commit_qualified(&c, "q1", "hostA", qkeys);
        report("a qualified value is logged",
               PMIX_SUCCESS == c.status && nqual0 + 1 == c.nlogged[0]);
        commit_qualified(&c, "q1", "hostB", qkeys);
        report("a qualified value with other qualifiers does not replace it",
               PMIX_SUCCESS == c.status && nqual0 + 2 == c.nlogged[0]);
        commit_qualified(&c, "q1", "hostA", qkeys);
        report("the same qualified value committed again replaces its entry",
               PMIX_SUCCESS == c.status && nqual0 + 2 == c.nlogged[0]);
    }

    /* --- a rank's participant-set marks are held to
     * pmix_server_max_modex_marks, least recently used dropped first ---
     *
     * Three sets: A (width 0), B (width 1), C (width 2), with a cap of two.
     * A forgotten set is sent the rank's whole log again, which is how
     * "forgotten" is seen from outside. */
    {
        static const char *repkeys[] = {REPKEY, NULL};
        size_t cap0 = pmix_server_globals.max_modex_marks;
        commitrun_t c;
        collrun_t r;
        bool held = true;

        pmix_server_globals.max_modex_marks = 2;
        commit_one(&c, REPKEY, "v5", repkeys);
        report("a value is committed for the mark cases", PMIX_SUCCESS == c.status);

        collect_run(&r, 0, true);
        held = held && r.nmarks <= 2;
        report("set A is sent the new value",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "v5"));
        collect_run(&r, 1, true);
        held = held && r.nmarks <= 2;
        report("set B is sent the new value",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "v5"));
        collect_run(&r, 0, true);
        held = held && r.nmarks <= 2;
        report("set A, fenced over again, is sent nothing",
               PMIX_SUCCESS == r.status && 0 == r.d.nkey);

        /* a third set takes the place of the one least recently used */
        collect_run(&r, 2, true);
        held = held && r.nmarks <= 2;
        report("set C, new, is sent the value",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "v5"));
        report("the rank holds no more marks than the cap", held && 2 == r.nmarks);
        collect_run(&r, 0, true);
        report("set A, used more recently than B, is still remembered",
               PMIX_SUCCESS == r.status && 0 == r.d.nkey);
        collect_run(&r, 1, true);
        report("set B, least recently used, was forgotten and is sent the value again",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "v5"));

        /* 0 is no limit */
        pmix_server_globals.max_modex_marks = 0;
        collect_run(&r, 2, true);
        report("with no limit, set C is sent the value it was forgotten for",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey);
        report("...and the rank keeps a mark for all three sets", 3 == r.nmarks);
        pmix_server_globals.max_modex_marks = cap0;
    }

    /* --- the log holds keys, not values, and its tombstones are bounded ---
     *
     * Every set the rank holds a mark for has to pass a tombstone before
     * it goes, so the cases below first bring each existing set up to
     * date: widths 0-2 are the sets the cases above fenced over. */
    {
        static const char *bkeys[] = {"bnd.k1", NULL};
        static const int known[] = {0, 1, 2, 10, 11};
        commitrun_t c;
        collrun_t r;
        size_t n, ntomb0;
        bool ok, delta, bounded;
        char key[64];
        int i;

        commit_one(&c, "bnd.k1", "x1", bkeys);
        collect_run_key(&r, 10, true, "bnd.k1");
        report("a fence carries a committed value read from the datastore",
               PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, "x1"));
        report("no log entry holds a value but a qualified one", r.novalues);
        collect_run_key(&r, 11, true, "bnd.k1");
        for (n = 0; n < sizeof(known) / sizeof(known[0]); n++) {
            collect_run_key(&r, known[n], true, "bnd.k1");
        }
        ntomb0 = r.ntomb;

        commit_one(&c, "bnd.k1", NULL, bkeys);
        ok = true;
        for (n = 0; n + 1 < sizeof(known) / sizeof(known[0]); n++) {
            collect_run_key(&r, known[n], true, "bnd.k1");
            ok = ok && 1 == r.d.nkey && r.d.last_undef;
        }
        report("every set but one is sent the tombstone", ok);
        report("...which stays while that one set is behind it", ntomb0 + 1 == r.ntomb);
        collect_run_key(&r, 11, true, "bnd.k1");
        report("...and goes once the last set has been sent it",
               1 == r.d.nkey && r.d.last_undef && 0 == r.ntomb && r.dropped);

        collect_run_key(&r, 12, false, "bnd.k1");
        report("a set starting from nothing after that is flagged complete",
               PMIX_SUCCESS == r.status && 0 != (r.d.flags & PMIX_GDS_MODEX_COMPLETE));
        report("...and carries no tombstone for the key", 0 == r.d.nkey);
        collect_run_key(&r, 10, true, "bnd.k1");
        report("a set with a mark is not flagged complete",
               PMIX_SUCCESS == r.status && 0 == (r.d.flags & PMIX_GDS_MODEX_COMPLETE));

        /* commit and delete a new key over and over, one set fencing
         * after each and the others never again */
        bounded = true;
        for (i = 0; i < 200; i++) {
            snprintf(key, sizeof(key), "bnd.churn.%d", i);
            commit_one(&c, key, "v", NULL);
            commit_one(&c, key, NULL, NULL);
            collect_run_key(&r, 13, true, key);
            /* no more tombstones than live keys, with the floor */
            bounded = bounded && (r.ntomb <= PMIX_MODEX_MIN_TOMBSTONES ||
                                  r.ntomb <= r.nlog - r.ntomb);
        }
        report("a rank deleting key after key holds no more tombstones than the bound",
               bounded);
        collect_run_key(&r, 13, true, key);
        delta = (PMIX_SUCCESS == r.status && 0 == (r.d.flags & PMIX_GDS_MODEX_COMPLETE));
        report("...the set that kept fencing keeps its mark and is sent a delta",
               delta && 1 <= r.nmarks);
        report("...and the sets that stopped were dropped", r.nmarks < 8);

        /* the rank has dropped tombstones by now, so a set starting from
         * nothing is flagged complete - and one whose mark was pushed out
         * while its fence was in flight must start from nothing too */
        evict_inflight_run(&r, 30);
        report("a fence whose mark was pushed out in flight completes",
               PMIX_SUCCESS == r.status);
        collect_run_key(&r, 30, true, key);
        report("...and its set's next fence starts from nothing, flagged complete",
               PMIX_SUCCESS == r.status && 0 != (r.d.flags & PMIX_GDS_MODEX_COMPLETE));
    }

    /* --- a fence result is not stored over a rank of our own ---
     *
     * The rank commits a value, and a result carrying an older one for it
     * then arrives - as one packed before that commit does. Our store must
     * keep the newer value, since the next contribution reads it there. */
    {
        static const char *okeys[] = {"own.k", NULL};
        static const char *rk[] = {"own.k"};
        static const char *rv[] = {"older"};
        commitrun_t c;
        storerun_t s;
        collrun_t r;
        pmix_proc_t me;

        commit_one(&c, "own.k", "newer", okeys);
        PMIX_LOAD_PROCID(&me, CMTNS, 0);
        store_result(&s, &me, 0, rk, rv, 1, "own.k");
        report("a result carrying an older value for our own rank is taken",
               PMIX_SUCCESS == s.status);
        report("...and our store keeps the newer value", s.found && 0 == strcmp(s.val, "newer"));
        collect_run_key(&r, 14, false, "own.k");
        report("...which is what the next contribution sends",
               1 == r.d.nkey && 0 == strcmp(r.d.lastval, "newer"));
    }

    /* --- a complete blob replaces what we hold for the rank --- */
    {
        static const char *k2[] = {"cmp.a", "cmp.b"};
        static const char *v2[] = {"1", "2"};
        static const char *k1[] = {"cmp.a"};
        static const char *v1[] = {"1"};
        storerun_t s;
        pmix_proc_t rp;

        PMIX_LOAD_PROCID(&rp, OTHERNS, 5);
        store_result(&s, &rp, 0, k2, v2, 2, "cmp.b");
        report("a result for another node's rank is stored",
               PMIX_SUCCESS == s.status && s.found && 0 == strcmp(s.val, "2"));
        store_result(&s, &rp, 0, k1, v1, 1, "cmp.b");
        report("a delta that no longer carries a key leaves it in place",
               PMIX_SUCCESS == s.status && s.found);
        store_result(&s, &rp, PMIX_GDS_MODEX_COMPLETE, k1, v1, 1, "cmp.b");
        report("a complete blob that does not carry a key takes it out",
               PMIX_SUCCESS == s.status && !s.found);
        store_result(&s, &rp, 0, NULL, NULL, 0, "cmp.a");
        report("...and keeps the key it does carry", s.found && 0 == strcmp(s.val, "1"));

        /* A value held under a key with qualifiers - a group's construct
         * data is stored that way - did not come from the process's
         * commits, and no tombstone can name it. The qualified one is
         * stored first, so a removal that takes the first entry with the
         * key takes it rather than the plain one. */
        {
            kvrun_t k;

            kv_run(&k, &rp, "cmp.q", "qualified", "hostQ");
            report("a qualified value is held for the rank", PMIX_SUCCESS == k.status);
            kv_run(&k, &rp, "cmp.q", NULL, "hostQ");
            report("...and reads back with its qualifier",
                   k.found && 0 == strcmp(k.got, "qualified"));
            kv_run(&k, &rp, "cmp.q", "plain", NULL);
            report("...and a plain one under the same key", PMIX_SUCCESS == k.status);
            store_result(&s, &rp, PMIX_GDS_MODEX_COMPLETE, k1, v1, 1, "cmp.q");
            report("a complete blob without the key takes the plain value out",
                   PMIX_SUCCESS == s.status && !s.found);
            kv_run(&k, &rp, "cmp.q", NULL, "hostQ");
            report("...and leaves the qualified one",
                   k.found && 0 == strcmp(k.got, "qualified"));
        }

        /* and the other way round: a complete blob that carries the key
         * only as a qualified value does not carry the plain value */
        {
            static const char *rk[] = {"?cmp.r"};
            static const char *rv[] = {"qr"};
            kvrun_t k;

            kv_run(&k, &rp, "cmp.r", "plain", NULL);
            store_result(&s, &rp, PMIX_GDS_MODEX_COMPLETE, rk, rv, 1, "cmp.r");
            report("a complete blob carrying a key only qualified takes the plain value out",
                   PMIX_SUCCESS == s.status && !s.found);
        }
    }

    /* --- a plain delete takes the plain value, not a qualified one --- */
    {
        storerun_t s;
        kvrun_t k;
        pmix_proc_t rp;
        static const char *dk[] = {"del.q"};
        static const char *dv[] = {NULL};

        PMIX_LOAD_PROCID(&rp, OTHERNS, 6);
        kv_run(&k, &rp, "del.q", "qualified", "hostD");
        kv_run(&k, &rp, "del.q", "plain", NULL);
        /* a tombstone for the key arriving in a fence result */
        store_result(&s, &rp, 0, dk, dv, 1, "del.q");
        report("a tombstone in a fence result takes the plain value out",
               PMIX_SUCCESS == s.status && !s.found);
        kv_run(&k, &rp, "del.q", NULL, "hostD");
        report("...and leaves the qualified one stored first",
               k.found && 0 == strcmp(k.got, "qualified"));
    }

    /* --- a rank with no marks keeps no tombstone ---
     * Nobody holds a mark that could still need it, so a deletion leaves
     * nothing on the log; a set fencing later starts from nothing and is
     * told the contribution is complete. */
    {
        commitrun_t c;
        rankstate_t rs, rs0;

        rank_state(&rs0, true);
        report("the commit rank holds no marks", 0 == rs0.nmarks);
        commit_one(&c, "nomark.k", "v", NULL);
        rank_state(&rs, false);
        report("a rank with no marks commits a key", rs0.nlog + 1 == rs.nlog);
        commit_one(&c, "nomark.k", NULL, NULL);
        rank_state(&rs, false);
        report("...and deleting it leaves no tombstone",
               PMIX_SUCCESS == c.status && 0 == rs.ntomb && rs0.nlog == rs.nlog && rs.dropped);
    }

    /* --- a contribution of many entries reads its values in one fetch ---
     * and still sends each key's own value */
    {
        commitrun_t c;
        collrun_t r;
        char key[64], val[64];
        bool ok = true;
        int i;

        for (i = 0; i < 40; i++) {
            snprintf(key, sizeof(key), "bulk.k%d", i);
            snprintf(val, sizeof(val), "bulk.v%d", i);
            commit_one(&c, key, val, NULL);
            ok = ok && PMIX_SUCCESS == c.status;
        }
        report("forty keys are committed", ok);
        for (i = 0; ok && i < 40; i += 13) {
            snprintf(key, sizeof(key), "bulk.k%d", i);
            snprintf(val, sizeof(val), "bulk.v%d", i);
            collect_run_key(&r, 40 + i, false, key);
            ok = PMIX_SUCCESS == r.status && 1 == r.d.nkey && 0 == strcmp(r.d.lastval, val);
        }
        report("a set sent everything is sent each key's own value", ok);
    }

    if (NULL != commit_peer) {
        PMIX_RELEASE(commit_peer);
        commit_peer = NULL;
    }

    test_shmem3_contribution();

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    release_standin();
    PMIx_server_finalize();

    return (nfail > 0) ? 1 : 0;
}
