/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for the server side of PMIx_Get - pmix_server_get()
 * in src/server/pmix_server_get.c - and the deferred-request bookkeeping it
 * owns on pmix_server_globals.local_reqs.
 *
 * The process comes up as a PMIx server with a stub host module that
 * deliberately provides no direct_modex entry point, then registers an
 * nspace whose job size is larger than its local size. That combination is
 * what puts the two behaviors under test on the same code path:
 *
 *   local-vs-remote classification
 *      A target rank that is not one of our local ranks must be classified
 *      remote. The rank walk used to consult the loop variable after the
 *      loop had run to completion, i.e. after it had been left pointing at
 *      the list sentinel, and read a peer id out of it; whatever that
 *      garbage index happened to name in the client array decided the
 *      answer. When it named a live slot the request was treated as local
 *      and parked to wait for a commit that is never coming.
 *
 *      Be clear about what this half is worth: it pins the behavior, it
 *      does not reproduce the defect. The stale read stays inside the
 *      enclosing pmix_namespace_t, so it is undefined behavior that no
 *      sanitizer flags, and the value it picks up is usually out of range
 *      - which accidentally produces the right answer. These cases fail
 *      only when the garbage lands on a live client slot. They are here so
 *      that a future rework of the classification cannot regress the
 *      answer silently, not as a before/after reproducer.
 *
 *   deferred-request cleanup
 *      When the request cannot be launched - no host direct_modex support,
 *      or the host rejects the up-call - the tracker created to park it has
 *      to be fully discarded. Each parked requester holds its own reference
 *      on that tracker, so dropping only the creation reference left the
 *      tracker alive but unreachable: off local_reqs, so no later resolve
 *      could ever drain or free it, and still holding the caddy pointer the
 *      switchyard was about to free. The assertion here is that local_reqs
 *      is empty afterwards - which the old code also satisfied, because it
 *      did unlink the tracker; what it did not do was free it. So run this
 *      one under valgrind: the stranded tracker, its request, its info
 *      array and its key are what the leak report shows.
 *
 * Test cases:
 *
 *   remote rank, no direct_modex   -> PMIX_ERR_NOT_FOUND, nothing parked
 *   unknown nspace, no direct_modex-> PMIX_ERR_NOT_FOUND, nothing parked
 *   unknown nspace + IMMEDIATE     -> PMIX_ERR_NOT_FOUND, nothing parked
 *   local rank not yet connected,
 *      + IMMEDIATE                 -> PMIX_ERR_NOT_FOUND, nothing parked
 *   info count that wraps the
 *      allocation                  -> PMIX_ERR_BAD_PARAM (kills an
 *                                     unfixed library rather than
 *                                     failing it - see the case)
 *   info count that truncates      -> PMIX_ERR_BAD_PARAM
 *   WILDCARD rank                  -> job-level data handed to the callback
 *   WILDCARD, missing reserved key -> PMIX_ERR_NOT_FOUND, callback untouched
 *   WILDCARD, missing plain key    -> unchanged: success, empty payload
 *   WILDCARD, waiting on the host,
 *      when one proc departs       -> still waiting: the data is not that
 *                                     proc's. The whole job departing does
 *                                     answer it
 *   NULL key, remote rank          -> our host is asked, whatever it told us
 *                                     of the proc before; with IMMEDIATE,
 *                                     answered with that
 *   local rank not yet connected   -> parked, and answered PMIX_ERR_UNREACH
 *                                     by PMIx_server_finalize
 *   empty namespace, with a tracker
 *      already parked on that rank -> PMIX_ERR_BAD_PARAM, and the parked
 *                                     tracker is left alone
 *   deferred get from a peer that
 *      encodes differently         -> answered, once the data lands, in
 *                                     the requester's encoding
 *
 * That last one is about who a deferred answer is packed for. A get that
 * has to wait - for a local target's commit, or a remote target's direct
 * modex - is answered from check_req(), and the answer is copied byte for
 * byte into the reply to the requester. It used to be packed with the
 * server's own peer, so a requester whose encoding differs - a client of
 * an earlier release, or one whose buffer type is not the server's -
 * could not read it. The requester here is a stand-in whose buffer type
 * is the opposite of the server's and, where this build has the legacy
 * modules, whose module is v3; the answer is decoded with it.
 *
 * Every case but the last additionally asserts that the request left
 * local_reqs empty,
 * because a server that parks a request it can never answer hangs the
 * calling client rather than failing it.
 *
 * What this file cannot reach: the companion rule that a reserved key for
 * a *local* target fails fast instead of waiting out a timeout. Getting
 * there needs a local rank that has actually connected, because a
 * registered-but-unconnected one is deferred by the peerid check well
 * above that point - and this test has no real clients. The remote half
 * of the same change is covered by run-server-tests.sh in the swarm.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/gds.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/ptl/ptl_types.h"
#include "src/server/pmix_server_ops.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cost.h"

#define GETUT_NSPACE  "server-get-ut"
#define GETUT_NPROCS  4
#define GETUT_NLOCAL  2   /* ranks 0 and 1 are ours; 2 and 3 are not */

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

/* what the modex callback recorded */
static bool cb_fired = false;
static pmix_status_t cb_status = PMIX_SUCCESS;
static size_t cb_ndata = 0;
static char *cb_data = NULL; /* a copy of the payload, when one was sent */

/* Stand-in for the switchyard's get_cbfunc. The contract is the same:
 * whoever calls it owns answering the client and releasing the caddy, and
 * the release function (if any) frees the returned payload. */
static void get_cbfunc(pmix_status_t status, const char *data, size_t ndata,
                       void *cbdata, pmix_release_cbfunc_t relfn, void *relcbd)
{
    pmix_server_caddy_t *cd = (pmix_server_caddy_t *) cbdata;

    cb_fired = true;
    cb_status = status;
    cb_ndata = ndata;
    free(cb_data);
    cb_data = NULL;
    if (NULL != data && 0 < ndata) {
        cb_data = (char *) malloc(ndata);
        if (NULL != cb_data) {
            memcpy(cb_data, data, ndata);
        }
    }
    if (NULL != relfn) {
        relfn(relcbd);
    }
    PMIX_RELEASE(cd);
}

/* Build the wire form of a GET request: nspace, rank, ninfo, info[],
 * and - when one is given - the key - in the requester's encoding, which
 * is what the server reads it with. */
static pmix_buffer_t *build_get_request(pmix_peer_t *peer, const char *nspace,
                                        pmix_rank_t rank, const char *key,
                                        pmix_info_t *info, size_t ninfo)
{
    pmix_buffer_t *buf;
    pmix_status_t rc;
    char *cptr = (char *) nspace;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return NULL;
    }
    PMIX_BFROPS_PACK(rc, peer, buf, &cptr, 1, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return NULL;
    }
    PMIX_BFROPS_PACK(rc, peer, buf, &rank, 1, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return NULL;
    }
    PMIX_BFROPS_PACK(rc, peer, buf, &ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return NULL;
    }
    if (0 < ninfo) {
        PMIX_BFROPS_PACK(rc, peer, buf, info, ninfo, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(buf);
            return NULL;
        }
    }
    if (NULL != key) {
        cptr = (char *) key;
        PMIX_BFROPS_PACK(rc, peer, buf, &cptr, 1, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(buf);
            return NULL;
        }
    }
    return buf;
}

/* Build a GET request whose info count is a lie: the count is packed but
 * no info structs follow it. A handler that trusts the count never gets as
 * far as the unpack that would have caught it. */
static pmix_buffer_t *build_bad_ninfo_request(const char *nspace, pmix_rank_t rank,
                                              size_t ninfo)
{
    pmix_buffer_t *buf;
    pmix_status_t rc;
    char *cptr = (char *) nspace;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return NULL;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &cptr, 1, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return NULL;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &rank, 1, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return NULL;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return NULL;
    }
    return buf;
}

