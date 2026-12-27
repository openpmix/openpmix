/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for two of the directive/service command handlers
 * in src/server/pmix_server_control.c: pmix_server_log() and
 * pmix_server_job_ctrl(). Both are driven exactly as the switchyard drives
 * them - a wire buffer packed by hand and a peer - so no DVM, no client,
 * and no second process is involved.
 *
 * What is pinned down here:
 *
 *   log: the counts that arrive off the wire
 *      Both counts are carried in a size_t and then consumed through the
 *      int32_t count that PMIX_BFROPS_UNPACK takes. Every sibling handler
 *      in that file survives a count that does not fit, because it only
 *      ever uses the value to size an allocation that is immediately
 *      unpacked into - and the unpack screens a NULL destination and
 *      returns PMIX_ERR_BAD_PARAM. This handler is the exception twice
 *      over: it *indexes* the directive array to append the log source
 *      before anything has been unpacked into it, and it hands
 *      (info, ninfo) straight to plog even when the unpack was skipped.
 *      So a directive count of 0x80000000 truncated to a negative int32_t
 *      and the source was written at that negative offset off a NULL
 *      array. The bad-directive-count case therefore *crashes* an
 *      unfixed library rather than failing - the same bargain
 *      test/unit/iof_output.c makes.
 *
 *   log: the source directive is still appended
 *      The screen above must not cost the handler its actual job. A
 *      well-formed request has to come out of it with the caller's
 *      directives intact plus PMIX_LOG_SOURCE appended, and with
 *      PMIX_LOG_TIMESTAMP appended as well when the sender supplied a
 *      non-zero timestamp.
 *
 *   log: one source and one timestamp, both the server's
 *      A PMIX_LOG_SOURCE or PMIX_LOG_TIMESTAMP among the requester's own
 *      directives is dropped, so the host is handed exactly one of each:
 *      the source naming the connection's process, and the timestamp
 *      packed with the request (none when that is zero).
 *
 *   get_credential: a host that refuses must still be answered
 *      pmix_credential_cbfunc_t's contract is an error status and no
 *      credential. The copy the server used to make of that credential
 *      screens a NULL source, so the ordinary refusal used to take an
 *      error return that queued nothing and the client's
 *      PMIx_Get_credential never came back.
 *
 *   get_credential: the reply is packed before the up-call returns
 *      pmix_credential_cbfunc_t carries no (release_fn, release_cbdata)
 *      pair, so nothing the host passes to it survives the return of the
 *      call - and it is not the library's to release either, having no
 *      way to tell a host stack frame from something malloc'd. The
 *      answer is to be finished with it by the time the callback
 *      returns: pmix_server_cred_cbfunc packs the whole reply where it
 *      stands and thread-shifts only the finished buffer. It used to
 *      park the data instead and pack on the progress thread - copying
 *      the credential, but taking the info array by pointer, so a host
 *      that built that array on its stack (the natural thing to do for a
 *      one-element answer) had the server pack the frame after it had
 *      been reused. The stub below deliberately destructs and overwrites
 *      both the instant the callback returns, so the queued reply
 *      carries recognizable contents only if it was packed in time.
 *      Read back from the peer's send queue, which is where a reply to a
 *      socketless peer comes to rest.
 *
 *   log, job control, credentials: the host is told who is asking
 *      Each up-call carries one PMIX_USERID and one PMIX_GRPID in its
 *      directives. The uid is always the one the peer connected with; the
 *      gid is the request's own if it names one (a group to charge the
 *      work to), else the connection's. The directive counts the log
 *      cases check leave that pair out.
 *
 *   query: the counts and the keys array both arrive off the wire
 *      The query count sizes PMIX_QUERY_CREATE, which multiplies it by
 *      sizeof(pmix_query_t) with no overflow guard and then constructs
 *      every element it claimed, so it has to be refused before it
 *      reaches the allocator rather than after. And a query declaring no
 *      keys leaves the array NULL - the unpacker reports success for it -
 *      where pmix_parse_localquery walks it to a terminator that is not
 *      there. PMIx_Query_info_nb screens that in the requestor's own
 *      process, which buys a server nothing. The keyless case takes an
 *      unfixed library down rather than failing it.
 *
 *   job control: the target count the peer declared is not the one to walk
 *      PMIX_BFROPS_UNPACK fills min(packed, provided) and reports
 *      success, so declaring more targets than are sent leaves the tail
 *      of the array default-constructed - an empty nspace at
 *      PMIX_RANK_UNDEF. The handler creates a pmix_namespace_t for every
 *      target nspace it does not recognize, so each phantom appended one
 *      named "" to pmix_globals.nspaces for the life of the server - and
 *      PMIX_CHECK_NSPACE reports an empty name as matching every
 *      namespace, so the list walks in src/server that stop at the first
 *      match could stop there. These cases fail rather than crash.
 *
 *   job control: a repeated ignore directive must not accumulate
 *      The three epilog loops are near-copies of one another, and each
 *      has to scan the list it appends to. The ignores loop kept the
 *      files loop's scan list, so it asked whether the path was already
 *      registered for cleanup and appended to "ignores" either way: a
 *      repeated PMIX_CLEANUP_IGNORE was never seen as a duplicate and
 *      grew a list that lives as long as the namespace, and an ignore
 *      naming an already-registered cleanup path was dropped, so the
 *      epilog went on deleting a file the client asked it to keep. Both
 *      halves fail, rather than crash, against an unfixed library.
 *
 *   job control: a repeated cleanup directory upgrades the registered entry
 *      PMIX_REGISTER_CLEANUP_DIR for a path already on the epilog is a
 *      duplicate, and the RFC precedence rule is that the more permissive
 *      of the two flag sets wins. The upgrade has to be applied to the
 *      entry sitting on the epilog, not to the request-local copy that is
 *      discarded moments later - the latter compiles, runs, and silently
 *      does nothing, so a second PMIx_Job_control asking for recursive
 *      cleanup of an already-registered directory never took effect.
 *      This case fails, rather than crashes, against an unfixed library.
 *
 *   job control: a refused cleanup request must apply none of itself
 *      The three epilog lists outlive the request and a client has no
 *      way to take an entry back off one, so a request refused with
 *      PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES has to leave nothing
 *      behind. It used to keep its own ignores (applied first, which is
 *      what the conflict is detected against), every directory accepted
 *      ahead of the conflicting one, and any flag widening it had
 *      applied to an entry already registered - that last being the
 *      destructive one, since a directory the client believes untouched
 *      becomes recursive and takes its subtree with it at termination.
 *      All three cases fail, rather than crash, against an unfixed
 *      library.
 *
 *   job control: a comma-delimited path list, and what the epilog does
 *      The three path attributes are documented as comma-delimited
 *      lists, and the expansion used to happen only in
 *      pmix_execute_epilog - so an ignore of "/a,/b" matched no filename
 *      the epilog ever constructed, and a value of "," reached the
 *      epilog as an entry whose own split returns NULL and was then
 *      indexed. The last case here is the one the ignore list exists
 *      for: real files on disk, one registered for cleanup and then
 *      ignored, which the epilog deleted anyway because its
 *      cleanup_files loop never consulted the ignores at all. These
 *      cases fail rather than crash - the "," case drains the entry it
 *      registered so that it reports as a failure instead of taking the
 *      epilog below it down.
 *
 *   job control: a cleanup-only request is answered here
 *      whatever identity is stamped on it. The stamp is two entries for
 *      a peer with no transport, three when the transport reports the
 *      peer's pid, and one more when a group is requested; a request
 *      holding only cleanup directives must stay local in each case.
 *
 *   job control: the two cleanup modes, and the epilog's identity
 *      PMIX_CLEANUP_RECURSIVE and PMIX_CLEANUP_EMPTY are mutually
 *      exclusive - the first removes every file and then the
 *      directories that held them, the second removes only the
 *      directories that are empty and leaves every file alone - so a
 *      request naming both is refused. Both are driven over a real tree
 *      on disk, because what each one spares is as much the point as
 *      what it removes. The last case is the privilege drop: the epilog
 *      records the uid the host registered the peer with, and walks
 *      under it rather than as whatever user the server happens to be.
 *      We are unprivileged, so pointing the epilog at anyone else is a
 *      drop we cannot make, and the file must survive - paired with the
 *      same removal under our own identity, so the case cannot pass by
 *      the epilog simply never working.
 *
 *   monitor: the event a client's monitor may raise
 *      A request naming a PMIx code other than the monitor codes is
 *      refused before it goes anywhere; the monitor codes, PMIX_SUCCESS
 *      and the user's own codes (beyond PMIX_EXTERNAL_ERR_BASE, or
 *      positive) reach the host as asked.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/class/pmix_list.h"
#include "src/common/pmix_user_worker.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/plog/plog.h"
#include "src/mca/ptl/ptl.h"
#include "src/mca/ptl/ptl_types.h"
#include "src/runtime/pmix_rte.h"
#include "src/server/pmix_server_ops.h"
#include "user_work.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cost.h"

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

#define CTLUT_DIR "/tmp/pmix-server-control-ut-no-such-dir"

/* the sentinel the credential case looks for in the queued reply */
#define CTLUT_CREDKEY "credut.key"
#define CTLUT_CREDVAL "credut-value"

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

static void skip(const char *name, const char *why)
{
    fprintf(stdout, "  SKIP: %s (%s)\n", name, why);
}

/* The requester's PMIX_USERID and PMIX_GRPID in an array handed to the
 * host: how many of each, and their values. Every up-call made for a
 * client carries exactly one of each, from the pair recorded for the peer
 * when it connected - and a group it asked to be charged to, if it named
 * one, as PMIX_REQUESTED_GRPID. */
typedef struct {
    size_t nuid;
    size_t ngid;
    size_t nreq;
    uint32_t uid;
    uint32_t gid;
    uint32_t reqgid;
} ctlut_ident_t;

/* count the entries that are not the identity, and record the identity */
static size_t count_ident(const pmix_info_t *info, size_t ninfo, ctlut_ident_t *id)
{
    size_t n, nother = 0;

    memset(id, 0, sizeof(*id));
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
            ++id->nuid;
            id->uid = info[n].value.data.uint32;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GRPID)) {
            ++id->ngid;
            id->gid = info[n].value.data.uint32;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_REQUESTED_GRPID)) {
            ++id->nreq;
            id->reqgid = info[n].value.data.uint32;
        } else {
            ++nother;
        }
    }
    return nother;
}

/* true if the identity is the standin peer's, once each */
static bool ident_is_requester(const ctlut_ident_t *id)
{
    return 1 == id->nuid && 1 == id->ngid &&
           (uint32_t) pmix_globals.mypeer->info->uid == id->uid &&
           (uint32_t) pmix_globals.mypeer->info->gid == id->gid;
}

/* what the host's log2 entry point was handed - the directive count
 * leaves out the requester's identity, which is recorded apart */
static ctlut_ident_t log_ident;
static bool log_fired = false;
static size_t log_ndata = 0;
static size_t log_ndirs = 0;
static bool log_saw_source = false;
static bool log_saw_timestamp = false;
static size_t log_nsource = 0;
static size_t log_ntimestamp = 0;
static size_t log_nrequestor = 0;
static pmix_proc_t log_source;
static time_t log_timestamp = 0;

/* what the logging components were handed, when the server logs a
 * message itself: how many requesters, and the last */
static bool plog_fired = false;
static size_t plog_nrequestor = 0;
static pmix_proc_t plog_requestor;

static pmix_status_t stub_plog(const pmix_proc_t *source, const pmix_info_t data[], size_t ndata,
                               const pmix_info_t directives[], size_t ndirs)
{
    size_t n;
    (void) source;
    (void) data;
    (void) ndata;

    plog_fired = true;
    plog_nrequestor = 0;
    memset(&plog_requestor, 0, sizeof(plog_requestor));
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], PMIX_REQUESTOR)) {
            ++plog_nrequestor;
            if (PMIX_PROC == directives[n].value.type) {
                memcpy(&plog_requestor, directives[n].value.data.proc, sizeof(pmix_proc_t));
            }
        }
    }
    return PMIX_SUCCESS;
}

static pmix_status_t stub_log2(const pmix_proc_t *client,
                               const pmix_info_t data[], size_t ndata,
                               const pmix_info_t directives[], size_t ndirs,
                               pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;
    (void) client;
    (void) data;

    log_fired = true;
    log_ndata = ndata;
    log_ndirs = count_ident(directives, ndirs, &log_ident);
    log_saw_source = false;
    log_saw_timestamp = false;
    log_nsource = 0;
    log_ntimestamp = 0;
    log_nrequestor = 0;
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], PMIX_REQUESTOR)) {
            ++log_nrequestor;
        }
        if (PMIX_CHECK_KEY(&directives[n], PMIX_LOG_SOURCE)) {
            log_saw_source = true;
            ++log_nsource;
            if (PMIX_PROC == directives[n].value.type &&
                NULL != directives[n].value.data.proc) {
                memcpy(&log_source, directives[n].value.data.proc, sizeof(pmix_proc_t));
            }
        } else if (PMIX_CHECK_KEY(&directives[n], PMIX_LOG_TIMESTAMP)) {
            log_saw_timestamp = true;
            ++log_ntimestamp;
            if (PMIX_TIME == directives[n].value.type) {
                log_timestamp = directives[n].value.data.time;
            }
        }
    }
    /* complete synchronously - the arrays above belong to the caddy the
     * completion is about to release, so everything we want out of them
     * has already been copied */
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, cbdata);
    }
    return PMIX_SUCCESS;
}

/* what the switchyard's query callback was told */
static bool qry_fired = false;
static pmix_status_t qry_status = PMIX_SUCCESS;

static void qry_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                       void *cbdata, pmix_release_cbfunc_t relfn, void *relcbd)
{
    pmix_server_caddy_t *cd = (pmix_server_caddy_t *) cbdata;

    (void) info;
    (void) ninfo;
    qry_fired = true;
    qry_status = status;
    if (NULL != relfn) {
        relfn(relcbd);
    }
    PMIX_RELEASE(cd);
}

/* the handler refuses to run at all without one of these, but none of the
 * cases below is supposed to reach it: they are all pure cleanup requests,
 * which the server answers itself */
