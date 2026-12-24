/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for how the server registers an IOF pull request
 * (pmix_server_iofreg and its completion, _iofreg).
 *
 * A pull request names the sources whose output the requester wants. The
 * host decides whether to allow it - the requester's PMIX_USERID and
 * PMIX_GRPID are in the directives it is handed - so the request matches
 * no output until the host approves it. Output that arrives while the host
 * is deciding is not lost: it is cached, and replayed to the requester
 * once the request is approved.
 *
 * The requester is a stand-in peer with a namespace of its own, so output
 * forwarded to it is not mistaken for output sent back to the server. It
 * has no socket: the registration reply comes to rest on its send queue,
 * where the cases read it, but forwarded output is dropped on the way out.
 * So the server's IOF cache is the witness for forwarding - output that
 * matches no approved registration is cached, and output that matches one
 * is not. The stub host holds on to the approval callback, so each case
 * decides when - and how - the host answers.
 *
 * Test cases:
 *
 *   a source with no namespace   -> refused, and the host is not asked
 *   output while the host decides -> not forwarded, but cached
 *   the host approves             -> the requester gets its reply, the
 *                                    output cached meanwhile is handed
 *                                    over, and new output matches
 *   the host refuses              -> the request is removed, and nothing
 *                                    is forwarded
 *   the requester finalizes while
 *      the host decides, and its
 *      slot is reused             -> the answer leaves the new request
 *                                    alone
 *   the directives                -> carry the requester's uid and gid,
 *                                    and name it with PMIX_REQUESTOR
 *   a peer at its request limit   -> refused with PMIX_ERR_OUT_OF_RESOURCE,
 *                                    the host is not asked and nothing is
 *                                    registered; another peer's request
 *                                    is taken
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/ptl/ptl_types.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IPA_REQ_NSPACE  "iofpa-requester"
#define IPA_REQ2_NSPACE "iofpa-requester2"
#define IPA_SRC_NSPACE  "iofpa-source"
#define IPA_UID         5151
#define IPA_GID         5252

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
/* the stub host                                                       */
/* ------------------------------------------------------------------ */

static bool pull_called = false;
static pmix_op_cbfunc_t pull_cbfunc = NULL;
static void *pull_cbdata = NULL;
static size_t pull_nuid = 0;
static size_t pull_ngid = 0;
static uint32_t pull_uid = 0;
static uint32_t pull_gid = 0;
static size_t pull_nrequestor = 0;
static pmix_proc_t pull_requestor;

/* Record the request and hold on to the callback: the case decides when
 * the host answers */
static pmix_status_t stub_iof_pull(const pmix_proc_t procs[], size_t nprocs,
                                   const pmix_info_t directives[], size_t ndirs,
                                   pmix_iof_channel_t channels, pmix_op_cbfunc_t cbfunc,
                                   void *cbdata)
{
    size_t n;

    (void) procs;
    (void) nprocs;
    (void) channels;

    pull_called = true;
    pull_cbfunc = cbfunc;
    pull_cbdata = cbdata;
    pull_nuid = 0;
    pull_ngid = 0;
    pull_nrequestor = 0;
    memset(&pull_requestor, 0, sizeof(pull_requestor));
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], PMIX_REQUESTOR)) {
            ++pull_nrequestor;
            if (PMIX_PROC == directives[n].value.type && NULL != directives[n].value.data.proc) {
                memcpy(&pull_requestor, directives[n].value.data.proc, sizeof(pmix_proc_t));
            }
        }
        if (PMIX_CHECK_KEY(&directives[n], PMIX_USERID)) {
            ++pull_nuid;
            pull_uid = directives[n].value.data.uint32;
        } else if (PMIX_CHECK_KEY(&directives[n], PMIX_GRPID)) {
            ++pull_ngid;
            pull_gid = directives[n].value.data.uint32;
        }
    }
    return PMIX_SUCCESS;
}

static void reset_pull(void)
{
    pull_called = false;
    pull_cbfunc = NULL;
    pull_cbdata = NULL;
}

/* ------------------------------------------------------------------ */
/* the requesting peers                                                */
/* ------------------------------------------------------------------ */