static pmix_status_t do_bad_ninfo_get(size_t ninfo)
{
    pmix_server_caddy_t *cd;
    pmix_buffer_t *buf;
    pmix_status_t rc;

    cb_fired = false;

    buf = build_bad_ninfo_request(GETUT_NSPACE, 3, ninfo);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(pmix_globals.mypeer);
    cd->peer = pmix_globals.mypeer;
    cd->hdr.tag = 0;

    rc = pmix_server_get(buf, get_cbfunc, cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

/* Drive one server-side GET on behalf of peer. Returns what
 * pmix_server_get() returned; the caddy is released here on the error
 * return exactly as the switchyard does, and by the callback otherwise. */
static pmix_status_t do_get_as(pmix_peer_t *peer, const char *nspace, pmix_rank_t rank,
                               const char *key, pmix_info_t *info, size_t ninfo)
{
    pmix_server_caddy_t *cd;
    pmix_buffer_t *buf;
    pmix_status_t rc;

    cb_fired = false;
    cb_status = PMIX_SUCCESS;
    cb_ndata = 0;

    buf = build_get_request(peer, nspace, rank, key, info, ninfo);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(peer);
    cd->peer = peer;
    cd->hdr.tag = 0;

    rc = pmix_server_get(buf, get_cbfunc, cd);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

static pmix_status_t do_get(const char *nspace, pmix_rank_t rank,
                            const char *key, pmix_info_t *info, size_t ninfo)
{
    return do_get_as(pmix_globals.mypeer, nspace, rank, key, info, ninfo);
}

/* A requester that does not encode the way this server does: the
 * opposite buffer type, and - where this build has it - the v3 module, a
 * fixed-width integer encoding the native one does not share. It has a
 * namespace object of its own, since that is where a peer's encoding
 * lives, and borrows the server's identity, which the access check
 * admits. */
static pmix_peer_t *foreign_peer(void)
{
    pmix_peer_t *peer;
    pmix_namespace_t *ns;

    ns = PMIX_NEW(pmix_namespace_t);
    peer = PMIX_NEW(pmix_peer_t);
    if (NULL == ns || NULL == peer) {
        if (NULL != ns) {
            PMIX_RELEASE(ns);
        }
        if (NULL != peer) {
            PMIX_RELEASE(peer);
        }
        return NULL;
    }
    ns->nspace = strdup(pmix_globals.mypeer->nptr->nspace);
    memcpy(&ns->compat, &pmix_globals.mypeer->nptr->compat, sizeof(ns->compat));
    if (PMIX_BFROP_BUFFER_FULLY_DESC == ns->compat.type) {
        ns->compat.type = PMIX_BFROP_BUFFER_NON_DESC;
    } else {
        ns->compat.type = PMIX_BFROP_BUFFER_FULLY_DESC;
    }
#if PMIX_ENABLE_LEGACY_SUPPORT
    if (NULL != pmix_bfrops_base_assign_module("v3")) {
        ns->compat.bfrops = pmix_bfrops_base_assign_module("v3");
    }
#endif
    peer->nptr = ns;
    PMIX_RETAIN(pmix_globals.mypeer->info);
    peer->info = pmix_globals.mypeer->info;
    memcpy(&peer->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    return peer;
}

/* Store one value for a local rank, as its commit would, and resolve the
 * requests parked on it - on the progress thread, which owns both */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_rank_t rank;
    const char *key;
    const char *val;
    pmix_status_t status;
} landrun_t;

static void land_data(int sd, short args, void *cbdata)
{
    landrun_t *l = (landrun_t *) cbdata;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_proc_t proc;
    pmix_kval_t *kv;

    (void) sd;
    (void) args;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, GETUT_NSPACE)) {
            nptr = ns;
            break;
        }
    }
    l->status = PMIX_ERR_NOT_FOUND;
    if (NULL != nptr) {
        PMIX_LOAD_PROCID(&proc, GETUT_NSPACE, l->rank);
        kv = PMIX_NEW(pmix_kval_t);
        kv->key = strdup(l->key);
        PMIX_VALUE_CREATE(kv->value, 1);
        PMIX_VALUE_LOAD(kv->value, l->val, PMIX_STRING);
        PMIX_GDS_STORE_KV(l->status, pmix_globals.mypeer, &proc, PMIX_LOCAL, kv);
        PMIX_RELEASE(kv);
        if (PMIX_SUCCESS == l->status) {
            l->status = pmix_pending_resolve(nptr, l->rank, PMIX_SUCCESS, NULL);
        }
    }
    PMIX_WAKEUP_THREAD(&l->lock);
}

static pmix_status_t land(pmix_rank_t rank, const char *key, const char *val)
{
    landrun_t l;

    memset(&l, 0, sizeof(l));
    l.rank = rank;
    l.key = key;
    l.val = val;
    PMIX_CONSTRUCT_LOCK(&l.lock);
    PMIX_THREADSHIFT(&l, land_data);
    PMIX_WAIT_THREAD(&l.lock);
    PMIX_DESTRUCT_LOCK(&l.lock);
    return l.status;
}

/* Decode an answer the way the requester would: a byte object holding
 * the target's proc and its values, all in peer's encoding. True if one
 * of the values it carries is key = val */
static bool answer_reads(pmix_peer_t *peer, const char *data, size_t ndata,
                         const char *key, const char *val)
{
    pmix_buffer_t outer, inner;
    pmix_byte_object_t bo;
    pmix_proc_t proc;
    pmix_kval_t kv;
    pmix_status_t rc;
    int32_t cnt;
    bool ok = false;
    char *copy;

    copy = (char *) malloc(ndata);
    if (NULL == copy) {
        return false;
    }
    memcpy(copy, data, ndata);
    PMIX_CONSTRUCT(&outer, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(peer, &outer);
    PMIX_LOAD_BUFFER(peer, &outer, copy, ndata);
    PMIX_BYTE_OBJECT_CONSTRUCT(&bo);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, &outer, &bo, &cnt, PMIX_BYTE_OBJECT);
    if (PMIX_SUCCESS == rc && NULL != bo.bytes) {
        PMIX_CONSTRUCT(&inner, pmix_buffer_t);
        PMIX_BFROPS_ASSIGN_TYPE(peer, &inner);
        PMIX_LOAD_BUFFER(peer, &inner, bo.bytes, bo.size);
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, peer, &inner, &proc, &cnt, PMIX_PROC);
        /* the answer carries every value the server holds for the rank -
         * the per-proc job data the host registered among them - so look
         * for ours rather than expect it first */
        while (PMIX_SUCCESS == rc && !ok && 0 == strcmp(proc.nspace, GETUT_NSPACE)) {
            PMIX_CONSTRUCT(&kv, pmix_kval_t);
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, peer, &inner, &kv, &cnt, PMIX_KVAL);
            ok = (PMIX_SUCCESS == rc && NULL != kv.key && 0 == strcmp(kv.key, key) &&
                  NULL != kv.value && PMIX_STRING == kv.value->type &&
                  NULL != kv.value->data.string && 0 == strcmp(kv.value->data.string, val));
            PMIX_DESTRUCT(&kv);
        }
        PMIX_DESTRUCT(&inner);
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DESTRUCT(&outer);
    return ok;
}

/* Register an nspace with GETUT_NPROCS ranks of which only the first
 * GETUT_NLOCAL are on this node, then register those as clients so the
 * nspace reaches all_registered and the rank walk has something to walk. */
