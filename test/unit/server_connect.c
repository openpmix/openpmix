/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for pmix_server_connect() and
 * pmix_server_disconnect(), driven exactly as the switchyard drives them
 * - a wire buffer packed by hand and a peer - so no DVM, no client, and
 * no second process is involved.
 *
 * These cover the malformed-count screens, which both handlers share with
 * pmix_server_fence(): see the header of test/unit/server_fence.c for why
 * this family needs them when most of src/server does not. In short, the
 * info count is used to *index* the array before anything has been
 * unpacked into it - two slots are seeded at info[ninf] and info[ninf+1],
 * so a count near SIZE_MAX wraps "ninf + 2" down to a one-element array
 * and writes the seeds far outside it - and the proc count is multiplied
 * by sizeof(pmix_proc_t) to size the proc array, with the size_t rather
 * than the int32_t the unpack consumed driving the qsort and the free
 * afterwards.
 *
 * The info-count cases *crash* an unfixed library rather than failing it,
 * the same bargain test/unit/server_fence.c and test/unit/iof_output.c
 * make.
 *
 * The well-formed case asserts only that the request is not rejected as a
 * bad parameter: a screen that turned every connect into PMIX_ERR_BAD_PARAM
 * would satisfy every case above it, and that is what this guards against.
 * What the handler then does with a well-formed connect depends on the
 * host module and belongs to the multi-node suite.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/client/pmix_client_ops.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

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

static void op_stub(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
}

/* A host that ACCEPTS the connect, which is the only way to reach the
 * state where the host owns a tracker that is still on the collectives
 * list: a host that refuses - or an absent entry point - has the handler
 * tear the tracker down before it returns. Records the callback and its
 * cbdata, so the test can resolve the tracker afterwards. */
static int connect_calls = 0;
static void *connect_cbdata = NULL;
static pmix_op_cbfunc_t connect_answer = NULL;
/* whether the last up-call was handed a PMIX_USERID or PMIX_GRPID */
static bool upcall_has_id = false;
/* how many PMIX_LOCAL_COLLECTIVE_STATUS entries it was handed */
static size_t upcall_nstatus = 0;

static bool has_id(const pmix_info_t info[], size_t ninfo)
{
    size_t n;

    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_USERID) || PMIX_CHECK_KEY(&info[n], PMIX_GRPID)) {
            return true;
        }
    }
    return false;
}

static size_t count_key(const pmix_info_t info[], size_t ninfo, const char *key)
{
    size_t n, cnt = 0;

    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], key)) {
            ++cnt;
        }
    }
    return cnt;
}

/* the PMIX_JOB_INFO_ARRAY entries the host was handed for a connect: how
 * many, and a copy of the last. connect_decline has the stub refuse, which
 * tears the tracker down without a reply to the stand-in client */
static size_t njob_entries = 0;
static pmix_info_t job_entry;
static bool connect_decline = false;
static size_t upcall_nother = 0;
#define OTHER_KEY "connect.ut.other"

static pmix_status_t stub_connect(const pmix_proc_t procs[], size_t nprocs,
                                  const pmix_info_t info[], size_t ninfo,
                                  pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    (void) procs;
    (void) nprocs;

    ++connect_calls;
    connect_cbdata = cbdata;
    connect_answer = cbfunc;
    upcall_has_id = has_id(info, ninfo);
    upcall_nstatus = count_key(info, ninfo, PMIX_LOCAL_COLLECTIVE_STATUS);
    upcall_nother = count_key(info, ninfo, OTHER_KEY);
    njob_entries = 0;
    PMIX_INFO_DESTRUCT(&job_entry);
    PMIX_INFO_CONSTRUCT(&job_entry);
    for (size_t n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO_ARRAY)) {
            ++njob_entries;
            PMIX_INFO_DESTRUCT(&job_entry);
            PMIX_INFO_XFER(&job_entry, &info[n]);
        }
    }
    return connect_decline ? PMIX_ERR_NOT_SUPPORTED : PMIX_SUCCESS;
}

/* records, then declines - the handler tears the tracker down */
static int disconnect_calls = 0;

static pmix_status_t stub_disconnect(const pmix_proc_t procs[], size_t nprocs,
                                     const pmix_info_t info[], size_t ninfo,
                                     pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    (void) procs;
    (void) nprocs;
    (void) cbfunc;
    (void) cbdata;

    ++disconnect_calls;
    upcall_has_id = has_id(info, ninfo);
    upcall_nstatus = count_key(info, ninfo, PMIX_LOCAL_COLLECTIVE_STATUS);
    return PMIX_ERR_NOT_SUPPORTED;
}