static pmix_peer_t *make_peer(const char *nspace)
{
    pmix_peer_t *p;

    p = PMIX_NEW(pmix_peer_t);
    if (NULL == p) {
        return NULL;
    }
    PMIX_RETAIN(pmix_globals.mypeer->nptr);
    p->nptr = pmix_globals.mypeer->nptr;
    memcpy(&p->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    p->info = PMIX_NEW(pmix_rank_info_t);
    if (NULL == p->info) {
        PMIX_RELEASE(p);
        return NULL;
    }
    p->info->pname.nspace = strdup(nspace);
    p->info->pname.rank = 0;
    p->info->uid = IPA_UID;
    p->info->gid = IPA_GID;
    return p;
}

/* Replies queued to a socketless peer - the first sits in send_msg, the
 * rest on send_queue */
static size_t count_replies(pmix_peer_t *p)
{
    pmix_ptl_send_t *snd;
    size_t n = 0;

    if (NULL != p->send_msg) {
        ++n;
    }
    PMIX_LIST_FOREACH (snd, &p->send_queue, pmix_ptl_send_t) {
        ++n;
    }
    return n;
}

static size_t cached(void)
{
    return pmix_list_get_size(&pmix_server_globals.iof);
}

/* Everything the server handles for us is thread-shifted, so let anything
 * queued behind us run before looking. PMIx_Store_internal blocks on the
 * progress thread, so all that was queued ahead of it has run by the time
 * it returns. */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "iofpa-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

/* ------------------------------------------------------------------ */
/* driving the server                                                  */
/* ------------------------------------------------------------------ */

/* Send an IOF PULL for one source on stdout, as the switchyard would */
static pmix_status_t do_pull(pmix_peer_t *p, const char *srcnspace)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_proc_t src;
    pmix_iof_channel_t channels = PMIX_FWD_STDOUT_CHANNEL;
    pmix_status_t rc;
    size_t nprocs = 1, ninfo = 0, refid = 7;

    PMIX_LOAD_PROCID(&src, srcnspace, PMIX_RANK_WILDCARD);
    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &src, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &channels, 1, PMIX_IOF_CHANNEL);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &refid, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(p);
    cd->peer = p;
    cd->hdr.tag = 0;
    rc = pmix_server_iofreg(p, buf, pmix_server_iofreg_cbfunc, cd);
    PMIX_RELEASE(buf);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    progress_barrier();
    return rc;
}

/* Deliver one chunk of stdout from the source, as the host would */
static void deliver(const char *text)
{
    pmix_proc_t src;
    pmix_byte_object_t bo;

    PMIX_LOAD_PROCID(&src, IPA_SRC_NSPACE, 0);
    bo.bytes = (char *) text;
    bo.size = strlen(text);
    (void) PMIx_server_IOF_deliver(&src, PMIX_FWD_STDOUT_CHANNEL, &bo, NULL, 0, NULL, NULL);
    progress_barrier();
}

/* The host answers the pull it is holding */
static void host_answers(pmix_status_t status)
{
    if (NULL != pull_cbfunc) {
        pull_cbfunc(status, pull_cbdata);
    }
    progress_barrier();
}

/* the registration a peer holds, if any */
static pmix_iof_req_t *find_req(pmix_peer_t *p)
{
    pmix_iof_req_t *req;
    int i;

    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL != req && req->requestor == p) {
            return req;
        }
    }
    return NULL;
}

static void drop_peer_requests(pmix_peer_t *p)
{
    pmix_iof_req_t *req;
    int i;

    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL != req && req->requestor == p) {
            pmix_pointer_array_set_item(&pmix_globals.iof_requests, i, NULL);
            PMIX_RELEASE(req);
        }
    }
}

/* ------------------------------------------------------------------ */
/* the cases                                                           */
/* ------------------------------------------------------------------ */

static void test_empty_nspace(void)
{
    pmix_peer_t *p = make_peer(IPA_REQ_NSPACE);
    pmix_status_t rc;

    reset_pull();
    rc = do_pull(p, "");
    report("a pull naming a source with no namespace is refused", PMIX_ERR_BAD_PARAM == rc);
    report("and the host was not asked", !pull_called);
    report("and nothing was registered", NULL == find_req(p));
    PMIX_RELEASE(p);
}