static pmix_status_t register_job(void)
{
    pmix_info_t info[4];
    pmix_nspace_t ns;
    pmix_proc_t proc;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL, *nodelist = NULL;
    uint32_t nprocs = GETUT_NPROCS;
    pmix_rank_t r;

    /* two nodes: ours holds ranks 0 and 1, a second node holds 2 and 3.
     * A single-node map would make every rank local and the local-vs-remote
     * decision this test is about would never be taken. */
    if (0 > asprintf(&nodelist, "%s,server-get-ut-elsewhere", pmix_globals.hostname)) {
        return PMIX_ERR_NOMEM;
    }
    PMIx_generate_regex(nodelist, &noderegex);
    PMIx_generate_ppn("0,1;2,3", &ppnregex);

    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &nprocs, PMIX_UINT32);

    PMIX_LOAD_NSPACE(ns, GETUT_NSPACE);
    /* the second argument is the number of LOCAL procs, not the job size */
    rc = PMIx_server_register_nspace(ns, GETUT_NLOCAL, info, 4, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }

    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    PMIX_INFO_DESTRUCT(&info[3]);
    free(noderegex);
    free(ppnregex);
    free(nodelist);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    for (r = 0; r < GETUT_NLOCAL; r++) {
        PMIX_LOAD_PROCID(&proc, GETUT_NSPACE, r);
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

static bool nothing_parked(void);

/* Register a job with no procs on this node, laid out over nodelist
 * (comma-delimited) as ppn says (';' between nodes, ',' between ranks) -
 * the form PMIx_generate_ppn takes. */
static pmix_status_t register_map_job(const char *nspace, const char *nodelist,
                                      const char *ppn, uint32_t nprocs)
{
    pmix_info_t info[3];
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    size_t n;

    rc = PMIx_generate_regex(nodelist, &noderegex);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    rc = PMIx_generate_ppn(ppn, &ppnregex);
    if (PMIX_SUCCESS != rc) {
        free(noderegex);
        return rc;
    }
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, 0, info, 3, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    free(noderegex);
    free(ppnregex);
    return rc;
}

/* What this server now holds under PMIX_ANL_MAP for nspace - NULL when
 * it holds nothing. Read straight from the store rather than out of the
 * reply, so the case also shows the value was kept for later requests. */
static char *stored_anl_map(const char *nspace)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t opt;
    pmix_kval_t *kv;
    pmix_status_t rc;
    char *map = NULL;

    PMIX_INFO_LOAD(&opt, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_LOAD_PROCID(&proc, nspace, PMIX_RANK_WILDCARD);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &proc;
    cb.key = PMIX_ANL_MAP;
    cb.scope = PMIX_INTERNAL;
    cb.info = &opt;
    cb.ninfo = 1;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    cb.key = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_STRING == kv->value->type &&
            NULL != kv->value->data.string) {
            map = strdup(kv->value->data.string);
        }
    }
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&opt);
    return map;
}

/* Ask for PMIX_ANL_MAP for a job registered with the given layout, and
 * hold both the answer and what was stored against the expected string.
 * A second request must be answered too - from the store this time. */
static void check_anl_map(const char *name, const char *nspace, const char *nodelist,
                          const char *ppn, uint32_t nprocs, const char *expected)
{
    char label[256];
    char *map;
    pmix_status_t rc;

    rc = register_map_job(nspace, nodelist, ppn, nprocs);
    if (PMIX_SUCCESS != rc) {
        snprintf(label, sizeof(label), "%s: job registers (%s)", name, PMIx_Error_string(rc));
        report(label, false);
        return;
    }

    rc = do_get(nspace, PMIX_RANK_WILDCARD, PMIX_ANL_MAP, NULL, 0);
    snprintf(label, sizeof(label), "%s: request answered", name);
    report(label, PMIX_SUCCESS == rc && cb_fired && PMIX_SUCCESS == cb_status && 0 < cb_ndata);
    snprintf(label, sizeof(label), "%s: request parks nothing", name);
    report(label, nothing_parked());

    map = stored_anl_map(nspace);
    snprintf(label, sizeof(label), "%s: stored map is %s (got %s)", name, expected,
             (NULL == map) ? "nothing" : map);
    report(label, NULL != map && 0 == strcmp(map, expected));
    free(map);

    rc = do_get(nspace, PMIX_RANK_WILDCARD, PMIX_ANL_MAP, NULL, 0);
    snprintf(label, sizeof(label), "%s: repeat request answered", name);
    report(label, PMIX_SUCCESS == rc && cb_fired && PMIX_SUCCESS == cb_status && 0 < cb_ndata);
}

static bool nothing_parked(void)
{
    return (0 == pmix_list_get_size(&pmix_server_globals.local_reqs));
}

/* How many requesters are parked on the first (and, where this is used,
 * only) direct-modex tracker. A request that joined a tracker it had no
 * business joining shows up here and nowhere else - the tracker count is
 * unchanged by a join. */
static size_t parked_requesters(void)
{
    pmix_dmdx_local_t *lcd;

    lcd = (pmix_dmdx_local_t *) pmix_list_get_first(&pmix_server_globals.local_reqs);
    if (NULL == lcd ||
        pmix_list_get_end(&pmix_server_globals.local_reqs) == (pmix_list_item_t *) lcd) {
        return 0;
    }
    return pmix_list_get_size(&lcd->loc_reqs);
}

/* A value only the local chain holds is still answered.
 *
 * For a namespace served by gds/shmem3, a fence publishes what its local
 * clients committed at PMIX_LOCAL and PMIX_GLOBAL into the local chain
 * and takes it out of our own store. A client's get of such a key reaches
 * us when it has not read it itself - a tool, a client that fell back to
 * gds/hash - and must be answered from the chain at once, not parked to
 * wait for a commit that already happened. Linux only: shmem3 is not
 * built elsewhere. */
#define SGNS "server-get-shm3"

static void sg_commit(pmix_peer_t *peer, pmix_scope_t scope, const char *key, uint32_t val)
{
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, SGNS, 1);
    kv = PMIX_NEW(pmix_kval_t);
    kv->key = strdup(key);
    PMIX_VALUE_CREATE(kv->value, 1);
    PMIX_VALUE_LOAD(kv->value, &val, PMIX_UINT32);
    PMIX_GDS_LOCAL_COMMITTING(rc, peer->nptr, peer, &proc, scope, kv);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, kv);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_LOCAL_COMMITTED(rc, peer->nptr, peer, &proc, kv);
    }
    PMIX_RELEASE(kv);
}

static bool sg_in_our_store(const char *key, pmix_scope_t scope)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_status_t rc;
    bool found;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, SGNS, 1);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = scope;
    cb.scope_exact = true;
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    found = (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return found;
}

/* Ask for a refresh of rank 1's data on behalf of "peer", and say which of
 * "k1" and "k2" the answer queued to it carries. */
static pmix_status_t sg_refresh(pmix_peer_t *peer, const char *k1, const char *k2,
                                bool *has1, bool *has2)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_ptl_send_t *snd;
    pmix_kval_t *kv;
    pmix_rank_t rank = 1;
    pmix_status_t rc, status = PMIX_ERR_NOT_FOUND;
    char *cptr = (char *) SGNS;
    int32_t cnt;

    *has1 = false;
    *has2 = false;
    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &cptr, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &rank, 1, PMIX_PROC_RANK);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    cd = PMIX_NEW(pmix_server_caddy_t);
    PMIX_RETAIN(peer);
    cd->peer = peer;
    cd->hdr.tag = 0;
    rc = pmix_server_refresh_cache(cd, buf, NULL);
    PMIX_RELEASE(buf);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
        return rc;
    }
    snd = (pmix_ptl_send_t *) peer->send_msg;
    peer->send_msg = NULL;
    if (NULL == snd || NULL == snd->data) {
        return PMIX_ERR_NOT_FOUND;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, snd->data, &status, &cnt, PMIX_STATUS);
    while (PMIX_SUCCESS == rc) {
        kv = PMIX_NEW(pmix_kval_t);
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, snd->data, kv, &cnt, PMIX_KVAL);
        if (PMIX_SUCCESS == rc && NULL != kv->key) {
            *has1 = *has1 || 0 == strcmp(kv->key, k1);
            *has2 = *has2 || 0 == strcmp(kv->key, k2);
        }
        PMIX_RELEASE(kv);
    }
    PMIX_RELEASE(snd);
    return status;
}

/* The host's own PMIx_Get of rank 1's key, at "scope" (UNDEF: none
 * given): true if it reads "want". */
static bool sg_host_get(const char *key, uint32_t want, pmix_scope_t scope)
{
    pmix_proc_t proc;
    pmix_value_t *val = NULL;
    pmix_info_t info;
    pmix_status_t rc;
    bool ok;

    PMIX_LOAD_PROCID(&proc, SGNS, 1);
    PMIX_INFO_LOAD(&info, PMIX_DATA_SCOPE, &scope, PMIX_SCOPE);
    rc = PMIx_Get(&proc, key, (PMIX_SCOPE_UNDEF == scope) ? NULL : &info,
                  (PMIX_SCOPE_UNDEF == scope) ? 0 : 1, &val);
    PMIX_INFO_DESTRUCT(&info);
    ok = (PMIX_SUCCESS == rc && NULL != val && PMIX_UINT32 == val->type &&
          want == val->data.uint32);
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }
    return ok;
}