/* carrier for driving the handlers on the progress thread - they touch
 * pmix_server_globals.collectives, so they must not be called from
 * main(). The pmix_event_t is the thread-shift member required of every
 * caddy. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    bool disconnect;
    size_t nprocs;      /* the count to put on the wire */
    size_t nprocs_real; /* how many procs actually to pack */
    size_t ninf;        /* the count to put on the wire */
    size_t ninf_real;   /* how many info structs actually to pack */
    /* append a trailing object that is not a well-formed pmix_info_t, so
     * the connect handler's optional endpoint/job-info unpacks fail with
     * something other than "read past end of buffer" */
    bool bad_trailer;
    /* Pack the proc array in ONE call, the way PMIx_Connect does, rather
     * than one element at a time. The per-element form is what lets a
     * case put a count on the wire that disagrees with the payload, but
     * it is NOT the real wire layout: the unpacker reads the count that
     * introduces an array, so a handler asking for N finds only the first
     * element's run of 1 and leaves the rest in the buffer. Any case that
     * wants a well-formed multi-proc request has to use this. */
    bool array_procs;
    /* drive the handler with the completion the switchyard really passes,
     * rather than the inert stub - the teardown of a failed collective
     * runs through that callback, so a stub cannot observe it */
    bool real_cb;
    /* add a PMIX_USERID, a PMIX_GRPID and a PMIX_LOCAL_COLLECTIVE_STATUS to
     * the one directive, packed as one array of four - ninf must say 4 */
    bool ids;
    pmix_status_t status;
    size_t ncollectives;  /* trackers left on the list afterwards */
} cut_req_t;

static void do_op(int sd, short args, void *cbdata)
{
    cut_req_t *r = (cut_req_t *) cbdata;
    pmix_buffer_t buf;
    pmix_server_caddy_t *cd;
    pmix_proc_t proc;
    pmix_status_t rc;
    size_t n;
    bool flag = true;

    (void) sd;
    (void) args;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(pmix_globals.mypeer, &buf);

    /* the proc count, then the procs - the two may disagree on purpose */
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc && r->array_procs && 0 < r->nprocs_real) {
        pmix_proc_t *parray;
        PMIX_PROC_CREATE(parray, r->nprocs_real);
        if (NULL == parray) {
            PMIX_DESTRUCT(&buf);
            r->status = PMIX_ERR_NOMEM;
            PMIX_WAKEUP_THREAD(&r->lock);
            return;
        }
        for (n = 0; n < r->nprocs_real; n++) {
            PMIX_LOAD_PROCID(&parray[n], "connect.ut.ns", (pmix_rank_t) n);
        }
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, parray,
                         (int32_t) r->nprocs_real, PMIX_PROC);
        PMIX_PROC_FREE(parray, r->nprocs_real);
    } else {
        for (n = 0; PMIX_SUCCESS == rc && n < r->nprocs_real; n++) {
            /* a namespace this server has never been told about, so the
             * tracker comes out non-local and definition-complete */
            PMIX_LOAD_PROCID(&proc, "connect.ut.ns", (pmix_rank_t) n);
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &proc, 1, PMIX_PROC);
        }
    }
    /* the info count, then the info structs */
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->ninf, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && r->ids) {
        pmix_info_t dirs[4];
        uint32_t id = 4242;

        PMIX_INFO_LOAD(&dirs[0], PMIX_EMBED_BARRIER, &flag, PMIX_BOOL);
        PMIX_INFO_LOAD(&dirs[1], PMIX_USERID, &id, PMIX_UINT32);
        PMIX_INFO_LOAD(&dirs[2], PMIX_GRPID, &id, PMIX_UINT32);
        PMIX_INFO_LOAD(&dirs[3], PMIX_LOCAL_COLLECTIVE_STATUS, "mine", PMIX_STRING);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, dirs, 4, PMIX_INFO);
        for (n = 0; n < 4; n++) {
            PMIX_INFO_DESTRUCT(&dirs[n]);
        }
    }
    /* the directives go out in one pack call, as the procs do: N
     * one-element packs are N entries, and the unpack refuses the first
     * as shorter than the count it was asked for */
    if (!r->ids && PMIX_SUCCESS == rc && 0 < r->ninf_real) {
        pmix_info_t *dirs;

        PMIX_INFO_CREATE(dirs, r->ninf_real);
        if (NULL == dirs) {
            rc = PMIX_ERR_NOMEM;
        } else {
            for (n = 0; n < r->ninf_real; n++) {
                PMIX_INFO_LOAD(&dirs[n], PMIX_EMBED_BARRIER, &flag, PMIX_BOOL);
            }
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, dirs,
                             (int32_t) r->ninf_real, PMIX_INFO);
            PMIX_INFO_FREE(dirs, r->ninf_real);
        }
    }
    if (PMIX_SUCCESS == rc && r->bad_trailer) {
        /* A pmix_info_t goes onto the wire as key(string), flags, then a
         * value that leads with its own data type. The trailer has to
         * fail with a REAL error rather than the end-of-buffer the
         * handler reads as "no trailing info was sent", so lay down a
         * NULL key: the packer stores a zero length for it, the unpacker
         * hands it straight back as NULL, and pmix_bfrops_base_unpack_info
         * answers PMIX_ERROR.
         *
         * The earlier version of this wrote a well-formed key and flags
         * followed by an unrecognized type value - which does not work,
         * because in a fully-described buffer that value carries its own
         * type header and unpacks cleanly as a uint16. It only ever
         * "failed" because the procs above were packed one at a time, so
         * the handler left most of the array in the buffer and the drain
         * loop was reading proc bytes as directives. Anything relying on
         * that layout is testing the harness, not the handler. */
        char *k = NULL;

        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &k, 1, PMIX_STRING);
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
    PMIX_RETAIN(pmix_globals.mypeer);
    cd->peer = pmix_globals.mypeer;
    cd->hdr.tag = 0;

    if (r->disconnect) {
        rc = pmix_server_disconnect(cd, &buf,
                                    r->real_cb ? pmix_server_discnct_cbfunc : op_stub);
    } else {
        rc = pmix_server_connect(cd, &buf,
                                 r->real_cb ? pmix_server_cnct_cbfunc : op_stub);
    }
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_DESTRUCT(&buf);
    r->status = rc;
    r->ncollectives = pmix_list_get_size(&pmix_server_globals.collectives);
    PMIX_WAKEUP_THREAD(&r->lock);
}