static void test_approved(void)
{
    pmix_peer_t *p = make_peer(IPA_REQ_NSPACE);
    pmix_iof_req_t *req;
    size_t ncached;
    pmix_status_t rc;

    reset_pull();
    rc = do_pull(p, IPA_SRC_NSPACE);
    report("a pull is accepted and handed to the host", PMIX_SUCCESS == rc && pull_called);
    report("the host is given the requester's uid and gid",
           1 == pull_nuid && 1 == pull_ngid && IPA_UID == pull_uid && IPA_GID == pull_gid);
    report("and is told which process is asking",
           1 == pull_nrequestor && PMIX_CHECK_NSPACE(pull_requestor.nspace, IPA_REQ_NSPACE) &&
           0 == pull_requestor.rank);
    req = find_req(p);
    report("the request holds its slot but matches nothing yet",
           NULL != req && PMIX_FWD_NO_CHANNELS == req->channels);

    ncached = cached();
    deliver("early\n");
    report("output while the host decides is not sent - it is cached",
           0 == count_replies(p) && ncached + 1 == cached());

    host_answers(PMIX_SUCCESS);
    report("once approved, the requester gets its reply", 1 == count_replies(p));
    report("and the output cached meanwhile is handed over", ncached == cached());
    req = find_req(p);
    report("the request now matches its channels",
           NULL != req && PMIX_FWD_STDOUT_CHANNEL == req->channels);

    deliver("later\n");
    report("later output matches the request and is not cached", ncached == cached());

    drop_peer_requests(p);
    PMIX_RELEASE(p);
}

static void test_refused(void)
{
    pmix_peer_t *p = make_peer(IPA_REQ_NSPACE);
    size_t ncached;
    pmix_status_t rc;

    reset_pull();
    rc = do_pull(p, IPA_SRC_NSPACE);
    report("a pull the host will refuse is accepted for now", PMIX_SUCCESS == rc);
    ncached = cached();
    deliver("secret\n");

    host_answers(PMIX_ERR_NO_PERMISSIONS);
    report("once refused, the requester gets its reply", 1 == count_replies(p));
    report("the refused request is removed", NULL == find_req(p));
    report("the cached output is not handed over", ncached + 1 == cached());

    deliver("more secret\n");
    report("and later output matches nothing", ncached + 2 == cached());
    PMIX_RELEASE(p);
}

static void test_slot_reused(void)
{
    pmix_peer_t *p1 = make_peer(IPA_REQ_NSPACE);
    pmix_peer_t *p2 = make_peer(IPA_REQ2_NSPACE);
    pmix_op_cbfunc_t cb1;
    void *cbd1;
    pmix_iof_req_t *req2;
    pmix_status_t rc;

    /* the first requester asks, and finalizes before the host answers */
    reset_pull();
    rc = do_pull(p1, IPA_SRC_NSPACE);
    cb1 = pull_cbfunc;
    cbd1 = pull_cbdata;
    drop_peer_requests(p1);

    /* a second requester takes the freed slot */
    reset_pull();
    rc = do_pull(p2, IPA_SRC_NSPACE);
    req2 = find_req(p2);
    report("a second requester registers", PMIX_SUCCESS == rc && NULL != req2);

    /* the host refuses the first request: the second must survive */
    if (NULL != cb1) {
        cb1(PMIX_ERR_NO_PERMISSIONS, cbd1);
    }
    progress_barrier();
    report("refusing a departed request leaves the new one in its slot",
           NULL != find_req(p2) && req2 == find_req(p2));
    report("and still waiting for its own answer",
           NULL != req2 && PMIX_FWD_NO_CHANNELS == req2->channels);

    host_answers(PMIX_ERR_NO_PERMISSIONS);
    PMIX_RELEASE(p1);
    PMIX_RELEASE(p2);
}

/* how many registrations a peer holds */
static size_t count_reqs(pmix_peer_t *p)
{
    pmix_iof_req_t *req;
    size_t n = 0;
    int i;

    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL != req && req->requestor == p) {
            ++n;
        }
    }
    return n;
}

static void test_request_cap(void)
{
    pmix_peer_t *p = make_peer(IPA_REQ_NSPACE);
    pmix_peer_t *p2 = make_peer(IPA_REQ2_NSPACE);
    size_t saved = pmix_server_globals.max_iof_reqs_per_peer;
    pmix_status_t rc1, rc2, rc3, rc4;

    pmix_server_globals.max_iof_reqs_per_peer = 2;

    reset_pull();
    rc1 = do_pull(p, IPA_SRC_NSPACE);
    host_answers(PMIX_SUCCESS);
    reset_pull();
    rc2 = do_pull(p, IPA_SRC_NSPACE);
    host_answers(PMIX_SUCCESS);
    report("request cap: requests within the limit are taken",
           PMIX_SUCCESS == rc1 && PMIX_SUCCESS == rc2 && 2 == count_reqs(p));

    reset_pull();
    rc3 = do_pull(p, IPA_SRC_NSPACE);
    report("request cap: a request past the limit is refused",
           PMIX_ERR_OUT_OF_RESOURCE == rc3);
    report("request cap: and the host was not asked", !pull_called);
    report("request cap: and nothing was registered", 2 == count_reqs(p));

    reset_pull();
    rc4 = do_pull(p2, IPA_SRC_NSPACE);
    host_answers(PMIX_SUCCESS);
    report("request cap: the limit is per peer", PMIX_SUCCESS == rc4 && 1 == count_reqs(p2));

    pmix_server_globals.max_iof_reqs_per_peer = saved;
    drop_peer_requests(p);
    drop_peer_requests(p2);
    PMIX_RELEASE(p);
    PMIX_RELEASE(p2);
}