/* The host's own PMIx_Get of rank 1's key at PMIX_GLOBAL, which returns
 * every copy: true if it reads exactly "a" and "b". */
static bool sg_host_get_both(const char *key, uint32_t a, uint32_t b)
{
    pmix_proc_t proc;
    pmix_value_t *val = NULL;
    pmix_info_t info, *iptr;
    pmix_scope_t scope = PMIX_GLOBAL;
    pmix_status_t rc;
    bool ok = false, sa = false, sb = false;
    size_t n;

    PMIX_LOAD_PROCID(&proc, SGNS, 1);
    PMIX_INFO_LOAD(&info, PMIX_DATA_SCOPE, &scope, PMIX_SCOPE);
    rc = PMIx_Get(&proc, key, &info, 1, &val);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS == rc && NULL != val && PMIX_DATA_ARRAY == val->type &&
        NULL != val->data.darray && PMIX_INFO == val->data.darray->type &&
        2 == val->data.darray->size) {
        iptr = (pmix_info_t *) val->data.darray->array;
        for (n = 0; n < 2; n++) {
            if (PMIX_UINT32 == iptr[n].value.type) {
                sa = sa || a == iptr[n].value.data.uint32;
                sb = sb || b == iptr[n].value.data.uint32;
            }
        }
        ok = sa && sb;
    }
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }
    return ok;
}

/* The host's own PMIx_Query_info for rank 1's key: true if it is answered
 * with "want". */
static bool sg_query(const char *key, uint32_t want)
{
    pmix_query_t *q;
    pmix_info_t *results = NULL;
    pmix_proc_t proc;
    size_t nresults = 0, n;
    pmix_status_t rc;
    bool ok = false;

    PMIX_LOAD_PROCID(&proc, SGNS, 1);
    PMIX_QUERY_CREATE(q, 1);
    PMIX_ARGV_APPEND(rc, q[0].keys, key);
    PMIX_QUERY_QUALIFIERS_CREATE(&q[0], 1);
    PMIX_INFO_LOAD(&q[0].qualifiers[0], PMIX_PROCID, &proc, PMIX_PROC);
    rc = PMIx_Query_info(q, 1, &results, &nresults);
    for (n = 0; PMIX_SUCCESS == rc && n < nresults; n++) {
        if (PMIX_CHECK_KEY(&results[n], key) && PMIX_UINT32 == results[n].value.type &&
            want == results[n].value.data.uint32) {
            ok = true;
        }
    }
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_QUERY_FREE(q, 1);
    return ok;
}

static void test_shmem3_published(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t info[3], dir;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_rank_info_t *rinfo;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_nspace_t nspace;
    pmix_proc_t proc;
    pmix_status_t rc;
    uint32_t nprocs = 2;
    pmix_rank_t r;

    fprintf(stdout, "\n-- a value only shmem3's local chain holds is answered --\n");
    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, pmix_globals.hostname, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, "0-1", PMIX_STRING);
    PMIX_LOAD_NSPACE(nspace, SGNS);
    rc = PMIx_server_register_nspace(nspace, 2, info, 3, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    for (r = 0; r < 2 && (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc); r++) {
        PMIX_LOAD_PROCID(&proc, SGNS, r);
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, SGNS)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || 0 == pmix_list_get_size(&nptr->ranks)) {
        report("shmem3: a job served by shmem3 registers", false);
        return;
    }
    /* what a client's connection would have given the namespace */
    memcpy(&nptr->compat, &pmix_globals.mypeer->nptr->compat, sizeof(pmix_personality_t));
    nptr->compat.gds = mod;
    rinfo = (pmix_rank_info_t *) pmix_list_get_first(&nptr->ranks);
    peer = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    PMIX_RETAIN(rinfo);
    peer->info = rinfo;
    memcpy(&peer->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);

    sg_commit(peer, PMIX_LOCAL, "sg.l", 8);
    sg_commit(peer, PMIX_GLOBAL, "sg.g", 7);
    /* one key, a value for this node and another for the rest */
    sg_commit(peer, PMIX_LOCAL, "sg.both", 4);
    sg_commit(peer, PMIX_REMOTE, "sg.both", 5);
    report("shmem3: before the fence the host reads a two-scope key's PMIX_LOCAL value",
           sg_host_get("sg.both", 4, PMIX_SCOPE_UNDEF));
    report("shmem3: ...and both of its values at PMIX_GLOBAL",
           sg_host_get_both("sg.both", 4, 5));
    PMIX_GDS_BUILD_LOCAL(rc, nptr);
    report("shmem3: a fence publishes the values and takes them out of our store",
           PMIX_SUCCESS == rc && !sg_in_our_store("sg.l", PMIX_LOCAL) &&
           !sg_in_our_store("sg.g", PMIX_GLOBAL));

    rc = do_get(SGNS, 1, "sg.l", NULL, 0);
    report("shmem3: a get of a published PMIX_LOCAL value is answered at once",
           PMIX_SUCCESS == rc && cb_fired && PMIX_SUCCESS == cb_status && 0 < cb_ndata &&
           nothing_parked());
    rc = do_get(SGNS, 1, "sg.g", NULL, 0);
    report("shmem3: ...and of a published PMIX_GLOBAL one",
           PMIX_SUCCESS == rc && cb_fired && PMIX_SUCCESS == cb_status && 0 < cb_ndata &&
           nothing_parked());
    {
        bool hl, hg;

        rc = sg_refresh(peer, "sg.l", "sg.g", &hl, &hg);
        report("shmem3: a refresh of the rank's data carries both published values",
               PMIX_SUCCESS == rc && hl && hg);
    }
    report("shmem3: the host's own get reads a published PMIX_LOCAL value",
           sg_host_get("sg.l", 8, PMIX_SCOPE_UNDEF));
    report("shmem3: ...and a published PMIX_GLOBAL one",
           sg_host_get("sg.g", 7, PMIX_SCOPE_UNDEF));
    report("shmem3: ...and still a two-scope key's PMIX_LOCAL value after the fence",
           sg_host_get("sg.both", 4, PMIX_SCOPE_UNDEF));
    report("shmem3: ...and its PMIX_REMOTE value when asked for that scope",
           sg_host_get("sg.both", 5, PMIX_REMOTE));
    report("shmem3: ...and both of its values at PMIX_GLOBAL",
           sg_host_get_both("sg.both", 4, 5));
    report("shmem3: a query for a published value is answered here",
           sg_query("sg.l", 8));

    PMIX_RELEASE(peer);
    PMIx_server_deregister_nspace(nspace, NULL, NULL);
}

/* A host that takes a direct modex request and answers it when told to */
static pmix_modex_cbfunc_t dm_cbfunc = NULL;
static void *dm_cbdata = NULL;

static pmix_status_t dm_stub(const pmix_proc_t *proc, const pmix_info_t info[], size_t ninfo,
                             pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, info, ninfo);

    dm_cbfunc = cbfunc;
    dm_cbdata = cbdata;
    return PMIX_SUCCESS;
}

/* Who is told when a proc departs.
 *
 * A request for data of the job, a node or an application names the
 * WILDCARD rank. A name comparison that treats that as "any rank" takes it
 * for a request that the departing proc was to answer, and tells the
 * requester that the data is gone while the host is still fetching it.
 * Only the whole job departing ends such a request; one proc departing
 * ends the requests that name that proc. */