static size_t last_ncollectives = 0;

static bool next_ids = false;

static pmix_status_t drive_full(bool disconnect, size_t nprocs, size_t nprocs_real,
                                size_t ninf, size_t ninf_real, bool bad_trailer,
                                bool real_cb, bool array_procs)
{
    cut_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    req.ids = next_ids;
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.disconnect = disconnect;
    req.nprocs = nprocs;
    req.nprocs_real = nprocs_real;
    req.ninf = ninf;
    req.ninf_real = ninf_real;
    req.bad_trailer = bad_trailer;
    req.real_cb = real_cb;
    req.array_procs = array_procs;
    PMIX_THREADSHIFT(&req, do_op);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    last_ncollectives = req.ncollectives;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

static pmix_status_t drive(bool disconnect, size_t nprocs, size_t nprocs_real,
                           size_t ninf, size_t ninf_real)
{
    return drive_full(disconnect, nprocs, nprocs_real, ninf, ninf_real, false, false, true);
}

/* the completions thread-shift, so let anything queued behind us run
 * before we finalize. PMIx_Store_internal blocks on the progress thread,
 * so anything queued ahead of it has run by the time it returns. */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "server-connect-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

/* --- the job-level entry of a connect ---
 *
 * A client that provides its namespace's job data sends a
 * PMIX_JOB_INFO_ARRAY after its directives. The entry the host is given is
 * the server's own: built from the job's registration, once, and without
 * the job's owner, groups, access lists or session values, whatever the
 * client's holds. */
#define JOB_NS    "connect.ut.job"
#define JOB_KEY   "connect.ut.jobkey"
#define JOB_SIZE  4

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *entry_ns; /* the namespace the client's entry names */
    size_t nentries;      /* how many times to send it */
    pmix_status_t status;
} job_req_t;