static bool jobctrl_fired = false;
static size_t jobctrl_ntargets = 0;
static ctlut_ident_t jobctrl_ident;
static pmix_status_t stub_job_control(const pmix_proc_t *requestor,
                                      const pmix_proc_t targets[], size_t ntargets,
                                      const pmix_info_t directives[], size_t ndirs,
                                      pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    (void) requestor;
    (void) targets;
    (void) cbfunc;
    (void) cbdata;

    jobctrl_fired = true;
    jobctrl_ntargets = ntargets;
    (void) count_ident(directives, ndirs, &jobctrl_ident);
    return PMIX_ERR_NOT_SUPPORTED;
}

/* A transport whose sockets report the far end's pid, as the local one
 * does. Given to the standin, it makes the requester's stamp carry
 * PMIX_REQUESTOR_PID. Nothing calls it: the pid on record is the one
 * the server took when the peer connected */
static pmix_status_t stub_peer_identity(int sd, uid_t *uid, gid_t *gid, pid_t *pid)
{
    (void) sd;
    (void) uid;
    (void) gid;
    (void) pid;
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_ptl_module_t pid_transport = {
    .name = "ctlut",
    .local = true,
    .peer_identity = stub_peer_identity,
};

static void op_stub(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
}

/* Answer the credential request from data this frame owns, then take it
 * all back. pmix_credential_cbfunc_t hands down no release function, so
 * this is exactly what the contract permits - and it is what a server
 * that parked the data rather than packing it cannot survive. */
static bool cred_fired = false;
static ctlut_ident_t cred_ident;

/* Overwrite through a volatile pointer: a plain memset over a local the
 * function never reads again is dead code the compiler may drop, and the
 * whole point of the case is that the overwrite really happens. */
static void scribble(void *addr, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *) addr;
    size_t n;

    for (n = 0; n < len; n++) {
        p[n] = 0x5a;
    }
}

/* when set, the stub answers the way a host that cannot issue a
 * credential does: an error status and NO credential */
static bool cred_refuse = false;

static pmix_status_t stub_get_credential(const pmix_proc_t *proc,
                                         const pmix_info_t directives[], size_t ndirs,
                                         pmix_credential_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t reply[1];
    pmix_byte_object_t cred;
    char bytes[4] = {'c', 'r', 'e', 'd'};

    (void) proc;

    cred_fired = true;
    (void) count_ident(directives, ndirs, &cred_ident);
    if (cred_refuse) {
        /* pmix_credential_cbfunc_t's contract: PMIX_SUCCESS if a
         * credential could be assigned, "or else an appropriate error
         * code indicating the problem" - with nothing to point at */
        cbfunc(PMIX_ERR_NOT_SUPPORTED, NULL, NULL, 0, cbdata);
        return PMIX_SUCCESS;
    }
    cred.bytes = bytes;
    cred.size = sizeof(bytes);
    PMIX_INFO_LOAD(&reply[0], CTLUT_CREDKEY, CTLUT_CREDVAL, PMIX_STRING);

    cbfunc(PMIX_SUCCESS, &cred, reply, 1, cbdata);

    /* everything above is ours again the moment that call returns */
    PMIX_INFO_DESTRUCT(&reply[0]);
    scribble(reply, sizeof(reply));
    scribble(bytes, sizeof(bytes));
    return PMIX_SUCCESS;
}

/* Take the reply the server queued to a peer that has no socket. With
 * sd < 0 the send event is never armed, so the message simply comes to
 * rest on the peer and can be read back here. */
static pmix_buffer_t *take_queued_reply(void)
{
    pmix_peer_t *peer = standin();
    pmix_ptl_send_t *snd = peer->send_msg;
    pmix_buffer_t *buf;

    if (NULL == snd) {
        return NULL;
    }
    peer->send_msg = NULL;
    buf = snd->data;
    /* the buffer is ours now - the send's destructor would release it */
    snd->data = NULL;
    PMIX_RELEASE(snd);
    return buf;
}

/* Drive one GET_CREDENTIAL request. The wire form is just the directive
 * count followed by the directives. */
static pmix_status_t do_get_credential(void)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_status_t rc;
    size_t ndirs = 0;

    cred_fired = false;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    cd->peer = standin();
    PMIX_RETAIN(cd->peer);
    cd->hdr.tag = 0;

    rc = pmix_server_get_credential(standin(), buf,
                                    pmix_server_cred_cbfunc, cd);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

/* Build the wire form of a LOG request as a >= 3.0 client sends it:
 * timestamp, ninfo, info[], ndirs, directives[]. The two counts are passed
 * separately from the arrays so a caller can lie about them. */
static pmix_buffer_t *build_log_request(time_t timestamp,
                                        size_t claimed_ninfo, pmix_info_t *info,
                                        size_t actual_ninfo,
                                        size_t claimed_ndirs, pmix_info_t *dirs,
                                        size_t actual_ndirs)
{
    pmix_buffer_t *buf;
    pmix_status_t rc;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return NULL;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &timestamp, 1, PMIX_TIME);
    if (PMIX_SUCCESS != rc) {
        goto err;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &claimed_ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        goto err;
    }
    if (0 < actual_ninfo) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, info, actual_ninfo, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            goto err;
        }
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &claimed_ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        goto err;
    }
    if (0 < actual_ndirs) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, dirs, actual_ndirs, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            goto err;
        }
    }
    return buf;

err:
    PMIX_RELEASE(buf);
    return NULL;
}

static pmix_status_t do_log(time_t timestamp,
                            size_t claimed_ninfo, pmix_info_t *info, size_t actual_ninfo,
                            size_t claimed_ndirs, pmix_info_t *dirs, size_t actual_ndirs)
{
    pmix_buffer_t *buf;
    pmix_status_t rc;

    log_fired = false;
    log_ndata = 0;
    log_ndirs = 0;
    log_saw_source = false;
    log_saw_timestamp = false;

    buf = build_log_request(timestamp, claimed_ninfo, info, actual_ninfo,
                            claimed_ndirs, dirs, actual_ndirs);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    rc = pmix_server_log(standin(), buf, op_stub, NULL);
    PMIX_RELEASE(buf);
    return rc;
}

/* Drive one server-side QUERY carrying a single key and a single
 * qualifier, packed with whatever value type the caller names. The
 * server unpacks these off the wire, so it cannot lean on the screening
 * PMIx_Query_info_nb does in the requestor's own process. */
static pmix_status_t do_query(const char *key, const char *qualkey,
                              const void *qualval, pmix_data_type_t qualtype)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_query_t qry;
    pmix_status_t rc;
    size_t nqueries = 1;

    qry_fired = false;
    qry_status = PMIX_SUCCESS;

    PMIX_QUERY_CONSTRUCT(&qry);
    PMIX_ARGV_APPEND(rc, qry.keys, key);
    if (PMIX_SUCCESS != rc) {
        PMIX_QUERY_DESTRUCT(&qry);
        return rc;
    }
    qry.nqual = 1;
    PMIX_INFO_CREATE(qry.qualifiers, 1);
    PMIX_INFO_LOAD(&qry.qualifiers[0], qualkey, qualval, qualtype);

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        PMIX_QUERY_DESTRUCT(&qry);
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nqueries, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &qry, 1, PMIX_QUERY);
    }
    PMIX_QUERY_DESTRUCT(&qry);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    cd->peer = standin();
    PMIX_RETAIN(cd->peer);
    cd->hdr.tag = 0;

    rc = pmix_server_query(standin(), buf, qry_cbfunc, cd);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

/* Build and drive a JOB_CONTROL request carrying no targets, so the
 * cleanup directives land on the requesting peer's namespace epilog. */
static pmix_status_t do_job_ctrl(pmix_info_t *info, size_t ninfo)
{
    pmix_buffer_t *buf;
    pmix_status_t rc;
    size_t ntargets = 0;

    jobctrl_fired = false;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ntargets, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, info, ninfo, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    rc = pmix_server_job_ctrl(standin(), buf, NULL, NULL);
    PMIX_RELEASE(buf);
    return rc;
}

/* Drive a server-side QUERY whose declared query count is whatever the
 * caller names, with nothing packed behind it. The count sizes
 * PMIX_QUERY_CREATE, which multiplies it by sizeof(pmix_query_t) with no
 * overflow guard and then constructs every element it claimed, so a count
 * that does not survive the round trip through the int32_t the unpack
 * consumes has to be refused before it reaches the allocator. */
static pmix_status_t do_query_count(size_t nqueries)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_status_t rc;

    qry_fired = false;
    qry_status = PMIX_SUCCESS;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nqueries, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    cd->peer = standin();
    PMIX_RETAIN(cd->peer);
    cd->hdr.tag = 0;

    rc = pmix_server_query(standin(), buf, qry_cbfunc, cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

/* Drive a server-side QUERY carrying one query that declares no keys at
 * all. PMIX_QUERY_CONSTRUCT leaves "keys" NULL and the unpacker leaves it
 * that way for a zero count, reporting success - and pmix_parse_localquery
 * walks that array to its NULL terminator. PMIx_Query_info_nb screens this
 * in the requestor's own process, which buys a server nothing when the
 * query arrived off the wire. This case takes an unfixed library down
 * rather than failing it. */
static pmix_status_t do_query_nokeys(void)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_query_t qry;
    pmix_status_t rc;
    size_t nqueries = 1;

    qry_fired = false;
    qry_status = PMIX_SUCCESS;

    PMIX_QUERY_CONSTRUCT(&qry);  // keys stays NULL, nqual stays 0

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        PMIX_QUERY_DESTRUCT(&qry);
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nqueries, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &qry, 1, PMIX_QUERY);
    }
    PMIX_QUERY_DESTRUCT(&qry);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    cd->peer = standin();
    PMIX_RETAIN(cd->peer);
    cd->hdr.tag = 0;

    rc = pmix_server_query(standin(), buf, qry_cbfunc, cd);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

/* Build a JOB_CONTROL request declaring one number of targets and packing
 * another. The unpack used to fill min(packed, provided) and report
 * success, leaving the tail of the array default-constructed - an empty
 * nspace at PMIX_RANK_UNDEF - and the handler's walk creates a
 * pmix_namespace_t for every target nspace it does not recognize. An
 * empty name is one PMIX_CHECK_NSPACE reports as matching every
 * namespace, so each phantom was a permanent trap on a list every lookup
 * in src/server walks. A short array is now refused by the unpack. */
static pmix_status_t do_job_ctrl_targets(size_t declared, size_t packed)
{
    pmix_buffer_t *buf;
    pmix_proc_t *targets = NULL;
    pmix_status_t rc;
    size_t ninfo = 0, n;

    jobctrl_fired = false;
    jobctrl_ntargets = SIZE_MAX;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &declared, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc && 0 < packed) {
        PMIX_PROC_CREATE(targets, packed);
        if (NULL == targets) {
            PMIX_RELEASE(buf);
            return PMIX_ERR_NOMEM;
        }
        for (n = 0; n < packed; n++) {
            PMIX_LOAD_PROCID(&targets[n], pmix_globals.myid.nspace, PMIX_RANK_WILDCARD);
        }
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, targets, packed, PMIX_PROC);
        PMIX_PROC_FREE(targets, packed);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    rc = pmix_server_job_ctrl(standin(), buf, NULL, NULL);
    PMIX_RELEASE(buf);
    return rc;
}

/* A job-control request naming one target, packed exactly as a client
 * would pack it */
static pmix_status_t do_job_ctrl_one(const char *nspace, pmix_rank_t rank)
{
    pmix_buffer_t *buf;
    pmix_proc_t target;
    pmix_status_t rc;
    size_t one = 1, ninfo = 0;

    jobctrl_fired = false;
    jobctrl_ntargets = SIZE_MAX;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_LOAD_PROCID(&target, nspace, rank);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &one, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &target, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    rc = pmix_server_job_ctrl(standin(), buf, NULL, NULL);
    PMIX_RELEASE(buf);
    return rc;
}

/* How many namespaces on the global list carry an empty name. Nothing
 * legitimate ever puts one there. */
static size_t count_empty_nspaces(void)
{
    pmix_namespace_t *ns;
    size_t n = 0;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL == ns->nspace || 0 == strlen(ns->nspace)) {
            ++n;
        }
    }
    return n;
}

/* A request naming one target and carrying info */
static pmix_status_t do_job_ctrl_one_info(const char *nspace, pmix_rank_t rank,
                                          pmix_info_t *info, size_t ninfo)
{
    pmix_buffer_t *buf;
    pmix_proc_t target;
    pmix_status_t rc;
    size_t one = 1;

    jobctrl_fired = false;
    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_LOAD_PROCID(&target, nspace, rank);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &one, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &target, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < ninfo) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, info, ninfo, PMIX_INFO);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    rc = pmix_server_job_ctrl(standin(), buf, NULL, NULL);
    PMIX_RELEASE(buf);
    return rc;
}

/* Is there a namespace of this name on our list? */
static bool nspace_listed(const char *name)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && 0 == strcmp(ns->nspace, name)) {
            return true;
        }
    }
    return false;
}

/* How many entries sit on our own namespace's epilog ignore list. */
static size_t count_epilog_ignores(void)
{
    pmix_epilog_t *epi = &pmix_globals.mypeer->nptr->epilog;
    pmix_cleanup_file_t *cf;
    size_t n = 0;

    PMIX_LIST_FOREACH (cf, &epi->ignores, pmix_cleanup_file_t) {
        ++n;
    }
    return n;
}

/* How many entries sit on our own namespace's epilog cleanup-file list. */
static size_t count_epilog_files(void)
{
    pmix_epilog_t *epi = &pmix_globals.mypeer->nptr->epilog;
    pmix_cleanup_file_t *cf;
    size_t n = 0;

    PMIX_LIST_FOREACH (cf, &epi->cleanup_files, pmix_cleanup_file_t) {
        ++n;
    }
    return n;
}

/* run the epilog, and wait for the threads that do the work of it */
static void run_epilog(pmix_epilog_t *epi)
{
    pmix_execute_epilog(epi, NULL);
    pmix_test_user_work_wait();
}

static void drain_epilog_files(void)
{
    pmix_epilog_t *epi = &pmix_globals.mypeer->nptr->epilog;
    pmix_list_item_t *item;

    while (NULL != (item = pmix_list_remove_first(&epi->cleanup_files))) {
        PMIX_RELEASE(item);
    }
}

static void drain_epilog_ignores(void)
{
    pmix_epilog_t *epi = &pmix_globals.mypeer->nptr->epilog;
    pmix_list_item_t *item;

    while (NULL != (item = pmix_list_remove_first(&epi->ignores))) {
        PMIX_RELEASE(item);
    }
}