static void test_departures(void)
{
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_peer_t *peer;
    pmix_rank_info_t *info;
    pmix_proc_t proc;
    pmix_status_t rc;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, GETUT_NSPACE)) {
            nptr = ns;
        }
    }
    if (NULL == nptr || 0 == pmix_list_get_size(&nptr->ranks)) {
        report("found a local rank to have depart", 0);
        return;
    }
    info = (pmix_rank_info_t *) pmix_list_get_first(&nptr->ranks);
    peer = PMIX_NEW(pmix_peer_t);
    if (NULL == peer) {
        report("created a peer to have depart", 0);
        return;
    }
    PMIX_RETAIN(info);
    peer->info = info;

    pmix_host_server.direct_modex = dm_stub;

    rc = do_get(GETUT_NSPACE, PMIX_RANK_WILDCARD, PMIX_FABRIC_COORDINATES, NULL, 0);
    report("WILDCARD request waits on the host",
           PMIX_SUCCESS == rc && !cb_fired && NULL != dm_cbfunc && 1 == parked_requesters());

    pmix_server_purge_events(peer, NULL, PMIX_ERR_LOST_CONNECTION);
    report("a peer departing leaves a WILDCARD request waiting",
           !cb_fired && 1 == parked_requesters());

    PMIX_LOAD_PROCID(&proc, GETUT_NSPACE, 1);
    pmix_server_purge_events(NULL, &proc, PMIX_ERR_LOST_CONNECTION);
    report("a proc departing leaves a WILDCARD request waiting",
           !cb_fired && 1 == parked_requesters());

    PMIX_LOAD_PROCID(&proc, GETUT_NSPACE, PMIX_RANK_WILDCARD);
    pmix_server_purge_events(NULL, &proc, PMIX_ERR_NOT_FOUND);
    report("the job departing answers a WILDCARD request",
           cb_fired && PMIX_ERR_NOT_FOUND == cb_status && nothing_parked());

    /* the host still owes us its answer, and is owed its reference back */
    if (NULL != dm_cbfunc) {
        dm_cbfunc(PMIX_ERR_NOT_FOUND, NULL, 0, dm_cbdata, NULL, NULL);
    }
    pmix_host_server.direct_modex = NULL;

    /* a request that does name a proc */
    rc = do_get(GETUT_NSPACE, info->pname.rank, "some.local.key", NULL, 0);
    PMIX_LOAD_PROCID(&proc, GETUT_NSPACE, info->pname.rank + 1);
    pmix_server_purge_events(NULL, &proc, PMIX_ERR_LOST_CONNECTION);
    report("another proc departing leaves a proc's request waiting",
           PMIX_SUCCESS == rc && !cb_fired && 1 == parked_requesters());
    pmix_server_purge_events(peer, NULL, PMIX_ERR_LOST_CONNECTION);
    report("the proc departing answers its request",
           cb_fired && PMIX_ERR_LOST_CONNECTION == cb_status && nothing_parked());

    PMIX_RELEASE(peer);
}

/* Everything about a proc on another node. Our host told us something of
 * every proc in the job, so there is always an answer here - but not what
 * the proc posted, which only its own server has. So the host is asked,
 * unless the requester will not wait */
static void test_null_key(void)
{
    pmix_info_t imm;
    pmix_status_t rc;
    bool flag = true;

    pmix_host_server.direct_modex = dm_stub;
    dm_cbfunc = NULL;

    PMIX_INFO_LOAD(&imm, PMIX_IMMEDIATE, &flag, PMIX_BOOL);
    rc = do_get(GETUT_NSPACE, 3, NULL, &imm, 1);
    PMIX_INFO_DESTRUCT(&imm);
    report("a NULL key with IMMEDIATE is answered with what we hold",
           PMIX_SUCCESS == rc && cb_fired && PMIX_SUCCESS == cb_status && 0 < cb_ndata &&
           NULL == dm_cbfunc);

    rc = do_get(GETUT_NSPACE, 3, NULL, NULL, 0);
    report("a NULL key for a remote proc asks the host",
           PMIX_SUCCESS == rc && !cb_fired && NULL != dm_cbfunc && 1 == parked_requesters());
    if (NULL != dm_cbfunc) {
        dm_cbfunc(PMIX_ERR_NOT_FOUND, NULL, 0, dm_cbdata, NULL, NULL);
        for (int n = 0; n < 200 && !cb_fired; n++) {
            usleep(10000);
        }
    }
    report("...and is given the host's answer",
           cb_fired && PMIX_ERR_NOT_FOUND == cb_status && nothing_parked());
    pmix_host_server.direct_modex = NULL;
}

/* a requester with an identity of its own, so that what is counted for it
 * is not counted for this server */
static pmix_peer_t *requester(pmix_rank_t rank)
{
    pmix_peer_t *peer = PMIX_NEW(pmix_peer_t);

    PMIX_RETAIN(pmix_globals.mypeer->nptr);
    peer->nptr = pmix_globals.mypeer->nptr;
    memcpy(&peer->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->pname.nspace = strdup(pmix_globals.mypeer->info->pname.nspace);
    peer->info->pname.rank = rank;
    peer->info->uid = pmix_globals.mypeer->info->uid;
    peer->info->gid = pmix_globals.mypeer->info->gid;
    return peer;
}

static void nothing(int sd, short args, void *cbdata)
{
    landrun_t *l = (landrun_t *) cbdata;

    (void) sd;
    (void) args;
    PMIX_WAKEUP_THREAD(&l->lock);
}

/* what the progress thread is doing now is over */
static void progress_barrier(void)
{
    landrun_t l;

    memset(&l, 0, sizeof(l));
    PMIX_CONSTRUCT_LOCK(&l.lock);
    PMIX_THREADSHIFT(&l, nothing);
    PMIX_WAIT_THREAD(&l.lock);
    PMIX_DESTRUCT_LOCK(&l.lock);
}

/* a get that is to time out after a second, and has */
static bool timed_out_get(pmix_peer_t *peer, bool with_host)
{
    pmix_dmdx_local_t *lcd;
    pmix_info_t tmo;
    pmix_status_t rc;
    int n, secs = 1;

    PMIX_INFO_LOAD(&tmo, PMIX_TIMEOUT, &secs, PMIX_INT);
    rc = do_get_as(peer, GETUT_NSPACE, 1, "getut.never", &tmo, 1);
    PMIX_INFO_DESTRUCT(&tmo);
    if (PMIX_SUCCESS != rc || cb_fired || nothing_parked()) {
        return false;
    }
    if (with_host) {
        /* as when the job's registration showed the target to be elsewhere */
        lcd = (pmix_dmdx_local_t *) pmix_list_get_last(&pmix_server_globals.local_reqs);
        lcd->requested = true;
    }
    for (n = 0; n < 1000 && !cb_fired; n++) {
        usleep(10000);
    }
    /* the rest of what the timer does follows the callback */
    progress_barrier();
    return cb_fired && PMIX_ERR_TIMEOUT == cb_status;
}

/* a host that has yet to answer anything it was asked */
static struct {
    pmix_modex_cbfunc_t cbfunc;
    void *cbdata;
} owed[COST_FACTOR * 1024];
static size_t nowed = 0;

static pmix_status_t owing_stub(const pmix_proc_t *proc, const pmix_info_t info[], size_t ninfo,
                                pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, info, ninfo);

    if (COST_FACTOR * 1024 == nowed) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    owed[nowed].cbfunc = cbfunc;
    owed[nowed].cbdata = cbdata;
    ++nowed;
    return PMIX_SUCCESS;
}

/* n gets for as many targets on other nodes, each of them answered */
static void many_gets(size_t n, void *arg)
{
    size_t m;

    for (m = 0; m < n; m++) {
        if (PMIX_SUCCESS != do_get_as((pmix_peer_t *) arg, GETUT_NSPACE, 100 + m, "getut.never",
                                      NULL, 0)) {
            report("index: a get is taken", 0);
            break;
        }
    }
    for (m = 0; m < nowed; m++) {
        owed[m].cbfunc(PMIX_ERR_NOT_FOUND, NULL, 0, owed[m].cbdata, NULL, NULL);
    }
    nowed = 0;
    progress_barrier();
}