static void do_job_connect(int sd, short args, void *cbdata)
{
    job_req_t *r = (job_req_t *) cbdata;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_server_caddy_t *cd;
    pmix_peer_t *peer;
    pmix_buffer_t buf;
    pmix_proc_t procs[2];
    pmix_info_t info, other;
    pmix_info_t *ip;
    pmix_data_array_t *da;
    size_t n, nprocs = 2, ninfo = 0;
    uint32_t u32 = 99;
    gid_t gid = 4242;
    pmix_data_array_t gids = {.type = PMIX_UINT32, .size = 1, .array = &gid};
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, JOB_NS)) {
            nptr = ns;
        }
    }
    if (NULL == nptr || 0 == pmix_list_get_size(&nptr->ranks)) {
        r->status = PMIX_ERR_NOT_FOUND;
        PMIX_WAKEUP_THREAD(&r->lock);
        return;
    }
    /* a client of the job, with no socket */
    nptr->compat = pmix_globals.mypeer->nptr->compat;
    peer = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    peer->info = (pmix_rank_info_t *) pmix_list_get_first(&nptr->ranks);
    PMIX_RETAIN(peer->info);
    memcpy(&peer->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_LOAD_PROCID(&procs[0], JOB_NS, 0);
    PMIX_LOAD_PROCID(&procs[1], "connect.ut.ns", 0);
    PMIX_BFROPS_PACK(rc, peer, &buf, &nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, &buf, procs, 2, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, &buf, &ninfo, 1, PMIX_SIZE);
    }
    /* what the client says of its job: wrong where the server knows
     * better, and with the values only a registration gives */
    PMIX_DATA_ARRAY_CREATE(da, 8, PMIX_INFO);
    ip = (pmix_info_t *) da->array;
    PMIX_INFO_LOAD(&ip[0], PMIX_NSPACE, r->entry_ns, PMIX_PROC_NSPACE);
    PMIX_INFO_LOAD(&ip[1], PMIX_JOB_SIZE, &u32, PMIX_UINT32);
    PMIX_INFO_LOAD(&ip[2], PMIX_USERID, &u32, PMIX_UINT32);
    PMIX_INFO_LOAD(&ip[3], PMIX_GRPID, &u32, PMIX_UINT32);
    PMIX_INFO_LOAD(&ip[4], PMIX_USER_GRPIDS, &gids, PMIX_DATA_ARRAY);
    PMIX_INFO_LOAD(&ip[5], PMIX_ACCESS_USERIDS, &gids, PMIX_DATA_ARRAY);
    PMIX_INFO_LOAD(&ip[6], PMIX_UNIV_SIZE, &u32, PMIX_UINT32);
    PMIX_INFO_LOAD(&ip[7], OTHER_KEY, &u32, PMIX_UINT32);
    PMIX_INFO_LOAD(&info, PMIX_JOB_INFO_ARRAY, da, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(da);
    PMIX_INFO_LOAD(&other, OTHER_KEY, &u32, PMIX_UINT32);
    for (n = 0; PMIX_SUCCESS == rc && n < r->nentries; n++) {
        PMIX_BFROPS_PACK(rc, peer, &buf, &info, 1, PMIX_INFO);
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, peer, &buf, &other, 1, PMIX_INFO);
        }
    }
    PMIX_INFO_DESTRUCT(&info);
    PMIX_INFO_DESTRUCT(&other);

    if (PMIX_SUCCESS == rc) {
        cd = PMIX_NEW(pmix_server_caddy_t);
        PMIX_RETAIN(peer);
        cd->peer = peer;
        cd->hdr.tag = 0;
        rc = pmix_server_connect(cd, &buf, pmix_server_cnct_cbfunc);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(cd);
        }
    }
    PMIX_DESTRUCT(&buf);
    PMIX_RELEASE(peer);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t job_connect(const char *entry_ns, size_t nentries)
{
    job_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.entry_ns = entry_ns;
    req.nentries = nentries;
    connect_calls = 0;
    connect_decline = true;
    PMIX_THREADSHIFT(&req, do_job_connect);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    progress_barrier();
    connect_decline = false;
    return rc;
}

