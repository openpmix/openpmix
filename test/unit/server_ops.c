/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for the classic client commands in
 * src/server/pmix_server_ops.c - abort, publish, lookup and spawn -
 * driven from hand-packed wire buffers, the way the switchyard drives
 * them.
 *
 * The process comes up as a PMIx server whose stub host module supplies
 * just enough of pmix_server_module_t to reach the arms under test.
 *
 * Test cases:
 *
 *   abort proc count that
 *      wraps                 -> PMIX_ERR_BAD_PARAM (kills an unfixed
 *                               library rather than failing it)
 *   abort proc count that
 *      truncates negative    -> PMIX_ERR_BAD_PARAM
 *   well-formed abort        -> reaches the host with the procs we sent
 *   abort with abort2 set    -> abort2, not abort, is called, and is
 *                               given the requester's uid and gid; the
 *                               host's own PMIx_Abort reaches it with none
 *   publish                  -> the host is given the uid the connection
 *                               handshake established, NOT the one the
 *                               command carried
 *   publish naming a
 *      PMIX_USERID of its own -> the host is given one uid and one gid,
 *                               the handshake's
 *   lookup answered with
 *      PMIX_OPERATION_SUCCEEDED -> PMIX_ERR_NOT_SUPPORTED
 *   spawn carrying no
 *      job-level directives  -> the IOF directives are still parsed, so a
 *                               tool's child job is forwarded to it, and
 *                               the host is given only the requester's
 *                               uid and gid
 *   spawn naming an owner
 *      below the top level   -> PMIX_ERR_BAD_PARAM, and the host is never
 *                               asked: a PMIX_USERID/PMIX_GRPID inside
 *                               PMIX_ACCESS_PERMISSIONS, inside one nested
 *                               in it, or inside a PMIX_JOB_INFO_ARRAY
 *   spawn the host declines  -> the host's status comes back, and the
 *                               request's directives and apps are
 *                               released once
 *
 * What this file cannot reach: anything that needs a peer with a live
 * socket, and the multi-node half of IOF inheritance. Those are covered
 * by test/unit/iof_inherit.c and contrib/dockerswarm/run-spawn-iof.sh.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/ptl/ptl_types.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"

#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cost.h"

#define OPSUT_ABORT_MSG "server-ops-ut abort"
#define OPSUT_CHILD     "server-ops-ut-child"

/* a uid the command claims, deliberately not the one this process runs
 * as - "nobody" on every platform we build on, and in any case not
 * geteuid(), which is what the peer was registered with */
#define OPSUT_CLAIMED_UID ((uint32_t) 4242)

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

/* ------------------------------------------------------------------ */
/* what the host entry points were handed                             */
/* ------------------------------------------------------------------ */

static bool abort_fired = false;
static size_t abort_nprocs = 0;
static char *abort_msg = NULL;

static bool publish_fired = false;
static uint32_t publish_uid = 0;
static bool publish_uid_found = false;
static size_t publish_nuid = 0;
static size_t publish_ngid = 0;

static bool lookup_fired = false;
/* the keys the host was handed: how many, and whether each was in its place */
static size_t lookup_nkeys = 0;
static bool lookup_in_order = false;

static bool spawn_fired = false;
static size_t spawn_ninfo = 0;   /* not counting the requester's identity or type */
static size_t spawn_nident = 0;  /* PMIX_USERID and PMIX_GRPID entries */
static size_t spawn_ntype = 0;   /* PMIX_REQUESTOR_IS_TOOL and _IS_CLIENT entries */
static bool spawn_by_tool = false;
static bool spawn_refuse = false;
/* the uid a spawn's PMIX_ACCESS_PERMISSIONS reached the host with, and
 * whether it arrived as a number */
static bool spawn_access_numeric = false;
static uint32_t spawn_access_uid = 0;

static pmix_status_t stub_abort(const pmix_proc_t *proc, void *server_object,
                                int status, const char msg[],
                                pmix_proc_t procs[], size_t nprocs,
                                pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    (void) proc;
    (void) server_object;
    (void) status;
    (void) procs;

    abort_fired = true;
    abort_nprocs = nprocs;
    if (NULL != abort_msg) {
        free(abort_msg);
        abort_msg = NULL;
    }
    if (NULL != msg) {
        abort_msg = strdup(msg);
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, cbdata);
    }
    return PMIX_SUCCESS;
}

/* what abort2 was handed beyond what abort is */
static bool abort2_fired = false;
static size_t abort2_ninfo = 0;
static size_t abort2_nuid = 0;
static size_t abort2_ngid = 0;
static uint32_t abort2_uid = 0;
static uint32_t abort2_gid = 0;