/* What waits for a requester goes with it, and there is a limit to it */
static void test_waiting(void)
{
    pmix_peer_t *p1 = requester(11), *p2 = requester(12);
    pmix_dmdx_local_t *lcd;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_status_t rc;
    size_t held, more, nlocal;
    pmix_proc_t gone;
    int n;

    PMIX_LOAD_PROCID(&gone, p1->info->pname.nspace, p1->info->pname.rank);
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, GETUT_NSPACE)) {
            nptr = ns;
        }
    }

    rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    report("waiting: a get that has to wait is counted for its requester",
           PMIX_SUCCESS == rc && !cb_fired && 1 == p1->info->ngets);
    pmix_server_purge_events(p2, NULL, PMIX_ERR_LOST_CONNECTION);
    report("waiting: another process leaving does not end it",
           !cb_fired && 1 == parked_requesters());
    pmix_server_purge_events(p1, NULL, PMIX_ERR_LOST_CONNECTION);
    report("waiting: the requester leaving does",
           cb_fired && 0 == p1->info->ngets && nothing_parked());

    report("waiting: a get times out", timed_out_get(p1, false));
    report("waiting: and leaves nothing behind", nothing_parked() && 0 == p1->info->ngets);

    report("waiting: a get the host has times out", timed_out_get(p1, true));
    report("waiting: its record stays, and stays counted",
           !nothing_parked() && 0 == parked_requesters() && 1 == p1->info->ngets);
    rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    report("waiting: asking again joins that record",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&pmix_server_globals.local_reqs) &&
           1 == parked_requesters() && 1 == p1->info->ngets);
    pmix_server_purge_events(p1, NULL, PMIX_ERR_LOST_CONNECTION);
    report("waiting: the requester disconnecting is answered, and the record stays",
           cb_fired && PMIX_ERR_LOST_CONNECTION == cb_status && !nothing_parked() &&
               0 == parked_requesters() && 1 == p1->info->ngets);
    pmix_server_purge_events(p1, NULL, PMIX_ERR_LOST_CONNECTION);
    report("waiting: and is counted once, though it disconnects again",
           !nothing_parked() && 1 == p1->info->ngets);
    pmix_server_purge_events(NULL, &gone, PMIX_ERR_LOST_CONNECTION);
    report("waiting: the host deregistering the requester ends it",
           nothing_parked() && 0 == p1->info->ngets && 0 == p1->info->nbytes);
    rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    lcd = (pmix_dmdx_local_t *) pmix_list_get_last(&pmix_server_globals.local_reqs);
    lcd->requested = true;
    pmix_server_purge_events(NULL, &gone, PMIX_ERR_LOST_CONNECTION);
    report("waiting: and one it still waits on",
           PMIX_SUCCESS == rc && cb_fired && nothing_parked() && 0 == p1->info->ngets);

    /* the same with a host that has yet to answer */
    pmix_host_server.direct_modex = owing_stub;
    pmix_server_globals.get_limit = 2;
    for (n = 0; n < 2; n++) {
        rc = do_get_as(p1, GETUT_NSPACE, 100 + n, "getut.never", NULL, 0);
        report("waiting: the host is asked", PMIX_SUCCESS == rc && (size_t) n + 1 == nowed);
    }
    pmix_server_purge_events(p1, NULL, PMIX_ERR_LOST_CONNECTION);
    report("waiting: what the host owes is counted for a requester that disconnected",
           0 == parked_requesters() && 2 == p1->info->ngets);
    rc = do_get_as(p1, GETUT_NSPACE, 102, "getut.never", NULL, 0);
    report("waiting: which is at its limit when it is back",
           PMIX_ERR_OUT_OF_RESOURCE == rc && 2 == nowed);
    pmix_server_globals.get_limit = PMIX_GET_LIMIT;
    rc = do_get_as(p1, GETUT_NSPACE, 100, "getut.never", NULL, 0);
    report("waiting: and asking again does not ask the host again",
           PMIX_SUCCESS == rc && !cb_fired && 2 == nowed && 2 == p1->info->ngets);
    for (held = 0; held < nowed; held++) {
        owed[held].cbfunc(PMIX_ERR_NOT_FOUND, NULL, 0, owed[held].cbdata, NULL, NULL);
    }
    nowed = 0;
    progress_barrier();
    report("waiting: the host's answers end them all",
           cb_fired && PMIX_ERR_NOT_FOUND == cb_status && nothing_parked() &&
               0 == p1->info->ngets && 0 == p1->info->nbytes);
    pmix_host_server.direct_modex = NULL;

    report("waiting: a third one the host has times out", timed_out_get(p1, true));
    lcd = (pmix_dmdx_local_t *) pmix_list_get_last(&pmix_server_globals.local_reqs);
    /* as the host does until it answers */
    PMIX_RETAIN(lcd);
    pmix_server_fail_local_reqs(lcd, PMIX_ERR_LOST_CONNECTION);
    report("waiting: it is not counted once its target has left",
           nothing_parked() && 0 == p1->info->ngets && NULL == lcd->holder);
    PMIX_RELEASE(lcd);

    pmix_server_globals.get_limit = 3;
    for (n = 0, rc = PMIX_SUCCESS; PMIX_SUCCESS == rc && n < 10; n++) {
        rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    }
    report("waiting: a process has a limit, and is told when it is there",
           4 == n && PMIX_ERR_OUT_OF_RESOURCE == rc && 3 == parked_requesters());
    report("waiting: another process has its own",
           PMIX_SUCCESS == do_get_as(p2, GETUT_NSPACE, 1, "getut.never", NULL, 0));
    pmix_server_globals.get_limit = PMIX_GET_LIMIT;
    pmix_server_purge_events(p1, NULL, PMIX_ERR_LOST_CONNECTION);
    pmix_server_purge_events(p2, NULL, PMIX_ERR_LOST_CONNECTION);
    report("waiting: nothing is left of either", nothing_parked());

    /* what they hold is kept to a limit as well */
    rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    held = p1->info->nbytes;
    report("waiting: what a get sent is counted for its requester",
           PMIX_SUCCESS == rc && strlen("getut.never") < held);
    rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    more = p1->info->nbytes - held;
    report("waiting: so is what a second one sent", PMIX_SUCCESS == rc && 0 < more);
    pmix_server_globals.byte_limit = p1->info->nbytes + more;
    rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    report("waiting: one that just fits is taken", PMIX_SUCCESS == rc);
    rc = do_get_as(p1, GETUT_NSPACE, 1, "getut.never", NULL, 0);
    report("waiting: one that does not fit is refused",
           PMIX_ERR_OUT_OF_RESOURCE == rc && 3 == parked_requesters());
    rc = do_get_as(p1, GETUT_NSPACE, 0, "getut.never", NULL, 0);
    report("waiting: nor does one for another target, which leaves nothing",
           PMIX_ERR_OUT_OF_RESOURCE == rc &&
               1 == pmix_list_get_size(&pmix_server_globals.local_reqs));
    pmix_server_globals.byte_limit = PMIX_BYTE_LIMIT;
    pmix_server_purge_events(p1, NULL, PMIX_ERR_LOST_CONNECTION);
    report("waiting: what is gone is not counted", nothing_parked() && 0 == p1->info->nbytes);
    report("waiting: one the host has times out", timed_out_get(p1, true));
    report("waiting: what its record holds stays counted", 0 < p1->info->nbytes);
    pmix_server_purge_events(NULL, &gone, PMIX_ERR_LOST_CONNECTION);
    report("waiting: until that goes too", nothing_parked() && 0 == p1->info->nbytes);

    /* requesters of different identities have a tracker each for the same
     * target, and one that is resolved leaves the others alone */
    p2->info->gid = p1->info->gid + 1;
    rc = (NULL == nptr) ? PMIX_ERR_NOT_FOUND
                        : do_get_as(p1, GETUT_NSPACE, 1, "getut.index", NULL, 0);
    if (PMIX_SUCCESS == rc) {
        rc = do_get_as(p2, GETUT_NSPACE, 1, "getut.index", NULL, 0);
    }
    if (PMIX_SUCCESS == rc) {
        /* one that names no rank waits only where all the ranks are */
        nlocal = nptr->nlocalprocs;
        nptr->nlocalprocs = nptr->nprocs;
        rc = do_get_as(p1, GETUT_NSPACE, PMIX_RANK_UNDEF, "getut.index", NULL, 0);
        nptr->nlocalprocs = nlocal;
    }
    if (PMIX_SUCCESS == rc) {
        rc = do_get_as(p1, GETUT_NSPACE, 0, "getut.index", NULL, 0);
    }
    report("index: each identity, and each target, has a tracker",
           PMIX_SUCCESS == rc && 4 == pmix_list_get_size(&pmix_server_globals.local_reqs));
    pmix_server_purge_events(p2, NULL, PMIX_ERR_LOST_CONNECTION);
    report("index: one of two for a target can go",
           3 == pmix_list_get_size(&pmix_server_globals.local_reqs) && 3 == p1->info->ngets);
    rc = do_get_as(p2, GETUT_NSPACE, 1, "getut.index", NULL, 0);
    report("index: and come back",
           PMIX_SUCCESS == rc && 4 == pmix_list_get_size(&pmix_server_globals.local_reqs));
    rc = land(1, "getut.index", "found");
    report("index: a commit answers all that wait for its rank, and those that named none",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&pmix_server_globals.local_reqs) &&
               1 == p1->info->ngets && 0 == p2->info->ngets);
    pmix_server_purge_events(p1, NULL, PMIX_ERR_LOST_CONNECTION);
    report("index: the last one goes with its requester", nothing_parked());

    pmix_host_server.direct_modex = owing_stub;
    report("index: the cost of waiting gets follows how many there are",
           cost_follows_input("waiting gets", many_gets, 1024, p1));
    pmix_host_server.direct_modex = NULL;
    report("index: and nothing is left of them", nothing_parked() && 0 == p1->info->nbytes);

    PMIX_RELEASE(p1);
    PMIX_RELEASE(p2);
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_status_t rc;
    pmix_info_t imm;
    pmix_info_t scopeinfo;
    pmix_scope_t scope;
    bool flag = true;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_get: server-side PMIx_Get unit tests\n");

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* the stub module has no direct_modex, which is the configuration these
     * tests need - assert it rather than assume it */
    if (NULL != pmix_host_server.direct_modex) {
        fprintf(stderr, "test setup error: host module advertises direct_modex\n");
        PMIx_server_finalize();
        return 1;
    }

    rc = register_job();
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "register_job failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }

    /* --- a rank that is not one of ours is remote ------------------- */
    rc = do_get(GETUT_NSPACE, 3, "some.remote.key", NULL, 0);
    report("remote rank reports not-found", PMIX_ERR_NOT_FOUND == rc);
    report("remote rank parks nothing", nothing_parked());

    /* rank 2 is the other non-local one - same answer */
    rc = do_get(GETUT_NSPACE, 2, "some.remote.key", NULL, 0);
    report("second remote rank reports not-found", PMIX_ERR_NOT_FOUND == rc);
    report("second remote rank parks nothing", nothing_parked());

    /* --- an nspace we have never heard of --------------------------- */
    rc = do_get("no-such-nspace", 0, "some.key", NULL, 0);
    report("unknown nspace reports not-found", PMIX_ERR_NOT_FOUND == rc);
    report("unknown nspace parks nothing", nothing_parked());

    /* --- the same, but the caller refuses to wait ------------------- */
    PMIX_INFO_LOAD(&imm, PMIX_IMMEDIATE, &flag, PMIX_BOOL);
    rc = do_get("no-such-nspace", 0, "some.key", &imm, 1);
    report("unknown nspace with IMMEDIATE reports not-found", PMIX_ERR_NOT_FOUND == rc);
    report("unknown nspace with IMMEDIATE parks nothing", nothing_parked());

    /* --- a mistyped PMIX_DATA_SCOPE qualifier ----------------------- */
    /* the directive arrives off the wire, so its type tag is the peer's
     * word. Read raw, the scope would be the low bytes of a pointer -
     * which cannot crash (a scope is only ever compared, never used as an
     * index) but selects which table is searched, so the request would be
     * answered confidently and wrongly */
    PMIX_INFO_LOAD(&scopeinfo, PMIX_DATA_SCOPE, "not-a-scope", PMIX_STRING);
    rc = do_get(GETUT_NSPACE, 0, "some.local.key", &scopeinfo, 1);
    report("mistyped PMIX_DATA_SCOPE is rejected", PMIX_ERR_BAD_PARAM == rc);
    report("mistyped PMIX_DATA_SCOPE parks nothing", nothing_parked());
    PMIX_INFO_DESTRUCT(&scopeinfo);

    /* and a well-formed one still reaches the ordinary answer */
    scope = PMIX_LOCAL;
    PMIX_INFO_LOAD(&scopeinfo, PMIX_DATA_SCOPE, &scope, PMIX_SCOPE);
    rc = do_get(GETUT_NSPACE, 3, "some.remote.key", &scopeinfo, 1);
    report("well-formed PMIX_DATA_SCOPE is accepted", PMIX_ERR_BAD_PARAM != rc);
    PMIX_INFO_DESTRUCT(&scopeinfo);

    /* --- a local rank that has not connected yet -------------------- */
    rc = do_get(GETUT_NSPACE, 0, "some.local.key", &imm, 1);
    report("unconnected local rank with IMMEDIATE reports not-found",
           PMIX_ERR_NOT_FOUND == rc);
    report("unconnected local rank with IMMEDIATE parks nothing", nothing_parked());
    PMIX_INFO_DESTRUCT(&imm);

    /* --- a lying info count off the wire ---------------------------- */
    /* The count is packed and no info structs follow it, so nothing
     * downstream screens it. PMIx_Info_create multiplies it by
     * sizeof(pmix_info_t) with no overflow guard and then constructs that
     * many elements, so this value - chosen to wrap the product - hands
     * back a two-element allocation the constructor loop walks off the end
     * of. Like the info-count case in server_fence.c, this one kills an
     * unfixed library rather than failing it. */
    rc = do_bad_ninfo_get((SIZE_MAX / sizeof(pmix_info_t)) + 2);
    report("wrapping info count is rejected", PMIX_ERR_BAD_PARAM == rc);
    report("wrapping info count parks nothing", nothing_parked());

    /* the same screen catches the count that merely truncates: it names a
     * different number of directives than the scan below the unpack walks.
     * Express it in terms of INT32_MAX rather than a shift, so it is still
     * a rejected value where size_t is 32 bits wide */
    rc = do_bad_ninfo_get(((size_t) INT32_MAX) + 1);
    report("truncating info count is rejected", PMIX_ERR_BAD_PARAM == rc);
    report("truncating info count parks nothing", nothing_parked());

    /* --- job-level data still comes back ---------------------------- */
    rc = do_get(GETUT_NSPACE, PMIX_RANK_WILDCARD, PMIX_JOB_SIZE, NULL, 0);
    report("wildcard get succeeds", PMIX_SUCCESS == rc);
    report("wildcard get answered the caller", cb_fired && PMIX_SUCCESS == cb_status);
    report("wildcard get returned a payload", 0 < cb_ndata);
    report("wildcard get parks nothing", nothing_parked());

    /* --- a reserved key we were never given ------------------------- */
    /* The job registered above supplies no such key, so the job-level
     * fetch finds nothing. That must NOT be answered as a success with an
     * empty payload - the client cannot tell that apart from the value
     * being absent, and it forecloses the one party that may still have
     * it. The request goes up instead, and because this host module has
     * no direct_modex it comes straight back as not-found. */
    rc = do_get(GETUT_NSPACE, PMIX_RANK_WILDCARD, "pmix.getut.absent", NULL, 0);
    report("wildcard get of a missing reserved key reports not-found",
           PMIX_ERR_NOT_FOUND == rc);
    report("wildcard get of a missing reserved key answers nothing", !cb_fired);
    report("wildcard get of a missing reserved key parks nothing", nothing_parked());

    /* --- the same, for a key that is not reserved -------------------- */
    /* Only reserved keys are surfaced to the host: a non-reserved key is
     * put by a process, so a job-level miss on one says nothing about
     * what the host knows. This case is here to pin that narrowing - it
     * still takes the original path and answers with an empty payload. */
    rc = do_get(GETUT_NSPACE, PMIX_RANK_WILDCARD, "getut.absent", NULL, 0);
    report("wildcard get of a missing non-reserved key still succeeds",
           PMIX_SUCCESS == rc);
    report("wildcard get of a missing non-reserved key answered the caller",
           cb_fired && PMIX_SUCCESS == cb_status);
    report("wildcard get of a missing non-reserved key parks nothing",
           nothing_parked());

    /* --- PMIX_ANL_MAP worked out from the job's own map --------------- */
    /* None of these jobs is given PMIX_ANL_MAP by its host, so each
     * answer is computed by the server from the node list and per-node
     * peers, and stored for the job's other procs. Each layout is one a
     * PMI-2 reader expands back to the same placement: blocks are
     * expanded in order and cycled when ranks remain. */
    check_anl_map("ANL map by slot", "anl-ut-slot", "anlut-a,anlut-b", "0,1;2,3", 4,
                  "(vector,(0,2,2))");
    check_anl_map("ANL map by node", "anl-ut-node", "anlut-a,anlut-b", "0,2;1,3", 4,
                  "(vector,(0,2,1))");
    check_anl_map("ANL map uneven", "anl-ut-uneven", "anlut-a,anlut-b", "0,1,2;3", 4,
                  "(vector,(0,1,3),(1,1,1))");
    /* the last pass over the nodes is cut short, and is still one block */
    check_anl_map("ANL map short last pass", "anl-ut-wrap", "anlut-a,anlut-b,anlut-c",
                  "0,3,6;1,4;2,5", 7, "(vector,(0,3,1))");
    /* node ids follow rank order, not the order the host listed nodes */
    check_anl_map("ANL map renumbered", "anl-ut-renum", "anlut-a,anlut-b", "2,3;0,1", 4,
                  "(vector,(0,2,2))");
    /* a cycle of two different blocks */
    check_anl_map("ANL map two-block cycle", "anl-ut-twoblk", "anlut-a,anlut-b,anlut-c",
                  "0,1,4,5;2,6;3,7", 8, "(vector,(0,1,2),(1,2,1))");
    /* a node in the map that hosts none of the job's ranks */
    check_anl_map("ANL map with an empty node", "anl-ut-empty", "anlut-a,anlut-b,anlut-c",
                  "0,1;;2,3", 4, "(vector,(0,2,2))");

    /* A placement no shorter description fits: two hundred nodes taking
     * one and two ranks in turn. Each node is a block of its own, which
     * runs past the 1024 bytes a PMI-2 value may occupy - so nothing is
     * offered, nothing is stored, and the request is treated like any
     * other absent reserved key (here: not found, as there is no
     * direct_modex to ask). */
    {
        char *nodes = NULL, *ppn = NULL, *tmp;
        uint32_t rank = 0, nd;
        bool ok = true;

        for (nd = 0; ok && nd < 200; nd++) {
            if (0 > asprintf(&tmp, "%s%sanlut-n%03u", (NULL == nodes) ? "" : nodes,
                             (NULL == nodes) ? "" : ",", nd)) {
                ok = false;
                break;
            }
            free(nodes);
            nodes = tmp;
            if (0 == nd % 2) {
                rc = asprintf(&tmp, "%s%s%u", (NULL == ppn) ? "" : ppn,
                              (NULL == ppn) ? "" : ";", rank);
                rank += 1;
            } else {
                rc = asprintf(&tmp, "%s%s%u,%u", (NULL == ppn) ? "" : ppn,
                              (NULL == ppn) ? "" : ";", rank, rank + 1);
                rank += 2;
            }
            if (0 > rc) {
                ok = false;
                break;
            }
            free(ppn);
            ppn = tmp;
        }
        if (ok) {
            rc = register_map_job("anl-ut-long", nodes, ppn, rank);
            ok = (PMIX_SUCCESS == rc);
        }
        report("ANL map too long: job registers", ok);
        if (ok) {
            char *map;

            rc = do_get("anl-ut-long", PMIX_RANK_WILDCARD, PMIX_ANL_MAP, NULL, 0);
            report("ANL map too long: reports not-found", PMIX_ERR_NOT_FOUND == rc);
            report("ANL map too long: answers nothing", !cb_fired);
            report("ANL map too long: parks nothing", nothing_parked());
            map = stored_anl_map("anl-ut-long");
            report("ANL map too long: stores nothing", NULL == map);
            free(map);
        }
        free(nodes);
        free(ppn);
    }

    /* --- a deferred answer is packed for its requester -------------- */
    /* Rank 1 is registered and has not connected, so a get for it waits
     * for its data. When the data lands, the parked request is answered
     * from check_req(); the answer must be in the requester's encoding,
     * not the server's. */
    {
        pmix_peer_t *fp = foreign_peer();

        report("a requester with a different encoding was built",
               NULL != fp && fp->nptr->compat.type != pmix_globals.mypeer->nptr->compat.type);
        if (NULL != fp) {
            rc = do_get_as(fp, GETUT_NSPACE, 1, "getut.encoded", NULL, 0);
            report("a get for an uncommitted local rank is deferred",
                   PMIX_SUCCESS == rc && !cb_fired && !nothing_parked());
            rc = land(1, "getut.encoded", "in-your-format");
            report("the data lands and the parked request is resolved",
                   PMIX_SUCCESS == rc && cb_fired && PMIX_SUCCESS == cb_status);
            report("...leaving nothing parked", nothing_parked());
            report("the deferred answer reads in the requester's encoding",
                   NULL != cb_data &&
                   answer_reads(fp, cb_data, cb_ndata, "getut.encoded", "in-your-format"));
            /* its namespace goes with it - the peer holds the only
             * reference */
            PMIX_RELEASE(fp);
        }
    }

    test_shmem3_published();

    test_departures();

    test_null_key();

    test_waiting();

    /* --- a request still parked when the server finalizes ----------- */
    /* Same target as the IMMEDIATE case above, but willing to wait: rank 0
     * is registered and has not connected, so the request is parked on
     * local_reqs to await its commit. No PMIX_TIMEOUT is given and this
     * arm passes a zero timeval, so nothing is armed that could answer the
     * request behind our back - it is still sitting there when finalize
     * runs. This has to be the last case, since everything above asserts
     * that local_reqs is empty. */
    rc = do_get(GETUT_NSPACE, 0, "some.local.key", NULL, 0);
    report("unconnected local rank defers the request", PMIX_SUCCESS == rc);
    report("deferred request parks a tracker", !nothing_parked());
    report("deferred request is not answered while it waits", !cb_fired);

    /* --- a request naming an empty namespace ------------------------ */
    /* This is the reason the case sits here, with a tracker already
     * parked: PMIX_CHECK_NSPACE short-circuits to "true" for an invalid
     * name, so an empty namespace matches every namespace it is compared
     * against. Unscreened, this request walks local_reqs, finds the
     * tracker parked above on {GETUT_NSPACE, 0} - the ranks agree - and
     * joins it, so the caller is told SUCCESS and will be answered with
     * another proc's data. The contamination runs the other way too: had
     * the empty-namespace request come first, every later request for
     * rank 0 in a real namespace would have joined its tracker instead. */
    rc = do_get("", 0, "some.local.key", NULL, 0);
    report("empty namespace is rejected", PMIX_ERR_BAD_PARAM == rc);
    report("empty namespace parked nothing new",
           1 == pmix_list_get_size(&pmix_server_globals.local_reqs));
    report("empty namespace did not join the parked tracker",
           1 == parked_requesters());

    PMIx_server_finalize();

    /* Finalize owes that requester an answer, and owes itself the caddy
     * back. A bare list destruct gives neither: every request parked on a
     * tracker holds a reference on it, so destructing local_reqs drops
     * only the creation reference and leaves the tracker, the request, the
     * server caddy it holds and the peer that caddy retains alive and
     * unreachable. The callback firing is the visible half; the leak is
     * the half you need valgrind to see. */
    report("finalize answers a parked requester",
           cb_fired && PMIX_ERR_UNREACH == cb_status);

    fprintf(stdout, "server_get: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