static void test_job_entry(void)
{
    static const char *left_out[] = {PMIX_USERID, PMIX_GRPID, PMIX_USER_GRPIDS,
                                     PMIX_ACCESS_USERIDS, PMIX_SESSION_ID, PMIX_UNIV_SIZE,
                                     PMIX_SESSION_INFO_ARRAY, NULL};
    pmix_info_t info[5];
    const pmix_info_t *ip = NULL;
    pmix_proc_t proc;
    pmix_status_t rc;
    uint32_t u32, size = 0, val = 0;
    size_t n, nitems = 0, nout = 0;
    size_t before;

    u32 = JOB_SIZE;
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &u32, PMIX_UINT32);
    u32 = 17;
    PMIX_INFO_LOAD(&info[1], JOB_KEY, &u32, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_SESSION_ID, &u32, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &u32, PMIX_UINT32);
    u32 = (uint32_t) geteuid();
    PMIX_INFO_LOAD(&info[4], PMIX_USERID, &u32, PMIX_UINT32);
    PMIX_LOAD_PROCID(&proc, JOB_NS, 0);
    rc = PMIx_server_register_nspace(proc.nspace, 1, info, 5, NULL, NULL);
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    report("a job is registered", PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    for (n = 0; n < 5; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }

    before = pmix_list_get_size(&pmix_server_globals.collectives);
    (void) job_connect(JOB_NS, 2);
    report("a connect with job-level entries reaches the host", 1 == connect_calls);
    report("the host is given one for the namespace, however many were sent",
           1 == njob_entries);
    if (1 == njob_entries && PMIX_DATA_ARRAY == job_entry.value.type) {
        ip = (const pmix_info_t *) job_entry.value.data.darray->array;
        nitems = job_entry.value.data.darray->size;
    }
    report("it leads with the namespace",
           0 < nitems && PMIX_CHECK_KEY(&ip[0], PMIX_NSPACE) &&
               PMIX_PROC_NSPACE == ip[0].value.type &&
               0 == strcmp(*ip[0].value.data.nspace, JOB_NS));
    for (n = 0; n < nitems; n++) {
        if (PMIX_CHECK_KEY(&ip[n], PMIX_JOB_SIZE)) {
            (void) PMIx_Value_get_number(&ip[n].value, &size, PMIX_UINT32);
        } else if (PMIX_CHECK_KEY(&ip[n], JOB_KEY)) {
            (void) PMIx_Value_get_number(&ip[n].value, &val, PMIX_UINT32);
        }
        for (size_t k = 0; NULL != left_out[k]; k++) {
            if (PMIX_CHECK_KEY(&ip[n], left_out[k])) {
                fprintf(stdout, "    holds %s\n", left_out[k]);
                ++nout;
            }
        }
    }
    report("its values are the registration's, not the client's", JOB_SIZE == size && 17 == val);
    report("without the owner, groups, access lists or session values", 0 < nitems && 0 == nout);
    report("a value only the client gave is not in it", 0 < nitems && 0 == count_key(ip, nitems, OTHER_KEY));
    report("and any other key after the directives is dropped", 0 == upcall_nother);

    rc = job_connect("connect.ut.ns", 1);
    report("an entry naming another namespace is refused",
           PMIX_ERR_BAD_PARAM == rc && 0 == connect_calls);
    report("neither leaves a tracker behind",
           before == pmix_list_get_size(&pmix_server_globals.collectives));

    PMIX_INFO_DESTRUCT(&job_entry);
    PMIx_server_deregister_nspace(proc.nspace, NULL, NULL);
}

/* --- a rank that calls again before the connect is complete ---
 *
 * What a rank has committed goes to the host with the connect. Each call
 * of the rank is answered, but its data is given once. The job here has
 * two processes on this node and only one is registered, so the connect
 * waits while the first calls. */
#define RPT_NS "connect.ut.repeat"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    size_t ncalls;
    size_t nparked;  /* calls waiting on the tracker */
    size_t nentries; /* PMIX_PROC_INFO_ARRAY entries on it */
    bool newest;     /* the entry has the last value committed */
    pmix_status_t status;
} rpt_req_t;

/* the peer commits a value of a key it may have committed before */
static pmix_status_t publish(pmix_peer_t *peer, const char *text)
{
    pmix_scope_t scope = PMIX_GLOBAL;
    pmix_buffer_t buf, bkt;
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_status_t rc;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_CONSTRUCT(&bkt, pmix_buffer_t);
    PMIX_VALUE_LOAD(&val, text, PMIX_STRING);
    kv.key = (char *) "connect.ut.endpt";
    kv.value = &val;
    PMIX_BFROPS_PACK(rc, peer, &buf, &scope, 1, PMIX_SCOPE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, &bkt, &kv, 1, PMIX_KVAL);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, &buf, &bkt, 1, PMIX_BUFFER);
    }
    if (PMIX_SUCCESS == rc) {
        rc = pmix_server_commit(peer, &buf);
    }
    PMIX_VALUE_DESTRUCT(&val);
    PMIX_DESTRUCT(&bkt);
    PMIX_DESTRUCT(&buf);
    return rc;
}