static pmix_status_t stub_abort2(const pmix_proc_t *proc, void *server_object,
                                 int status, const char msg[],
                                 pmix_proc_t procs[], size_t nprocs,
                                 const pmix_info_t info[], size_t ninfo,
                                 pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;

    abort2_fired = true;
    abort2_ninfo = ninfo;
    abort2_nuid = 0;
    abort2_ngid = 0;
    for (n = 0; NULL != info && n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_USERID)) {
            ++abort2_nuid;
            abort2_uid = info[n].value.data.uint32;
        } else if (PMIx_Check_key(info[n].key, PMIX_GRPID)) {
            ++abort2_ngid;
            abort2_gid = info[n].value.data.uint32;
        }
    }
    /* the rest is recorded as abort records it */
    abort_fired = false;
    stub_abort(proc, server_object, status, msg, procs, nprocs, NULL, NULL);
    abort_fired = false;
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, cbdata);
    }
    return PMIX_SUCCESS;
}

static pmix_status_t stub_publish(const pmix_proc_t *proc,
                                  const pmix_info_t info[], size_t ninfo,
                                  pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;

    (void) proc;

    publish_fired = true;
    publish_uid_found = false;
    publish_uid = 0;
    publish_nuid = 0;
    publish_ngid = 0;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
            publish_uid_found = true;
            publish_uid = info[n].value.data.uint32;
            ++publish_nuid;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GRPID)) {
            ++publish_ngid;
        }
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, cbdata);
    }
    return PMIX_SUCCESS;
}

/* Answer the way a host that finished the work inline is tempted to.
 * There is no channel for the data in that answer, so the library has to
 * refuse it rather than let the client read a status-only reply as a
 * successful lookup. */
static pmix_status_t stub_lookup(const pmix_proc_t *proc, char **keys,
                                 const pmix_info_t info[], size_t ninfo,
                                 pmix_lookup_cbfunc_t cbfunc, void *cbdata)
{
    char want[32];

    (void) proc;
    (void) info;
    (void) ninfo;
    (void) cbfunc;
    (void) cbdata;

    lookup_fired = true;
    lookup_in_order = true;
    for (lookup_nkeys = 0; NULL != keys && NULL != keys[lookup_nkeys]; lookup_nkeys++) {
        snprintf(want, sizeof(want), "key-%zu", lookup_nkeys);
        lookup_in_order = lookup_in_order && 0 == strcmp(want, keys[lookup_nkeys]);
    }
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_status_t stub_unpublish(const pmix_proc_t *proc, char **keys,
                                    const pmix_info_t info[], size_t ninfo,
                                    pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    (void) cbfunc;
    return stub_lookup(proc, keys, info, ninfo, NULL, cbdata);
}

static pmix_status_t stub_spawn(const pmix_proc_t *proc,
                                const pmix_info_t job_info[], size_t ninfo,
                                const pmix_app_t apps[], size_t napps,
                                pmix_spawn_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;

    (void) proc;
    (void) apps;
    (void) napps;

    spawn_fired = true;
    spawn_ninfo = 0;
    spawn_nident = 0;
    spawn_ntype = 0;
    spawn_by_tool = false;
    spawn_access_numeric = false;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&job_info[n], PMIX_USERID) ||
            PMIX_CHECK_KEY(&job_info[n], PMIX_GRPID)) {
            ++spawn_nident;
        } else if (PMIX_CHECK_KEY(&job_info[n], PMIX_REQUESTOR_IS_TOOL)) {
            ++spawn_ntype;
            spawn_by_tool = PMIX_INFO_TRUE(&job_info[n]);
        } else if (PMIX_CHECK_KEY(&job_info[n], PMIX_REQUESTOR_IS_CLIENT)) {
            ++spawn_ntype;
        } else {
            ++spawn_ninfo;
        }
        if (PMIX_CHECK_KEY(&job_info[n], PMIX_ACCESS_PERMISSIONS) &&
            PMIX_DATA_ARRAY == job_info[n].value.type &&
            NULL != job_info[n].value.data.darray &&
            PMIX_INFO == job_info[n].value.data.darray->type &&
            1 == job_info[n].value.data.darray->size) {
            pmix_info_t *p = (pmix_info_t *) job_info[n].value.data.darray->array;
            if (PMIX_CHECK_KEY(&p[0], PMIX_ACCESS_USERIDS) &&
                PMIX_DATA_ARRAY == p[0].value.type &&
                PMIX_UINT32 == p[0].value.data.darray->type &&
                1 == p[0].value.data.darray->size) {
                spawn_access_numeric = true;
                spawn_access_uid = ((uint32_t *) p[0].value.data.darray->array)[0];
            }
        }
    }
    if (spawn_refuse) {
        /* a host that declines the request: the callback is not called */
        return PMIX_ERR_NOT_SUPPORTED;
    }
    /* the namespace of the job we "started" - the only channel for it is
     * this callback, which is why PMIX_OPERATION_SUCCEEDED is not an
     * answer a host may give here */
    if (NULL != cbfunc) {
        cbfunc(PMIX_SUCCESS, (char *) OPSUT_CHILD, cbdata);
    }
    return PMIX_SUCCESS;
}

/* the completion the switchyard would supply for a spawn - it owns the
 * server caddy on this path, so give it back */