/* A blocking round trip through the progress thread. pmix_server_query
 * thread-shifts, so this is what makes its completion observable without
 * a sleep: anything queued ahead of this call has run by the time it
 * returns. */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "server-control-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

static pmix_cleanup_dir_t *only_epilog_dir(size_t *count)
{
    pmix_epilog_t *epi = &pmix_globals.mypeer->nptr->epilog;
    pmix_cleanup_dir_t *cd, *found = NULL;

    *count = 0;
    PMIX_LIST_FOREACH (cd, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
        ++(*count);
        if (NULL == found) {
            found = cd;
        }
    }
    return found;
}

static void drain_epilog_dirs(void)
{
    pmix_epilog_t *epi = &pmix_globals.mypeer->nptr->epilog;
    pmix_list_item_t *item;

    /* drain rather than PMIX_LIST_DESTRUCT: the epilog owns the list and
     * will destruct it itself, and PMIX_LIST_DESTRUCT is not idempotent */
    while (NULL != (item = pmix_list_remove_first(&epi->cleanup_dirs))) {
        PMIX_RELEASE(item);
    }
}

/* A cleanup request naming "nprocs" targets */
static pmix_status_t do_job_ctrl_list(pmix_proc_t *procs, size_t nprocs, pmix_info_t *info,
                                      size_t ninfo)
{
    pmix_buffer_t *buf = PMIX_NEW(pmix_buffer_t);
    pmix_status_t rc;

    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc && 0 < nprocs) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, procs, nprocs, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, info, ninfo, PMIX_INFO);
    }
    if (PMIX_SUCCESS == rc) {
        rc = pmix_server_job_ctrl(standin(), buf, NULL, NULL);
    }
    PMIX_RELEASE(buf);
    return rc;
}

/* "n" paths, comma-delimited */
static char *many_paths(size_t n, const char *kind)
{
    const size_t len = strlen(CTLUT_DIR) + 32;
    char *str = (char *) malloc(n * len + 1), *p = str;
    size_t i;

    for (i = 0; i < n; i++) {
        p += snprintf(p, len, "%s%s/%s-%zu", (0 == i) ? "" : ",", CTLUT_DIR, kind, i);
    }
    return str;
}

/* files, directories and paths to leave alone, all in one request, and
 * then again, when every one is there already */
static void cleanup_many(size_t n, void *arg)
{
    char *files = many_paths(n, "f"), *dirs = many_paths(n, "d"), *leave = many_paths(n, "i");
    pmix_info_t at[3];
    size_t ndirs;
    int k;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, files, PMIX_STRING);
    PMIX_INFO_LOAD(&at[1], PMIX_REGISTER_CLEANUP_DIR, dirs, PMIX_STRING);
    PMIX_INFO_LOAD(&at[2], PMIX_CLEANUP_IGNORE, leave, PMIX_STRING);
    for (k = 0; k < 2; k++) {
        (void) do_job_ctrl(at, 3);
        (void) only_epilog_dir(&ndirs);
        if (n != count_epilog_files() || n != ndirs || n != count_epilog_ignores()) {
            ++nfail;
        }
    }
    for (k = 0; k < 3; k++) {
        PMIX_INFO_DESTRUCT(&at[k]);
    }
    drain_epilog_files();
    drain_epilog_dirs();
    drain_epilog_ignores();
    free(files);
    free(dirs);
    free(leave);
}

/* one target named "n" times */
static void target_many(size_t n, void *arg)
{
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_list_item_t *item;
    pmix_proc_t *procs;
    pmix_info_t at;
    size_t i;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    PMIX_PROC_CREATE(procs, n);
    for (i = 0; i < n; i++) {
        PMIX_LOAD_PROCID(&procs[i], pmix_globals.myid.nspace, PMIX_RANK_WILDCARD);
    }
    PMIX_INFO_LOAD(&at, PMIX_REGISTER_CLEANUP, CTLUT_DIR "/t0," CTLUT_DIR "/t1," CTLUT_DIR "/t2",
                   PMIX_STRING);
    /* the job as the server lists it, which is where a target is looked up */
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, pmix_globals.myid.nspace)) {
            nptr = ns;
            break;
        }
    }
    if (PMIX_OPERATION_SUCCEEDED != do_job_ctrl_list(procs, n, &at, 1) || NULL == nptr ||
        3 != pmix_list_get_size(&nptr->epilog.cleanup_files)) {
        ++nfail;
    }
    PMIX_INFO_DESTRUCT(&at);
    while (NULL != nptr &&
           NULL != (item = pmix_list_remove_first(&nptr->epilog.cleanup_files))) {
        PMIX_RELEASE(item);
    }
    PMIX_PROC_FREE(procs, n);
}

/* Different paths that every plain multiplicative hash gives one number:
 * "Aa" and "BB" are the same to it. "n" is a power of two */
static void alike_many(size_t n, void *arg)
{
    char *paths = (char *) malloc(n * (sizeof(CTLUT_DIR) + 34) + 1), *at = paths;
    pmix_info_t info;
    size_t k, bit;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    for (k = 0; k < n; k++) {
        at += sprintf(at, "%s%s/", (0 == k) ? "" : ",", CTLUT_DIR);
        for (bit = 0; bit < 14; bit++) {
            at += sprintf(at, "%s", (k >> bit & 1) ? "Aa" : "BB");
        }
    }
    PMIX_INFO_LOAD(&info, PMIX_REGISTER_CLEANUP, paths, PMIX_STRING);
    (void) do_job_ctrl(&info, 1);
    if (n != count_epilog_files()) {
        ++nfail;
    }
    PMIX_INFO_DESTRUCT(&info);
    drain_epilog_files();
    free(paths);
}

/* half of the paths are one identity's, and the rest another's */
static void identities_many(size_t n, void *arg)
{
    pmix_epilog_t epi;
    pmix_cleanup_file_t *cf;
    size_t k;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    PMIX_CONSTRUCT(&epi.cleanup_files, pmix_list_t);
    PMIX_CONSTRUCT(&epi.cleanup_dirs, pmix_list_t);
    PMIX_CONSTRUCT(&epi.ignores, pmix_list_t);
    for (k = 0; k < n; k++) {
        cf = PMIX_NEW(pmix_cleanup_file_t);
        cf->path = strdup(CTLUT_DIR "/absent");
        /* no user has these: nothing is done for them */
        cf->uid = (uid_t) -1;
        cf->gid = (2 * k < n) ? 1 : 2;
        pmix_list_append(&epi.cleanup_files, &cf->super);
    }
    pmix_execute_epilog(&epi, NULL);
    PMIX_LIST_DESTRUCT(&epi.cleanup_files);
    PMIX_LIST_DESTRUCT(&epi.cleanup_dirs);
    PMIX_LIST_DESTRUCT(&epi.ignores);
}

static void test_many_cleanups(void)
{
    pmix_info_t at[2];
    pmix_status_t rc;

    drain_epilog_files();
    drain_epilog_dirs();
    drain_epilog_ignores();

    PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP,
                   CTLUT_DIR "/r0," CTLUT_DIR "/r1," CTLUT_DIR "/r0", PMIX_STRING);
    rc = do_job_ctrl(at, 1);
    report("a path given twice in one request is registered once",
           PMIX_OPERATION_SUCCEEDED == rc && 2 == count_epilog_files());
    PMIX_INFO_DESTRUCT(&at[0]);
    drain_epilog_files();

    report("the cost of cleanup paths follows how many are given",
           cost_follows_input("cleanup paths", cleanup_many, 512, NULL));
    report("the cost of cleanup targets follows how many are given",
           cost_follows_input("cleanup targets", target_many, 512, NULL));
    report("the cost of cleanup paths does not depend on which they are",
           cost_follows_input("paths alike", alike_many, 256, NULL));
    report("the cost of a cleanup for two identities follows its paths",
           cost_follows_input("identities", identities_many, 1024, NULL));
}

static atomic_int walk_held;

static void hold_walk(void *arg)
{
    PMIX_HIDE_UNUSED_PARAMS(arg);
    while (0 != atomic_load(&walk_held)) {
        usleep(1000);
    }
}

/* a process may have only so many paths registered */
static void test_cleanup_limit(void)
{
    pmix_info_t at[2];
    pmix_rank_info_t *info = standin()->info;
    size_t before, held;
    pmix_status_t rc;

    drain_epilog_files();
    drain_epilog_dirs();
    drain_epilog_ignores();
    before = info->ncleanups;
    pmix_server_globals.count_limit = before + 3;

    PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, CTLUT_DIR "/l0," CTLUT_DIR "/l1", PMIX_STRING);
    rc = do_job_ctrl(at, 1);
    report("cleanup limit: paths within it are registered, and counted",
           PMIX_OPERATION_SUCCEEDED == rc && 2 == count_epilog_files() &&
           before + 2 == info->ncleanups);
    rc = do_job_ctrl(at, 1);
    report("cleanup limit: the same paths again count once",
           PMIX_OPERATION_SUCCEEDED == rc && before + 2 == info->ncleanups);
    PMIX_INFO_DESTRUCT(&at[0]);

    PMIX_INFO_LOAD(&at[0], PMIX_CLEANUP_IGNORE, CTLUT_DIR "/l2", PMIX_STRING);
    PMIX_INFO_LOAD(&at[1], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/l3", PMIX_STRING);
    rc = do_job_ctrl(at, 2);
    report("cleanup limit: a request that would pass it is refused",
           PMIX_ERR_OUT_OF_RESOURCE == rc);
    report("cleanup limit: and none of it is registered",
           2 == count_epilog_files() && 0 == count_epilog_ignores() &&
           before + 2 == info->ncleanups);
    PMIX_INFO_DESTRUCT(&at[0]);
    PMIX_INFO_DESTRUCT(&at[1]);

    drain_epilog_files();
    report("cleanup limit: paths that are gone are not counted", before == info->ncleanups);

    pmix_server_globals.count_limit = 3;
    PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP,
                   CTLUT_DIR "/m," CTLUT_DIR "/m," CTLUT_DIR "/m," CTLUT_DIR "/m", PMIX_STRING);
    rc = do_job_ctrl(at, 1);
    PMIX_INFO_DESTRUCT(&at[0]);
    report("cleanup limit: so is the number of paths read from one request",
           PMIX_ERR_OUT_OF_RESOURCE == rc && 0 == count_epilog_files());

    /* those that have left the count and are still to be removed */
    atomic_store(&walk_held, 1);
    (void) pmix_user_worker_submit(geteuid(), PMIX_USER_WORKER_FILES, hold_walk, NULL, NULL,
                                   NULL);
    PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, CTLUT_DIR "/n0," CTLUT_DIR "/n1", PMIX_STRING);
    rc = do_job_ctrl(at, 1);
    pmix_execute_epilog(&pmix_globals.mypeer->nptr->epilog, NULL);
    report("cleanup limit: paths being removed are counted for their user",
           PMIX_OPERATION_SUCCEEDED == rc && before == info->ncleanups &&
           2 == pmix_epilog_under_way(geteuid()));
    rc = do_job_ctrl(at, 1);
    report("cleanup limit: and leave room for so many fewer",
           PMIX_ERR_OUT_OF_RESOURCE == rc && 0 == count_epilog_files());
    atomic_store(&walk_held, 0);
    pmix_test_user_work_wait();
    report("cleanup limit: until they are gone", 0 == pmix_epilog_under_way(geteuid()));
    rc = do_job_ctrl(at, 1);
    report("cleanup limit: when there is room again",
           PMIX_OPERATION_SUCCEEDED == rc && 2 == count_epilog_files());
    PMIX_INFO_DESTRUCT(&at[0]);
    drain_epilog_files();
    pmix_server_globals.count_limit = PMIX_COUNT_LIMIT;

    /* and only so much memory taken by them */
    held = info->nbytes;
    pmix_server_globals.byte_limit = held + 2 * sizeof(CTLUT_DIR "/b0");
    PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, CTLUT_DIR "/b0," CTLUT_DIR "/b1", PMIX_STRING);
    rc = do_job_ctrl(at, 1);
    PMIX_INFO_DESTRUCT(&at[0]);
    report("cleanup limit: paths that just fit in memory are registered",
           PMIX_OPERATION_SUCCEEDED == rc && 2 == count_epilog_files() &&
               pmix_server_globals.byte_limit == info->nbytes);
    PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/b2", PMIX_STRING);
    rc = do_job_ctrl(at, 1);
    report("cleanup limit: one more is refused", PMIX_ERR_OUT_OF_RESOURCE == rc);
    drain_epilog_files();
    report("cleanup limit: what is gone takes none", held == info->nbytes);
    rc = do_job_ctrl(at, 1);
    report("cleanup limit: and there is room again",
           PMIX_OPERATION_SUCCEEDED == rc && held + sizeof(CTLUT_DIR "/b2") == info->nbytes);
    PMIX_INFO_DESTRUCT(&at[0]);
    drain_epilog_dirs();
    report("cleanup limit: directories give theirs back", held == info->nbytes);
    pmix_server_globals.byte_limit = PMIX_BYTE_LIMIT;
}

/* PMIx_Abort's server-role branch, which hands the request to the host
 * through pmix_server_abort_fn_t.
 *
 * It lives here rather than with the other client-API cases because it
 * needs a server with a host module behind it, which is what this file
 * already stands up. The typedef defines that up-call as completing
 * through the callback it is given, with the requestor held until it
 * does. PMIx_Abort used to pass NULL for it and return whatever the
 * up-call returned, so a host honoring the contract got a NULL
 * dereference, one that guards it (as PRRTE does) answered every abort
 * with "queued" and its later rejection never reached the caller, and a
 * host completing inline had PMIX_OPERATION_SUCCEEDED handed to the
 * application as a failure. */
static int abort_mode = 0;
static int abort_saw_null_cbfunc = 0;
static int abort_fired = 0;
static pmix_op_cbfunc_t abort_saved_cb = NULL;
static void *abort_saved_cbdata = NULL;

static void *abort_late_thread(void *arg)
{
    (void) arg;
    /* answer well after the up-call returned, so the only way PMIx_Abort
     * can report this status is by having waited for it */
    usleep(50000);
    abort_saved_cb(PMIX_ERR_TIMEOUT, abort_saved_cbdata);
    return NULL;
}