static void do_repeat(int sd, short args, void *cbdata)
{
    rpt_req_t *r = (rpt_req_t *) cbdata;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_server_trkr_t *trk;
    pmix_server_caddy_t *cd;
    pmix_buffer_t buf;
    pmix_peer_t *peer;
    pmix_proc_t proc;
    size_t n, nprocs = 1, ninfo = 0;
    const pmix_info_t *own;
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, RPT_NS)) {
            nptr = ns;
        }
    }
    if (NULL == nptr || 0 == pmix_list_get_size(&nptr->ranks)) {
        r->status = PMIX_ERR_NOT_FOUND;
        PMIX_WAKEUP_THREAD(&r->lock);
        return;
    }
    nptr->compat = pmix_globals.mypeer->nptr->compat;
    peer = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    peer->info = (pmix_rank_info_t *) pmix_list_get_first(&nptr->ranks);
    PMIX_RETAIN(peer->info);
    memcpy(&peer->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));

    rc = publish(peer, "endpoint 0");
    PMIX_LOAD_PROCID(&proc, RPT_NS, PMIX_RANK_WILDCARD);
    for (n = 0; PMIX_SUCCESS == rc && n < r->ncalls; n++) {
        if (r->ncalls == n + 1) {
            /* it has more to share by its last call, as a process that was
             * lost and started again does */
            rc = publish(peer, "endpoint 1");
            if (PMIX_SUCCESS != rc) {
                break;
            }
        }
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, peer, &buf, &nprocs, 1, PMIX_SIZE);
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, peer, &buf, &proc, 1, PMIX_PROC);
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, peer, &buf, &ninfo, 1, PMIX_SIZE);
        }
        if (PMIX_SUCCESS == rc) {
            cd = PMIX_NEW(pmix_server_caddy_t);
            PMIX_RETAIN(peer);
            cd->peer = peer;
            rc = pmix_server_connect(cd, &buf, op_stub);
            if (PMIX_SUCCESS != rc) {
                PMIX_RELEASE(cd);
            }
        }
        PMIX_DESTRUCT(&buf);
    }
    trk = pmix_server_get_tracker(NULL, &proc, 1, PMIX_CONNECTNB_CMD);
    if (NULL != trk) {
        r->nparked = pmix_list_get_size(&trk->local_cbs);
        r->nentries = count_key(trk->info, trk->ninfo, PMIX_PROC_INFO_ARRAY);
        for (n = 0; n < trk->ninfo; n++) {
            if (PMIX_CHECK_KEY(&trk->info[n], PMIX_PROC_INFO_ARRAY)) {
                own = (const pmix_info_t *) trk->info[n].value.data.darray->array;
                r->newest = 2 == trk->info[n].value.data.darray->size &&
                            0 == strcmp("endpoint 1", own[1].value.data.string);
            }
        }
        pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
        PMIX_RELEASE(trk);
    }
    PMIX_RELEASE(peer);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void test_repeat(void)
{
    rpt_req_t req;
    pmix_proc_t proc;
    pmix_info_t info;
    uint32_t size = 2;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, RPT_NS, 0);
    PMIX_INFO_LOAD(&info, PMIX_JOB_SIZE, &size, PMIX_UINT32);
    rc = PMIx_server_register_nspace(proc.nspace, 2, &info, 1, NULL, NULL);
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    report("a job with a process still to register",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.ncalls = 5;
    connect_calls = 0;
    PMIX_THREADSHIFT(&req, do_repeat);
    PMIX_WAIT_THREAD(&req.lock);
    PMIX_DESTRUCT_LOCK(&req.lock);
    report("a rank's calls all wait for the connect",
           PMIX_SUCCESS == req.status && 0 == connect_calls && 5 == req.nparked);
    report("and its data is on it once", 1 == req.nentries);
    report("as it was at its last call", req.newest);
    PMIx_server_deregister_nspace(proc.nspace, NULL, NULL);
}