/* deliver this much stdout from a job, all of it the one character */
static void deliver_from(const char *nspace, char what, size_t size)
{
    pmix_proc_t src;
    pmix_byte_object_t bo;

    PMIX_LOAD_PROCID(&src, nspace, 0);
    bo.bytes = (char *) malloc(size);
    memset(bo.bytes, what, size);
    bo.size = size;
    (void) PMIx_server_IOF_deliver(&src, PMIX_FWD_STDOUT_CHANNEL, &bo, NULL, 0, NULL, NULL);
    progress_barrier();
    free(bo.bytes);
}

/* the first characters of what is held for a job, in order */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *nspace;
    char *text;
    size_t size;
} held_t;

/* the progress thread may be dropping some of it */
static void read_held(int sd, short args, void *cbdata)
{
    held_t *h = (held_t *) cbdata;
    pmix_iof_cache_t *iof;
    size_t n = 0;

    (void) sd;
    (void) args;
    PMIX_LIST_FOREACH (iof, &pmix_server_globals.iof, pmix_iof_cache_t) {
        if (0 == strcmp(iof->source.nspace, h->nspace) && n < h->size - 1) {
            h->text[n++] = iof->bo->bytes[0];
        }
    }
    h->text[n] = '\0';
    PMIX_WAKEUP_THREAD(&h->lock);
}

static const char *held_for(const char *nspace)
{
    static char text[64];
    held_t h;

    memset(&h, 0, sizeof(h));
    PMIX_CONSTRUCT_LOCK(&h.lock);
    h.nspace = nspace;
    h.text = text;
    h.size = sizeof(text);
    PMIX_THREADSHIFT(&h, read_held);
    PMIX_WAIT_THREAD(&h.lock);
    PMIX_DESTRUCT_LOCK(&h.lock);
    return text;
}

#define IPA_CHUNK (100 * 1024)

/* The memory unread output holds is limited, and so is one job's part */
static void test_cache_bytes(void)
{
    size_t saved = pmix_server_globals.max_iof_cache_bytes;
    pmix_peer_t *p;
    int n;

    /* room for some 15 chunks, and 3 from any one job */
    pmix_server_globals.max_iof_cache_bytes = 16 * IPA_CHUNK;

    deliver_from("ipa-one", 'x', 10);
    for (n = 0; n < 8; n++) {
        deliver_from("ipa-two", 'a' + n, IPA_CHUNK);
    }
    report("cache bytes: a job holds no more than its part, the newest of its output",
           0 == strcmp("fgh", held_for("ipa-two")));
    report("cache bytes: another job's older output stays", 0 == strcmp("x", held_for("ipa-one")));
    deliver_from("ipa-two", 'z', 5 * IPA_CHUNK);
    report("cache bytes: output larger than that is not held, and pushes nothing out",
           0 == strcmp("fgh", held_for("ipa-two")));

    for (n = 0; n < 3; n++) {
        deliver_from("ipa-three", 'a' + n, IPA_CHUNK);
        deliver_from("ipa-four", 'a' + n, IPA_CHUNK);
        deliver_from("ipa-five", 'a' + n, IPA_CHUNK);
        deliver_from("ipa-six", 'a' + n, IPA_CHUNK);
    }
    /* 15 chunks, and the few bytes of the first job */
    report("cache bytes: what fits the limit is all held",
           16 == cached() && 0 == strcmp("x", held_for("ipa-one")));
    deliver_from("ipa-seven", 'a', IPA_CHUNK);
    report("cache bytes: past the limit, the oldest of all goes first",
           0 == strcmp("", held_for("ipa-one")) && 0 == strcmp("gh", held_for("ipa-two")) &&
           0 == strcmp("a", held_for("ipa-seven")) && 15 == cached());

    /* what a tool takes makes room again */
    p = make_peer(IPA_REQ_NSPACE);
    reset_pull();
    (void) do_pull(p, "ipa-two");
    host_answers(PMIX_SUCCESS);
    drop_peer_requests(p);
    PMIX_RELEASE(p);
    report("cache bytes: a request is given what is held",
           0 == strcmp("", held_for("ipa-two")) && 13 == cached());
    deliver_from("ipa-two", 'n', IPA_CHUNK);
    deliver_from("ipa-two", 'o', IPA_CHUNK);
    report("cache bytes: and what it took no longer counts",
           0 == strcmp("no", held_for("ipa-two")) && 15 == cached() &&
           0 == strcmp("abc", held_for("ipa-three")));

    pmix_server_globals.max_iof_cache_bytes = 0;
    for (n = 0; n < 6; n++) {
        deliver_from("ipa-eight", 'a' + n, IPA_CHUNK);
    }
    report("cache bytes: zero is no limit",
           0 == strcmp("abcdef", held_for("ipa-eight")) && 21 == cached());
    pmix_server_globals.max_iof_cache_bytes = saved;
}