static void spawn_done(pmix_status_t status, char nspace[], void *cbdata)
{
    pmix_server_caddy_t *cd = (pmix_server_caddy_t *) cbdata;

    (void) status;
    (void) nspace;

    if (NULL != cd) {
        PMIX_RELEASE(cd);
    }
}

/* ------------------------------------------------------------------ */
/* driving the handlers on the progress thread                        */
/* ------------------------------------------------------------------ */

typedef enum {
    OPSUT_ABORT,
    OPSUT_PUBLISH,
    OPSUT_LOOKUP,
    OPSUT_LOOKUP_EMPTY_KEY,
    OPSUT_SPAWN
} opsut_cmd_t;

/* Carrier for driving a handler on the progress thread - every one of
 * them touches state the progress thread owns, so none may be called
 * from main(). The pmix_event_t is the thread-shift member required of
 * every caddy. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    opsut_cmd_t cmd;
    size_t nprocs;      /* the count to put on the wire */
    size_t nprocs_real; /* how many procs actually to pack */
    size_t ninfo;       /* the count to put on the wire */
    size_t ninfo_real;  /* how many info structs actually to pack */
    bool as_tool;       /* present the requestor as a tool */
    bool claim_uid;     /* publish: include a PMIX_USERID of our own */
    const char *access_user; /* spawn: a job directive allowing this user, by name */
    int nested_id;      /* spawn: an identity key below the top level - see pack_nested_id */
    bool ninfo_absent;  /* publish: put a zero count where the info count belongs */
    pmix_status_t status;
} opsut_req_t;

static pmix_status_t pack_abort(pmix_buffer_t *buf, opsut_req_t *r)
{
    pmix_status_t rc, abstat = PMIX_ERR_JOB_ABORTED;
    pmix_proc_t *procs;
    char *msg = (char *) OPSUT_ABORT_MSG;
    size_t n;

    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &abstat, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &msg, 1, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* the proc count and the procs may disagree on purpose - that is the
     * whole point of the malformed-count cases. The procs go out in one
     * pack call, as the client sends them: packing them one at a time
     * writes a run of one-element arrays, which the server rightly
     * refuses, and a harness that did that would be testing itself */
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &r->nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc || 0 == r->nprocs_real) {
        return rc;
    }
    PMIX_PROC_CREATE(procs, r->nprocs_real);
    if (NULL == procs) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < r->nprocs_real; n++) {
        PMIX_LOAD_PROCID(&procs[n], pmix_globals.myid.nspace, (pmix_rank_t) n);
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, procs, r->nprocs_real, PMIX_PROC);
    PMIX_PROC_FREE(procs, r->nprocs_real);
    return rc;
}

/* publish and lookup share a preamble: the effective user id, whose
 * value the server must discard in favor of the one the handshake
 * established */
static pmix_status_t pack_uid(pmix_buffer_t *buf)
{
    pmix_status_t rc;
    uint32_t uid = OPSUT_CLAIMED_UID;

    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &uid, 1, PMIX_UINT32);
    return rc;
}

static pmix_status_t pack_publish(pmix_buffer_t *buf, opsut_req_t *r)
{
    pmix_status_t rc;
    pmix_info_t *info;
    uint32_t claimed = OPSUT_CLAIMED_UID;
    size_t n;

    rc = pack_uid(buf);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* a zero count where the server expects the one info count leaves
     * it nothing to read - see the exact-count cases in main() */
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &r->ninfo,
                     r->ninfo_absent ? 0 : 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc || 0 == r->ninfo_real) {
        return rc;
    }
    /* one pack call for the array, as in pack_abort */
    PMIX_INFO_CREATE(info, r->ninfo_real);
    if (NULL == info) {
        return PMIX_ERR_NOMEM;
    }
    for (n = 0; n < r->ninfo_real; n++) {
        if (r->claim_uid && 0 == n) {
            PMIX_INFO_LOAD(&info[n], PMIX_USERID, &claimed, PMIX_UINT32);
        } else {
            PMIX_INFO_LOAD(&info[n], "server-ops-ut.key", "value", PMIX_STRING);
        }
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, info, r->ninfo_real, PMIX_INFO);
    PMIX_INFO_FREE(info, r->ninfo_real);
    return rc;
}

static pmix_status_t pack_lookup(pmix_buffer_t *buf, opsut_req_t *r)
{
    pmix_status_t rc;
    char *key = (char *) "server-ops-ut.key";
    bool empty = (OPSUT_LOOKUP_EMPTY_KEY == r->cmd);
    size_t nkeys = empty ? 2 : 1;

    rc = pack_uid(buf);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &nkeys, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &key, 1, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    if (empty) {
        /* a second key carrying a count of zero strings */
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, NULL, 0, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &r->ninfo, 1, PMIX_SIZE);
    return rc;
}

/* Identity keys placed below the top level of a spawn's job-level
 * directives, where stamp_requester does not replace them */