/* --- what a connect reply holds ---
 *
 * The reply carries a blob for each namespace, led by its name, which the
 * client stores under that name. A NULL string is a legal thing to unpack,
 * so a blob that holds one names no namespace, and the connect reports it
 * rather than storing it. The request goes to a stand-in server on a socket
 * nobody reads, and the reply is handed to our receive path on the tag the
 * request used. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *server;
    pmix_status_t status;
} reply_req_t;

static pmix_status_t reply_status = PMIX_SUCCESS;
static bool reply_answered = false;

static void reply_cb(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(cbdata);
    reply_status = status;
    reply_answered = true;
}

static void deliver_reply(int sd, short args, void *cbdata)
{
    reply_req_t *r = (reply_req_t *) cbdata;
    pmix_ptl_recv_t *msg;
    pmix_buffer_t bkt, *reply;
    pmix_byte_object_t bo;
    pmix_status_t rc, ret = PMIX_SUCCESS;
    char *nspace = NULL;
    size_t nbytes = 0;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_CONSTRUCT(&bkt, pmix_buffer_t);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &bkt, &nspace, 1, PMIX_STRING);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, reply, &ret, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_UNLOAD_BUFFER(&bkt, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, reply, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    }
    PMIX_DESTRUCT(&bkt);
    if (PMIX_SUCCESS == rc) {
        msg = PMIX_NEW(pmix_ptl_recv_t);
        PMIX_RETAIN(r->server);
        msg->peer = r->server;
        msg->hdr.tag = r->server->dyn_tags_current;
        PMIX_UNLOAD_BUFFER(reply, msg->data, nbytes);
        msg->hdr.nbytes = (uint32_t) nbytes;
        pmix_ptl_base_process_msg(-1, 0, msg);
    }
    PMIX_RELEASE(reply);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void test_reply(void)
{
    pmix_peer_t *server, *saved = pmix_client_globals.myserver;
    reply_req_t req;
    pmix_proc_t procs[2];
    pmix_status_t rc;
    int sv[2];

    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        report("a socket pair for the stand-in server", false);
        return;
    }
    server = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(pmix_globals.mypeer->nptr);
    server->nptr = pmix_globals.mypeer->nptr;
    PMIX_RETAIN(pmix_globals.mypeer->info);
    server->info = pmix_globals.mypeer->info;
    memcpy(&server->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    server->sd = sv[0];

    pmix_client_globals.myserver = server;
    pmix_atomic_set_bool(&pmix_globals.connected);
    PMIX_LOAD_PROCID(&procs[0], pmix_globals.myid.nspace, pmix_globals.myid.rank);
    PMIX_LOAD_PROCID(&procs[1], "connect.ut.ns", 0);
    rc = PMIx_Connect_nb(procs, 2, NULL, 0, reply_cb, NULL);
    report("a connect request goes out", PMIX_SUCCESS == rc);
    progress_barrier();

    if (PMIX_SUCCESS == rc) {
        memset(&req, 0, sizeof(req));
        PMIX_CONSTRUCT_LOCK(&req.lock);
        req.server = server;
        PMIX_THREADSHIFT(&req, deliver_reply);
        PMIX_WAIT_THREAD(&req.lock);
        PMIX_DESTRUCT_LOCK(&req.lock);
        progress_barrier();
    }
    report("a reply whose blob names no namespace fails the connect",
           reply_answered && PMIX_ERR_BAD_PARAM == reply_status);

    pmix_atomic_unset_bool(&pmix_globals.connected);
    pmix_client_globals.myserver = saved;
    PMIX_RELEASE(server);
    progress_barrier();
    close(sv[1]);
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_status_t rc;
    int i;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_connect: connect/disconnect handler unit tests\n");

    mymodule.connect = stub_connect;
    mymodule.disconnect = stub_disconnect;

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* both handlers carry the same two screens, so run the same cases
     * against each rather than trusting them to stay in step */
    for (i = 0; i < 2; i++) {
        bool dis = (1 == i);
        const char *who = dis ? "disconnect" : "connect";
        char name[128];

        /* SIZE_MAX wraps "ninf + 2" to 1: the array is allocated with
         * room for one element and the seeds are then written at info[0]
         * and info[SIZE_MAX]. Against an unfixed library this is where
         * the program dies. */
        rc = drive(dis, 1, 1, SIZE_MAX, 0);
        snprintf(name, sizeof(name), "%s rejects an info count of SIZE_MAX", who);
        report(name, PMIX_ERR_BAD_PARAM == rc);

        rc = drive(dis, 1, 1, (size_t) 0x80000000ULL, 0);
        snprintf(name, sizeof(name), "%s rejects an info count that truncates negative", who);
        report(name, PMIX_ERR_BAD_PARAM == rc);

        rc = drive(dis, (size_t) 1 << 40, 1, 0, 0);
        snprintf(name, sizeof(name), "%s rejects an oversized proc count", who);
        report(name, PMIX_ERR_BAD_PARAM == rc);

        rc = drive(dis, 0, 0, 0, 0);
        snprintf(name, sizeof(name), "%s rejects a zero proc count", who);
        report(name, PMIX_ERR_BAD_PARAM == rc);

        /* arrays shorter than their counts: the unpack refuses a count
         * that differs from the one packed, so the handler never sees a
         * default-constructed tail */
        rc = drive(dis, 3, 1, 0, 0);
        snprintf(name, sizeof(name), "%s rejects a proc array shorter than its count", who);
        report(name, PMIX_ERR_UNPACK_FAILURE == rc);

        rc = drive(dis, 1, 1, 3, 1);
        snprintf(name, sizeof(name), "%s rejects an info array shorter than its count", who);
        report(name, PMIX_ERR_UNPACK_FAILURE == rc);

        /* the screens must not simply reject everything */
        rc = drive(dis, 1, 1, 1, 1);
        snprintf(name, sizeof(name), "%s accepts a well-formed request", who);
        report(name, PMIX_ERR_BAD_PARAM != rc);

        progress_barrier();
    }

    /* A connect whose optional trailing info is malformed fails after the
     * tracker has been created but before this caddy has joined it. The
     * handler owes the collective a completion on that arm: without one
     * the tracker sits on pmix_server_globals.collectives for the life of
     * the server, and any participant that contributed ahead of this one
     * waits in PMIx_Connect forever. Drive it with the completion the
     * switchyard really passes - an inert stub cannot tear a tracker
     * down, so it cannot tell the two behaviors apart - and hold the
     * collectives list against itself across the call. Against an
     * unfixed library the list grows by one and stays that way. */
    {
        pmix_status_t st;
        size_t before, after;

        progress_barrier();
        before = pmix_list_get_size(&pmix_server_globals.collectives);
        st = drive_full(false, 3, 3, 1, 1, true, true, true);
        progress_barrier();
        after = pmix_list_get_size(&pmix_server_globals.collectives);

        report("a malformed trailing info is rejected",
               PMIX_SUCCESS != st);
        report("a connect that fails past tracker creation strands nothing",
               after == before);
    }

    /* --- a tracker the host already owns is not modified, and not
     *     completed underneath it ---
     *
     * pmix_server_get_tracker matches on the participant set, so a second
     * contribution over the same set while the host still owns the
     * tracker - a fork/exec'd clone of a rank that already called in -
     * is handed that in-flight tracker. Everything between the lookup and
     * the local_cbs append then modifies it: add_trk_info frees the very
     * info array this server passed to pmix_host_server.connect, and a
     * failure in there jumps to trkerr, which clears host_called and
     * drives the completion - replying to every participant, unlinking
     * the tracker and releasing it while the host still holds it as
     * cbdata. The host's callback then runs on freed memory.
     *
     * Drive it with a malformed trailing info, which is what makes the
     * second contribution take that failure path, and hold the
     * collectives list against itself: against an unfixed library the
     * in-flight tracker is torn down and the count drops. A distinct proc
     * count keeps this off the trackers the cases above left behind. */
    {
        pmix_status_t st;
        size_t before, after;
        int calls_before;

        progress_barrier();
        connect_calls = 0;
        connect_cbdata = NULL;

        /* first contribution: the namespace is unknown to this server, so
         * the tracker is definition-complete on arrival and goes straight
         * to the host, which accepts and says nothing further */
        st = drive_full(false, 5, 5, 1, 1, false, true, true);
        progress_barrier();
        report("a connect the host accepts reaches it once",
               PMIX_SUCCESS == st && 1 == connect_calls && NULL != connect_cbdata);

        calls_before = connect_calls;
        before = pmix_list_get_size(&pmix_server_globals.collectives);
        st = drive_full(false, 5, 5, 1, 1, true, true, true);
        progress_barrier();
        after = pmix_list_get_size(&pmix_server_globals.collectives);

        report("a late contribution does not tear down the host's tracker",
               after == before);
        report("the late contribution is accepted and parked",
               PMIX_SUCCESS == st);
        report("the host is not called a second time",
               connect_calls == calls_before);

        /* resolve it once, which is all the host was ever asked for */
        if (NULL != connect_cbdata) {
            connect_answer(PMIX_SUCCESS, connect_cbdata);
            progress_barrier();
        }
    }

    /* --- a connect or disconnect names no requester ---
     *
     * the collective is made for all of its participants, so a
     * PMIX_USERID or PMIX_GRPID one of them sends is not passed up.
     * Distinct proc counts keep these off the trackers above. */
    {
        pmix_status_t st;
        size_t before;

        progress_barrier();
        before = pmix_list_get_size(&pmix_server_globals.collectives);
        connect_calls = 0;
        connect_cbdata = NULL;
        upcall_has_id = true;
        next_ids = true;
        st = drive_full(false, 7, 7, 4, 4, false, true, true);
        next_ids = false;
        progress_barrier();
        report("a connect carrying an identity reaches the host",
               PMIX_SUCCESS == st && 1 == connect_calls);
        report("the participant's PMIX_USERID and PMIX_GRPID are not passed up to connect",
               !upcall_has_id);
        report("nor its PMIX_LOCAL_COLLECTIVE_STATUS, only the server's",
               1 == upcall_nstatus);
        if (NULL != connect_cbdata) {
            connect_answer(PMIX_SUCCESS, connect_cbdata);
            progress_barrier();
        }

        disconnect_calls = 0;
        upcall_has_id = true;
        next_ids = true;
        st = drive_full(true, 7, 7, 4, 4, false, true, true);
        next_ids = false;
        progress_barrier();
        report("a disconnect carrying an identity reaches the host", 1 == disconnect_calls);
        report("the participant's PMIX_USERID and PMIX_GRPID are not passed up to disconnect",
               !upcall_has_id);
        report("nor its PMIX_LOCAL_COLLECTIVE_STATUS there, only the server's",
               1 == upcall_nstatus);
        report("neither leaves a tracker behind",
               before == pmix_list_get_size(&pmix_server_globals.collectives));
        (void) st;
    }

    test_job_entry();
    test_repeat();
    test_reply();

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    PMIx_server_finalize();

    return (nfail > 0) ? 1 : 0;
}