static pmix_status_t stub_abort(const pmix_proc_t *proc, void *server_object, int status,
                                const char msg[], pmix_proc_t procs[], size_t nprocs,
                                pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pthread_t tid;

    (void) proc;
    (void) server_object;
    (void) status;
    (void) msg;
    (void) procs;
    (void) nprocs;

    abort_fired++;
    if (NULL == cbfunc) {
        abort_saw_null_cbfunc = 1;
        return PMIX_SUCCESS;
    }
    if (0 == abort_mode) {
        /* answer immediately, the way a host that has the answer to hand
         * does - the wakeup lands before the wait */
        cbfunc(PMIX_ERR_NOT_FOUND, cbdata);
        return PMIX_SUCCESS;
    }
    if (1 == abort_mode) {
        abort_saved_cb = cbfunc;
        abort_saved_cbdata = cbdata;
        if (0 != pthread_create(&tid, NULL, abort_late_thread, NULL)) {
            return PMIX_ERROR;
        }
        pthread_detach(tid);
        return PMIX_SUCCESS;
    }
    /* did the work itself; no callback is coming */
    return PMIX_OPERATION_SUCCEEDED;
}

static void test_abort_upcall(void)
{
    pmix_status_t rc;

    abort_mode = 0;
    abort_fired = 0;
    rc = PMIx_Abort(1, "inline", NULL, 0);
    report("abort reached the host", 1 == abort_fired);
    report("abort was given a callback", !abort_saw_null_cbfunc);
    report("an inline answer reaches the caller", PMIX_ERR_NOT_FOUND == rc);

    abort_mode = 1;
    abort_fired = 0;
    rc = PMIx_Abort(1, "deferred", NULL, 0);
    report("a deferred answer is waited for", PMIX_ERR_TIMEOUT == rc);

    abort_mode = 2;
    abort_fired = 0;
    rc = PMIx_Abort(1, "inline-complete", NULL, 0);
    report("PMIX_OPERATION_SUCCEEDED reads as success", PMIX_SUCCESS == rc);
}

/* ---- monitor: a request answered by the host ----------------------- *
 * A monitor request naming another node goes to the host, and the
 * server's caddy then holds two arrays in turn: the monitor argument it
 * unpacked from the client, and the results that replace it. Both are
 * the caddy's to free. The stub answers from its own allocation and
 * frees it only when told the server is done with it, as a host must. */
#define CTLUT_MONKEY "ctlut.mon.result"
static pmix_info_t *mon_answer = NULL;
static volatile bool mon_done = false;
static pmix_status_t mon_status = PMIX_ERROR;
static bool mon_saw_answer = false;

static void mon_release(void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(cbdata);
    PMIX_INFO_FREE(mon_answer, 1);
    mon_answer = NULL;
}

/* whether the host was asked, and for which code */
static volatile bool mon_host_asked = false;
static pmix_status_t mon_host_error = PMIX_SUCCESS;
/* what it answers, and what its function returns */
static pmix_status_t mon_host_answer = PMIX_SUCCESS;
static pmix_status_t mon_host_return = PMIX_SUCCESS;

static pmix_status_t stub_monitor(const pmix_proc_t *requestor, const pmix_info_t *monitor,
                                  pmix_status_t error, const pmix_info_t directives[],
                                  size_t ndirs, pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    uint32_t v = 42;
    PMIX_HIDE_UNUSED_PARAMS(requestor, monitor, directives, ndirs);

    mon_host_error = error;
    mon_host_asked = true;
    if (PMIX_SUCCESS != mon_host_return) {
        return mon_host_return;
    }
    if (PMIX_SUCCESS != mon_host_answer) {
        cbfunc(mon_host_answer, NULL, 0, cbdata, NULL, NULL);
        return PMIX_SUCCESS;
    }
    PMIX_INFO_CREATE(mon_answer, 1);
    PMIX_INFO_LOAD(&mon_answer[0], CTLUT_MONKEY, &v, PMIX_UINT32);
    cbfunc(PMIX_SUCCESS, mon_answer, 1, cbdata, mon_release, NULL);
    return PMIX_SUCCESS;
}

static void mon_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                       pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(cbdata);
    mon_status = status;
    mon_saw_answer = (1 == ninfo && NULL != info && PMIX_CHECK_KEY(&info[0], CTLUT_MONKEY));
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    mon_done = true;
}

/* A monitor request for another node, raising "err" when it trips. On a
 * PMIX_SUCCESS return this waits for the host's answer to come back. */
static pmix_status_t do_monitor(pmix_status_t err)
{
    pmix_buffer_t *buf;
    pmix_info_t monitor, dir;
    pmix_data_array_t da;
    char *nodes[1] = {"ctlut-elsewhere"};
    pmix_status_t rc;
    size_t ndirs = 1;
    int tries;

    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_PROC_RESOURCE_USAGE, NULL, PMIX_BOOL);
    da.type = PMIX_STRING;
    da.size = 1;
    da.array = nodes;
    PMIX_INFO_LOAD(&dir, PMIX_MONITOR_TARGET_NODES, &da, PMIX_DATA_ARRAY);

    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &monitor, 1, PMIX_INFO);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &err, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ndirs, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &dir, 1, PMIX_INFO);
    }
    PMIX_INFO_DESTRUCT(&monitor);
    PMIX_INFO_DESTRUCT(&dir);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_PACK_FAILURE;
    }
    mon_done = false;
    mon_host_asked = false;
    mon_host_error = PMIX_SUCCESS;
    rc = pmix_server_monitor(standin(), buf, mon_cbfunc, NULL);
    PMIX_RELEASE(buf);
    for (tries = 0; PMIX_SUCCESS == rc && !mon_done && tries < 500; tries++) {
        usleep(10000);
    }
    return rc;
}

/* ---- monitor: the event a client's monitor may raise ---------------- *
 * A client may name only the monitor codes (PMIX_SUCCESS means the
 * monitor's own), or a code of its own - beyond PMIX_EXTERNAL_ERR_BASE,
 * or positive. Any other PMIx code is refused before the request goes
 * anywhere. */
static void test_monitor_codes(void)
{
    pmix_status_t refused[] = {
        PMIX_DEBUGGER_RELEASE, PMIX_PROC_TERMINATED, PMIX_ERR_PROC_ABORTED,
        PMIX_GROUP_CONSTRUCT_COMPLETE, PMIX_EVENT_JOB_END, PMIX_ERR_NOT_FOUND
    };
    pmix_status_t accepted[] = {
        PMIX_SUCCESS, PMIX_MONITOR_HEARTBEAT_ALERT, PMIX_MONITOR_FILE_ALERT,
        PMIX_MONITOR_RESUSAGE_UPDATE, PMIX_EXTERNAL_ERR_BASE, PMIX_EXTERNAL_ERR_BASE - 1, 1, 12345
    };
    pmix_status_t rc;
    size_t n;
    bool ok;

    ok = true;
    for (n = 0; n < sizeof(refused) / sizeof(refused[0]); n++) {
        rc = do_monitor(refused[n]);
        if (PMIX_ERR_BAD_PARAM != rc || mon_host_asked) {
            fprintf(stdout, "    a monitor raising %s was not refused: %s%s\n",
                    PMIx_Error_string(refused[n]), PMIx_Error_string(rc),
                    mon_host_asked ? " (the host was asked)" : "");
            ok = false;
        }
    }
    report("monitor: a request to raise a PMIx event code is refused", ok);

    rc = do_monitor(PMIX_DEBUGGER_RELEASE);
    report("monitor: a request to raise a debugger release is refused",
           PMIX_ERR_BAD_PARAM == rc && !mon_host_asked);
    rc = do_monitor(PMIX_PROC_TERMINATED);
    report("monitor: a request to raise a process's termination is refused",
           PMIX_ERR_BAD_PARAM == rc && !mon_host_asked);

    ok = true;
    for (n = 0; n < sizeof(accepted) / sizeof(accepted[0]); n++) {
        rc = do_monitor(accepted[n]);
        if (PMIX_SUCCESS != rc || !mon_host_asked || accepted[n] != mon_host_error ||
            !mon_done) {
            fprintf(stdout, "    a monitor raising %d (%s) was not passed on: %s\n",
                    (int) accepted[n], PMIx_Error_string(accepted[n]), PMIx_Error_string(rc));
            ok = false;
        }
    }
    report("monitor: a monitor code, a user code or a positive code is passed to the host", ok);

    rc = do_monitor(PMIX_EXTERNAL_ERR_BASE - 1);
    report("monitor: a user code beyond PMIX_EXTERNAL_ERR_BASE is accepted",
           PMIX_SUCCESS == rc && mon_host_asked &&
               PMIX_EXTERNAL_ERR_BASE - 1 == mon_host_error);
    rc = do_monitor(7);
    report("monitor: a positive code is accepted",
           PMIX_SUCCESS == rc && mon_host_asked && 7 == mon_host_error);

    report("monitor: a request that is over holds nothing", 0 == standin()->info->nbytes);
    pmix_server_globals.byte_limit = sizeof(pmix_info_t);
    rc = do_monitor(7);
    pmix_server_globals.byte_limit = PMIX_BYTE_LIMIT;
    report("monitor: one larger than the server may hold is refused",
           PMIX_ERR_OUT_OF_RESOURCE == rc && !mon_host_asked &&
               0 == standin()->info->nbytes);
}

/* A request that covers this node and another is answered from both. If the
 * host has an error for its part, the requester is told that the answer is
 * partial, and given ours */
static void test_monitor_both(void)
{
    static const struct {
        const char *what;
        pmix_status_t ret, answer, expect;
        bool theirs;
    } cases[] = {
        {"monitor: this node's part and the host's are put together",
         PMIX_SUCCESS, PMIX_SUCCESS, PMIX_SUCCESS, true},
        {"monitor: the host answers with an error, and ours is given as partial",
         PMIX_SUCCESS, PMIX_ERR_UNREACH, PMIX_ERR_PARTIAL_SUCCESS, false},
        {"monitor: the host refuses, and ours is given as partial",
         PMIX_ERR_NOT_SUPPORTED, PMIX_SUCCESS, PMIX_ERR_PARTIAL_SUCCESS, false},
        {"monitor: the host has nothing to add, and ours is the answer",
         PMIX_OPERATION_SUCCEEDED, PMIX_SUCCESS, PMIX_SUCCESS, false}};
    pmix_info_t monitor, dir, *results;
    pmix_data_array_t da;
    char *nodes[2] = {pmix_globals.hostname, "ctlut-elsewhere"};
    pmix_status_t rc;
    size_t n, m, nresults;
    bool ours, theirs, ok;

    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_NODE_RESOURCE_USAGE);
    da.type = PMIX_STRING;
    da.size = 2;
    da.array = nodes;
    PMIX_INFO_LOAD(&dir, PMIX_MONITOR_TARGET_NODES, &da, PMIX_DATA_ARRAY);
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        mon_host_return = cases[n].ret;
        mon_host_answer = cases[n].answer;
        mon_host_asked = false;
        results = NULL;
        nresults = 0;
        ours = false;
        theirs = false;
        rc = PMIx_Process_monitor(&monitor, PMIX_SUCCESS, &dir, 1, &results, &nresults);
        for (m = 0; m < nresults; m++) {
            ours |= PMIX_CHECK_KEY(&results[m], PMIX_NODE_RESOURCE_USAGE);
            theirs |= PMIX_CHECK_KEY(&results[m], CTLUT_MONKEY);
        }
        ok = mon_host_asked && cases[n].expect == rc && ours && cases[n].theirs == theirs;
        if (!ok) {
            fprintf(stdout, "    %s, %lu results\n", PMIx_Error_string(rc),
                    (unsigned long) nresults);
        }
        report(cases[n].what, ok);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
    }
    mon_host_return = PMIX_SUCCESS;
    mon_host_answer = PMIX_SUCCESS;
    PMIX_INFO_DESTRUCT(&monitor);
    PMIX_INFO_DESTRUCT(&dir);
}

/* The host knows which other nodes a monitor reached, so it is told of a
 * cancel - unless it is the host's own, for this node alone. A host that
 * takes no cancel leaves the requester's answer as it was */
static void test_monitor_cancel(void)
{
    static const struct {
        const char *what;
        bool localonly;
        pmix_status_t ret, answer, expect;
        bool asked;
    } cases[] = {
        {"monitor: the host is told of a cancel",
         false, PMIX_OPERATION_SUCCEEDED, PMIX_SUCCESS, PMIX_SUCCESS, true},
        {"monitor: but not of one for this node alone",
         true, PMIX_OPERATION_SUCCEEDED, PMIX_SUCCESS, PMIX_SUCCESS, false},
        {"monitor: a host that takes no cancel does not fail it",
         false, PMIX_ERR_NOT_SUPPORTED, PMIX_SUCCESS, PMIX_SUCCESS, true},
        {"monitor: nor does one that says so in its answer",
         false, PMIX_SUCCESS, PMIX_ERR_NOT_SUPPORTED, PMIX_SUCCESS, true},
        {"monitor: one that could not reach every node says so",
         false, PMIX_SUCCESS, PMIX_ERR_UNREACH, PMIX_ERR_PARTIAL_SUCCESS, true}};
    pmix_info_t monitor, dir, *results;
    pmix_status_t rc;
    size_t n, nresults;

    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_CANCEL, "ctlut-monitor", PMIX_STRING);
    PMIX_INFO_LOAD(&dir, PMIX_MONITOR_LOCAL_ONLY, NULL, PMIX_BOOL);
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        mon_host_return = cases[n].ret;
        mon_host_answer = cases[n].answer;
        mon_host_asked = false;
        results = NULL;
        nresults = 0;
        rc = PMIx_Process_monitor(&monitor, PMIX_SUCCESS, &dir, cases[n].localonly ? 1 : 0,
                                  &results, &nresults);
        if (cases[n].asked != mon_host_asked || cases[n].expect != rc) {
            fprintf(stdout, "    %s, host %sasked\n", PMIx_Error_string(rc),
                    mon_host_asked ? "" : "not ");
        }
        report(cases[n].what, cases[n].asked == mon_host_asked && cases[n].expect == rc);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
    }
    mon_host_return = PMIX_SUCCESS;
    mon_host_answer = PMIX_SUCCESS;
    PMIX_INFO_DESTRUCT(&monitor);
    PMIX_INFO_DESTRUCT(&dir);
}