enum {
    OPSUT_NESTED_NONE = 0,
    OPSUT_NESTED_PERMS_UID,    /* PMIX_ACCESS_PERMISSIONS { PMIX_USERID: 0 } */
    OPSUT_NESTED_PERMS_GID,    /* PMIX_ACCESS_PERMISSIONS { PMIX_GRPID: 0 } */
    OPSUT_NESTED_PERMS_NESTED, /* ... { PMIX_ACCESS_PERMISSIONS { PMIX_USERID: 0 } } */
    OPSUT_NESTED_JOBINFO_UID   /* PMIX_JOB_INFO_ARRAY { PMIX_USERID: 0 } */
};

static void load_info_array(pmix_info_t *info, const char *key, pmix_info_t *entries, size_t n)
{
    pmix_data_array_t da;

    da.type = PMIX_INFO;
    da.size = n;
    da.array = entries;
    PMIX_INFO_LOAD(info, key, &da, PMIX_DATA_ARRAY);
}

static pmix_status_t pack_nested_id(pmix_buffer_t *buf, int nested_id)
{
    pmix_info_t info, entry[2], inner;
    uint32_t root = 0;
    pmix_status_t rc;

    switch (nested_id) {
    case OPSUT_NESTED_PERMS_UID:
        PMIX_INFO_LOAD(&entry[0], PMIX_USERID, &root, PMIX_UINT32);
        load_info_array(&info, PMIX_ACCESS_PERMISSIONS, entry, 1);
        PMIX_INFO_DESTRUCT(&entry[0]);
        break;
    case OPSUT_NESTED_PERMS_GID:
        PMIX_INFO_LOAD(&entry[0], PMIX_GRPID, &root, PMIX_UINT32);
        load_info_array(&info, PMIX_ACCESS_PERMISSIONS, entry, 1);
        PMIX_INFO_DESTRUCT(&entry[0]);
        break;
    case OPSUT_NESTED_PERMS_NESTED:
        PMIX_INFO_LOAD(&inner, PMIX_USERID, &root, PMIX_UINT32);
        load_info_array(&entry[0], PMIX_ACCESS_PERMISSIONS, &inner, 1);
        PMIX_INFO_DESTRUCT(&inner);
        load_info_array(&info, PMIX_ACCESS_PERMISSIONS, entry, 1);
        PMIX_INFO_DESTRUCT(&entry[0]);
        break;
    default:
        PMIX_INFO_LOAD(&entry[0], PMIX_USERID, &root, PMIX_UINT32);
        load_info_array(&info, PMIX_JOB_INFO_ARRAY, entry, 1);
        PMIX_INFO_DESTRUCT(&entry[0]);
        break;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &info, 1, PMIX_INFO);
    PMIX_INFO_DESTRUCT(&info);
    return rc;
}

static pmix_status_t pack_spawn(pmix_buffer_t *buf, opsut_req_t *r)
{
    pmix_status_t rc;
    pmix_app_t app;
    pmix_info_t info;
    size_t napps = 1, n;

    /* the job-level directives - zero of them is a legal request
     * (PMIx_Spawn(NULL, 0, ...)) */
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &r->ninfo, 1, PMIX_SIZE);
    for (n = 0; PMIX_SUCCESS == rc && n < r->ninfo_real; n++) {
        if (OPSUT_NESTED_NONE != r->nested_id && 0 == n) {
            rc = pack_nested_id(buf, r->nested_id);
            continue;
        }
        if (NULL != r->access_user && 0 == n) {
            /* PMIX_ACCESS_PERMISSIONS { PMIX_ACCESS_USERIDS: [ name ] } */
            pmix_data_array_t *names, perms;
            pmix_info_t entry;
            PMIX_DATA_ARRAY_CREATE(names, 1, PMIX_STRING);
            ((char **) names->array)[0] = strdup(r->access_user);
            PMIX_INFO_LOAD(&entry, PMIX_ACCESS_USERIDS, names, PMIX_DATA_ARRAY);
            PMIX_DATA_ARRAY_FREE(names);
            perms.type = PMIX_INFO;
            perms.size = 1;
            perms.array = &entry;
            PMIX_INFO_LOAD(&info, PMIX_ACCESS_PERMISSIONS, &perms, PMIX_DATA_ARRAY);
            PMIX_INFO_DESTRUCT(&entry);
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &info, 1, PMIX_INFO);
            PMIX_INFO_DESTRUCT(&info);
            continue;
        }
        PMIX_INFO_LOAD(&info, "server-ops-ut.spawnkey", "value", PMIX_STRING);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &info, 1, PMIX_INFO);
        PMIX_INFO_DESTRUCT(&info);
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &napps, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_APP_CONSTRUCT(&app);
    app.cmd = strdup("/bin/true");
    rc = PMIx_Argv_append_nosize(&app.argv, "true");
    if (PMIX_SUCCESS == rc) {
        app.maxprocs = 1;
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &app, 1, PMIX_APP);
    }
    PMIX_APP_DESTRUCT(&app);
    return rc;
}