static bool start_job(const char *name)
{
    pmix_nspace_t ns;
    pmix_info_t info;
    uint32_t size = 1;
    pmix_status_t rc;

    PMIX_LOAD_NSPACE(ns, name);
    PMIX_INFO_LOAD(&info, PMIX_JOB_SIZE, &size, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, 1, &info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    return PMIX_OPERATION_SUCCEEDED == rc;
}

static void end_job(const char *name)
{
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, name);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    progress_barrier();
}

/* wait for what is held for a job to be this */
static bool comes_to(const char *name, const char *what)
{
    int n;

    for (n = 0; n < 1000 && 0 != strcmp(what, held_for(name)); n++) {
        usleep(10000);
    }
    return 0 == strcmp(what, held_for(name));
}

/* Output nobody asked for goes some time after its job has ended */
static void test_ended_job(void)
{
    int saved = pmix_server_globals.iof_ended_hold;
    bool ok;

    /* long enough for none of it to go while this looks */
    pmix_server_globals.iof_ended_hold = 1000;
    ok = start_job("ipa-ends");
    deliver_from("ipa-ends", 'a', 10);
    end_job("ipa-ends");
    report("ended job: its output is kept for a while",
           ok && 0 == strcmp("a", held_for("ipa-ends")));
    deliver_from("ipa-ends", 'b', 10);
    report("ended job: what comes late is kept with it", 0 == strcmp("ab", held_for("ipa-ends")));

    pmix_server_globals.iof_ended_hold = 1;
    ok = start_job("ipa-goes");
    deliver_from("ipa-goes", 'a', 10);
    deliver_from("ipa-stays", 'a', 10);
    end_job("ipa-goes");
    /* a new job of that name has nothing to do with it */
    ok = start_job("ipa-goes") && ok;
    deliver_from("ipa-goes", 'c', 10);
    report("ended job: then it goes, and a new job's does not", ok && comes_to("ipa-goes", "c"));
    report("ended job: nor does any other job's", 0 == strcmp("a", held_for("ipa-stays")));

    /* a job that had written nothing when it ended */
    ok = start_job("ipa-late");
    end_job("ipa-late");
    pmix_server_globals.iof_ended_hold = 1000;
    deliver_from("ipa-late", 'l', 10);
    report("ended job: output that only comes late is kept",
           ok && 0 == strcmp("l", held_for("ipa-late")));
    pmix_server_globals.iof_ended_hold = 1;
    ok = start_job("ipa-later");
    end_job("ipa-later");
    deliver_from("ipa-later", 'l', 10);
    report("ended job: and goes as well", ok && comes_to("ipa-later", ""));

    /* and some is left waiting for its time as the server finalizes */
    pmix_server_globals.iof_ended_hold = saved;
    end_job("ipa-goes");
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    fprintf(stdout, "iof_pull_approval: IOF pull registration unit tests\n");

    mymodule.iof_pull = stub_iof_pull;
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    test_empty_nspace();
    test_approved();
    test_refused();
    test_slot_reused();
    test_request_cap();
    test_cache_bytes();
    test_ended_job();

    PMIx_server_finalize();

    fprintf(stdout, "iof_pull_approval: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