/* The host is asked about named processes only if one is not ours */
static void test_monitor_procs(void)
{
    static const struct {
        const char *what;
        pmix_rank_t ranks[2];
        bool asked;
    } cases[] = {
        {"monitor: the host is not asked about our own clients", {0, 1}, false},
        {"monitor: it is if one named is not ours", {0, 2}, true},
        {"monitor: and if none is", {2, 3}, true},
        {"monitor: and about all ranks of a job not known to be all here",
         {0, PMIX_RANK_WILDCARD}, true}};
    pmix_info_t monitor, dir, *results;
    pmix_data_array_t da;
    pmix_proc_t procs[2];
    pmix_peer_t *ours[2];
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    size_t n, nresults;
    int idx[2];

    for (n = 0; n < 2; n++) {
        ours[n] = PMIX_NEW(pmix_peer_t);
        PMIX_RETAIN(pmix_globals.mypeer->nptr);
        ours[n]->nptr = pmix_globals.mypeer->nptr;
        ours[n]->info = PMIX_NEW(pmix_rank_info_t);
        ours[n]->info->pname.nspace = strdup("ctlut-monjob");
        ours[n]->info->pname.rank = (pmix_rank_t) n;
        ours[n]->proc_type = pmix_globals.mypeer->proc_type;
        idx[n] = pmix_pointer_array_add(&pmix_server_globals.clients, ours[n]);
    }
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_PROC_RESOURCE_USAGE);
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        PMIX_LOAD_PROCID(&procs[0], "ctlut-monjob", cases[n].ranks[0]);
        PMIX_LOAD_PROCID(&procs[1], "ctlut-monjob", cases[n].ranks[1]);
        da.type = PMIX_PROC;
        da.size = 2;
        da.array = procs;
        PMIX_INFO_LOAD(&dir, PMIX_MONITOR_TARGET_PROCS, &da, PMIX_DATA_ARRAY);
        mon_host_asked = false;
        results = NULL;
        nresults = 0;
        (void) PMIx_Process_monitor(&monitor, PMIX_SUCCESS, &dir, 1, &results, &nresults);
        report(cases[n].what, cases[n].asked == mon_host_asked);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
        PMIX_INFO_DESTRUCT(&dir);
    }

    /* one the host registered as ours that has not connected */
    ns = PMIX_NEW(pmix_namespace_t);
    ns->nspace = strdup("ctlut-monreg");
    pmix_list_append(&pmix_globals.nspaces, &ns->super);
    info = PMIX_NEW(pmix_rank_info_t);
    info->pname.nspace = strdup("ctlut-monreg");
    info->pname.rank = 0;
    pmix_list_append(&ns->ranks, &info->super);
    PMIX_LOAD_PROCID(&procs[0], "ctlut-monreg", 0);
    da.size = 1;
    PMIX_INFO_LOAD(&dir, PMIX_MONITOR_TARGET_PROCS, &da, PMIX_DATA_ARRAY);
    mon_host_asked = false;
    results = NULL;
    nresults = 0;
    (void) PMIx_Process_monitor(&monitor, PMIX_SUCCESS, &dir, 1, &results, &nresults);
    report("monitor: nor about a process of ours that has not connected", !mon_host_asked);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_INFO_DESTRUCT(&dir);
    pmix_list_remove_item(&pmix_globals.nspaces, &ns->super);
    PMIX_RELEASE(ns);

    PMIX_INFO_DESTRUCT(&monitor);
    for (n = 0; n < 2; n++) {
        pmix_pointer_array_set_item(&pmix_server_globals.clients, idx[n], NULL);
        PMIX_RELEASE(ours[n]);
    }
}

/* Which node a request is for: whether the host is asked says how it was
 * read, and with no host function, whether it is answered at all */
static void ask_where(const char *what, const pmix_info_t *monitor, const pmix_info_t *dirs,
                      size_t ndirs, bool asked)
{
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;

    mon_host_asked = false;
    rc = PMIx_Process_monitor(monitor, PMIX_SUCCESS, dirs, ndirs, &results, &nresults);
    if (PMIX_SUCCESS != rc || asked != mon_host_asked) {
        fprintf(stdout, "    %s, host %sasked\n", PMIx_Error_string(rc),
                mon_host_asked ? "" : "not ");
    }
    report(what, PMIX_SUCCESS == rc && asked == mon_host_asked);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
}

static void test_monitor_where(void)
{
    char *alias[] = {"ctlut-othername"}, *elsewhere[] = {"ctlut-elsewhere"};
    pmix_info_t monitor, dirs[2];
    pmix_data_array_t da;
    pmix_node_pid_t np;
    pmix_nspace_t ns;
    pmix_proc_t proc;
    uint32_t two = 2;
    bool no = false;
    size_t n;

    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_NODE_RESOURCE_USAGE);

    /* a node may be known by several names */
    PMIx_Argv_append_nosize(&pmix_globals.aliases, alias[0]);
    PMIX_DATA_ARRAY_CONSTRUCT(&da, 0, PMIX_STRING);
    da.size = 1;
    da.array = alias;
    PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_TARGET_NODES, &da, PMIX_DATA_ARRAY);
    ask_where("monitor: another name of our node is our node", &monitor, dirs, 1, false);
    PMIX_INFO_DESTRUCT(&dirs[0]);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_PROC_RESOURCE_USAGE);
    np.hostname = alias[0];
    np.nodeid = UINT32_MAX;
    np.pid = getpid();
    da.type = PMIX_NODE_PID;
    da.array = &np;
    PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_TARGET_PIDS, &da, PMIX_DATA_ARRAY);
    ask_where("monitor: also where it says which node a pid is on", &monitor, dirs, 1, false);
    PMIX_INFO_DESTRUCT(&dirs[0]);

    /* this node alone, wherever among the directives that is said */
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_NODE_RESOURCE_USAGE);
    da.type = PMIX_STRING;
    da.array = elsewhere;
    for (n = 0; n < 2; n++) {
        PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_LOCAL_ONLY, NULL, PMIX_BOOL);
        PMIX_INFO_LOAD(&dirs[1 - n], PMIX_MONITOR_TARGET_NODES, &da, PMIX_DATA_ARRAY);
        ask_where((0 == n) ? "monitor: this node alone, whatever target follows"
                           : "monitor: this node alone, whatever target came first",
                  &monitor, dirs, 2, false);
        PMIX_INFO_DESTRUCT(&dirs[0]);
        PMIX_INFO_DESTRUCT(&dirs[1]);
    }
    PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_LOCAL_ONLY, &no, PMIX_BOOL);
    PMIX_INFO_LOAD(&dirs[1], PMIX_MONITOR_TARGET_NODES, &da, PMIX_DATA_ARRAY);
    ask_where("monitor: but not if that is given as false", &monitor, dirs, 2, true);
    PMIX_INFO_DESTRUCT(&dirs[0]);
    PMIX_INFO_DESTRUCT(&dirs[1]);

    /* a job that is all here stays so when one of its processes ends */
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_PROC_RESOURCE_USAGE);
    PMIX_LOAD_NSPACE(ns, "ctlut-monhere");
    PMIX_INFO_LOAD(&dirs[0], PMIX_JOB_SIZE, &two, PMIX_UINT32);
    (void) PMIx_server_register_nspace(ns, 2, dirs, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&dirs[0]);
    for (n = 0; n < 2; n++) {
        PMIX_LOAD_PROCID(&proc, ns, (pmix_rank_t) n);
        (void) PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    proc.rank = PMIX_RANK_WILDCARD;
    da.type = PMIX_PROC;
    da.array = &proc;
    PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_TARGET_PROCS, &da, PMIX_DATA_ARRAY);
    ask_where("monitor: all ranks of a job that is all here are ours", &monitor, dirs, 1, false);
    proc.rank = 1;
    PMIx_server_deregister_client(&proc, NULL, NULL);
    ask_where("monitor: they still are once one has ended", &monitor, dirs, 1, false);
    /* the job is now one here and one on another node */
    PMIX_INFO_LOAD(&dirs[1], PMIX_JOB_SIZE, &two, PMIX_UINT32);
    (void) PMIx_server_register_nspace(ns, -1, &dirs[1], 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&dirs[1]);
    proc.rank = PMIX_RANK_WILDCARD;
    ask_where("monitor: they are not once the host says the job has others", &monitor, dirs, 1,
              true);
    /* and now it is the one that is here */
    two = 1;
    PMIX_INFO_LOAD(&dirs[1], PMIX_JOB_SIZE, &two, PMIX_UINT32);
    (void) PMIx_server_register_nspace(ns, -1, &dirs[1], 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&dirs[1]);
    ask_where("monitor: and are when it says that these are all", &monitor, dirs, 1, false);
    PMIX_INFO_DESTRUCT(&dirs[0]);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
}

static void test_monitor_host_reply(void)
{
    pmix_buffer_t *buf;
    pmix_info_t monitor, dir;
    pmix_data_array_t da;
    char *nodes[1] = {"ctlut-elsewhere"};
    pmix_status_t rc, err = PMIX_SUCCESS;
    size_t ndirs = 1;
    int tries;

    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_PROC_RESOURCE_USAGE, NULL, PMIX_BOOL);
    da.type = PMIX_STRING;
    da.size = 1;
    da.array = nodes;
    PMIX_INFO_LOAD(&dir, PMIX_MONITOR_TARGET_NODES, &da, PMIX_DATA_ARRAY);

    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &monitor, 1, PMIX_INFO);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &err, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ndirs, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &dir, 1, PMIX_INFO);
    }
    PMIX_INFO_DESTRUCT(&monitor);
    PMIX_INFO_DESTRUCT(&dir);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        report("monitor: request packed", 0);
        return;
    }
    mon_done = false;
    rc = pmix_server_monitor(standin(), buf, mon_cbfunc, NULL);
    PMIX_RELEASE(buf);
    report("monitor: a request for another node is accepted", PMIX_SUCCESS == rc);
    for (tries = 0; PMIX_SUCCESS == rc && !mon_done && tries < 500; tries++) {
        usleep(10000);
    }
    report("monitor: the host's answer reaches the requester",
           mon_done && PMIX_SUCCESS == mon_status && mon_saw_answer);
    report("monitor: the host is told the server is done with its answer",
           NULL == mon_answer);
}

/* ---- allocation: the host's results outlive the user's callback ---- *
 * An answer handed to a callback with a release function belongs to the
 * sender until that function is called, and the caller may call it after
 * the callback returns. The stub host answers from its own allocation and
 * frees it only in its release; the user's callback keeps the results
 * without releasing them. */
#define CTLUT_ALLOCKEY "ctlut.alloc.result"
static pmix_info_t *alloc_answer = NULL;
static volatile bool alloc_done = false;
static bool alloc_host_released = false;
static pmix_info_t *alloc_seen = NULL;
static pmix_release_cbfunc_t alloc_relfn = NULL;
static void *alloc_relcbdata = NULL;

static void alloc_host_release(void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(cbdata);
    PMIX_INFO_FREE(alloc_answer, 1);
    alloc_answer = NULL;
    alloc_host_released = true;
}

static pmix_status_t stub_allocate(const pmix_proc_t *client, pmix_alloc_directive_t directive,
                                   const pmix_info_t data[], size_t ndata,
                                   pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(client, directive, data, ndata);

    PMIX_INFO_CREATE(alloc_answer, 1);
    PMIX_INFO_LOAD(&alloc_answer[0], CTLUT_ALLOCKEY, "granted", PMIX_STRING);
    cbfunc(PMIX_SUCCESS, alloc_answer, 1, cbdata, alloc_host_release, NULL);
    return PMIX_SUCCESS;
}

static void alloc_keep(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                       pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
    alloc_seen = (1 == ninfo) ? info : NULL;
    alloc_relfn = release_fn;
    alloc_relcbdata = release_cbdata;
    alloc_done = true;
}