static void do_cmd(int sd, short args, void *cbdata)
{
    opsut_req_t *r = (opsut_req_t *) cbdata;
    pmix_buffer_t buf;
    pmix_server_caddy_t *cd;
    pmix_status_t rc;
    pmix_proc_type_t saved;

    (void) sd;
    (void) args;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(pmix_globals.mypeer, &buf);

    switch (r->cmd) {
    case OPSUT_ABORT:
        rc = pack_abort(&buf, r);
        break;
    case OPSUT_PUBLISH:
        rc = pack_publish(&buf, r);
        break;
    case OPSUT_LOOKUP:
    case OPSUT_LOOKUP_EMPTY_KEY:
        rc = pack_lookup(&buf, r);
        break;
    default:
        rc = pack_spawn(&buf, r);
        break;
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

    /* A tool is not a member of a job, so it has no parent to inherit
     * output forwarding from and keeps its own "forward everything to me"
     * default - which is the branch of pmix_server_spawn_parser under
     * test. This process is a server, so borrow the flag for the call. */
    saved = pmix_globals.mypeer->proc_type;
    if (r->as_tool) {
        pmix_globals.mypeer->proc_type.type |= PMIX_PROC_TOOL;
    }

    switch (r->cmd) {
    case OPSUT_ABORT:
        rc = pmix_server_abort(cd->peer, &buf, NULL, cd);
        break;
    case OPSUT_PUBLISH:
        rc = pmix_server_publish(cd->peer, &buf, NULL, cd);
        break;
    case OPSUT_LOOKUP:
    case OPSUT_LOOKUP_EMPTY_KEY:
        rc = pmix_server_lookup(cd->peer, &buf, NULL, cd);
        break;
    default:
        rc = pmix_server_spawn(cd->peer, &buf, spawn_done, cd);
        break;
    }
    pmix_globals.mypeer->proc_type = saved;

    if (PMIX_SUCCESS != rc || OPSUT_SPAWN != r->cmd) {
        /* the switchyard owns the caddy on a non-success return, and the
         * three status-only commands were given no completion of their
         * own above, so nothing else will let go of it */
        PMIX_RELEASE(cd);
    }
    PMIX_DESTRUCT(&buf);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

/* for the next spawn driven: a job directive allowing this user, by name */
static const char *access_user_name = NULL;
/* for the next spawn driven: an identity key below the top level */
static int nested_kind = OPSUT_NESTED_NONE;

static pmix_status_t drive_claim(opsut_cmd_t cmd, size_t nprocs, size_t nprocs_real,
                                 size_t ninfo, size_t ninfo_real, bool as_tool,
                                 bool claim_uid)
{
    opsut_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    req.claim_uid = claim_uid;
    req.access_user = access_user_name;
    req.nested_id = nested_kind;
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.cmd = cmd;
    req.nprocs = nprocs;
    req.nprocs_real = nprocs_real;
    req.ninfo = ninfo;
    req.ninfo_real = ninfo_real;
    req.as_tool = as_tool;
    PMIX_THREADSHIFT(&req, do_cmd);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

static pmix_status_t drive(opsut_cmd_t cmd, size_t nprocs, size_t nprocs_real,
                           size_t ninfo, size_t ninfo_real, bool as_tool)
{
    return drive_claim(cmd, nprocs, nprocs_real, ninfo, ninfo_real, as_tool, false);
}

/* a publish whose info count is packed with a zero element count */
static pmix_status_t drive_publish_no_count(void)
{
    opsut_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.cmd = OPSUT_PUBLISH;
    req.ninfo_absent = true;
    PMIX_THREADSHIFT(&req, do_cmd);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

/* The spawn completion thread-shifts, so let anything queued behind us
 * run before we look at the IOF request table. PMIx_Store_internal
 * blocks on the progress thread, so anything queued ahead of it has run
 * by the time it returns. */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "server-ops-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

/* Does anything forward the child job's output, and on which channels? */
static pmix_iof_channel_t child_iof_channels(void)
{
    pmix_iof_req_t *req;
    pmix_iof_channel_t channels = PMIX_FWD_NO_CHANNELS;
    int n;

    progress_barrier();
    for (n = 0; n < pmix_globals.iof_requests.size; n++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, n);
        if (NULL == req || NULL == req->procs || 0 == req->nprocs) {
            continue;
        }
        if (0 == strncmp(req->procs[0].nspace, OPSUT_CHILD, PMIX_MAX_NSLEN)) {
            channels |= req->channels;
        }
    }
    return channels;
}

/* --- many keys ---
 *
 * Packed as a client packs them: each key in a call of its own */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    size_t nkeys;    /* the count to put on the wire */
    size_t nreal;    /* how many keys actually to pack */
    bool unpublish;
    pmix_status_t status;
} keys_req_t;

static void do_keys(int sd, short args, void *cbdata)
{
    keys_req_t *r = (keys_req_t *) cbdata;
    pmix_server_caddy_t *cd;
    pmix_buffer_t buf;
    pmix_status_t rc;
    size_t n, ninfo = 0;
    char name[32], *key = name;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(pmix_globals.mypeer, &buf);
    rc = pack_uid(&buf);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->nkeys, 1, PMIX_SIZE);
    }
    for (n = 0; PMIX_SUCCESS == rc && n < r->nreal; n++) {
        snprintf(name, sizeof(name), "key-%zu", n);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &key, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS == rc && r->nkeys == r->nreal) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        cd = PMIX_NEW(pmix_server_caddy_t);
        PMIX_RETAIN(pmix_globals.mypeer);
        cd->peer = pmix_globals.mypeer;
        rc = r->unpublish ? pmix_server_unpublish(cd->peer, &buf, NULL, cd)
                          : pmix_server_lookup(cd->peer, &buf, NULL, cd);
        PMIX_RELEASE(cd);
    }
    PMIX_DESTRUCT(&buf);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t drive_keys(size_t nkeys, size_t nreal, bool unpublish)
{
    keys_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.nkeys = nkeys;
    req.nreal = nreal;
    req.unpublish = unpublish;
    lookup_fired = false;
    lookup_nkeys = 0;
    PMIX_THREADSHIFT(&req, do_keys);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

static void lookup_many(size_t n, void *arg)
{
    (void) drive_keys(n, n, *(bool *) arg);
}

static void test_many_keys(void)
{
    bool unpublish;
    int n;

    for (n = 0; n < 2; n++) {
        unpublish = (1 == n);
        (void) drive_keys(100, 100, unpublish);
        report(unpublish ? "an unpublish hands the host its keys, in order"
                         : "a lookup hands the host its keys, in order",
               lookup_fired && 100 == lookup_nkeys && lookup_in_order);
        (void) drive_keys(3, 2, unpublish);
        report("and is refused when it holds fewer than it says", !lookup_fired);
        report("as it is with a count no message could hold",
               PMIX_SUCCESS != drive_keys(SIZE_MAX, 1, unpublish) && !lookup_fired);
        report("the cost follows the number of keys",
               cost_follows_input(unpublish ? "unpublish" : "lookup", lookup_many, 2000,
                                  &unpublish));
    }
}

/* a user or group named many times is resolved each time it is named */
static void test_many_names(void)
{
    pmix_info_t info[2], *out = NULL;
    pmix_data_array_t *da;
    struct passwd *pw = getpwuid(geteuid());
    size_t n, nout = 0, good = 0;
    pmix_status_t rc;

    if (NULL == pw) {
        fprintf(stdout, "  SKIP: this user has no name\n");
        return;
    }
    PMIX_DATA_ARRAY_CREATE(da, 500, PMIX_STRING);
    for (n = 0; n < 500; n++) {
        ((char **) da->array)[n] = strdup((1 == n % 5) ? "0" : pw->pw_name);
    }
    PMIX_INFO_LOAD(&info[0], PMIX_ACCESS_USERIDS, da, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_FREE(da);
    PMIX_INFO_LOAD(&info[1], PMIX_USERID, pw->pw_name, PMIX_STRING);
    rc = pmix_server_normalize_ids(info, 2, &out, &nout);
    if (PMIX_SUCCESS == rc && 2 == nout && PMIX_DATA_ARRAY == out[0].value.type &&
        PMIX_UINT32 == out[0].value.data.darray->type && 500 == out[0].value.data.darray->size) {
        for (n = 0; n < 500; n++) {
            if (((uint32_t *) out[0].value.data.darray->array)[n] ==
                ((1 == n % 5) ? 0 : (uint32_t) geteuid())) {
                ++good;
            }
        }
    }
    report("a user named many times is resolved each time", 500 == good);
    report("in a list and out of it", 2 == nout && PMIX_UINT32 == out[1].value.type &&
                                          (uint32_t) geteuid() == out[1].value.data.uint32);
    if (NULL != out) {
        PMIX_INFO_FREE(out, nout);
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_iof_channel_t channels;
    pmix_status_t rc;
    uint32_t myuid;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_ops: classic server command unit tests\n");

    mymodule.abort = stub_abort;
    mymodule.publish = stub_publish;
    mymodule.lookup = stub_lookup;
    mymodule.unpublish = stub_unpublish;
    mymodule.spawn = stub_spawn;

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* --- an abort proc count that cannot survive the round trip --- *
     * PMIx_Proc_create computes "n * sizeof(pmix_proc_t)" with no
     * overflow guard and then constructs every one of the n elements, so
     * a count large enough to wrap that product yields a short allocation
     * whose constructor loop runs straight off the end - and scaddes then
     * walks the same size_t at PMIX_PROC_FREE. Against an unfixed library
     * this case does not fail, it smashes the heap. */
    rc = drive(OPSUT_ABORT, SIZE_MAX, 0, 0, 0, false);
    report("abort rejects a proc count of SIZE_MAX", PMIX_ERR_BAD_PARAM == rc);
    report("SIZE_MAX proc count never reached the host", !abort_fired);

    rc = drive(OPSUT_ABORT, (size_t) 0x80000000ULL, 0, 0, 0, false);
    report("abort rejects a proc count that truncates negative",
           PMIX_ERR_BAD_PARAM == rc);

    /* --- an abort whose procs fall short of its count --- *
     * The count says three and the array on the wire holds one. The
     * unpack used to fill one, report success and lower its count, and
     * the handler - which never read the count back - handed the host
     * three targets, two of them an empty namespace that
     * PMIX_CHECK_NSPACE reads as a wildcard. */
    abort_fired = false;
    rc = drive(OPSUT_ABORT, 3, 1, 0, 0, false);
    report("abort refuses a proc array shorter than its count",
           PMIX_ERR_UNPACK_FAILURE == rc);
    report("the short proc array never reached the host", !abort_fired);

    /* --- a publish with no info count, and one whose array is short --- *
     * The info count is a scalar the handler never initializes; with a
     * zero element count on the wire the unpack used to succeed without
     * writing it, and the stack's garbage sized the info array. */
    publish_fired = false;
    rc = drive_publish_no_count();
    report("publish refuses a zero count where its info count belongs",
           PMIX_ERR_UNPACK_FAILURE == rc);
    report("publish with no info count never reached the host", !publish_fired);

    publish_fired = false;
    rc = drive(OPSUT_PUBLISH, 0, 0, 3, 1, false);
    report("publish refuses an info array shorter than its count",
           PMIX_ERR_UNPACK_FAILURE == rc);
    report("the short info array never reached the host", !publish_fired);

    /* --- a well-formed abort --- */
    abort_fired = false;
    rc = drive(OPSUT_ABORT, 2, 2, 0, 0, false);
    report("well-formed abort is accepted", PMIX_SUCCESS == rc);
    report("well-formed abort reached the host with its procs",
           abort_fired && 2 == abort_nprocs);
    report("well-formed abort carried its message",
           NULL != abort_msg && 0 == strcmp(OPSUT_ABORT_MSG, abort_msg));

    /* --- abort2 is preferred, and names the requester --- */
    pmix_host_server.abort2 = stub_abort2;
    abort_fired = false;
    abort2_fired = false;
    abort_nprocs = 0;
    rc = drive(OPSUT_ABORT, 2, 2, 0, 0, false);
    report("abort goes to abort2 when the host provides it",
           PMIX_SUCCESS == rc && abort2_fired && !abort_fired);
    report("abort2 is given the procs and the message",
           2 == abort_nprocs && NULL != abort_msg &&
               0 == strcmp(OPSUT_ABORT_MSG, abort_msg));
    report("abort2 is given the requester's uid and gid, once each",
           1 == abort2_nuid && 1 == abort2_ngid &&
               (uint32_t) pmix_globals.mypeer->info->uid == abort2_uid &&
               (uint32_t) pmix_globals.mypeer->info->gid == abort2_gid);

    /* the host aborting on its own behalf is the requester itself */
    abort2_fired = false;
    {
        pmix_proc_t target;

        PMIX_LOAD_PROCID(&target, OPSUT_CHILD, 0);
        rc = PMIx_Abort(PMIX_ERR_JOB_ABORTED, OPSUT_ABORT_MSG, &target, 1);
    }
    report("the host's own abort goes to abort2, with no identity added",
           PMIX_SUCCESS == rc && abort2_fired && 0 == abort2_ninfo);
    pmix_host_server.abort2 = NULL;

    /* --- publish takes the requestor's identity from the connection --- *
     * The user id is half of the pair the host stores the published data
     * under and later decides access by. It arrives on the wire, but a
     * per-command claim is exactly what the connection handshake exists
     * to rule out: it refuses a peer claiming a uid other than the one it
     * was registered with, so peer->info holds the pair the host itself
     * vouched for. Against an unfixed library the seeded PMIX_USERID is
     * whatever the command asked for. */
    myuid = (uint32_t) pmix_globals.mypeer->info->uid;
    rc = drive(OPSUT_PUBLISH, 0, 0, 1, 1, false);
    report("publish is accepted", PMIX_SUCCESS == rc);
    report("publish seeded a user id", publish_fired && publish_uid_found);
    report("publish used the handshake's uid, not the command's",
           publish_uid == myuid && publish_uid != OPSUT_CLAIMED_UID);
    report("publish carried exactly one uid and one gid",
           1 == publish_nuid && 1 == publish_ngid);

    /* --- a publish that names a uid of its own among its info --- */
    rc = drive_claim(OPSUT_PUBLISH, 0, 0, 2, 2, false, true);
    report("publish naming its own uid is accepted", PMIX_SUCCESS == rc);
    report("the host was given the handshake's uid in its place",
           1 == publish_nuid && 1 == publish_ngid && publish_uid == myuid);

    /* --- a lookup the host answers atomically --- *
     * PMIX_OPERATION_SUCCEEDED means "done, and I will not call your
     * callback" - but the callback is the only channel this operation's
     * result has. Left alone, the client is sent a synthesized
     * status-only reply and then reads the value count out of the bytes
     * that are not there, so a lookup its host reported as complete comes
     * back as an unpack error. */
    rc = drive(OPSUT_LOOKUP, 0, 0, 0, 0, false);
    report("lookup refuses an atomic completion", PMIX_ERR_NOT_SUPPORTED == rc);
    report("the lookup did reach the host", lookup_fired);

    /* --- a lookup whose second key arrives with a count of zero --- *
     * the unpack refuses a zero count where one value is expected, so
     * the key is never read from whatever the variable last held */
    lookup_fired = false;
    rc = drive(OPSUT_LOOKUP_EMPTY_KEY, 0, 0, 0, 0, false);
    report("lookup refuses a key sent with a count of zero", PMIX_ERR_UNPACK_FAILURE == rc);
    report("the malformed lookup did not reach the host", !lookup_fired);

    /* --- a spawn carrying no job-level directives --- *
     * PMIx_Spawn(NULL, 0, apps, napps, ...) is a legal request and
     * reaches us with a wire ninfo of zero. Naming no output channel is
     * precisely what selects the defaults pmix_server_spawn_parser
     * exists to apply, so skipping the parse for want of directives left
     * cd->channels and cd->inherit_iof at what the caddy constructor gave
     * them - forward nothing, inherit nothing - and a tool such as prun
     * never saw a line of its job's output. */
    rc = drive(OPSUT_SPAWN, 0, 0, 0, 0, true);
    report("a spawn with no directives is accepted", PMIX_SUCCESS == rc);
    report("it reached the host with only the requester's identity and type",
           spawn_fired && 0 == spawn_ninfo && 2 == spawn_nident && 2 == spawn_ntype);
    report("...which says the requester is a tool", spawn_by_tool);
    channels = child_iof_channels();
    report("a tool's child job has its stdout forwarded",
           0 != (channels & PMIX_FWD_STDOUT_CHANNEL));
    report("a tool's child job has its stderr forwarded",
           0 != (channels & PMIX_FWD_STDERR_CHANNEL));
    report("a tool's child job has its stddiag forwarded",
           0 != (channels & PMIX_FWD_STDDIAG_CHANNEL));

    /* --- a spawn allowing another user by name --- *
     * the name is resolved where it enters, so the host is given the
     * number */
    {
        struct passwd *pw = getpwuid(geteuid());

        if (NULL != pw && NULL != pw->pw_name) {
            spawn_fired = false;
            access_user_name = pw->pw_name;
            rc = drive(OPSUT_SPAWN, 0, 0, 1, 1, false);
            access_user_name = NULL;
            report("a spawn allowing a user by name is accepted", PMIX_SUCCESS == rc);
            report("the host is given that user as a number",
                   spawn_fired && spawn_access_numeric &&
                   (uint32_t) geteuid() == spawn_access_uid);
        } else {
            fprintf(stdout, "  SKIP: this process's user has no name\n");
        }
    }

    /* --- a spawn naming an owner below the top level --- *
     * The requester's own PMIX_USERID and PMIX_GRPID are replaced by the
     * connection's at the top level only. A spawn carrying an identity
     * key inside PMIX_ACCESS_PERMISSIONS or a PMIX_JOB_INFO_ARRAY, or an
     * access list nested in another, is refused before the host is
     * asked. Without the change every one of these reaches the host. */
    {
        static const struct {
            int kind;
            const char *what;
        } nested[] = {
            {OPSUT_NESTED_PERMS_UID, "a PMIX_USERID inside PMIX_ACCESS_PERMISSIONS"},
            {OPSUT_NESTED_PERMS_GID, "a PMIX_GRPID inside PMIX_ACCESS_PERMISSIONS"},
            {OPSUT_NESTED_PERMS_NESTED, "a PMIX_ACCESS_PERMISSIONS nested in another"},
            {OPSUT_NESTED_JOBINFO_UID, "a PMIX_USERID inside a PMIX_JOB_INFO_ARRAY"},
        };
        char name[160];
        size_t k;

        for (k = 0; k < sizeof(nested) / sizeof(nested[0]); k++) {
            spawn_fired = false;
            nested_kind = nested[k].kind;
            rc = drive(OPSUT_SPAWN, 0, 0, 1, 1, false);
            nested_kind = OPSUT_NESTED_NONE;
            snprintf(name, sizeof(name), "a spawn carrying %s is refused", nested[k].what);
            report(name, PMIX_ERR_BAD_PARAM == rc);
            snprintf(name, sizeof(name), "...and never reaches the host (%s)", nested[k].what);
            report(name, !spawn_fired);
        }
    }

    /* --- a spawn the host declines --- *
     * the request's directives and apps are released exactly once on
     * the way out */
    spawn_fired = false;
    spawn_refuse = true;
    rc = drive(OPSUT_SPAWN, 0, 0, 1, 1, false);
    spawn_refuse = false;
    report("a spawn the host declines returns the host's status",
           PMIX_ERR_NOT_SUPPORTED == rc);
    report("the declined spawn reached the host", spawn_fired);

    if (NULL != abort_msg) {
        free(abort_msg);
        abort_msg = NULL;
    }
    test_many_keys();
    test_many_names();

    PMIx_server_finalize();

    fprintf(stdout, "server_ops: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