static void test_alloc_release(void)
{
    pmix_status_t rc;
    int tries;

    alloc_done = false;
    rc = PMIx_Allocation_request_nb(PMIX_ALLOC_NEW, NULL, 0, alloc_keep, NULL);
    for (tries = 0; PMIX_SUCCESS == rc && !alloc_done && tries < 500; tries++) {
        usleep(10000);
    }
    report("allocation: the host's answer reaches the caller",
           PMIX_SUCCESS == rc && alloc_done && NULL != alloc_seen);
    report("allocation: the host keeps its answer until the caller releases it",
           alloc_done && !alloc_host_released && NULL != alloc_seen &&
               PMIX_CHECK_KEY(&alloc_seen[0], CTLUT_ALLOCKEY));
    if (NULL != alloc_relfn) {
        alloc_relfn(alloc_relcbdata);
    }
    report("allocation: the caller's release reaches the host", alloc_host_released);
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_status_t rc;
    pmix_info_t data, dirs[1], jc[2];
    char cleanupval[600];
    pmix_cleanup_dir_t *cd;
    size_t ndirs;
    bool flag = true;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_control: server-side log and job-control unit tests\n");

    mymodule.log2 = stub_log2;
    mymodule.job_control = stub_job_control;
    mymodule.get_credential = stub_get_credential;
    mymodule.abort = stub_abort;
    mymodule.monitor = stub_monitor;
    mymodule.allocate = stub_allocate;

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* take the gateway question out of the picture: with this set the
     * handler always passes the record up to the host, which is the arm
     * these cases are about */
    pmix_log_host_only = true;

    PMIX_INFO_LOAD(&data, PMIX_LOG_STDERR, "hello", PMIX_STRING);
    PMIX_INFO_LOAD(&dirs[0], PMIX_LOG_GENERATE_TIMESTAMP, &flag, PMIX_BOOL);

    /* --- a well-formed record reaches the host with the source added --- */
    rc = do_log(0, 1, &data, 1, 1, dirs, 1);
    report("well-formed log accepted", PMIX_SUCCESS == rc);
    report("well-formed log reached the host", log_fired);
    report("well-formed log kept the caller's data", 1 == log_ndata);
    report("well-formed log appended the source", 2 == log_ndirs && log_saw_source);
    report("well-formed log added no timestamp", !log_saw_timestamp);
    report("well-formed log carried the requester's uid and gid",
           ident_is_requester(&log_ident));

    /* --- a record naming a uid and gid of its own ------------------------ *
     * from another user's peer, both are replaced, and the gid is not
     * taken as a group asked for. The stand-in shares the server's own
     * record, which runs as our own user - a pair from that would be one
     * it relays - so it runs as someone else for this case */
    {
        pmix_info_t claimdirs[2];
        uint32_t claimed = 7777;
        uid_t saveduid = standin()->info->uid;

        standin()->info->uid = (0 == geteuid() ? 4242 : geteuid() + 1);
        PMIX_INFO_LOAD(&claimdirs[0], PMIX_USERID, &claimed, PMIX_UINT32);
        PMIX_INFO_LOAD(&claimdirs[1], PMIX_GRPID, &claimed, PMIX_UINT32);
        rc = do_log(0, 1, &data, 1, 2, claimdirs, 2);
        report("log naming its own uid and gid accepted", PMIX_SUCCESS == rc);
        report("the host was given the connection's uid and gid, and no requested group",
               ident_is_requester(&log_ident) && 0 == log_ident.nreq && 1 == log_ndirs &&
               log_saw_source);
        standin()->info->uid = saveduid;
        PMIX_INFO_DESTRUCT(&claimdirs[0]);
        PMIX_INFO_DESTRUCT(&claimdirs[1]);
    }

    /* --- a record naming the process it is for ------------------------- *
     * the server says who that is, except for a peer that may relay
     * another's request. A server that logs the message itself hands it to
     * its logging components with that name; one that passes it to its
     * host names the requester in the up-call */
    {
        pmix_info_t reqdirs[2];
        pmix_proc_t other, third;
        uid_t saveduid = standin()->info->uid;
        uint32_t savedflags = pmix_globals.mypeer->proc_type.type;
        pmix_plog_API_module_t savedplog = pmix_plog;

        PMIX_LOAD_PROCID(&other, "ctlut-other-nspace", 3);
        PMIX_LOAD_PROCID(&third, "ctlut-third-nspace", 5);
        PMIX_INFO_LOAD(&reqdirs[0], PMIX_REQUESTOR, &other, PMIX_PROC);
        PMIX_INFO_LOAD(&reqdirs[1], PMIX_REQUESTOR, &third, PMIX_PROC);

        standin()->info->uid = (0 == geteuid() ? 4242 : geteuid() + 1);
        rc = do_log(0, 1, &data, 1, 2, reqdirs, 2);
        report("the host is not handed a requester the record names",
               PMIX_SUCCESS == rc && log_fired && 0 == log_nrequestor);

        pmix_log_host_only = false;
        PMIX_SET_PROC_TYPE(&pmix_globals.mypeer->proc_type, PMIX_PROC_GATEWAY);
        pmix_plog.log = stub_plog;
        plog_fired = false;
        (void) do_log(0, 1, &data, 1, 2, reqdirs, 2);
        report("a gateway logs a message as its sender's",
               plog_fired && !log_fired && 1 == plog_nrequestor &&
               0 == strcmp(plog_requestor.nspace, standin()->info->pname.nspace) &&
               plog_requestor.rank == standin()->info->pname.rank);
        plog_fired = false;
        (void) do_log(1234567, 1, &data, 1, 0, NULL, 0);
        report("a gateway names the sender of a message that names none",
               plog_fired && 1 == plog_nrequestor &&
               0 == strcmp(plog_requestor.nspace, standin()->info->pname.nspace));

        standin()->info->uid = geteuid();
        plog_fired = false;
        (void) do_log(0, 1, &data, 1, 2, reqdirs, 2);
        report("a gateway keeps the one name a relaying peer gives",
               plog_fired && 1 == plog_nrequestor && PMIx_Check_procid(&plog_requestor, &other));

        pmix_plog = savedplog;
        pmix_globals.mypeer->proc_type.type = savedflags;
        pmix_log_host_only = true;
        standin()->info->uid = saveduid;
        PMIX_INFO_DESTRUCT(&reqdirs[0]);
        PMIX_INFO_DESTRUCT(&reqdirs[1]);
    }

    /* --- a record carrying a timestamp gets that appended too --------- */
    rc = do_log(1234567, 1, &data, 1, 1, dirs, 1);
    report("timestamped log accepted", PMIX_SUCCESS == rc);
    report("timestamped log appended source and timestamp",
           3 == log_ndirs && log_saw_source && log_saw_timestamp);

    /* --- a record with no directives at all still gets a source ------- */
    rc = do_log(0, 0, NULL, 0, 0, NULL, 0);
    report("empty log accepted", PMIX_SUCCESS == rc);
    report("empty log still carries the source", 1 == log_ndirs && log_saw_source);

    /* --- a record naming a source and a timestamp of its own ------------ *
     * both are dropped: the host sees the server's source alone, and the
     * timestamp packed with the request, or none */
    {
        pmix_info_t own[3];
        pmix_proc_t other;
        time_t claimed = 42;
        bool named = false;

        PMIX_LOAD_PROCID(&other, "ctlut-other-nspace", 3);
        PMIX_INFO_LOAD(&own[0], PMIX_LOG_SOURCE, &other, PMIX_PROC);
        PMIX_INFO_LOAD(&own[1], PMIX_LOG_TIMESTAMP, &claimed, PMIX_TIME);
        PMIX_INFO_LOAD(&own[2], PMIX_LOG_GENERATE_TIMESTAMP, &flag, PMIX_BOOL);

        memset(&log_source, 0, sizeof(log_source));
        rc = do_log(0, 1, &data, 1, 3, own, 3);
        named = 0 == strcmp(log_source.nspace, standin()->info->pname.nspace) &&
                log_source.rank == standin()->info->pname.rank;
        report("log naming its own source accepted", PMIX_SUCCESS == rc);
        report("the host was given one source, the requester's", 1 == log_nsource && named);
        report("the requester's timestamp was dropped", 0 == log_ntimestamp);
        report("the requester's other directives were kept", 2 == log_ndirs);

        rc = do_log(1234567, 1, &data, 1, 3, own, 3);
        report("timestamped log naming its own timestamp accepted", PMIX_SUCCESS == rc);
        report("the host was given one timestamp, the one sent with the request",
               1 == log_nsource && 1 == log_ntimestamp && 1234567 == log_timestamp);

        PMIX_INFO_DESTRUCT(&own[0]);
        PMIX_INFO_DESTRUCT(&own[1]);
        PMIX_INFO_DESTRUCT(&own[2]);
    }

    /* --- counts that do not survive the trip through int32_t ---------- */
    rc = do_log(0, (size_t) 0x80000000UL, &data, 1, 1, dirs, 1);
    report("log rejects an unusable info count", PMIX_ERR_BAD_PARAM == rc);
    report("log did not hand the host a bogus info count", !log_fired);

    rc = do_log(0, 1, &data, 1, (size_t) 0x80000000UL, dirs, 1);
    report("log rejects an unusable directive count", PMIX_ERR_BAD_PARAM == rc);
    report("log did not hand the host a bogus directive count", !log_fired);

    /* --- counts that fit an int32_t but not the bytes that follow ----- */
    rc = do_log(0, 100000, &data, 1, 1, dirs, 1);
    report("log rejects an info count larger than the message",
           PMIX_ERR_BAD_PARAM == rc);
    report("log did not hand the host an oversized info count", !log_fired);

    rc = do_log(0, 1, &data, 1, 100000, dirs, 1);
    report("log rejects a directive count larger than the message",
           PMIX_ERR_BAD_PARAM == rc);
    report("log did not hand the host an oversized directive count", !log_fired);

    PMIX_INFO_DESTRUCT(&data);
    PMIX_INFO_DESTRUCT(&dirs[0]);

    /* --- query qualifiers arrive off the wire and must be screened ---- */
    {
        pmix_proc_t qp;
        pmix_rank_t qr = 1;

        PMIX_LOAD_PROCID(&qp, "server-control-ut-nspace", 0);
        rc = do_query(PMIX_QUERY_NAMESPACES, PMIX_PROCID, &qp, PMIX_PROC);
        progress_barrier();
        report("well-formed PROCID qualifier is accepted",
               PMIX_SUCCESS == rc && qry_fired && PMIX_ERR_BAD_PARAM != qry_status);

        /* a PROCID tagged as a string makes the union a char* - reading
         * it as a pmix_proc_t* walks off the end of that string */
        rc = do_query(PMIX_QUERY_NAMESPACES, PMIX_PROCID, "not-a-proc", PMIX_STRING);
        progress_barrier();
        report("mistyped PROCID qualifier is rejected",
               PMIX_SUCCESS == rc && qry_fired && PMIX_ERR_BAD_PARAM == qry_status);

        rc = do_query(PMIX_QUERY_NAMESPACES, PMIX_NSPACE, &qr, PMIX_PROC_RANK);
        progress_barrier();
        report("mistyped NSPACE qualifier is rejected",
               PMIX_SUCCESS == rc && qry_fired && PMIX_ERR_BAD_PARAM == qry_status);

        rc = do_query(PMIX_QUERY_NAMESPACES, PMIX_RANK, "not-a-rank", PMIX_STRING);
        progress_barrier();
        report("mistyped RANK qualifier is rejected",
               PMIX_SUCCESS == rc && qry_fired && PMIX_ERR_BAD_PARAM == qry_status);

        /* the query count sizes an allocation that constructs every
         * element it claimed, so it has to be refused before it gets
         * there rather than after */
        rc = do_query_count((size_t) 0x80000000UL);
        report("query rejects an unusable query count", PMIX_ERR_BAD_PARAM == rc);

        /* nothing follows the count, so no query fits */
        rc = do_query_count(100000);
        report("query rejects a query count larger than the message",
               PMIX_ERR_BAD_PARAM == rc);

        /* a query naming no keys at all reaches the key walk in
         * pmix_parse_localquery, which has no terminator to find */
        rc = do_query_nokeys();
        progress_barrier();
        report("keyless query is rejected",
               PMIX_SUCCESS == rc && qry_fired && PMIX_ERR_BAD_PARAM == qry_status);
    }

    /* --- the credential reply must carry a copy of the host's info ---- */
    {
        pmix_buffer_t *reply;
        pmix_status_t ret = PMIX_SUCCESS;
        pmix_byte_object_t bo;
        pmix_info_t *rinfo = NULL;
        size_t rninfo = 0;
        int32_t cnt;

        /* nothing should be parked on us before this */
        reply = take_queued_reply();
        if (NULL != reply) {
            PMIX_RELEASE(reply);
        }

        rc = do_get_credential();
        progress_barrier();
        report("credential request accepted", PMIX_SUCCESS == rc);
        report("credential request reached the host", cred_fired);

        reply = take_queued_reply();
        if (NULL == reply) {
            skip("credential reply carries the host's info",
                 "no reply came to rest on this peer");
        } else {
            PMIX_BYTE_OBJECT_CONSTRUCT(&bo);
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, reply, &ret, &cnt, PMIX_STATUS);
            report("credential reply carries a status", PMIX_SUCCESS == rc);
            report("credential reply reports success", PMIX_SUCCESS == ret);
            if (PMIX_SUCCESS == rc && PMIX_SUCCESS == ret) {
                cnt = 1;
                PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, reply, &bo, &cnt,
                                   PMIX_BYTE_OBJECT);
                report("credential reply carries the credential",
                       PMIX_SUCCESS == rc && 4 == bo.size && NULL != bo.bytes
                           && 0 == memcmp(bo.bytes, "cred", 4));
                cnt = 1;
                PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, reply, &rninfo, &cnt, PMIX_SIZE);
                if (PMIX_SUCCESS == rc && 1 == rninfo) {
                    PMIX_INFO_CREATE(rinfo, rninfo);
                    cnt = (int32_t) rninfo;
                    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, reply, rinfo, &cnt,
                                       PMIX_INFO);
                }
                report("credential reply carries one info", PMIX_SUCCESS == rc
                           && 1 == rninfo && NULL != rinfo);
                /* the host destructed and overwrote its array before it
                 * returned, so this survives only if the reply was
                 * packed while the callback was still running */
                report("credential reply kept the host's key",
                       NULL != rinfo && PMIX_CHECK_KEY(&rinfo[0], CTLUT_CREDKEY));
                report("credential reply kept the host's value",
                       NULL != rinfo && PMIX_STRING == rinfo[0].value.type
                           && NULL != rinfo[0].value.data.string
                           && 0 == strcmp(rinfo[0].value.data.string, CTLUT_CREDVAL));
                if (NULL != rinfo) {
                    PMIX_INFO_FREE(rinfo, rninfo);
                }
            }
            PMIX_BYTE_OBJECT_DESTRUCT(&bo);
            PMIX_RELEASE(reply);
        }
    }

    /* --- a host that cannot issue a credential must still answer ------ */
    /* The contract on pmix_credential_cbfunc_t is an error status and no
     * credential, and the credential is packed only under a success
     * status - so the reply path was written for this. But the callback
     * used to copy the credential unconditionally, and the copy screens
     * a NULL source and reports PMIX_ERR_BAD_PARAM, so the ordinary
     * refusal took an error return that released everything and queued
     * nothing. The client's PMIx_Get_credential never came back.
     * Against an unfixed library the first assertion below reports no
     * reply at all. */
    {
        pmix_buffer_t *reply;
        pmix_status_t ret = PMIX_SUCCESS;
        int32_t cnt;

        reply = take_queued_reply();
        if (NULL != reply) {
            PMIX_RELEASE(reply);
        }

        cred_refuse = true;
        rc = do_get_credential();
        progress_barrier();
        cred_refuse = false;
        report("refused credential request accepted", PMIX_SUCCESS == rc);
        report("refused credential request reached the host", cred_fired);
        report("credential request carried the requester's uid and gid",
               ident_is_requester(&cred_ident));

        reply = take_queued_reply();
        report("a refused credential request is still answered", NULL != reply);
        if (NULL != reply) {
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, reply, &ret, &cnt, PMIX_STATUS);
            report("the refusal reply carries the host's status",
                   PMIX_SUCCESS == rc && PMIX_ERR_NOT_SUPPORTED == ret);
            PMIX_RELEASE(reply);
        }
    }

    /* --- job control: register a cleanup directory -------------------- */
    PMIX_INFO_LOAD(&jc[0], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR, PMIX_STRING);
    rc = do_job_ctrl(jc, 1);
    report("cleanup directory registered", PMIX_OPERATION_SUCCEEDED == rc);
    report("cleanup registration stayed local to us", !jobctrl_fired);
    cd = only_epilog_dir(&ndirs);
    report("epilog holds exactly one directory", 1 == ndirs && NULL != cd);
    report("registered directory is not recursive",
           NULL != cd && !cd->recurse && !cd->leave_topdir);

    /* --- the same request with a larger stamp ----------------------------- *
     * a requested group adds PMIX_REQUESTED_GRPID, and a transport that
     * reports the pid adds PMIX_REQUESTOR_PID. Neither makes the request
     * anything but cleanup */
    {
        pmix_info_t grp[2];
        uint32_t mygid = (uint32_t) standin()->info->gid;
        struct pmix_ptl_module_t *saved = standin()->transport;
        pid_t savedpid = standin()->info->pid;

        PMIX_INFO_LOAD(&grp[0], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR, PMIX_STRING);
        PMIX_INFO_LOAD(&grp[1], PMIX_GRPID, &mygid, PMIX_UINT32);
        rc = do_job_ctrl(grp, 2);
        report("cleanup naming a group is answered here",
               PMIX_OPERATION_SUCCEEDED == rc && !jobctrl_fired);

        standin()->transport = &pid_transport;
        if (0 >= standin()->info->pid) {
            standin()->info->pid = getpid();
        }
        rc = do_job_ctrl(jc, 1);
        report("cleanup over a transport that reports the pid is answered here",
               PMIX_OPERATION_SUCCEEDED == rc && !jobctrl_fired);
        rc = do_job_ctrl(grp, 2);
        report("...and with a group named as well",
               PMIX_OPERATION_SUCCEEDED == rc && !jobctrl_fired);
        standin()->transport = saved;
        standin()->info->pid = savedpid;

        cd = only_epilog_dir(&ndirs);
        report("the epilog still holds the one directory", 1 == ndirs && NULL != cd);
        PMIX_INFO_DESTRUCT(&grp[0]);
        PMIX_INFO_DESTRUCT(&grp[1]);
    }

    /* --- the same directory again, now asking for recursion ----------- */
    PMIX_INFO_LOAD(&jc[1], PMIX_CLEANUP_RECURSIVE, &flag, PMIX_BOOL);
    rc = do_job_ctrl(jc, 2);
    report("repeated cleanup directory accepted", PMIX_OPERATION_SUCCEEDED == rc);
    cd = only_epilog_dir(&ndirs);
    report("repeat did not duplicate the entry", 1 == ndirs && NULL != cd);
    report("repeat upgraded the registered entry to recursive",
           NULL != cd && cd->recurse);
    PMIX_INFO_DESTRUCT(&jc[1]);

    /* --- and once more asking to leave the top directory -------------- */
    PMIX_INFO_LOAD(&jc[1], PMIX_CLEANUP_LEAVE_TOPDIR, &flag, PMIX_BOOL);
    rc = do_job_ctrl(jc, 2);
    report("third cleanup directive accepted", PMIX_OPERATION_SUCCEEDED == rc);
    cd = only_epilog_dir(&ndirs);
    report("third request did not duplicate the entry", 1 == ndirs && NULL != cd);
    report("third request added leave-topdir", NULL != cd && cd->leave_topdir);
    report("third request did not undo recursion", NULL != cd && cd->recurse);
    PMIX_INFO_DESTRUCT(&jc[1]);
    PMIX_INFO_DESTRUCT(&jc[0]);

    drain_epilog_dirs();

    /* --- a repeated ignore directive must not accumulate -------------- */
    {
        size_t nign;

        drain_epilog_ignores();
        PMIX_INFO_LOAD(&jc[0], PMIX_CLEANUP_IGNORE, CTLUT_DIR "/keepme", PMIX_STRING);
        rc = do_job_ctrl(jc, 1);
        report("ignore directive accepted", PMIX_OPERATION_SUCCEEDED == rc);
        nign = count_epilog_ignores();
        report("ignore directive reached the epilog", 1 == nign);

        /* the duplicate scan used to read cleanup_files - the list this
         * loop does not append to - so the same directive registered
         * again was never seen as a repeat */
        rc = do_job_ctrl(jc, 1);
        report("repeated ignore directive accepted", PMIX_OPERATION_SUCCEEDED == rc);
        nign = count_epilog_ignores();
        report("repeated ignore did not duplicate the entry", 1 == nign);
        PMIX_INFO_DESTRUCT(&jc[0]);

        /* an ignore naming a path already registered for cleanup used to
         * be dropped on the floor by that same scan, so the epilog went
         * on deleting a file the client had asked it to leave alone */
        drain_epilog_ignores();
        PMIX_INFO_LOAD(&jc[0], PMIX_REGISTER_CLEANUP, CTLUT_DIR "/gone", PMIX_STRING);
        rc = do_job_ctrl(jc, 1);
        report("cleanup file registered", PMIX_OPERATION_SUCCEEDED == rc);
        PMIX_INFO_DESTRUCT(&jc[0]);
        PMIX_INFO_LOAD(&jc[0], PMIX_CLEANUP_IGNORE, CTLUT_DIR "/gone", PMIX_STRING);
        rc = do_job_ctrl(jc, 1);
        report("ignore of a registered cleanup path accepted",
               PMIX_OPERATION_SUCCEEDED == rc);
        nign = count_epilog_ignores();
        report("ignore of a registered cleanup path was recorded", 1 == nign);
        PMIX_INFO_DESTRUCT(&jc[0]);
        drain_epilog_ignores();
    }

    /* --- a conflicting request must apply none of itself --------------- */
    {
        pmix_info_t at[4];
        size_t nign, nd;
        pmix_cleanup_dir_t *rd;
        bool yes = true;

        drain_epilog_ignores();
        drain_epilog_dirs();

        /* the simplest shape: one request naming the same path as both an
         * ignore and a cleanup directory. The ignores are applied first,
         * so the conflict is discovered with this request's own ignore
         * already on a list that outlives it - and the client is told the
         * request failed. A refused request must leave nothing behind, or
         * that path is poisoned for every later request naming it */
        PMIX_INFO_LOAD(&at[0], PMIX_CLEANUP_IGNORE, CTLUT_DIR "/both", PMIX_STRING);
        PMIX_INFO_LOAD(&at[1], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/both", PMIX_STRING);
        rc = do_job_ctrl(at, 2);
        report("a self-conflicting cleanup request is refused",
               PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES == rc);
        nign = count_epilog_ignores();
        report("a refused request registered no ignore", 0 == nign);
        only_epilog_dir(&nd);
        report("a refused request registered no directory", 0 == nd);
        PMIX_INFO_DESTRUCT(&at[0]);
        PMIX_INFO_DESTRUCT(&at[1]);

        /* and the same for a directory accepted ahead of the conflicting
         * one - it used to be registered for deletion by a request the
         * client was told had failed, which is the destructive direction */
        PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/ok", PMIX_STRING);
        PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_IGNORE, CTLUT_DIR "/bad", PMIX_STRING);
        PMIX_INFO_LOAD(&at[2], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/bad", PMIX_STRING);
        rc = do_job_ctrl(at, 3);
        report("a partly conflicting cleanup request is refused",
               PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES == rc);
        only_epilog_dir(&nd);
        report("a refused request kept no directory accepted ahead of the conflict",
               0 == nd);
        report("a refused request kept none of its ignores",
               0 == count_epilog_ignores());
        PMIX_INFO_DESTRUCT(&at[0]);
        PMIX_INFO_DESTRUCT(&at[1]);
        PMIX_INFO_DESTRUCT(&at[2]);

        /* the sharpest arm: the flag widening a duplicate directive
         * applies to the entry already on the epilog. Left applied by a
         * request that then failed, a directory the client believes
         * untouched has become recursive and takes a whole subtree with
         * it at termination */
        PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/keep", PMIX_STRING);
        rc = do_job_ctrl(at, 1);
        report("directory registered for the widening case",
               PMIX_OPERATION_SUCCEEDED == rc);
        rd = only_epilog_dir(&nd);
        report("the registered directory starts non-recursive",
               1 == nd && NULL != rd && !rd->recurse);
        PMIX_INFO_DESTRUCT(&at[0]);

        PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/keep", PMIX_STRING);
        PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_RECURSIVE, &yes, PMIX_BOOL);
        PMIX_INFO_LOAD(&at[2], PMIX_CLEANUP_IGNORE, CTLUT_DIR "/bad", PMIX_STRING);
        PMIX_INFO_LOAD(&at[3], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR "/bad", PMIX_STRING);
        rc = do_job_ctrl(at, 4);
        report("a conflicting request carrying a flag upgrade is refused",
               PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES == rc);
        rd = only_epilog_dir(&nd);
        report("a refused request did not widen an existing entry",
               1 == nd && NULL != rd && !rd->recurse);
        report("a refused request added no second directory", 1 == nd);
        report("a refused request added no ignore", 0 == count_epilog_ignores());
        PMIX_INFO_DESTRUCT(&at[0]);
        PMIX_INFO_DESTRUCT(&at[1]);
        PMIX_INFO_DESTRUCT(&at[2]);
        PMIX_INFO_DESTRUCT(&at[3]);

        drain_epilog_dirs();
        drain_epilog_ignores();
    }

    /* --- the epilog must honor an ignore, and a comma-delimited list --- */
    {
        char tdir[] = "/tmp/pmix-ctlut-XXXXXX";
        char *base, pgone[256], pkeep[256];
        pmix_info_t at[2];
        FILE *fp;
        size_t nign;

        drain_epilog_ignores();
        drain_epilog_dirs();
        drain_epilog_files();

        /* PMIX_CLEANUP_IGNORE is documented as a comma-delimited list,
         * and the expansion used to happen only inside the epilog - which
         * compares an ignore against a filename it has constructed, so a
         * list of more than one path matched nothing at all */
        PMIX_INFO_LOAD(&at[0], PMIX_CLEANUP_IGNORE,
                       CTLUT_DIR "/one," CTLUT_DIR "/two", PMIX_STRING);
        rc = do_job_ctrl(at, 1);
        report("a comma-delimited ignore is accepted", PMIX_OPERATION_SUCCEEDED == rc);
        nign = count_epilog_ignores();
        report("a comma-delimited ignore registers one entry per path", 2 == nign);
        PMIX_INFO_DESTRUCT(&at[0]);
        drain_epilog_ignores();

        /* a value naming no path at all reached the epilog as an entry
         * whose own split returned NULL and was then indexed */
        PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, ",", PMIX_STRING);
        rc = do_job_ctrl(at, 1);
        report("a cleanup value naming no path is refused", PMIX_ERR_BAD_PARAM == rc);
        report("a cleanup value naming no path registered nothing",
               0 == count_epilog_files());
        PMIX_INFO_DESTRUCT(&at[0]);
        /* an unfixed library accepted it, and the entry it left behind
         * takes the epilog below down with a NULL dereference. Drain it
         * so this case reports as a failure rather than a signal */
        drain_epilog_files();

        /* and the whole point of an ignore: the epilog must not delete
         * the file. The ignores list was consulted only for the contents
         * of a cleanup *directory* - the cleanup_files loop unlinked
         * every path on it unconditionally, so an ignore naming a path
         * already registered for cleanup was recorded and then ignored */
        base = mkdtemp(tdir);
        if (NULL == base) {
            report("made a scratch directory for the epilog case", false);
        } else {
            snprintf(pgone, sizeof(pgone), "%s/gone", base);
            snprintf(pkeep, sizeof(pkeep), "%s/keep", base);
            fp = fopen(pgone, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            fp = fopen(pkeep, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            report("scratch files created",
                   0 == access(pgone, F_OK) && 0 == access(pkeep, F_OK));

            snprintf(cleanupval, sizeof(cleanupval), "%s,%s", pgone, pkeep);
            PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, cleanupval, PMIX_STRING);
            rc = do_job_ctrl(at, 1);
            report("both scratch files registered for cleanup",
                   PMIX_OPERATION_SUCCEEDED == rc && 2 == count_epilog_files());
            PMIX_INFO_DESTRUCT(&at[0]);

            PMIX_INFO_LOAD(&at[0], PMIX_CLEANUP_IGNORE, pkeep, PMIX_STRING);
            rc = do_job_ctrl(at, 1);
            report("ignore of one of them accepted", PMIX_OPERATION_SUCCEEDED == rc);
            PMIX_INFO_DESTRUCT(&at[0]);

            run_epilog(&pmix_globals.mypeer->nptr->epilog);
            report("the epilog removed the file it was asked to remove",
                   0 != access(pgone, F_OK));
            report("the epilog kept the file it was asked to ignore",
                   0 == access(pkeep, F_OK));

            unlink(pgone);
            unlink(pkeep);
            rmdir(base);
        }
        drain_epilog_ignores();
        drain_epilog_files();
    }

    /* --- many paths, and many targets --------------------------------- */
    test_many_cleanups();
    test_cleanup_limit();

    /* --- PMIX_CLEANUP_EMPTY, and its exclusion with RECURSIVE --------- */
    {
        char tdir[] = "/tmp/pmix-ctlut-e-XXXXXX";
        char tdir2[] = "/tmp/pmix-ctlut-r-XXXXXX";
        char tdir3[] = "/tmp/pmix-ctlut-p-XXXXXX";
        char tdir4[] = "/tmp/pmix-ctlut-l-XXXXXX";
        char tdir5[] = "/tmp/pmix-ctlut-o-XXXXXX";
        char linkp[300], outp[300], *outside;
        struct stat sb;
        char *base;
        char demptyp[300], dfullp[300], dnestp[300], fkeepp[300];
        pmix_info_t at[3];
        FILE *fp;
        bool yes = true;
        pmix_cleanup_dir_t *rd;
        size_t nd;

        drain_epilog_ignores();
        drain_epilog_dirs();
        drain_epilog_files();

        /* the two modes say opposite things about what happens to a
         * file, so a request naming both has not said what it wants */
        PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, CTLUT_DIR, PMIX_STRING);
        PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_RECURSIVE, &yes, PMIX_BOOL);
        PMIX_INFO_LOAD(&at[2], PMIX_CLEANUP_EMPTY, &yes, PMIX_BOOL);
        rc = do_job_ctrl(at, 3);
        report("recursive plus empty is refused",
               PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES == rc);
        only_epilog_dir(&nd);
        report("the refused mode combination registered nothing", 0 == nd);
        PMIX_INFO_DESTRUCT(&at[1]);
        PMIX_INFO_DESTRUCT(&at[2]);

        /* a request carrying nothing but cleanup directives is one we
         * answer ourselves - PMIX_CLEANUP_EMPTY was not counted as one
         * of them, so such a request went to the host as well */
        PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_EMPTY, &yes, PMIX_BOOL);
        rc = do_job_ctrl(at, 2);
        report("a cleanup request naming empty is answered locally",
               PMIX_OPERATION_SUCCEEDED == rc && !jobctrl_fired);
        rd = only_epilog_dir(&nd);
        report("the empty flag reached the registered entry",
               1 == nd && NULL != rd && rd->empty && !rd->recurse);
        PMIX_INFO_DESTRUCT(&at[0]);
        PMIX_INFO_DESTRUCT(&at[1]);
        drain_epilog_dirs();

        /* and what it actually does: remove the empty directories at any
         * depth, and leave every file exactly where it is */
        base = mkdtemp(tdir);
        if (NULL == base) {
            report("made a scratch tree for the empty-cleanup case", false);
        } else {
            snprintf(demptyp, sizeof(demptyp), "%s/empty", base);
            snprintf(dfullp, sizeof(dfullp), "%s/full", base);
            snprintf(dnestp, sizeof(dnestp), "%s/empty/deeper", base);
            snprintf(fkeepp, sizeof(fkeepp), "%s/full/keep", base);
            mkdir(dfullp, 0700);
            mkdir(demptyp, 0700);
            mkdir(dnestp, 0700);
            fp = fopen(fkeepp, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            report("scratch tree built",
                   0 == access(dnestp, F_OK) && 0 == access(fkeepp, F_OK));

            PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, base, PMIX_STRING);
            PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_EMPTY, &yes, PMIX_BOOL);
            PMIX_INFO_LOAD(&at[2], PMIX_CLEANUP_LEAVE_TOPDIR, &yes, PMIX_BOOL);
            rc = do_job_ctrl(at, 3);
            report("the empty-cleanup directory registered",
                   PMIX_OPERATION_SUCCEEDED == rc);
            PMIX_INFO_DESTRUCT(&at[0]);
            PMIX_INFO_DESTRUCT(&at[1]);
            PMIX_INFO_DESTRUCT(&at[2]);

            run_epilog(&pmix_globals.mypeer->nptr->epilog);
            report("an empty directory at depth was removed", 0 != access(dnestp, F_OK));
            report("the directory that held only empty ones went too",
                   0 != access(demptyp, F_OK));
            report("a directory holding a file was left alone", 0 == access(dfullp, F_OK));
            report("the file itself was left alone", 0 == access(fkeepp, F_OK));
            report("leave-topdir kept the top directory", 0 == access(base, F_OK));

            unlink(fkeepp);
            rmdir(dnestp);
            rmdir(demptyp);
            rmdir(dfullp);
            rmdir(base);
        }
        drain_epilog_dirs();

        /* the other mode, over the same shape of tree - it takes the
         * files as well as the directories, and this pins the branch the
         * empty mode was threaded through */
        base = mkdtemp(tdir2);
        if (NULL == base) {
            report("made a scratch tree for the recursive case", false);
        } else {
            snprintf(dfullp, sizeof(dfullp), "%s/full", base);
            snprintf(fkeepp, sizeof(fkeepp), "%s/full/gone", base);
            mkdir(dfullp, 0700);
            fp = fopen(fkeepp, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, base, PMIX_STRING);
            PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_RECURSIVE, &yes, PMIX_BOOL);
            rc = do_job_ctrl(at, 2);
            report("the recursive directory registered", PMIX_OPERATION_SUCCEEDED == rc);
            PMIX_INFO_DESTRUCT(&at[0]);
            PMIX_INFO_DESTRUCT(&at[1]);

            run_epilog(&pmix_globals.mypeer->nptr->epilog);
            report("recursive cleanup removed the nested file", 0 != access(fkeepp, F_OK));
            report("recursive cleanup removed the directory holding it",
                   0 != access(dfullp, F_OK));
            report("recursive cleanup removed the top directory", 0 != access(base, F_OK));

            unlink(fkeepp);
            rmdir(dfullp);
            rmdir(base);
        }
        drain_epilog_dirs();
        drain_epilog_files();

        /* A symlink inside the tree is an entry, not a directory: the
         * recursive walk removes the link and leaves what it points at
         * alone. And a registered path that is itself a symlink is not
         * followed at all. */
        base = mkdtemp(tdir4);
        outside = mkdtemp(tdir5);
        if (NULL == base || NULL == outside) {
            report("made scratch trees for the symlink case", false);
        } else {
            snprintf(outp, sizeof(outp), "%s/precious", outside);
            snprintf(linkp, sizeof(linkp), "%s/link", base);
            snprintf(fkeepp, sizeof(fkeepp), "%s/gone", base);
            fp = fopen(outp, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            fp = fopen(fkeepp, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            report("symlink scratch tree built",
                   0 == symlink(outside, linkp) && 0 == access(outp, F_OK));

            PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, base, PMIX_STRING);
            PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_RECURSIVE, &yes, PMIX_BOOL);
            rc = do_job_ctrl(at, 2);
            report("the symlink-case directory registered", PMIX_OPERATION_SUCCEEDED == rc);
            PMIX_INFO_DESTRUCT(&at[0]);
            PMIX_INFO_DESTRUCT(&at[1]);

            run_epilog(&pmix_globals.mypeer->nptr->epilog);
            report("recursive cleanup does not follow a symlink out of the tree",
                   0 == access(outp, F_OK));
            report("recursive cleanup removes the symlink itself", 0 != lstat(linkp, &sb));
            report("recursive cleanup still removes the tree", 0 != access(base, F_OK));
            drain_epilog_dirs();

            /* the registered path itself a symlink to the outside tree */
            unlink(linkp);
            rmdir(base);
            if (0 == symlink(outside, base)) {
                PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP_DIR, base, PMIX_STRING);
                PMIX_INFO_LOAD(&at[1], PMIX_CLEANUP_RECURSIVE, &yes, PMIX_BOOL);
                rc = do_job_ctrl(at, 2);
                PMIX_INFO_DESTRUCT(&at[0]);
                PMIX_INFO_DESTRUCT(&at[1]);
                run_epilog(&pmix_globals.mypeer->nptr->epilog);
                report("a registered directory that is a symlink is not followed",
                       PMIX_OPERATION_SUCCEEDED == rc && 0 == access(outp, F_OK));
                unlink(base);
            } else {
                report("made the registered symlink", false);
            }

            unlink(fkeepp);
            unlink(outp);
            rmdir(outside);
            rmdir(base);
        }
        drain_epilog_dirs();
        drain_epilog_files();

        /* The privilege drop. Each entry is removed as the peer that
         * registered it. We are unprivileged, so any other uid is a drop
         * we cannot make - and the right answer to that is to remove
         * nothing at all, rather than to remove it as ourselves, which is
         * the behavior pmix_execute_epilog exists to stop. Give the
         * registered entry a uid that is not ours and check the file
         * survives; then register it again as ourselves and check the
         * same file goes, so the case cannot pass by simply never
         * working. */
        base = mkdtemp(tdir3);
        if (NULL == base) {
            report("made a scratch file for the privilege case", false);
        } else {
            pmix_cleanup_file_t *entry;

            snprintf(fkeepp, sizeof(fkeepp), "%s/owned", base);
            fp = fopen(fkeepp, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, fkeepp, PMIX_STRING);
            rc = do_job_ctrl(at, 1);
            report("the privilege-case file registered", PMIX_OPERATION_SUCCEEDED == rc);
            PMIX_INFO_DESTRUCT(&at[0]);
            entry = (pmix_cleanup_file_t *) pmix_list_get_last(
                &pmix_globals.mypeer->nptr->epilog.cleanup_files);
            report("a cleanup entry records the identity of its requester",
                   NULL != entry && geteuid() == entry->uid && getegid() == entry->gid);

            /* nobody's real uid, and certainly not ours */
            if (NULL != entry) {
                entry->uid = geteuid() + 1;
            }
            run_epilog(&pmix_globals.mypeer->nptr->epilog);
            report("a cleanup we cannot drop for removes nothing",
                   0 == access(fkeepp, F_OK));

            /* and the same request under our own identity does go through,
             * so the case above is not passing on a broken epilog */
            PMIX_INFO_LOAD(&at[0], PMIX_REGISTER_CLEANUP, fkeepp, PMIX_STRING);
            rc = do_job_ctrl(at, 1);
            report("the privilege-case file registered again",
                   PMIX_OPERATION_SUCCEEDED == rc);
            PMIX_INFO_DESTRUCT(&at[0]);
            run_epilog(&pmix_globals.mypeer->nptr->epilog);
            report("a cleanup under our own identity does remove it",
                   0 != access(fkeepp, F_OK));

            unlink(fkeepp);
            rmdir(base);
        }
        drain_epilog_dirs();
        drain_epilog_ignores();
        drain_epilog_files();
    }

    /* --- a target count larger than the packed array ------------------ */
    {
        size_t before, after;

        before = count_empty_nspaces();

        /* the well-formed form first, so the refusal below is known to
         * be about the count and nothing else */
        rc = do_job_ctrl_targets(1, 1);
        report("a request packing every target it declares reaches the host",
               jobctrl_fired && 1 == jobctrl_ntargets);
        report("job control carried the requester's uid and gid",
               ident_is_requester(&jobctrl_ident));

        /* the count to unpack must equal the count packed */
        rc = do_job_ctrl_targets(4, 1);
        report("job control refuses more targets declared than packed",
               PMIX_ERR_UNPACK_FAILURE == rc);
        report("over-declared request never reached the host", !jobctrl_fired);
        after = count_empty_nspaces();
        report("over-declared targets created no phantom namespace",
               before == after);

        /* a count that cannot survive the trip through int32_t must not
         * reach PMIX_PROC_CREATE at all */
        rc = do_job_ctrl_targets((size_t) 0x80000000UL, 1);
        report("job control rejects an unusable target count",
               PMIX_ERR_BAD_PARAM == rc);
        report("job control did not hand the host a bogus target count",
               !jobctrl_fired);
        report("rejected target count created no phantom namespace",
               before == count_empty_nspaces());

        /* a count that fits an int32_t but not the bytes that follow */
        rc = do_job_ctrl_targets(100000, 1);
        report("job control rejects a target count larger than the message",
               PMIX_ERR_BAD_PARAM == rc);
        report("job control did not hand the host an oversized target count",
               !jobctrl_fired);
    }

    /* --- a target that names no namespace at all -------------------- */
    {
        size_t before = count_empty_nspaces();

        /* a target must name a valid namespace */
        rc = do_job_ctrl_one("", 0);
        report("job control rejects a target with an empty namespace",
               PMIX_ERR_BAD_PARAM == rc);
        report("an empty-namespace target did not reach the host", !jobctrl_fired);
        report("an empty-namespace target created no namespace",
               before == count_empty_nspaces());
    }

    /* --- cleanup is removed as the peer that asked for it --------- */
    {
        char tdir4[PMIX_PATH_MAX], fpath[PMIX_PATH_MAX + 32];
        pmix_epilog_t *epi = &pmix_globals.mypeer->nptr->epilog;
        pmix_cleanup_file_t *orphan;
        pmix_cleanup_dir_t *cdir;
        char *dbase;
        FILE *fp;
        size_t nentries;
        bool yes = true, widened = false;
        pmix_info_t ci[2];

        snprintf(tdir4, sizeof(tdir4), "%s/srvctl4.XXXXXX",
                 (NULL == getenv("TMPDIR")) ? "/tmp" : getenv("TMPDIR"));
        dbase = mkdtemp(tdir4);
        if (NULL == dbase) {
            report("made a scratch directory for the identity cases", false);
        } else {
            /* an entry nobody vouched for is never acted on - it used to run
             * as the server, root on a root server */
            snprintf(fpath, sizeof(fpath), "%s/orphan", dbase);
            fp = fopen(fpath, "w");
            if (NULL != fp) {
                fclose(fp);
            }
            orphan = PMIX_NEW(pmix_cleanup_file_t);
            orphan->path = strdup(fpath);
            pmix_list_append(&epi->cleanup_files, &orphan->super);
            run_epilog(epi);
            report("a cleanup entry with no recorded identity removes nothing",
                   0 == access(fpath, F_OK));
            unlink(fpath);

            /* another peer's entry for the same directory is its own: a
             * second requester neither stands in for it nor widens it */
            PMIX_INFO_LOAD(&ci[0], PMIX_REGISTER_CLEANUP_DIR, dbase, PMIX_STRING);
            rc = do_job_ctrl(ci, 1);
            PMIX_INFO_DESTRUCT(&ci[0]);
            cdir = (pmix_cleanup_dir_t *) pmix_list_get_last(&epi->cleanup_dirs);
            if (PMIX_OPERATION_SUCCEEDED == rc && NULL != cdir) {
                cdir->uid = geteuid() + 1; /* as if someone else had asked */
            }
            PMIX_INFO_LOAD(&ci[0], PMIX_REGISTER_CLEANUP_DIR, dbase, PMIX_STRING);
            PMIX_INFO_LOAD(&ci[1], PMIX_CLEANUP_RECURSIVE, &yes, PMIX_BOOL);
            rc = do_job_ctrl(ci, 2);
            PMIX_INFO_DESTRUCT(&ci[0]);
            PMIX_INFO_DESTRUCT(&ci[1]);
            nentries = pmix_list_get_size(&epi->cleanup_dirs);
            PMIX_LIST_FOREACH (cdir, &epi->cleanup_dirs, pmix_cleanup_dir_t) {
                if (geteuid() + 1 == cdir->uid && cdir->recurse) {
                    widened = true;
                }
            }
            report("another peer's identical cleanup is a separate entry",
                   PMIX_OPERATION_SUCCEEDED == rc && 2 == nentries);
            report("another peer's request does not widen an entry to recursive", !widened);
            drain_epilog_dirs();
            rmdir(dbase);
        }

        /* a job we do not know: no namespace is invented for it, and
         * cleanup aimed at it is refused */
        PMIX_INFO_LOAD(&ci[0], PMIX_REGISTER_CLEANUP, "/nonexistent/pmix-v02", PMIX_STRING);
        rc = do_job_ctrl_one_info("no-such-job-v02", PMIX_RANK_WILDCARD, ci, 1);
        PMIX_INFO_DESTRUCT(&ci[0]);
        report("cleanup aimed at an unknown job is refused", PMIX_ERR_NOT_FOUND == rc);
        report("cleanup aimed at an unknown job invented no namespace",
               !nspace_listed("no-such-job-v02"));
        rc = do_job_ctrl_one("no-such-job-v02b", PMIX_RANK_WILDCARD);
        report("job control naming an unknown job invents no namespace",
               !nspace_listed("no-such-job-v02b"));
    }

    /* --- the host's abort up-call --------------------------------- */
    test_abort_upcall();
    test_monitor_host_reply();
    test_monitor_codes();
    test_monitor_both();
    test_monitor_cancel();
    test_monitor_procs();
    test_monitor_where();
    test_alloc_release();

    release_standin();
    PMIx_server_finalize();

    fprintf(stdout, "server_control: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
