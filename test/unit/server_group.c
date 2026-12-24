/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for the server side of the group collective -
 * pmix_server_group() in src/server/pmix_server_group.c - driven from
 * hand-packed wire buffers, the way the switchyard drives it.
 *
 * The process comes up as a PMIx server whose stub host module supplies a
 * "group" entry point that declines every request. Declining is
 * deliberate: the handler's refusal arm hands the whole block to
 * grpcbfunc, which replies to every participant and tears the block down,
 * so each case leaves pmix_server_globals.grp_collectives empty and the
 * next one starts from a known state. Accepting would leave the
 * completion to this program, and a host stub cannot drive one without a
 * peer that has a socket.
 *
 * Test cases:
 *
 *   a construct expired
 *      while collecting      -> goes to the host as timed out, naming who had
 *                               called; a later caller is answered
 *                               PMIX_ERR_TIMEOUT; nothing else to expire
 *   the host is told who
 *      took part             -> PMIX_LOCAL_PARTICIPANTS names the caller; a
 *                               caller's own list is replaced, not passed;
 *                               every local proc of a namespace is given as
 *                               PMIX_RANK_LOCAL_PEERS, some of them by rank
 *   empty group id           -> PMIX_ERR_BAD_PARAM (kills an unfixed
 *                               library rather than failing it - see the
 *                               case)
 *   proc count that wraps    -> PMIX_ERR_BAD_PARAM
 *   info count that wraps    -> PMIX_ERR_BAD_PARAM
 *   info count that
 *      truncates negative    -> PMIX_ERR_BAD_PARAM
 *   well-formed construct    -> reaches the host with the local-collective
 *                               status seeded in the last info slot, and
 *                               leaves nothing on grp_collectives
 *   participant namespace
 *      registered late       -> parks, and is forwarded to the host by the
 *                               registration rather than waiting forever
 *   two participants, one
 *      namespace late        -> the expected-local count is the membership,
 *                               not the membership times the number of
 *                               participants that named it
 *   a construct or destruct
 *      joining a block of
 *      its ID                -> PMIX_ERR_BAD_PARAM unless it names the same
 *                               participants, in any order; a job's
 *                               wildcard matches a list of all of its procs
 *   a construct of another
 *      method under that ID  -> PMIX_ERR_BAD_PARAM; under an add-members
 *                               construct's ID, PMIX_ERR_EXISTS
 *   an add-members call by a
 *      process the leaders
 *      did not name          -> PMIX_ERR_EXISTS, and the named leaders
 *                               still complete the construct; called
 *                               first, it is joined by no leader naming
 *                               other leaders, nor by a bootstrap call
 *   add-members leaders named
 *      through a group       -> the group stands for its members, as in
 *                               the collective method, and the construct
 *                               completes
 *   two bootstrap blocks,
 *      host accepts both     -> each block survives until its own completion
 *                               arrives (kills an unfixed library)
 *   a construct after
 *      another caller's
 *      follower of its ID    -> goes to the host on a block of its own,
 *                               rather than joining the follower's
 *   a follower's completion
 *      while a block of its
 *      ID is collecting      -> the collecting block is left alone
 *   a PMIX_TIMEOUT on a call
 *      joining a block the
 *      host holds            -> arms no timer: the host is not sent a
 *                               cancel and the block stays the host's
 *   a held group's ID        -> the record keeps one group per ID: the same
 *                               membership again changes nothing, another
 *                               is PMIX_ERR_EXISTS; a construct of a held
 *                               ID is refused before the host sees it
 *   a held group's destruct  -> runs over the recorded members whatever
 *                               procs were named, and only for a member
 *   an ID that names a job   -> a construct is refused before the host
 *                               sees it when the server knows the job,
 *                               and goes to the host when it does not
 *   a construct the host
 *      completes over an ID
 *      recorded meanwhile    -> the record is kept, not replaced
 *   a member calling twice
 *      before the other      -> one participant: the block waits for the
 *                               other, whether the definition was complete
 *                               at the repeat call or completed after it
 *   a member lost and back   -> counted once by the block, whether it was
 *                               gone when the block was counted, lost
 *                               while the block waited, or had already
 *                               called through the connection it lost
 *   a member that called and
 *      was lost before the
 *      definition settled    -> counted when it does: its call stays on
 *                               the block, so it does not stand in for a
 *                               member yet to call
 *
 *   a member's job that has
 *      ended                 -> goes to the host, whether the job ended
 *                               before the call or while the block waited;
 *                               a call one of its procs had made does not
 *                               stand in for a live member's; the name
 *                               used again is waited for as any other
 *
 * Every case asserts that grp_collectives is empty afterwards, because a
 * block left parked there with participants on it hangs those clients for
 * the life of the server.
 *
 * What this file cannot reach: anything past the host up-call. A group
 * spanning servers, the departed-member accounting and the two-level
 * block/tracker engine under a real host are covered by
 * contrib/dockerswarm/run-tests.sh and run-server-tests.sh, and by the
 * run_grp*.pl programs under test/simple.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define GRPUT_NSPACE "server-group-ut"
#define GRPUT_LATE   "server-group-ut-late"
#define GRPUT_TWO    "server-group-ut-two"
#define GRPUT_LATE2  "server-group-ut-late2"
#define GRPUT_LATE3  "server-group-ut-late3"
#define GRPUT_MATCH  "server-group-ut-match"
/* a job whose ranks are 0, 2 and 3 - as one that has shrunk from four,
 * losing rank 1, has them */
#define GRPUT_HOLES  "server-group-ut-holes"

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

/* what the host's group entry point was handed */
static bool group_fired = false;
static size_t group_ninfo = 0;
/* the PMIX_LOCAL_PARTICIPANTS the host was given */
#define GRPUT_MAXPART 8
static bool group_part_seen = false;
/* the PMIX_LOCAL_COLLECTIVE_STATUS the host was given */
static pmix_status_t group_local_status = PMIX_SUCCESS;
static size_t group_npart = 0;
static pmix_proc_t group_part[GRPUT_MAXPART];
static bool group_status_last = false;
/* whether the host was handed a PMIX_USERID or PMIX_GRPID, and whether
 * drive_group puts both after its first directive */
static bool group_has_id = false;
/* how many PMIX_LOCAL_COLLECTIVE_STATUS entries the host was handed */
static size_t group_nstatus = 0;
static bool next_ids = false;
/* the PMIX_GROUP_ADD_MEMBERS entries the host was handed, and the procs in
 * the last of them; and its PMIX_GROUP_FT_COLLECTIVE entries */
#define GRPUT_MAXADD 8
static size_t group_naddkeys = 0;
static size_t group_nadd = 0;
static pmix_proc_t group_add[GRPUT_MAXADD];
static size_t group_nft = 0;
/* the PMIX_GROUP_INFO the host was given: its leading proc and size */
static bool group_contrib_seen = false;
static pmix_group_operation_t group_op = PMIX_GROUP_NONE;
static size_t group_nprocs = 0;
static pmix_proc_t group_contrib;
static size_t group_contrib_size = 0;
static char *group_id = NULL;

/* When set, the stub accepts the operation and parks the completion so the
 * test can drive it. A declining stub tears the block down on the spot and
 * so cannot reach any state in which the host owns a block. */
#define GRPUT_MAXHELD 4
static bool group_accept = false;
static pmix_info_cbfunc_t held_cbfunc[GRPUT_MAXHELD];
static void *held_cbdata[GRPUT_MAXHELD];
static size_t nheld = 0;

static pmix_status_t stub_group(pmix_group_operation_t op, char grp[],
                                const pmix_proc_t procs[], size_t nprocs,
                                const pmix_info_t directives[], size_t ndirs,
                                pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    (void) procs;

    group_fired = true;
    group_op = op;
    group_nprocs = nprocs;
    group_ninfo = ndirs;
    group_status_last = false;
    group_contrib_seen = false;
    group_has_id = false;
    group_nstatus = 0;
    group_part_seen = false;
    group_npart = 0;
    group_local_status = PMIX_SUCCESS;
    group_naddkeys = 0;
    group_nadd = 0;
    group_nft = 0;
    for (size_t d = 0; NULL != directives && d < ndirs; d++) {
        const pmix_info_t *gi;

        if (PMIX_CHECK_KEY(&directives[d], PMIX_LOCAL_COLLECTIVE_STATUS) &&
            PMIX_STATUS == directives[d].value.type) {
            group_local_status = directives[d].value.data.status;
        }
        if (PMIX_CHECK_KEY(&directives[d], PMIX_LOCAL_COLLECTIVE_STATUS)) {
            ++group_nstatus;
        }
        if (PMIX_CHECK_KEY(&directives[d], PMIX_GROUP_FT_COLLECTIVE)) {
            ++group_nft;
        }
        if (PMIX_CHECK_KEY(&directives[d], PMIX_GROUP_ADD_MEMBERS) &&
            PMIX_DATA_ARRAY == directives[d].value.type &&
            NULL != directives[d].value.data.darray &&
            GRPUT_MAXADD >= directives[d].value.data.darray->size) {
            ++group_naddkeys;
            group_nadd = directives[d].value.data.darray->size;
            memcpy(group_add, directives[d].value.data.darray->array,
                   group_nadd * sizeof(pmix_proc_t));
        }

        if (PMIX_CHECK_KEY(&directives[d], PMIX_LOCAL_PARTICIPANTS) &&
            PMIX_DATA_ARRAY == directives[d].value.type &&
            NULL != directives[d].value.data.darray &&
            PMIX_PROC == directives[d].value.data.darray->type) {
            group_part_seen = true;
            group_npart = directives[d].value.data.darray->size;
            if (GRPUT_MAXPART >= group_npart && 0 < group_npart) {
                memcpy(group_part, directives[d].value.data.darray->array,
                       group_npart * sizeof(pmix_proc_t));
            }
            continue;
        }

        if (PMIX_CHECK_KEY(&directives[d], PMIX_USERID) ||
            PMIX_CHECK_KEY(&directives[d], PMIX_GRPID)) {
            group_has_id = true;
        }

        if (!PMIX_CHECK_KEY(&directives[d], PMIX_GROUP_INFO) ||
            PMIX_DATA_ARRAY != directives[d].value.type ||
            NULL == directives[d].value.data.darray) {
            continue;
        }
        gi = (const pmix_info_t *) directives[d].value.data.darray->array;
        group_contrib_size = directives[d].value.data.darray->size;
        if (0 < group_contrib_size && PMIX_CHECK_KEY(&gi[0], PMIX_PROCID) &&
            PMIX_PROC == gi[0].value.type) {
            memcpy(&group_contrib, gi[0].value.data.proc, sizeof(pmix_proc_t));
            group_contrib_seen = true;
        }
    }
    if (NULL != directives && 0 < ndirs) {
        group_status_last = PMIX_CHECK_KEY(&directives[ndirs - 1],
                                           PMIX_LOCAL_COLLECTIVE_STATUS);
    }
    if (NULL != group_id) {
        free(group_id);
        group_id = NULL;
    }
    if (NULL != grp) {
        group_id = strdup(grp);
    }
    if (group_accept) {
        /* accept and hold the completion, so the block stays on
         * grp_collectives with the host owning it */
        if (nheld < GRPUT_MAXHELD) {
            held_cbfunc[nheld] = cbfunc;
            held_cbdata[nheld] = cbdata;
            ++nheld;
        }
        return PMIX_SUCCESS;
    }
    (void) cbfunc;
    (void) cbdata;
    /* decline, so the handler takes its refusal arm: it hands the block to
     * grpcbfunc, which answers every participant and tears the block down.
     * Accepting would leave the completion to us. */
    return PMIX_ERR_NOT_SUPPORTED;
}

/* Carrier for driving pmix_server_group on the progress thread - it
 * touches pmix_server_globals.grp_collectives, so it must not be called
 * from main(). The pmix_event_t is the thread-shift member required of
 * every caddy. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *grpid;  /* NULL packs the empty string the unpacker
                         * turns back into a NULL pointer */
    const char *pns;    /* namespace the participants are named in */
    size_t nprocs;      /* the count to put on the wire */
    size_t nprocs_real; /* how many procs actually to pack */
    size_t ninf;        /* the count to put on the wire */
    size_t ninf_real;   /* how many info structs actually to pack */
    /* when set, pack these procs verbatim instead of synthesizing
     * pns:0..nprocs_real-1 - the multi-namespace and wildcard cases need
     * a membership the rank-counting form cannot express */
    const pmix_proc_t *plist;
    bool bootstrap;     /* pack PMIX_GROUP_BOOTSTRAP rather than FT_COLLECTIVE */
    /* when set, the first info is a PMIX_GROUP_INFO contribution led by
     * this proc, as a client's own contribution is led by itself */
    const pmix_proc_t *contributor;
    /* the same, but with no leading proc at all - as a client before
     * v6.0 sends the caller's array */
    bool bare_contribution;
    /* the second and third infos are a PMIX_USERID and a PMIX_GRPID */
    bool ids;
    /* the operation - a construct unless set - and the peer asking, the
     * server's own unless set */
    pmix_group_operation_t op;
    pmix_peer_t *peer;
    /* when set, the last info is a PMIX_TIMEOUT of this many seconds */
    uint32_t tmo;
    /* when set, the infos are a PMIX_GROUP_ADD_MEMBERS naming these */
    const pmix_proc_t *addmbrs;
    size_t naddmbrs;
    /* when set, the first info is a PMIX_LOCAL_PARTICIPANTS of the
     * caller's own, naming this proc */
    const pmix_proc_t *fakepart;
    pmix_status_t status;
} grp_req_t;

/* give the added members as a string, or without their key */
static bool addmbrs_wrong = false;
static bool addmbrs_nokey = false;

static void do_group(int sd, short args, void *cbdata)
{
    grp_req_t *r = (grp_req_t *) cbdata;
    pmix_buffer_t buf;
    pmix_server_caddy_t *cd;
    pmix_proc_t *procs = NULL;
    pmix_info_t *dirs = NULL;
    pmix_status_t rc;
    size_t n;
    size_t nboot = 2;
    char *cptr;
    bool flag = true;

    (void) sd;
    (void) args;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_BFROPS_ASSIGN_TYPE(pmix_globals.mypeer, &buf);

    /* the group id */
    cptr = (char *) r->grpid;
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &cptr, 1, PMIX_STRING);

    /* The proc count, then the procs. The two may disagree on purpose:
     * that is the whole point of the malformed-count cases. Each array
     * goes out in ONE pack call, because that is what every PMIx client
     * does and it is what the unpack's exact-count rule is held
     * against - packing element by element writes N separate one-element
     * arrays, which the unpack correctly rejects, so a harness that did
     * that would be testing itself. */
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->nprocs, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < r->nprocs_real) {
        PMIX_PROC_CREATE(procs, r->nprocs_real);
        if (NULL == procs) {
            PMIX_DESTRUCT(&buf);
            r->status = PMIX_ERR_NOMEM;
            PMIX_WAKEUP_THREAD(&r->lock);
            return;
        }
        for (n = 0; n < r->nprocs_real; n++) {
            if (NULL != r->plist) {
                memcpy(&procs[n], &r->plist[n], sizeof(pmix_proc_t));
            } else {
                PMIX_LOAD_PROCID(&procs[n], r->pns, (pmix_rank_t) n);
            }
        }
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, procs,
                         (int32_t) r->nprocs_real, PMIX_PROC);
        PMIX_PROC_FREE(procs, r->nprocs_real);
    }
    /* the info count, then the info structs */
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &r->ninf, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && 0 < r->ninf_real) {
        PMIX_INFO_CREATE(dirs, r->ninf_real);
        if (NULL == dirs) {
            PMIX_DESTRUCT(&buf);
            r->status = PMIX_ERR_NOMEM;
            PMIX_WAKEUP_THREAD(&r->lock);
            return;
        }
        for (n = 0; n < r->ninf_real; n++) {
            if (0 == n && NULL != r->fakepart) {
                pmix_data_array_t *fp;

                PMIX_DATA_ARRAY_CREATE(fp, 1, PMIX_PROC);
                memcpy(fp->array, r->fakepart, sizeof(pmix_proc_t));
                PMIX_INFO_LOAD(&dirs[n], PMIX_LOCAL_PARTICIPANTS, fp, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_FREE(fp);
            } else if (0 == n && r->bare_contribution) {
                pmix_data_array_t *gi;
                uint32_t gv = 7;

                PMIX_DATA_ARRAY_CREATE(gi, 1, PMIX_INFO);
                PMIX_INFO_LOAD((pmix_info_t *) gi->array, "grput.value", &gv, PMIX_UINT32);
                PMIX_INFO_LOAD(&dirs[n], PMIX_GROUP_INFO, gi, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_FREE(gi);
            } else if (0 == n && NULL != r->contributor) {
                pmix_data_array_t *gi;
                pmix_info_t *gpi;
                uint32_t gv = 7;

                PMIX_DATA_ARRAY_CREATE(gi, 2, PMIX_INFO);
                gpi = (pmix_info_t *) gi->array;
                PMIX_INFO_LOAD(&gpi[0], PMIX_PROCID, r->contributor, PMIX_PROC);
                PMIX_INFO_LOAD(&gpi[1], "grput.value", &gv, PMIX_UINT32);
                PMIX_INFO_LOAD(&dirs[n], PMIX_GROUP_INFO, gi, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_FREE(gi);
            } else if (r->ids && (1 == n || 2 == n)) {
                uint32_t id = 4242;

                PMIX_INFO_LOAD(&dirs[n], (1 == n) ? PMIX_USERID : PMIX_GRPID, &id,
                               PMIX_UINT32);
            } else if (r->ids && 3 == n) {
                PMIX_INFO_LOAD(&dirs[n], PMIX_LOCAL_COLLECTIVE_STATUS, "mine", PMIX_STRING);
            } else if (0 < r->tmo && n == r->ninf_real - 1) {
                PMIX_INFO_LOAD(&dirs[n], PMIX_TIMEOUT, &r->tmo, PMIX_UINT32);
            } else if (NULL != r->addmbrs) {
                pmix_data_array_t *am;

                PMIX_DATA_ARRAY_CREATE(am, r->naddmbrs, PMIX_PROC);
                memcpy(am->array, r->addmbrs, r->naddmbrs * sizeof(pmix_proc_t));
                PMIX_INFO_LOAD(&dirs[n], PMIX_GROUP_ADD_MEMBERS, am, PMIX_DATA_ARRAY);
                PMIX_DATA_ARRAY_FREE(am);
                if (addmbrs_wrong) {
                    PMIX_INFO_DESTRUCT(&dirs[n]);
                    PMIX_INFO_LOAD(&dirs[n], PMIX_GROUP_ADD_MEMBERS, "these", PMIX_STRING);
                }
                if (addmbrs_nokey) {
                    PMIX_LOAD_KEY(dirs[n].key, "");
                }
            } else if (r->bootstrap) {
                PMIX_INFO_LOAD(&dirs[n], PMIX_GROUP_BOOTSTRAP, &nboot, PMIX_SIZE);
            } else {
                PMIX_INFO_LOAD(&dirs[n], PMIX_GROUP_FT_COLLECTIVE, &flag, PMIX_BOOL);
            }
        }
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, dirs,
                         (int32_t) r->ninf_real, PMIX_INFO);
        PMIX_INFO_FREE(dirs, r->ninf_real);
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
    cd->peer = (NULL != r->peer) ? r->peer : pmix_globals.mypeer;
    PMIX_RETAIN(cd->peer);
    cd->hdr.tag = 0;

    rc = pmix_server_group(cd, &buf, r->op);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_DESTRUCT(&buf);
    r->status = rc;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t drive_group(const char *grpid, const char *pns,
                                 size_t nprocs, size_t nprocs_real,
                                 size_t ninf, size_t ninf_real)
{
    grp_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.grpid = grpid;
    req.pns = pns;
    req.nprocs = nprocs;
    req.nprocs_real = nprocs_real;
    req.ninf = ninf;
    req.ninf_real = ninf_real;
    req.ids = next_ids;
    group_fired = false;
    PMIX_THREADSHIFT(&req, do_group);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

/* Drive a construct whose group info names `contributor` as its sender.
 * The caddy's peer is this server's own, so only its own name is the
 * sender's. */
static pmix_status_t drive_group_contrib(const char *grpid, const pmix_proc_t *contributor,
                                         bool bare)
{
    grp_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.grpid = grpid;
    req.pns = GRPUT_NSPACE;
    req.nprocs = 1;
    req.nprocs_real = 1;
    req.ninf = 1;
    req.ninf_real = 1;
    req.contributor = contributor;
    req.bare_contribution = bare;
    group_fired = false;
    PMIX_THREADSHIFT(&req, do_group);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

/* Drive one participant whose membership is given explicitly. */
/* The same, from the given peer - NULL for the server's own. Two calls are
 * two participants only when they come from two processes: the server
 * counts a process once, however many calls it makes */
static pmix_status_t drive_group_procs_as(const char *grpid,
                                          const pmix_proc_t *procs, size_t nprocs,
                                          bool bootstrap, pmix_peer_t *peer)
{
    grp_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.peer = peer;
    req.grpid = grpid;
    req.plist = procs;
    req.nprocs = nprocs;
    req.nprocs_real = nprocs;
    req.ninf = 1;
    req.ninf_real = 1;
    req.bootstrap = bootstrap;
    group_fired = false;
    PMIX_THREADSHIFT(&req, do_group);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

static pmix_status_t drive_group_procs(const char *grpid,
                                       const pmix_proc_t *procs, size_t nprocs,
                                       bool bootstrap)
{
    return drive_group_procs_as(grpid, procs, nprocs, bootstrap, NULL);
}

/* Drive one participant naming these procs, with a PMIX_TIMEOUT */
static pmix_status_t drive_group_tmo(const char *grpid, const pmix_proc_t *procs, size_t nprocs,
                                     uint32_t tmo)
{
    grp_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.grpid = grpid;
    req.plist = procs;
    req.nprocs = nprocs;
    req.nprocs_real = nprocs;
    req.ninf = 2;
    req.ninf_real = 2;
    req.tmo = tmo;
    group_fired = false;
    group_op = PMIX_GROUP_NONE;
    PMIX_THREADSHIFT(&req, do_group);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

/* Drive a construct or destruct naming these procs (none: NULL, 0), asked
 * by `peer` (NULL: the server's own) */
static pmix_status_t drive_op(pmix_group_operation_t op, const char *grpid,
                              const pmix_proc_t *procs, size_t nprocs, pmix_peer_t *peer)
{
    grp_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.op = op;
    req.grpid = grpid;
    req.plist = procs;
    req.nprocs = nprocs;
    req.nprocs_real = nprocs;
    req.peer = peer;
    group_fired = false;
    group_op = PMIX_GROUP_NONE;
    group_nprocs = 0;
    PMIX_THREADSHIFT(&req, do_group);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

static bool was_added(const pmix_proc_t *proc)
{
    size_t n;

    for (n = 0; n < group_nadd; n++) {
        if (0 == strcmp(group_add[n].nspace, proc->nspace) && group_add[n].rank == proc->rank) {
            return true;
        }
    }
    return false;
}

/* Drive an "add members" construct by `peer`: these leaders, adding these */
static pmix_status_t drive_addmembers(const char *grpid, const pmix_proc_t *procs,
                                      size_t nprocs, const pmix_proc_t *add, size_t nadd,
                                      pmix_peer_t *peer)
{
    grp_req_t req;
    pmix_status_t rc;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.op = PMIX_GROUP_CONSTRUCT;
    req.grpid = grpid;
    req.plist = procs;
    req.nprocs = nprocs;
    req.nprocs_real = nprocs;
    req.ninf = 1;
    req.ninf_real = 1;
    req.addmbrs = add;
    req.naddmbrs = nadd;
    req.peer = peer;
    group_fired = false;
    group_op = PMIX_GROUP_NONE;
    group_nprocs = 0;
    PMIX_THREADSHIFT(&req, do_group);
    PMIX_WAIT_THREAD(&req.lock);
    rc = req.status;
    PMIX_DESTRUCT_LOCK(&req.lock);
    return rc;
}

/* A peer for another process: a client of this server's namespace object,
 * so what it sends unpacks as the server's own does, but not the server -
 * which counts as a participant in anything it asks */
static pmix_peer_t *other_peer(const char *ns, pmix_rank_t rank)
{
    pmix_peer_t *peer = PMIX_NEW(pmix_peer_t);

    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->pname.nspace = strdup(ns);
    peer->info->pname.rank = rank;
    peer->nptr = pmix_globals.mypeer->nptr;
    PMIX_RETAIN(peer->nptr);
    peer->proc_type = pmix_globals.mypeer->proc_type;
    return peer;
}

/* A namespace known only as a dmodex reply leaves it: no local procs
 * registered, no clients - on the progress thread, where the list lives */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *ns;
} bare_ns_t;

static void do_bare_ns(int sd, short args, void *cbdata)
{
    bare_ns_t *b = (bare_ns_t *) cbdata;
    pmix_namespace_t *nptr = PMIX_NEW(pmix_namespace_t);

    (void) sd;
    (void) args;
    nptr->nspace = strdup(b->ns);
    pmix_list_append(&pmix_globals.nspaces, &nptr->super);
    PMIX_WAKEUP_THREAD(&b->lock);
}

static void add_bare_nspace(const char *ns)
{
    bare_ns_t b;

    PMIX_CONSTRUCT_LOCK(&b.lock);
    b.ns = ns;
    PMIX_THREADSHIFT(&b, do_bare_ns);
    PMIX_WAIT_THREAD(&b.lock);
    PMIX_DESTRUCT_LOCK(&b.lock);
}

/* The group records live on the progress thread */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *grpid;
    const pmix_proc_t *members;
    size_t nmembers;
    bool lookup;                /* only look the group up */
    pmix_status_t status;
    size_t held;                /* members recorded, after */
    bool has_first;             /* ...and whether the first given is one */
} rec_req_t;

static void do_record(int sd, short args, void *cbdata)
{
    rec_req_t *r = (rec_req_t *) cbdata;
    pmix_group_t *grp;
    size_t n;

    (void) sd;
    (void) args;
    if (!r->lookup && NULL != r->members) {
        r->status = pmix_server_grp_record(r->grpid, r->members, r->nmembers, SIZE_MAX,
                                           false, false);
    }
    grp = pmix_server_grp_find(r->grpid);
    r->held = (NULL == grp) ? 0 : grp->nmbrs;
    r->has_first = false;
    for (n = 0; NULL != grp && NULL != r->members && n < grp->nmbrs; n++) {
        if (0 == strcmp(grp->members[n].nspace, r->members[0].nspace) &&
            grp->members[n].rank == r->members[0].rank) {
            r->has_first = true;
        }
    }
    PMIX_WAKEUP_THREAD(&r->lock);
}

static pmix_status_t record_or_look(const char *grpid, const pmix_proc_t *members, size_t n,
                                    bool lookup, size_t *held, bool *has_first)
{
    rec_req_t req;

    memset(&req, 0, sizeof(req));
    PMIX_CONSTRUCT_LOCK(&req.lock);
    req.grpid = grpid;
    req.members = members;
    req.nmembers = n;
    req.lookup = lookup;
    PMIX_THREADSHIFT(&req, do_record);
    PMIX_WAIT_THREAD(&req.lock);
    PMIX_DESTRUCT_LOCK(&req.lock);
    if (NULL != held) {
        *held = req.held;
    }
    if (NULL != has_first) {
        *has_first = req.has_first;
    }
    return req.status;
}

/* record a group of these members */
static pmix_status_t record(const char *grpid, const pmix_proc_t *members, size_t n,
                            size_t *held, bool *has_first)
{
    return record_or_look(grpid, members, n, false, held, has_first);
}

/* how many members the group held under this ID has, and whether `first` is
 * one of them - recording nothing */
static size_t held_with(const char *grpid, const pmix_proc_t *first, bool *has_first)
{
    size_t held = 0;

    (void) record_or_look(grpid, first, (NULL == first) ? 0 : 1, true, &held, has_first);
    return held;
}

static size_t held_members(const char *grpid)
{
    return held_with(grpid, NULL, NULL);
}

/* Register a namespace with nlocal procs on this node, giving the job's
 * size as a host must */
static pmix_status_t register_nspace_sized(const char *ns, int nlocal, uint32_t size)
{
    pmix_nspace_t nspace;
    pmix_info_t info;
    pmix_status_t rc;

    PMIX_LOAD_NSPACE(nspace, ns);
    PMIX_INFO_LOAD(&info, PMIX_JOB_SIZE, &size, PMIX_UINT32);
    rc = PMIx_server_register_nspace(nspace, nlocal, &info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

/* A job of nlocal procs, all of them on this node - or, for nlocal 0, a
 * job of one proc placed elsewhere */
static pmix_status_t register_nspace_n(const char *ns, int nlocal)
{
    return register_nspace_sized(ns, nlocal, (0 < nlocal) ? (uint32_t) nlocal : 1);
}

/* A job of three procs, all on this node, with ranks 0, 2 and 3 - and
 * its clients */
static pmix_status_t register_nspace_holes(void)
{
    pmix_nspace_t nspace;
    pmix_info_t info[3];
    pmix_proc_t p;
    pmix_rank_t r[3] = {0, 2, 3};
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t size = 3;
    pmix_status_t rc;
    size_t n;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0,2,3", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &size, PMIX_UINT32);
    free(noderegex);
    free(ppnregex);
    PMIX_LOAD_NSPACE(nspace, GRPUT_HOLES);
    rc = PMIx_server_register_nspace(nspace, 3, info, 3, NULL, NULL);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    for (n = 0; PMIX_SUCCESS == rc && n < 3; n++) {
        PMIX_LOAD_PROCID(&p, GRPUT_HOLES, r[n]);
        rc = PMIx_server_register_client(&p, geteuid(), getegid(), NULL, NULL, NULL);
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            rc = PMIX_SUCCESS;
        }
    }
    return rc;
}

/* Register a namespace that places no procs on this node. That is enough
 * for check_definition_complete: it needs the namespace to be known and
 * its local count to be settled, and a count of zero settles it with
 * nothing to wait for. */
static pmix_status_t register_nspace(const char *ns)
{
    return register_nspace_n(ns, 0);
}

/* grpcbfunc thread-shifts, so let anything queued behind us run before we
 * look at grp_collectives. PMIx_Store_internal blocks on the progress
 * thread, so anything queued ahead of it has run by the time it returns. */
/* pmix_server_set_participants(), on the progress thread, where the
 * namespace list it reads lives */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *a, *b, *c;
    int failures;
} part_req_t;

static pmix_server_caddy_t *caller(pmix_list_t *l, pmix_peer_t *p)
{
    pmix_server_caddy_t *cd = PMIX_NEW(pmix_server_caddy_t);

    cd->peer = p;
    PMIX_RETAIN(p);
    pmix_list_append(l, &cd->super);
    return cd;
}

static const pmix_data_array_t *parts_of(pmix_info_t *info, size_t ninfo, size_t *at)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_LOCAL_PARTICIPANTS) &&
            PMIX_DATA_ARRAY == info[n].value.type) {
            *at = n;
            return info[n].value.data.darray;
        }
    }
    return NULL;
}

static void do_set_participants(int sd, short args, void *cbdata)
{
    part_req_t *r = (part_req_t *) cbdata;
    pmix_list_t l1, l2;
    pmix_list_t *cbs[2];
    pmix_info_t *info = NULL;
    size_t ninfo = 0, at = 0;
    const pmix_data_array_t *d;
    const pmix_proc_t *p;
    pmix_status_t rc, st = PMIX_SUCCESS;
    pmix_proc_t other;
    pmix_data_array_t fake;
    int f = 0;

    (void) sd;
    (void) args;
    PMIX_CONSTRUCT(&l1, pmix_list_t);
    PMIX_CONSTRUCT(&l2, pmix_list_t);

    /* one of GRPUT_TWO's two local procs - named itself */
    caller(&l1, r->b);
    cbs[0] = &l1;
    rc = pmix_server_set_participants(&info, &ninfo, cbs, 1);
    d = parts_of(info, ninfo, &at);
    p = (NULL != d) ? (const pmix_proc_t *) d->array : NULL;
    if (PMIX_SUCCESS != rc || NULL == d || 1 != d->size || PMIX_PROC != d->type ||
        !PMIX_CHECK_NSPACE(p[0].nspace, GRPUT_TWO) || 1 != p[0].rank) {
        fprintf(stdout, "  FAIL: one of a namespace's local procs is named by rank\n");
        ++f;
    } else {
        fprintf(stdout, "  PASS: one of a namespace's local procs is named by rank\n");
    }

    /* both of them, one of them twice, over two lists - the namespace once */
    caller(&l1, r->b);
    caller(&l2, r->a);
    cbs[1] = &l2;
    rc = pmix_server_set_participants(&info, &ninfo, cbs, 2);
    d = parts_of(info, ninfo, &at);
    p = (NULL != d) ? (const pmix_proc_t *) d->array : NULL;
    if (PMIX_SUCCESS != rc || NULL == d || 1 != d->size || 1 != ninfo ||
        !PMIX_CHECK_NSPACE(p[0].nspace, GRPUT_TWO) || PMIX_RANK_LOCAL_PEERS != p[0].rank) {
        fprintf(stdout, "  FAIL: all of a namespace's local procs, a repeat among them, "
                        "are its PMIX_RANK_LOCAL_PEERS - and replace the earlier list\n");
        ++f;
    } else {
        fprintf(stdout, "  PASS: all of a namespace's local procs, a repeat among them, "
                        "are its PMIX_RANK_LOCAL_PEERS - and replace the earlier list\n");
    }
    PMIX_INFO_FREE(info, ninfo);
    info = NULL;
    ninfo = 0;

    /* a proc of another namespace too, after a trailing status: sorted, by
     * namespace, and the status stays last */
    caller(&l2, r->c);
    PMIX_INFO_CREATE(info, 2);
    ninfo = 2;
    PMIX_INFO_LOAD(&info[0], PMIX_TIMEOUT, &ninfo, PMIX_SIZE);
    PMIX_INFO_LOAD(&info[1], PMIX_LOCAL_COLLECTIVE_STATUS, &st, PMIX_STATUS);
    rc = pmix_server_set_participants(&info, &ninfo, cbs, 2);
    d = parts_of(info, ninfo, &at);
    p = (NULL != d) ? (const pmix_proc_t *) d->array : NULL;
    if (PMIX_SUCCESS != rc || NULL == d || 2 != d->size || 3 != ninfo || 1 != at ||
        !PMIX_CHECK_KEY(&info[2], PMIX_LOCAL_COLLECTIVE_STATUS) ||
        !PMIX_CHECK_KEY(&info[0], PMIX_TIMEOUT) ||
        0 <= pmix_util_compare_proc(&p[0], &p[1])) {
        fprintf(stdout, "  FAIL: two namespaces are given sorted, ahead of a trailing status\n");
        ++f;
    } else {
        fprintf(stdout, "  PASS: two namespaces are given sorted, ahead of a trailing status\n");
    }
    PMIX_INFO_FREE(info, ninfo);

    /* one a caller supplied is replaced in place */
    PMIX_LOAD_PROCID(&other, "grput.someone-else", 3);
    fake.type = PMIX_PROC;
    fake.array = &other;
    fake.size = 1;
    PMIX_INFO_CREATE(info, 1);
    ninfo = 1;
    PMIX_INFO_LOAD(&info[0], PMIX_LOCAL_PARTICIPANTS, &fake, PMIX_DATA_ARRAY);
    PMIX_LIST_DESTRUCT(&l2);
    PMIX_CONSTRUCT(&l2, pmix_list_t);
    rc = pmix_server_set_participants(&info, &ninfo, cbs, 1);
    d = parts_of(info, ninfo, &at);
    p = (NULL != d) ? (const pmix_proc_t *) d->array : NULL;
    if (PMIX_SUCCESS != rc || 1 != ninfo || NULL == d || 1 != d->size ||
        !PMIX_CHECK_NSPACE(p[0].nspace, GRPUT_TWO)) {
        fprintf(stdout, "  FAIL: a list already there is replaced in place\n");
        ++f;
    } else {
        fprintf(stdout, "  PASS: a list already there is replaced in place\n");
    }
    PMIX_INFO_FREE(info, ninfo);
    info = NULL;
    ninfo = 0;

    /* nobody - an empty list, which says no local proc took part */
    cbs[0] = &l2;
    rc = pmix_server_set_participants(&info, &ninfo, cbs, 1);
    d = parts_of(info, ninfo, &at);
    if (PMIX_SUCCESS != rc || 1 != ninfo || NULL == d || 0 != d->size) {
        fprintf(stdout, "  FAIL: no callers is an empty list\n");
        ++f;
    } else {
        fprintf(stdout, "  PASS: no callers is an empty list\n");
    }
    PMIX_INFO_FREE(info, ninfo);

    PMIX_LIST_DESTRUCT(&l1);
    PMIX_LIST_DESTRUCT(&l2);
    r->failures = f;
    PMIX_WAKEUP_THREAD(&r->lock);
}

static void test_set_participants(pmix_peer_t *a, pmix_peer_t *b)
{
    part_req_t r;

    memset(&r, 0, sizeof(r));
    PMIX_CONSTRUCT_LOCK(&r.lock);
    r.a = a;
    r.b = b;
    r.c = other_peer(GRPUT_NSPACE, 0);
    PMIX_THREADSHIFT(&r, do_set_participants);
    PMIX_WAIT_THREAD(&r.lock);
    PMIX_DESTRUCT_LOCK(&r.lock);
    PMIX_RELEASE(r.c);
    nfail += r.failures;
    npass += 5 - r.failures;
}

static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "server-group-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

static bool nothing_parked(void)
{
    progress_barrier();
    return (0 == pmix_list_get_size(&pmix_server_globals.grp_collectives));
}

static size_t parked(void)
{
    progress_barrier();
    return pmix_list_get_size(&pmix_server_globals.grp_collectives);
}

/* --- a member that is lost and comes back ---------------------------
 *
 * A member of a job registered with three local clients, on that job's own
 * rank entry - so that losing it (its socket closes and the server reads
 * the close) and bringing it back (pmix_server_rank_returned, as the
 * connection handler does when the host's restarted process connects)
 * act on the state the block is counted from. */
#define GRPRET_NSPACE "grpret.ns"
#define GRPRET_LATE   "grpret.late"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *ns; // NULL: GRPRET_NSPACE
    pmix_rank_t rank;
    int sd;
    bool returning;
    bool reap;
    pmix_peer_t *peer;
    bool result;
} member_t;

static pmix_namespace_t *find_ret_ns(const char *name)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, (NULL == name) ? GRPRET_NSPACE : name)) {
            return ns;
        }
    }
    return NULL;
}

static void do_member(int sd, short args, void *cbdata)
{
    member_t *m = (member_t *) cbdata;
    pmix_namespace_t *nptr = find_ret_ns(m->ns);
    pmix_rank_info_t *info, *found = NULL;
    pmix_peer_t *p;

    (void) sd;
    (void) args;
    m->result = false;
    if (m->reap) {
        m->result = pmix_ptl_base_reap_if_closed(m->peer);
        PMIX_WAKEUP_THREAD(&m->lock);
        return;
    }
    m->peer = NULL;
    if (NULL != nptr) {
        PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
            if (info->pname.rank == m->rank) {
                found = info;
                break;
            }
        }
    }
    if (NULL == found) {
        PMIX_WAKEUP_THREAD(&m->lock);
        return;
    }
    if (NULL == nptr->compat.bfrops) {
        memcpy(&nptr->compat, &pmix_globals.mypeer->nptr->compat, sizeof(pmix_personality_t));
    }
    p = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    p->nptr = nptr;
    PMIX_RETAIN(found);
    p->info = found;
    memcpy(&p->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    p->sd = m->sd;
    p->index = pmix_pointer_array_add(&pmix_server_globals.clients, p);
    found->peerid = p->index;
    found->proc_cnt = 1;
    if (m->returning) {
        pmix_server_rank_returned(nptr, found);
    }
    m->peer = p;
    PMIX_WAKEUP_THREAD(&m->lock);
}

static void run_member(member_t *m)
{
    PMIX_CONSTRUCT_LOCK(&m->lock);
    PMIX_THREADSHIFT(m, do_member);
    PMIX_WAIT_THREAD(&m->lock);
    PMIX_DESTRUCT_LOCK(&m->lock);
}

/* a connected member of namespace ns (NULL: GRPRET_NSPACE) */
static pmix_peer_t *member_of(const char *ns, pmix_rank_t rank, int *other, bool returning);

/* a connected member - with a socket whose other end is in *other, so it
 * can be lost, when other is non-NULL - or one that is coming back */
static pmix_peer_t *member(pmix_rank_t rank, int *other, bool returning)
{
    return member_of(NULL, rank, other, returning);
}

static pmix_peer_t *member_of(const char *ns, pmix_rank_t rank, int *other, bool returning)
{
    member_t m;
    int sv[2] = {-1, -1};

    memset(&m, 0, sizeof(m));
    m.ns = ns;
    if (NULL != other) {
        if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
            return NULL;
        }
        *other = sv[1];
    }
    m.rank = rank;
    m.sd = sv[0];
    m.returning = returning;
    run_member(&m);
    return m.peer;
}

/* close the far end of a member's socket and have the server notice */
static bool lose(pmix_peer_t *peer, int other)
{
    member_t m;

    memset(&m, 0, sizeof(m));
    close(other);
    m.reap = true;
    m.peer = peer;
    run_member(&m);
    return m.result;
}

/* a construct over the job's three ranks, asked by peer */
static pmix_status_t construct_by(const char *grpid, pmix_peer_t *peer)
{
    pmix_proc_t mbrs[3];
    pmix_rank_t r;

    for (r = 0; r < 3; r++) {
        PMIX_LOAD_PROCID(&mbrs[r], GRPRET_NSPACE, r);
    }
    return drive_op(PMIX_GROUP_CONSTRUCT, grpid, mbrs, 3, peer);
}

/* A member lost and then back - the host restarted its process - must be
 * counted once by a block, whichever way it stands with that block. In
 * each case the returned member calls BEFORE some member still alive, which
 * is when an unfixed library hands the block to the host short of one call:
 * its call stood in for the live member's, and the host was told the group
 * was assembled while one of its members had not yet asked to join. */
static void test_returning_member(void)
{
    pmix_peer_t *r0, *r1, *r2;
    pmix_proc_t p;
    pmix_rank_t r;
    pmix_status_t rc;
    int far;
    size_t baseline;

    if (PMIX_SUCCESS != register_nspace_n(GRPRET_NSPACE, 3)) {
        report("returning member: the job registers", 0);
        return;
    }
    for (r = 0; r < 3; r++) {
        PMIX_LOAD_PROCID(&p, GRPRET_NSPACE, r);
        (void) PMIx_server_register_client(&p, geteuid(), getegid(), NULL, NULL, NULL);
    }
    progress_barrier();
    baseline = pmix_list_get_size(&pmix_server_globals.grp_collectives);
    r0 = member(0, NULL, false);
    r1 = member(1, NULL, false);

    /* left out: rank 2 is gone when the block is counted, and back by the
     * time it calls */
    r2 = member(2, &far, false);
    report("returning member: rank 2 is lost", NULL != r2 && lose(r2, far));
    rc = construct_by("grpret.excluded", r0);
    report("left out: the first call parks", PMIX_SUCCESS == rc && !group_fired);
    r2 = member(2, NULL, true);
    rc = construct_by("grpret.excluded", r2);
    report("left out: the returned member's call does not stand in for another's",
           PMIX_SUCCESS == rc && !group_fired);
    rc = construct_by("grpret.excluded", r1);
    report("left out: the block goes to the host once every member has called",
           PMIX_SUCCESS == rc && group_fired);
    progress_barrier();
    report("left out: nothing is parked",
           baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));

    /* departed: rank 2 is lost while the block waits, and comes back */
    r2 = member(2, &far, false);
    rc = construct_by("grpret.departed", r0);
    report("departed: the first call parks", PMIX_SUCCESS == rc && !group_fired);
    report("departed: rank 2 is lost while the block waits", lose(r2, far));
    r2 = member(2, NULL, true);
    rc = construct_by("grpret.departed", r2);
    report("departed: the returned member is not counted as departed and as called",
           PMIX_SUCCESS == rc && !group_fired);
    rc = construct_by("grpret.departed", r1);
    report("departed: the block goes to the host once every member has called",
           PMIX_SUCCESS == rc && group_fired);
    progress_barrier();
    report("departed: nothing is parked",
           baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));

    /* called twice: rank 0 calls, its connection is lost, and it calls
     * again once back */
    r0 = member(0, &far, false);
    rc = construct_by("grpret.twice", r0);
    report("twice: the first call parks", PMIX_SUCCESS == rc && !group_fired);
    report("twice: the caller's connection is lost", lose(r0, far));
    r0 = member(0, NULL, true);
    rc = construct_by("grpret.twice", r0);
    report("twice: its second call parks", PMIX_SUCCESS == rc && !group_fired);
    rc = construct_by("grpret.twice", r1);
    report("twice: one process is counted once, so rank 2 is still awaited",
           PMIX_SUCCESS == rc && !group_fired);
    rc = construct_by("grpret.twice", r2);
    report("twice: the block goes to the host once every member has called",
           PMIX_SUCCESS == rc && group_fired);
    progress_barrier();
    report("twice: nothing is parked",
           baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));

    /* lost before the count: rank 0 calls while the definition cannot be
     * settled - the membership names a job not registered yet - and is
     * lost before it is. The count then leaves rank 0 out, but its call is
     * still on the block, so it is counted in: left out, it stood in for a
     * member that had not called, and the block went to the host on
     * rank 1's call without rank 2's */
    {
        pmix_proc_t mbrs[4];

        for (r = 0; r < 3; r++) {
            PMIX_LOAD_PROCID(&mbrs[r], GRPRET_NSPACE, r);
        }
        PMIX_LOAD_PROCID(&mbrs[3], GRPRET_LATE, PMIX_RANK_WILDCARD);
        r0 = member(0, &far, false);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpret.lostfirst", mbrs, 4, r0);
        report("lost before count: the first call parks", PMIX_SUCCESS == rc && !group_fired);
        report("lost before count: the caller's connection is lost", lose(r0, far));
        rc = register_nspace(GRPRET_LATE);
        progress_barrier();
        report("lost before count: settling the definition does not complete it",
               PMIX_SUCCESS == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpret.lostfirst", mbrs, 4, r1);
        report("lost before count: the lost member's call does not stand in for another's",
               PMIX_SUCCESS == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpret.lostfirst", mbrs, 4, r2);
        report("lost before count: the block goes to the host once every member has called",
               PMIX_SUCCESS == rc && group_fired);
        progress_barrier();
        report("lost before count: nothing is parked",
               baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
    }
}

/* --- a job that has ended --------------------------------------------
 *
 * A construct naming a job the host has deregistered. The job has no
 * process here and will have none, so the call goes to the host, which can
 * answer it. One naming a job the server has not been told of yet waits
 * for it to be registered, as the cases above check. */
#define GRPEND_NSPACE "grpend.ns"
#define GRPEND_OVER   "grpend.over"
#define GRPEND_WAIT   "grpend.wait"
#define GRPEND_CALLED "grpend.called"
#define GRPEND_LATE   "grpend.late"
#define GRPEND_LATE2  "grpend.late2"
/* PMIX_SERVER_MAX_ENDED in pmix_server_registration.c */
#define GRPEND_MAX    256

static void end_job(const char *ns)
{
    pmix_nspace_t nspace;

    PMIX_LOAD_NSPACE(nspace, ns);
    PMIx_server_deregister_nspace(nspace, NULL, NULL);
}

static void test_ended_job(void)
{
    pmix_peer_t *r0, *r1, *c0;
    pmix_proc_t mbrs[3];
    pmix_status_t rc;
    pmix_rank_t r;
    size_t baseline;
    char ns[64];
    int n;

    if (PMIX_SUCCESS != register_nspace_n(GRPEND_NSPACE, 2) ||
        PMIX_SUCCESS != register_nspace(GRPEND_OVER) ||
        PMIX_SUCCESS != register_nspace_n(GRPEND_CALLED, 1)) {
        report("ended job: the jobs register", 0);
        return;
    }
    for (r = 0; r < 2; r++) {
        PMIX_LOAD_PROCID(&mbrs[0], GRPEND_NSPACE, r);
        rc = PMIx_server_register_client(&mbrs[0], geteuid(), getegid(), NULL, NULL, NULL);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            report("ended job: the clients register", 0);
            return;
        }
    }
    PMIX_LOAD_PROCID(&mbrs[0], GRPEND_CALLED, 0);
    rc = PMIx_server_register_client(&mbrs[0], geteuid(), getegid(), NULL, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        report("ended job: the third client registers", 0);
        return;
    }
    r0 = member_of(GRPEND_NSPACE, 0, NULL, false);
    r1 = member_of(GRPEND_NSPACE, 1, NULL, false);
    c0 = member_of(GRPEND_CALLED, 0, NULL, false);
    if (NULL == r0 || NULL == r1 || NULL == c0) {
        report("ended job: the members connect", 0);
        return;
    }
    baseline = parked();

    /* over before the call */
    end_job(GRPEND_OVER);
    PMIX_LOAD_PROCID(&mbrs[0], GRPEND_NSPACE, 0);
    PMIX_LOAD_PROCID(&mbrs[1], GRPEND_OVER, PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-over", mbrs, 2, r0);
    report("ended job: a call naming it goes to the host", PMIX_SUCCESS == rc && group_fired);
    report("ended job: ...with the membership it was given", group_fired && 2 == group_nprocs);
    report("ended job: ...and nothing is parked", baseline == parked());

    /* the live members are still waited for */
    PMIX_LOAD_PROCID(&mbrs[0], GRPEND_NSPACE, PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-live", mbrs, 2, r0);
    report("ended job: the live members are waited for", PMIX_SUCCESS == rc && !group_fired);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-live", mbrs, 2, r1);
    report("ended job: ...and complete the block", PMIX_SUCCESS == rc && group_fired);
    report("ended job: ...leaving nothing parked", baseline == parked());

    /* over while the block waits to be told of it */
    PMIX_LOAD_PROCID(&mbrs[0], GRPEND_NSPACE, 0);
    PMIX_LOAD_PROCID(&mbrs[1], GRPEND_WAIT, PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-wait", mbrs, 2, r0);
    report("ended job: a call naming a job not heard of waits",
           PMIX_SUCCESS == rc && !group_fired);
    end_job(GRPEND_WAIT);
    progress_barrier();
    report("ended job: ...and goes to the host when that job ends", group_fired);
    report("ended job: ...leaving nothing parked", baseline == parked());

    /* One of its procs has called, and it ends before the block is
     * counted. That call stays on the block, so it is counted: left out,
     * it would stand in for rank 1's */
    PMIX_LOAD_PROCID(&mbrs[0], GRPEND_NSPACE, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&mbrs[1], GRPEND_CALLED, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&mbrs[2], GRPEND_LATE, PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-called", mbrs, 3, r0);
    report("ended job: a live member's call parks", PMIX_SUCCESS == rc && !group_fired);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-called", mbrs, 3, c0);
    report("ended job: its own proc's call parks", PMIX_SUCCESS == rc && !group_fired);
    end_job(GRPEND_CALLED);
    progress_barrier();
    report("ended job: its end does not settle a block waiting for another job", !group_fired);
    rc = register_nspace(GRPEND_LATE);
    progress_barrier();
    report("ended job: its proc's call does not stand in for a live member's",
           PMIX_SUCCESS == rc && !group_fired);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-called", mbrs, 3, r1);
    report("ended job: ...whose call completes the block", PMIX_SUCCESS == rc && group_fired);
    report("ended job: ...leaving nothing parked", baseline == parked());

    /* a new job under the name of one that ended, in a group with another
     * that ended: its member is a live one, and is counted as that only.
     * A job not heard of keeps the block from being counted until the
     * member's call is on it */
    PMIX_LOAD_PROCID(&mbrs[0], GRPEND_CALLED, 0);
    rc = register_nspace_n(GRPEND_CALLED, 1);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_server_register_client(&mbrs[0], geteuid(), getegid(), NULL, NULL, NULL);
    }
    c0 = member_of(GRPEND_CALLED, 0, NULL, false);
    if ((PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) || NULL == c0) {
        report("ended job: a new job takes the name", 0);
        return;
    }
    PMIX_LOAD_PROCID(&mbrs[1], GRPEND_OVER, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&mbrs[2], GRPEND_LATE2, PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-reused", mbrs, 3, c0);
    report("ended job: a member of a new job of that name parks", PMIX_SUCCESS == rc && !group_fired);
    rc = register_nspace(GRPEND_LATE2);
    progress_barrier();
    report("ended job: ...and is counted once when the block is", PMIX_SUCCESS == rc && group_fired);
    report("ended job: ...leaving nothing parked", baseline == parked());

    /* the name used again: a client of the new job is registered before
     * the job is, so the job is known but not yet counted */
    PMIX_LOAD_PROCID(&mbrs[1], GRPEND_OVER, 0);
    rc = PMIx_server_register_client(&mbrs[1], geteuid(), getegid(), NULL, NULL, NULL);
    PMIX_LOAD_PROCID(&mbrs[0], GRPEND_NSPACE, 0);
    PMIX_LOAD_PROCID(&mbrs[1], GRPEND_OVER, PMIX_RANK_WILDCARD);
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-again", mbrs, 2, r0);
    }
    report("ended job: a new job of that name is waited for", PMIX_SUCCESS == rc && !group_fired);
    rc = register_nspace_n(GRPEND_OVER, 1);
    progress_barrier();
    report("ended job: ...and so is its member", PMIX_SUCCESS == rc && !group_fired);
    end_job(GRPEND_OVER);
    progress_barrier();
    report("ended job: ...until it ends too", group_fired);
    report("ended job: ...leaving nothing parked", baseline == parked());

    /* only so many are remembered, the oldest forgotten first. A call
     * naming a forgotten one waits, as for any job not heard of */
    for (n = 0; n < GRPEND_MAX; n++) {
        snprintf(ns, sizeof(ns), "grpend.n%d", n);
        end_job(ns);
    }
    PMIX_LOAD_PROCID(&mbrs[1], "grpend.n0", PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-kept", mbrs, 2, r0);
    report("ended job: the oldest one kept is remembered", PMIX_SUCCESS == rc && group_fired);
    PMIX_LOAD_PROCID(&mbrs[1], GRPEND_OVER, PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpend.g-dropped", mbrs, 2, r0);
    report("ended job: one before it is not", PMIX_SUCCESS == rc && !group_fired);
    end_job(GRPEND_OVER);
    report("ended job: nothing is parked at the end", baseline == parked());
}

/* --- calls nobody is left to answer ---------------------------------
 *
 * A construct over a job's three ranks waits for all three. Its block is
 * let go of once none of those that called is still connected, and one
 * connection may have only so many calls waiting. */
#define GRPGONE_NSPACE "grpgone.ns"
/* PMIX_SERVER_MAX_GROUP_CALLS in pmix_server_group.c */
#define GRPGONE_MAX    1024

static void test_callers_gone(void)
{
    pmix_peer_t *r0, *r1, *r2, *old;
    pmix_proc_t mbrs[3];
    pmix_rank_t r;
    pmix_status_t rc;
    char id[64];
    int far0, far1, n;
    size_t baseline;
    int32_t refs;

    if (PMIX_SUCCESS != register_nspace_n(GRPGONE_NSPACE, 3)) {
        report("callers gone: the job registers", 0);
        return;
    }
    for (r = 0; r < 3; r++) {
        PMIX_LOAD_PROCID(&mbrs[r], GRPGONE_NSPACE, r);
        (void) PMIx_server_register_client(&mbrs[r], geteuid(), getegid(), NULL, NULL, NULL);
    }
    baseline = parked();
    r2 = member_of(GRPGONE_NSPACE, 2, NULL, false);

    /* the only caller is lost */
    r0 = member_of(GRPGONE_NSPACE, 0, &far0, false);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.lost", mbrs, 3, r0);
    report("callers gone: a call parks",
           PMIX_SUCCESS == rc && !group_fired && baseline + 1 == parked());
    report("callers gone: the only caller is lost, and nothing is parked",
           lose(r0, far0) && baseline == parked());

    /* the only caller finalizes, its call unanswered */
    r0 = member_of(GRPGONE_NSPACE, 0, &far0, true);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.fini", mbrs, 3, r0);
    report("callers gone: a call parks before its caller finalizes",
           PMIX_SUCCESS == rc && baseline + 1 == parked());
    r0->finalized = true;
    report("callers gone: the only caller finalized, and nothing is parked",
           lose(r0, far0) && baseline == parked());

    /* one of two callers is lost: its call stands while the other is here,
     * and calling again over and over leaves only its last call */
    r1 = member_of(GRPGONE_NSPACE, 1, &far1, false);
    r0 = member_of(GRPGONE_NSPACE, 0, &far0, false);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.two", mbrs, 3, r1);
    if (PMIX_SUCCESS == rc) {
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.two", mbrs, 3, r0);
    }
    old = r0;
    PMIX_RETAIN(old);
    report("callers gone: one of two callers is lost, and the block stands",
           PMIX_SUCCESS == rc && lose(r0, far0) && baseline + 1 == parked());
    refs = old->super.obj_reference_count;
    r0 = member_of(GRPGONE_NSPACE, 0, NULL, true);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.two", mbrs, 3, r0);
    report("callers gone: its next call takes the place of the one it lost",
           PMIX_SUCCESS == rc && !group_fired && refs - 1 == old->super.obj_reference_count);
    PMIX_RELEASE(old);
    /* one entry, PMIX_RANK_LOCAL_PEERS, stands for a job's every local proc */
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.two", mbrs, 3, r2);
    report("callers gone: the block goes to the host with all three, and nothing is parked",
           PMIX_SUCCESS == rc && group_fired && 1 == group_npart &&
           PMIX_RANK_LOCAL_PEERS == group_part[0].rank && baseline == parked());

    /* lost, and never back: the call it made is still counted */
    r0 = member_of(GRPGONE_NSPACE, 0, &far0, false);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.stands", mbrs, 3, r1);
    if (PMIX_SUCCESS == rc) {
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.stands", mbrs, 3, r0);
    }
    if (PMIX_SUCCESS == rc && lose(r0, far0)) {
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.stands", mbrs, 3, r2);
    }
    report("callers gone: a lost caller's call stands while another waits",
           PMIX_SUCCESS == rc && group_fired && 3 == group_npart && baseline == parked());

    /* the most calls one connection may have waiting */
    r0 = member_of(GRPGONE_NSPACE, 0, &far0, true);
    for (n = 0; n < GRPGONE_MAX; n++) {
        snprintf(id, sizeof(id), "grpgone.many.%d", n);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, id, mbrs, 3, r0);
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    report("call limit: a connection may have as many calls waiting as the limit",
           GRPGONE_MAX == n && baseline + GRPGONE_MAX == parked());
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.over", mbrs, 3, r0);
    report("call limit: one more is refused",
           PMIX_ERR_OUT_OF_RESOURCE == rc && baseline + GRPGONE_MAX == parked());
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpgone.other", mbrs, 3, r1);
    report("call limit: another connection's call is taken",
           PMIX_SUCCESS == rc && baseline + GRPGONE_MAX + 1 == parked());
    report("call limit: once it is gone, only the other's call is parked",
           lose(r0, far0) && baseline + 1 == parked());
    report("call limit: and once that is gone, nothing is", lose(r1, far1) && baseline == parked());
}

/* --- room an update drops -------------------------------------------
 *
 * A job registered with three local clients, two of them registered. A
 * construct over the whole job is counted at three, so it waits for the
 * third. An update that moves the third elsewhere - a count of two here -
 * means it is not coming: the block must stop waiting for it, and with
 * both members already called, go to the host. An unfixed library kept
 * the count of three and the block parked until its members gave up. */
#define GRPDROP_NSPACE "grpdrop.ns"

static void test_dropped_room(void)
{
    pmix_peer_t *r0, *r1;
    pmix_proc_t p, wild;
    pmix_info_t upd;
    pmix_nspace_t ns;
    pmix_status_t rc;
    size_t baseline;
    bool flag = true;
    pmix_rank_t r;

    if (PMIX_SUCCESS != register_nspace_n(GRPDROP_NSPACE, 3)) {
        report("dropped room: the job registers", 0);
        return;
    }
    for (r = 0; r < 2; r++) {
        PMIX_LOAD_PROCID(&p, GRPDROP_NSPACE, r);
        (void) PMIx_server_register_client(&p, geteuid(), getegid(), NULL, NULL, NULL);
    }
    progress_barrier();
    baseline = pmix_list_get_size(&pmix_server_globals.grp_collectives);
    r0 = member_of(GRPDROP_NSPACE, 0, NULL, false);
    r1 = member_of(GRPDROP_NSPACE, 1, NULL, false);
    PMIX_LOAD_PROCID(&wild, GRPDROP_NSPACE, PMIX_RANK_WILDCARD);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpdrop.grp", &wild, 1, r0);
    report("dropped room: the first call parks", PMIX_SUCCESS == rc && !group_fired);
    rc = drive_op(PMIX_GROUP_CONSTRUCT, "grpdrop.grp", &wild, 1, r1);
    report("dropped room: the second call parks - the third rank is expected",
           PMIX_SUCCESS == rc && !group_fired);

    PMIX_LOAD_NSPACE(ns, GRPDROP_NSPACE);
    PMIX_INFO_LOAD(&upd, PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    group_fired = false;
    rc = PMIx_server_register_nspace(ns, 2, &upd, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&upd);
    progress_barrier();
    report("dropped room: an update counting 2 here sends the block to the host",
           (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) && group_fired);
    report("dropped room: nothing is parked",
           baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_proc_t twoprocs[2], bootproc;
    pmix_peer_t *two0 = NULL, *two1 = NULL;   /* GRPUT_TWO's two local procs */
    size_t baseline;
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_group: server-side group handler unit tests\n");

    mymodule.group = stub_group;

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* --- an empty group id --- *
     * The string unpacker spells "zero length" as a NULL pointer and
     * reports success, and every use of the id below is a bare strcmp or
     * strdup against it - get_tracker searches grp_collectives with one
     * and then strdups it into the new block. So PMIx_Group_construct("")
     * from any local client took the server's progress thread down, and
     * with it every client on this node. The client library screens a
     * NULL pointer, which an empty string is not. Against an unfixed
     * library this case does not fail, it segfaults. */
    rc = drive_group(NULL, GRPUT_NSPACE, 1, 1, 0, 0);
    report("group rejects an empty group id", PMIX_ERR_BAD_PARAM == rc);
    report("empty group id parks nothing", nothing_parked());
    report("empty group id never reached the host", !group_fired);

    /* --- counts that cannot survive the round trip --- *
     * The status slot is seeded at info[ninf] before anything is unpacked
     * into the array, so a count near SIZE_MAX wraps "ninf + 1" to zero -
     * for which PMIx_Info_create answers NULL - and the seed is written at
     * info[SIZE_MAX]. The proc count is the mirror image: it sizes an
     * allocation and is the size_t, not the int32_t the unpack consumed,
     * that the memcpy in get_tracker walks. */
    rc = drive_group("grput.badninfo", GRPUT_NSPACE, 1, 1, SIZE_MAX, 0);
    report("group rejects an info count of SIZE_MAX", PMIX_ERR_BAD_PARAM == rc);
    report("SIZE_MAX info count parks nothing", nothing_parked());

    rc = drive_group("grput.truncninfo", GRPUT_NSPACE, 1, 1, (size_t) 0x80000000ULL, 0);
    report("group rejects an info count that truncates negative",
           PMIX_ERR_BAD_PARAM == rc);

    rc = drive_group("grput.badnprocs", GRPUT_NSPACE, (size_t) 1 << 40, 1, 0, 0);
    report("group rejects an oversized proc count", PMIX_ERR_BAD_PARAM == rc);
    report("oversized proc count parks nothing", nothing_parked());


    /* --- an array shorter than the count that introduced it --- *
     * The unpack used to report SUCCESS when it found fewer elements than
     * the count promised, writing back how many it found. Unchecked, the
     * trailing procs stayed as PMIX_PROC_CREATE left them, and an empty
     * nspace is what PMIX_CHECK_NSPACE reads as a WILDCARD: those phantom
     * participants were copied into the tracker, counted against
     * namespaces that do not exist, and sent to the host as members of the
     * group. The info array is the same shape one field along. The unpack
     * now refuses a count that differs from the one packed. */
    rc = drive_group("grput.shortprocs", GRPUT_NSPACE, 3, 1, 0, 0);
    report("group rejects a proc array shorter than its count",
           PMIX_ERR_UNPACK_FAILURE == rc);
    report("a short proc array parks nothing", nothing_parked());

    rc = drive_group("grput.shortinfo", GRPUT_NSPACE, 1, 1, 3, 1);
    report("group rejects an info array shorter than its count",
           PMIX_ERR_UNPACK_FAILURE == rc);
    report("a short info array parks nothing", nothing_parked());

    /* --- a well-formed construct --- *
     * The participant namespace is registered with no local procs, so
     * check_definition_complete has nothing to wait for and the block
     * completes on this single contribution and goes up to the host. */
    rc = register_nspace(GRPUT_NSPACE);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "register_nspace failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }
    rc = drive_group("grput.good", GRPUT_NSPACE, 1, 1, 1, 1);
    report("well-formed construct is accepted", PMIX_SUCCESS == rc);
    report("well-formed construct reached the host", group_fired);
    report("the host was given the group id we sent",
           NULL != group_id && 0 == strcmp("grput.good", group_id));
    /* the directive, the participants, then the status - see
     * pmix_server_set_participants() */
    report("the host was given the seeded status slot last",
           3 == group_ninfo && group_status_last);
    /* the one caller, by name: its namespace has local procs it is not */
    report("the host was told who took part - the one caller",
           group_part_seen && 1 == group_npart &&
               PMIX_CHECK_PROCID(&group_part[0], &pmix_globals.myid));
    /* the host declined, so the handler answered every participant and
     * tore the block down - nothing may be left waiting */
    report("a refused construct parks nothing", nothing_parked());

    /* --- a caller's own participant list --- *
     * the list is the server's to give: one a caller sends naming someone
     * else is replaced by the caller itself */
    {
        grp_req_t req;
        pmix_proc_t other;

        PMIX_LOAD_PROCID(&other, "grput.someone-else", 3);
        memset(&req, 0, sizeof(req));
        PMIX_CONSTRUCT_LOCK(&req.lock);
        req.grpid = "grput.fakepart";
        req.pns = GRPUT_NSPACE;
        req.nprocs = 1;
        req.nprocs_real = 1;
        req.ninf = 1;
        req.ninf_real = 1;
        req.fakepart = &other;
        group_fired = false;
        PMIX_THREADSHIFT(&req, do_group);
        PMIX_WAIT_THREAD(&req.lock);
        rc = req.status;
        PMIX_DESTRUCT_LOCK(&req.lock);
    }
    report("a construct carrying its own participant list is accepted", PMIX_SUCCESS == rc);
    report("...and the host is given the server's list, not the caller's",
           group_fired && group_part_seen && 1 == group_npart &&
               PMIX_CHECK_PROCID(&group_part[0], &pmix_globals.myid));
    report("...in place of the caller's, not beside it", 2 == group_ninfo && group_status_last);

    /* --- a group operation names no requester --- *
     * it is made for all of its members, so a PMIX_USERID or PMIX_GRPID
     * a member sends is not passed up */
    group_has_id = true;
    next_ids = true;
    rc = drive_group("grput.ids", GRPUT_NSPACE, 1, 1, 4, 4);
    next_ids = false;
    report("a construct carrying an identity reached the host",
           PMIX_SUCCESS == rc && group_fired);
    report("the member's PMIX_USERID and PMIX_GRPID are not passed up", !group_has_id);
    report("nor its PMIX_LOCAL_COLLECTIVE_STATUS, only the server's", 1 == group_nstatus);
    report("the rest of its directives and the status slot are",
           3 == group_ninfo && group_status_last);
    report("and it parks nothing", nothing_parked());

    /* --- group info is the sender's own --- *
     * Every member stores a contribution's values under the proc its
     * first entry names, and that has to be the proc that sent it: the
     * host is given the sender's name whether the array named itself,
     * named another proc, or - as a client before v6.0 sends it - named
     * no proc at all. */
    {
        pmix_proc_t other;

        rc = drive_group_contrib("grput.owncontrib", &pmix_globals.myid, false);
        report("group info naming its sender reaches the host so named",
               PMIX_SUCCESS == rc && group_fired && group_contrib_seen &&
                   PMIX_CHECK_PROCID(&group_contrib, &pmix_globals.myid) &&
                   2 == group_contrib_size);
        report("own contribution parks nothing", nothing_parked());

        PMIX_LOAD_PROCID(&other, GRPUT_NSPACE, 3);
        rc = drive_group_contrib("grput.othercontrib", &other, false);
        report("group info naming another proc reaches the host as the sender's",
               PMIX_SUCCESS == rc && group_fired && group_contrib_seen &&
                   PMIX_CHECK_PROCID(&group_contrib, &pmix_globals.myid) &&
                   2 == group_contrib_size);
        report("renamed contribution parks nothing", nothing_parked());

        rc = drive_group_contrib("grput.barecontrib", NULL, true);
        report("group info naming no proc reaches the host as the sender's",
               PMIX_SUCCESS == rc && group_fired && group_contrib_seen &&
                   PMIX_CHECK_PROCID(&group_contrib, &pmix_globals.myid) &&
                   2 == group_contrib_size);
        report("bare contribution parks nothing", nothing_parked());
    }

    /* --- a participant namespace that registers late --- *
     * check_definition_complete gives up the moment it meets a
     * participant namespace this server has not been told about, and the
     * only thing that ever calls it again is the arrival of another local
     * participant. So once the last local participant has contributed -
     * here, the only one - nothing was left to complete the block: it sat
     * on grp_collectives for the life of the server with every one of
     * those participants blocked in PMIx_Group_construct. Against an
     * unfixed library the first two assertions below pass and the last
     * two fail, which is exactly the hang. */
    rc = drive_group("grput.late", GRPUT_LATE, 1, 1, 1, 1);
    report("a construct naming an unregistered namespace is accepted",
           PMIX_SUCCESS == rc);
    report("it parks rather than reaching the host",
           !group_fired && !nothing_parked());

    rc = register_nspace(GRPUT_LATE);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "late register_nspace failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }
    progress_barrier();
    report("registering that namespace forwards the block", group_fired);
    report("and leaves nothing parked", nothing_parked());

    /* --- two participants, one namespace registering late --- *
     * The expected-local count is computed by walking every tracker on the
     * block, and every non-bootstrap participant hands us the same
     * membership - so once more than one participant has arrived before the
     * definition can be settled, each of them re-counts the whole
     * membership. The block's target becomes (real count x participants),
     * which its own participants can never reach: it sat on
     * grp_collectives for the life of the server with both clients blocked
     * in PMIx_Group_construct. Here two participants name a namespace with
     * two local procs plus one that is not registered yet, so the
     * definition can only be settled by the registration - with both
     * trackers already on the block, which is the state that miscounts. */
    rc = register_nspace_n(GRPUT_TWO, 2);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "register_nspace_n failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }
    /* each participant is a process of its own */
    two0 = other_peer(GRPUT_TWO, 0);
    two1 = other_peer(GRPUT_TWO, 1);
    PMIX_LOAD_PROCID(&twoprocs[0], GRPUT_TWO, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&twoprocs[1], GRPUT_LATE2, PMIX_RANK_WILDCARD);

    rc = drive_group_procs_as("grput.two", twoprocs, 2, false, two0);
    report("first of two participants is accepted", PMIX_SUCCESS == rc);
    rc = drive_group_procs_as("grput.two", twoprocs, 2, false, two1);
    report("second of two participants is accepted", PMIX_SUCCESS == rc);
    report("two callers: what both of them say is said once",
           1 == group_nft && 1 == group_nstatus);
    report("both park while a participant namespace is unknown",
           !group_fired && !nothing_parked());

    rc = register_nspace(GRPUT_LATE2);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "late register_nspace failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }
    progress_barrier();
    /* against an unfixed library nlocal is 4 rather than 2, so the block
     * never reaches its own target and these two fail */
    report("two participants are counted once, not once per participant",
           group_fired);
    report("and the block does not park forever", nothing_parked());

    /* --- a membership that names its namespace twice --- *
     * Two local procs, two participants, and a membership that lists the
     * namespace's wildcard twice. Each proc contributes once whatever
     * the list says, so the block expects two - against an unfixed
     * library it expected one per entry, four, and never fired. */
    PMIX_LOAD_PROCID(&twoprocs[0], GRPUT_TWO, PMIX_RANK_WILDCARD);
    PMIX_LOAD_PROCID(&twoprocs[1], GRPUT_TWO, PMIX_RANK_WILDCARD);
    rc = drive_group_procs_as("grput.dup", twoprocs, 2, false, two0);
    report("first participant of a repeated membership is accepted", PMIX_SUCCESS == rc);
    rc = drive_group_procs_as("grput.dup", twoprocs, 2, false, two1);
    report("second participant of a repeated membership is accepted", PMIX_SUCCESS == rc);
    progress_barrier();
    report("a repeated membership is counted once per proc", group_fired);
    report("and its block does not park forever", nothing_parked());
    /* both of GRPUT_TWO's local procs took part, so the host is given the
     * namespace once, rather than each of its ranks */
    report("every local proc of a namespace is given as PMIX_RANK_LOCAL_PEERS",
           group_part_seen && 1 == group_npart &&
               PMIX_CHECK_NSPACE(group_part[0].nspace, GRPUT_TWO) &&
               PMIX_RANK_LOCAL_PEERS == group_part[0].rank);

    /* --- the participant list itself --- *
     * pmix_server_set_participants() is what every family's upcall uses, so
     * the cases a group block cannot be steered into are driven directly */
    test_set_participants(two0, two1);

    /* --- one member calling twice --- *
     * A block is locally complete when its expected local members are
     * accounted for, and that count used to be the number of calls on the
     * block. A repeat call was discounted only for a member that had lost
     * its connection and come back, so a member that simply called twice
     * stood in for one that had not called. Against an unfixed library
     * both blocks below go to the host on two0's second call. */
    PMIX_LOAD_PROCID(&twoprocs[0], GRPUT_TWO, PMIX_RANK_WILDCARD);
    rc = drive_group_procs_as("grput.repeat", twoprocs, 1, false, two0);
    report("a member's call is accepted", PMIX_SUCCESS == rc && !group_fired);
    rc = drive_group_procs_as("grput.repeat", twoprocs, 1, false, two0);
    report("the same member's second call does not stand in for the other",
           PMIX_SUCCESS == rc && !group_fired);
    rc = drive_group_procs_as("grput.repeat", twoprocs, 1, false, two1);
    report("...which completes it", PMIX_SUCCESS == rc && group_fired);
    report("...and parks nothing", nothing_parked());

    /* the same, with both calls made before the definition can be settled:
     * the repeat is discounted then too, not only once nlocal is known */
    PMIX_LOAD_PROCID(&twoprocs[1], GRPUT_LATE3, PMIX_RANK_WILDCARD);
    rc = drive_group_procs_as("grput.repeat2", twoprocs, 2, false, two0);
    report("a member's call naming an unknown job is accepted",
           PMIX_SUCCESS == rc && !group_fired);
    rc = drive_group_procs_as("grput.repeat2", twoprocs, 2, false, two0);
    report("...and so is its second", PMIX_SUCCESS == rc && !group_fired);
    rc = register_nspace(GRPUT_LATE3);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "late register_nspace failed: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }
    progress_barrier();
    report("settling the definition does not count the repeat call", !group_fired);
    rc = drive_group_procs_as("grput.repeat2", twoprocs, 2, false, two1);
    report("...and the other member completes it", PMIX_SUCCESS == rc && group_fired);
    report("...and parks nothing", nothing_parked());

    /* --- the participants a block was made with --- *
     * A call joins a block of its ID only when it names the same
     * participants as the call that made it - in any order, a proc named
     * twice counting once, and a job's wildcard standing for all of its
     * procs. Another list is refused with PMIX_ERR_BAD_PARAM and the block
     * keeps collecting. Against an unfixed library a call naming another
     * list joined the block, which went to the host with the first
     * caller's list. A job of two procs, both of them here, so a block of
     * it goes to the host once both have called. */
    {
        pmix_proc_t both[3], rboth[2], one[1], wild[1], extra[3];
        pmix_peer_t *m0, *m1;

        rc = register_nspace_sized(GRPUT_MATCH, 2, 2);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "register_nspace_sized failed: %s\n", PMIx_Error_string(rc));
            PMIx_server_finalize();
            return 1;
        }
        /* a list of ranks is counted once its ranks are known */
        PMIX_LOAD_PROCID(&both[0], GRPUT_MATCH, 0);
        (void) PMIx_server_register_client(&both[0], geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_PROCID(&both[0], GRPUT_MATCH, 1);
        (void) PMIx_server_register_client(&both[0], geteuid(), getegid(), NULL, NULL, NULL);
        progress_barrier();
        m0 = other_peer(GRPUT_MATCH, 0);
        m1 = other_peer(GRPUT_MATCH, 1);
        PMIX_LOAD_PROCID(&both[0], GRPUT_MATCH, 0);
        PMIX_LOAD_PROCID(&both[1], GRPUT_MATCH, 1);
        PMIX_LOAD_PROCID(&both[2], GRPUT_MATCH, 0);
        PMIX_LOAD_PROCID(&rboth[0], GRPUT_MATCH, 1);
        PMIX_LOAD_PROCID(&rboth[1], GRPUT_MATCH, 0);
        PMIX_LOAD_PROCID(&one[0], GRPUT_MATCH, 1);
        PMIX_LOAD_PROCID(&wild[0], GRPUT_MATCH, PMIX_RANK_WILDCARD);
        PMIX_LOAD_PROCID(&extra[0], GRPUT_MATCH, 0);
        PMIX_LOAD_PROCID(&extra[1], GRPUT_MATCH, 1);
        PMIX_LOAD_PROCID(&extra[2], GRPUT_NSPACE, 0);

        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.list", both, 2, m0);
        report("a construct naming its participants starts a block",
               PMIX_SUCCESS == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.list", one, 1, m1);
        report("a construct of that ID naming fewer participants is refused",
               PMIX_ERR_BAD_PARAM == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.list", extra, 3, m1);
        report("...as is one naming more",
               PMIX_ERR_BAD_PARAM == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.list", rboth, 2, m1);
        report("...and the same participants in another order complete it",
               PMIX_SUCCESS == rc && group_fired && 2 == group_nprocs);
        report("...and park nothing", nothing_parked());

        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.wild", wild, 1, m0);
        report("a construct naming a job's wildcard starts a block",
               PMIX_SUCCESS == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.wild", one, 1, m1);
        report("a list of only some of that job's procs does not match it",
               PMIX_ERR_BAD_PARAM == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.wild", both, 3, m1);
        report("a list of all of them, one named twice, matches it",
               PMIX_SUCCESS == rc && group_fired);
        report("...and parks nothing", nothing_parked());

        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.wild2", rboth, 2, m0);
        report("a list of all of a job's procs starts a block",
               PMIX_SUCCESS == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.wild2", wild, 1, m1);
        report("...and that job's wildcard matches it",
               PMIX_SUCCESS == rc && group_fired && nothing_parked());

        /* a job's wildcard stands for the ranks the job has, which need
         * not be 0 through its size less one */
        {
            pmix_proc_t hlist[3], hwild[1];
            pmix_peer_t *h0, *h2, *h3;

            rc = register_nspace_holes();
            progress_barrier();
            report("a job with ranks 0, 2 and 3 is registered", PMIX_SUCCESS == rc);
            h0 = other_peer(GRPUT_HOLES, 0);
            h2 = other_peer(GRPUT_HOLES, 2);
            h3 = other_peer(GRPUT_HOLES, 3);
            PMIX_LOAD_PROCID(&hlist[0], GRPUT_HOLES, 0);
            PMIX_LOAD_PROCID(&hlist[1], GRPUT_HOLES, 2);
            PMIX_LOAD_PROCID(&hlist[2], GRPUT_HOLES, 3);
            PMIX_LOAD_PROCID(&hwild[0], GRPUT_HOLES, PMIX_RANK_WILDCARD);
            rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.holes", hwild, 1, h0);
            report("a construct naming that job's wildcard starts a block",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.holes", hlist, 3, h2);
            report("...and a list of its ranks 0, 2 and 3 matches it",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.holes", hwild, 1, h3);
            report("...and rank 3's call completes it",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked());
        }

        /* a destruct of a group this server does not hold runs over the
         * procs it names, so it is held to the same rule */
        rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.dlist", both, 2, m0);
        report("a destruct naming its participants starts a block",
               PMIX_SUCCESS == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.dlist", one, 1, m1);
        report("a destruct of that ID naming other participants is refused",
               PMIX_ERR_BAD_PARAM == rc && !group_fired);
        rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.dlist", wild, 1, m1);
        report("...and one naming the job's wildcard completes it",
               PMIX_SUCCESS == rc && group_fired && PMIX_GROUP_DESTRUCT == group_op);
        report("...and parks nothing", nothing_parked());

        /* one ID is not shared between methods: an "add members" call does
         * not join a block a plain construct made, though it names the
         * same leaders, nor a plain construct one an "add members" call
         * made: to any call but one of its named leaders, that ID is in
         * use. Against an unfixed library the first of these joined the
         * block, and the second joined it with no check at all, since such
         * a block recorded no list */
        {
            pmix_proc_t added[1], strayself[1], straymore[3], selfm0[1], amref[1];
            pmix_peer_t *stray;
            size_t held = 0;

            PMIX_LOAD_PROCID(&added[0], GRPUT_NSPACE, 5);
            rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.method", both, 2, m0);
            report("a plain construct starts a block",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_addmembers("grput.method", both, 2, added, 1, m1);
            report("an add-members construct of that ID is refused",
                   PMIX_ERR_BAD_PARAM == rc && !group_fired);
            rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.method", both, 2, m1);
            report("...and a plain one completes it",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked());

            rc = drive_addmembers("grput.method2", both, 2, added, 1, m0);
            report("an add-members construct starts a block",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.method2", both, 2, m1);
            report("a plain construct of that ID is told the ID is in use",
                   PMIX_ERR_EXISTS == rc && !group_fired);
            rc = drive_addmembers("grput.method2", rboth, 2, added, 1, m1);
            report("...and an add-members one completes it",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked());

            /* what the leaders of one server add is combined: each once,
             * and a job's wildcard in place of its ranks */
            {
                pmix_proc_t add0[4], add1[3];

                PMIX_LOAD_PROCID(&add0[0], GRPUT_NSPACE, 6);
                PMIX_LOAD_PROCID(&add0[1], GRPUT_NSPACE, 5);
                PMIX_LOAD_PROCID(&add0[2], GRPUT_HOLES, 2);
                PMIX_LOAD_PROCID(&add0[3], GRPUT_HOLES, 3);
                PMIX_LOAD_PROCID(&add1[0], GRPUT_HOLES, PMIX_RANK_WILDCARD);
                PMIX_LOAD_PROCID(&add1[1], GRPUT_NSPACE, 7);
                PMIX_LOAD_PROCID(&add1[2], GRPUT_NSPACE, 6);
                rc = drive_addmembers("grput.combine", both, 2, add0, 4, m0);
                report("a leader adds four procs", PMIX_SUCCESS == rc && !group_fired);
                rc = drive_addmembers("grput.combine", rboth, 2, add1, 3, m1);
                report("...another adds three, and the host is given one list",
                       PMIX_SUCCESS == rc && group_fired && 1 == group_naddkeys);
                report("...with each proc once", 4 == group_nadd &&
                       was_added(&add0[0]) && was_added(&add0[1]) &&
                       was_added(&add1[0]) && was_added(&add1[1]));
                report("...and one status", 1 == group_nstatus && nothing_parked());

                addmbrs_wrong = true;
                rc = drive_addmembers("grput.wrong", both, 2, add0, 4, m0);
                addmbrs_wrong = false;
                report("a leader whose added members are not procs is refused",
                       PMIX_ERR_TYPE_MISMATCH == rc && !group_fired && nothing_parked());

                /* an entry never filled in is no reason to refuse anybody */
                addmbrs_nokey = true;
                rc = drive_addmembers("grput.nokey", both, 2, add0, 4, m0);
                report("an info without a key is accepted", PMIX_SUCCESS == rc && !group_fired);
                rc = drive_addmembers("grput.nokey", rboth, 2, add1, 3, m1);
                addmbrs_nokey = false;
                report("...and the construct goes to the host",
                       PMIX_SUCCESS == rc && group_fired && nothing_parked());
            }

            /* A process of another job, not among the leaders, joins that
             * ID's add-members construct neither by naming only itself nor
             * by naming the leaders and itself. Against an unfixed library
             * both joined the block, counted toward its completion, and
             * went to the host as participants */
            stray = other_peer(GRPUT_NSPACE, 0);
            PMIX_LOAD_PROCID(&strayself[0], GRPUT_NSPACE, 0);
            PMIX_LOAD_PROCID(&straymore[0], GRPUT_MATCH, 0);
            PMIX_LOAD_PROCID(&straymore[1], GRPUT_MATCH, 1);
            PMIX_LOAD_PROCID(&straymore[2], GRPUT_NSPACE, 0);
            rc = drive_addmembers("grput.amstray", both, 2, added, 1, m0);
            report("an add-members construct of two leaders starts a block",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_addmembers("grput.amstray", strayself, 1, added, 1, stray);
            report("another job's add-members call naming itself is told the ID is in use",
                   PMIX_ERR_EXISTS == rc && !group_fired);
            rc = drive_addmembers("grput.amstray", straymore, 3, added, 1, stray);
            report("...and so is one naming the leaders and itself",
                   PMIX_ERR_EXISTS == rc && !group_fired);
            rc = drive_addmembers("grput.amstray", rboth, 2, added, 1, m1);
            report("...and the other named leader completes it",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked());

            /* The leaders are compared, not just looked up: a process that
             * calls first, naming the leaders and itself, is not joined by
             * them, and neither is a bootstrap call of that ID. Against an
             * unfixed library the leaders joined the first caller's block
             * and went to the host with it as a participant */
            rc = drive_addmembers("grput.amfirst", straymore, 3, added, 1, stray);
            report("an add-members call naming the leaders and itself starts a block",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_addmembers("grput.amfirst", both, 2, added, 1, m0);
            report("a leader naming other leaders is told the ID is in use",
                   PMIX_ERR_EXISTS == rc && !group_fired);
            rc = drive_addmembers("grput.amfirst", rboth, 2, added, 1, m1);
            report("...and so is the other leader",
                   PMIX_ERR_EXISTS == rc && !group_fired);
            PMIX_LOAD_PROCID(&selfm0[0], GRPUT_MATCH, 0);
            rc = drive_group_procs_as("grput.amfirst", selfm0, 1, true, m0);
            report("...and so is a bootstrap call of that ID",
                   PMIX_ERR_EXISTS == rc && !group_fired);
            rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_GROUP_CONSTRUCT, "grput.amfirst",
                                               NULL, 0, NULL, 0, NULL, NULL);
            progress_barrier();
            report("...and the block goes to the host with the first caller alone",
                   PMIX_OPERATION_SUCCEEDED == rc && group_fired && group_part_seen &&
                       1 == group_npart &&
                       PMIX_CHECK_NSPACE(group_part[0].nspace, GRPUT_NSPACE) &&
                       nothing_parked());

            /* A leader may name the leaders through a group they are in:
             * the group stands for its members, as in the collective
             * method, both when leaders are compared and at the host.
             * Against an unfixed library the second leader was told the ID
             * is in use, and the block never went to the host at all - its
             * completion check looked the group's ID up as a namespace */
            rc = record("grput.amheld", both, 2, &held, NULL);
            report("a group of both leaders is recorded", PMIX_SUCCESS == rc && 2 == held);
            PMIX_LOAD_PROCID(&amref[0], "grput.amheld", PMIX_RANK_WILDCARD);
            rc = drive_addmembers("grput.amgroup", amref, 1, added, 1, m0);
            report("a leader naming the leaders through a group starts a block",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_addmembers("grput.amgroup", rboth, 2, added, 1, m1);
            report("...which a leader naming them outright joins and completes",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked());
            report("...and the host is given the leaders as members", 2 == group_nprocs);
            rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.amheld", NULL, 0, m0);
            report("one leader's destruct of that group waits for the other",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.amheld", NULL, 0, m1);
            report("...whose destruct ends it",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked() &&
                       0 == held_members("grput.amheld"));
            PMIX_RELEASE(stray);
        }

        /* A leader of a bootstrap or "add members" construct names only
         * some of the participants, but it names itself: a bootstrap
         * leader gives its own ID, an "add members" leader the leaders. So
         * it is held to the participant rule like any other caller - only
         * a follower, which names nobody, is exempt. Against an unfixed
         * library a leader naming another process went to the host as
         * that process (openpmix#3850) */
        {
            pmix_proc_t self0[1], grpref[1], added[1];
            size_t held = 0;

            PMIX_LOAD_PROCID(&self0[0], GRPUT_MATCH, 0);
            PMIX_LOAD_PROCID(&added[0], GRPUT_NSPACE, 5);

            rc = drive_group_procs_as("grput.bsother", one, 1, true, m0);
            report("a bootstrap leader naming another process is refused",
                   PMIX_ERR_NOT_A_MEMBER == rc && !group_fired);
            report("...and parks nothing", nothing_parked());
            /* a bootstrap call goes up by itself, and the stub's refusal
             * comes straight back to its caller */
            rc = drive_group_procs_as("grput.bsself", self0, 1, true, m0);
            report("a bootstrap leader naming itself reaches the host",
                   PMIX_ERR_NOT_SUPPORTED == rc && group_fired && nothing_parked());

            rc = drive_addmembers("grput.amother", one, 1, added, 1, m0);
            report("an add-members leader not among the leaders it names is refused",
                   PMIX_ERR_NOT_A_MEMBER == rc && !group_fired);
            report("...and parks nothing", nothing_parked());
            rc = drive_addmembers("grput.amself", both, 2, added, 1, m0);
            report("an add-members leader among the leaders it names is accepted",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_addmembers("grput.amself", both, 2, added, 1, m1);
            report("...and the other leader completes it",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked());

            /* a leader may name itself through a group it belongs to - the
             * procs go to the host as named, so the check expands a copy */
            rc = record("grput.bsheld", both, 2, &held, NULL);
            report("a group of both procs is recorded", PMIX_SUCCESS == rc && 2 == held);
            PMIX_LOAD_PROCID(&grpref[0], "grput.bsheld", PMIX_RANK_WILDCARD);
            rc = drive_group_procs_as("grput.bsgroup", grpref, 1, true, m0);
            report("a bootstrap leader naming a group it is in reaches the host",
                   PMIX_ERR_NOT_SUPPORTED == rc && group_fired && nothing_parked());
            /* both members are local, so the destruct waits for both */
            rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.bsheld", NULL, 0, m0);
            report("one member's destruct of that group waits for the other",
                   PMIX_SUCCESS == rc && !group_fired);
            rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.bsheld", NULL, 0, m1);
            report("...whose destruct ends it",
                   PMIX_SUCCESS == rc && group_fired && nothing_parked() &&
                   0 == held_members("grput.bsheld"));

            /* a follower names nobody, and is still let through */
            rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.bsfollow", NULL, 0, m0);
            report("a follower naming nobody reaches the host",
                   PMIX_ERR_NOT_SUPPORTED == rc && group_fired && nothing_parked());
        }

        PMIX_RELEASE(m0);
        PMIX_RELEASE(m1);
    }

    /* --- one group per ID --- *
     * A group's ID is its own until it is destructed. The same membership
     * reported again - in another order, as an invited group is sorted and
     * a construct is not - is the same formation, and changes nothing;
     * another membership is refused and the record kept. Against an
     * unfixed library the second membership replaced the first. */
    {
        pmix_proc_t mine[2], rev[2], theirs[1], me1[1], others[2];
        pmix_peer_t *outsider;
        size_t held = 0;
        bool kept = false;

        /* members of a namespace the server knows, so a request naming them
         * reaches the host rather than waiting on a registration; the
         * server's own peer asks, and counts as a participant */
        PMIX_LOAD_PROCID(&mine[0], GRPUT_NSPACE, 0);
        PMIX_LOAD_PROCID(&mine[1], GRPUT_NSPACE, 1);
        memcpy(&rev[0], &mine[1], sizeof(pmix_proc_t));
        memcpy(&rev[1], &mine[0], sizeof(pmix_proc_t));
        PMIX_LOAD_PROCID(&theirs[0], GRPUT_NSPACE, 5);
        memcpy(&me1[0], &mine[0], sizeof(pmix_proc_t));

        rc = record("grput.held", mine, 2, &held, NULL);
        report("a group is recorded", PMIX_SUCCESS == rc && 2 == held);
        rc = record("grput.held", rev, 2, &held, NULL);
        report("the same membership again, in another order, changes nothing",
               PMIX_SUCCESS == rc && 2 == held);
        rc = record("grput.held", theirs, 1, NULL, NULL);
        report("another membership under a held ID is refused",
               PMIX_ERR_EXISTS == rc);
        held = held_with("grput.held", &mine[0], &kept);
        report("...and the group that holds it is kept", 2 == held && kept);

        /* the screen at the request: the host never sees it */
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.held", mine, 2, NULL);
        report("a construct of a held ID is refused", PMIX_ERR_EXISTS == rc);
        report("...before it reaches the host", !group_fired);
        report("...and parks nothing", nothing_parked());

        /* a destruct of it runs over the record - two members - though it
         * names the server alone */
        rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.held", me1, 1, NULL);
        report("a member's destruct naming a subset reaches the host",
               PMIX_SUCCESS == rc && group_fired && PMIX_GROUP_DESTRUCT == group_op);
        report("...with the recorded membership, not the procs it named",
               2 == group_nprocs);
        report("...and ends the group", nothing_parked() && 0 == held_members("grput.held"));

        /* a client not in a held group may not end it, though it names
         * itself - against an unfixed library its own list was all that was
         * checked, and the reply dropped the record */
        PMIX_LOAD_PROCID(&others[0], GRPUT_NSPACE, 1);
        PMIX_LOAD_PROCID(&others[1], GRPUT_NSPACE, 2);
        rc = record("grput.theirs", others, 2, &held, NULL);
        report("another group is recorded", PMIX_SUCCESS == rc && 2 == held);
        outsider = other_peer(GRPUT_NSPACE, 7);
        PMIX_LOAD_PROCID(&me1[0], GRPUT_NSPACE, 7);
        rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.theirs", me1, 1, outsider);
        report("a destruct by a process not in a held group is refused",
               PMIX_ERR_NOT_A_MEMBER == rc && !group_fired);
        report("...and the group is kept", 2 == held_members("grput.theirs"));
        rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.theirs", NULL, 0, outsider);
        report("...as it is when it names no procs", PMIX_ERR_NOT_A_MEMBER == rc &&
               !group_fired && 2 == held_members("grput.theirs"));
        PMIX_RELEASE(outsider);
        /* the record's own end, for the cases after this one */
        rc = drive_op(PMIX_GROUP_DESTRUCT, "grput.theirs", NULL, 0, NULL);
        report("its member's destruct ends it", PMIX_SUCCESS == rc &&
               nothing_parked() && 0 == held_members("grput.theirs"));
    }

    /* --- an ID that names a job --- *
     * A group and a job must not answer to one name: a construct under the
     * namespace of a job the server knows is refused before the host sees
     * it - one the host registered, or the server's own. One known only
     * from a dmodex reply's data is not the server's to judge, and goes to
     * the host as before. */
    {
        pmix_proc_t mine[1];

        PMIX_LOAD_PROCID(&mine[0], GRPUT_NSPACE, 0);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, GRPUT_NSPACE, mine, 1, NULL);
        report("a construct under a registered job's namespace is refused",
               PMIX_ERR_EXISTS == rc);
        report("...before it reaches the host", !group_fired);
        report("...and parks nothing", nothing_parked());
        rc = drive_op(PMIX_GROUP_CONSTRUCT, pmix_globals.myid.nspace, mine, 1, NULL);
        report("a construct under the server's own namespace is refused",
               PMIX_ERR_EXISTS == rc && !group_fired && nothing_parked());

        add_bare_nspace("grput.remote");
        group_accept = true;
        nheld = 0;
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.remote", mine, 1, NULL);
        report("a construct under a namespace known only from remote data reaches the host",
               PMIX_SUCCESS == rc && group_fired && 1 == nheld);
        if (1 == nheld) {
            held_cbfunc[0](PMIX_ERROR, NULL, 0, held_cbdata[0], NULL, NULL);
            progress_barrier();
            report("...and, failed by the host, parks nothing", nothing_parked());
        }
        group_accept = false;
        nheld = 0;
    }

    /* --- a construct the host completes over an ID recorded meanwhile --- *
     * The screen runs at the request; a group can still be recorded under
     * the ID before the host answers - by an invited group's announcement,
     * say, which the host should have refused. Its answer must not replace
     * that group. */
    group_accept = true;
    nheld = 0;
    {
        pmix_proc_t mine[1], others[2];
        pmix_info_t *ans;
        pmix_data_array_t darray;
        size_t held = 0;
        bool kept = false;

        PMIX_LOAD_PROCID(&mine[0], GRPUT_NSPACE, 0);
        PMIX_LOAD_PROCID(&others[0], GRPUT_NSPACE, 1);
        PMIX_LOAD_PROCID(&others[1], GRPUT_NSPACE, 2);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.race", mine, 1, NULL);
        report("a construct of a free ID reaches the host",
               PMIX_SUCCESS == rc && group_fired && 1 == nheld);
        rc = record("grput.race", others, 2, &held, NULL);
        report("a group is recorded under the ID meanwhile", PMIX_SUCCESS == rc);
        if (1 == nheld) {
            PMIX_INFO_CREATE(ans, 1);
            PMIX_DATA_ARRAY_CONSTRUCT(&darray, 1, PMIX_PROC);
            memcpy(darray.array, mine, sizeof(pmix_proc_t));
            PMIX_INFO_LOAD(&ans[0], PMIX_GROUP_MEMBERSHIP, &darray, PMIX_DATA_ARRAY);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            held_cbfunc[0](PMIX_SUCCESS, ans, 1, held_cbdata[0], NULL, NULL);
            progress_barrier();
            held = held_with("grput.race", &others[0], &kept);
            report("the host's answer does not replace it", 2 == held && kept);
            report("...and the construct parks nothing", nothing_parked());
            PMIX_INFO_FREE(ans, 1);
        }
    }
    group_accept = false;
    nheld = 0;

    /* --- two bootstrap blocks the host accepts separately --- *
     * A bootstrap participant gets a block of its own, so two of them on
     * one node put two blocks carrying the same group id on
     * grp_collectives, and each is handed to the host separately. The
     * completion sweep answers every block with that id - it has to, since
     * a host that treats them as one operation answers only one of them -
     * but it also freed them, including blocks whose own completion had not
     * arrived yet. The host then completed on a freed block: grpcbfunc
     * writes through it and _grpcbfunc strdup's its id. Against an unfixed
     * library the second completion below takes the process down. */
    group_accept = true;
    nheld = 0;
    /* measured against a baseline rather than against zero, so an earlier
     * case that stranded a block reports itself once rather than making
     * every case after it look broken too */
    progress_barrier();
    baseline = pmix_list_get_size(&pmix_server_globals.grp_collectives);
    PMIX_LOAD_PROCID(&bootproc, GRPUT_NSPACE, 0);
    rc = drive_group_procs("grput.boot", &bootproc, 1, true);
    report("first bootstrap participant is accepted", PMIX_SUCCESS == rc);
    rc = drive_group_procs("grput.boot", &bootproc, 1, true);
    report("second bootstrap participant is accepted", PMIX_SUCCESS == rc);
    report("the host was given both blocks", 2 == nheld);
    report("both blocks are parked with the host",
           baseline + 2 == pmix_list_get_size(&pmix_server_globals.grp_collectives));

    if (2 == nheld) {
        /* the first completion answers both participants and must leave the
         * second block alive for the completion it is still owed */
        held_cbfunc[0](PMIX_SUCCESS, NULL, 0, held_cbdata[0], NULL, NULL);
        progress_barrier();
        report("one completion clears both blocks off the list",
               baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
        /* and this one must not run on freed memory */
        held_cbfunc[1](PMIX_SUCCESS, NULL, 0, held_cbdata[1], NULL, NULL);
        progress_barrier();
        report("the second completion is absorbed safely",
               baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
    }
    group_accept = false;

    /* --- expiring a construct still collecting --- *
     * PMIx_server_collective_expire hands a block to the host before every
     * local member has called, as though it had timed out: the host gets
     * PMIX_ERR_TIMEOUT as the local status and the members that had called.
     * A member calling afterwards missed the deadline and is answered that,
     * not added; the block can be expired once; and there is nothing to
     * expire for an ID nobody has called. */
    group_accept = true;
    nheld = 0;
    progress_barrier();
    baseline = pmix_list_get_size(&pmix_server_globals.grp_collectives);
    PMIX_LOAD_PROCID(&twoprocs[0], GRPUT_TWO, PMIX_RANK_WILDCARD);
    rc = drive_group_procs_as("grput.expire", twoprocs, 1, false, two0);
    report("one of two members' construct is accepted, and waits for the other",
           PMIX_SUCCESS == rc && !group_fired);
    rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_GROUP_CONSTRUCT, "grput.expire", NULL, 0,
                                       NULL, 0, NULL, NULL);
    progress_barrier();
    report("expiring it hands it to the host", PMIX_OPERATION_SUCCEEDED == rc && group_fired);
    report("...as timed out", PMIX_ERR_TIMEOUT == group_local_status);
    report("...naming the one member that had called",
           group_part_seen && 1 == group_npart &&
               PMIX_CHECK_NSPACE(group_part[0].nspace, GRPUT_TWO) && 0 == group_part[0].rank);
    rc = drive_group_procs_as("grput.expire", twoprocs, 1, false, two1);
    report("a member calling after that is answered PMIX_ERR_TIMEOUT", PMIX_ERR_TIMEOUT == rc);
    rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_GROUP_CONSTRUCT, "grput.expire", NULL, 0,
                                       NULL, 0, NULL, NULL);
    report("a construct already with the host is not expired again", PMIX_ERR_NOT_FOUND == rc);
    if (1 == nheld) {
        held_cbfunc[0](PMIX_ERR_TIMEOUT, NULL, 0, held_cbdata[0], NULL, NULL);
        progress_barrier();
        report("the host's completion clears it",
               baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
    } else {
        report("the host was handed the expired construct once", false);
    }
    group_accept = false;
    rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_GROUP_CONSTRUCT, "grput.nobody", NULL, 0,
                                       NULL, 0, NULL, NULL);
    report("there is nothing to expire for an ID nobody has called", PMIX_ERR_NOT_FOUND == rc);
    rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_FENCE, NULL, twoprocs, 1, NULL, 0, NULL,
                                       NULL);
    report("...nor for a fence nobody has called", PMIX_ERR_NOT_FOUND == rc);
    rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_FENCE, NULL, NULL, 0, NULL, 0, NULL, NULL);
    report("a fence must be named by its procs", PMIX_ERR_BAD_PARAM == rc);
    rc = PMIx_server_collective_expire(PMIX_COLLECTIVE_GROUP_DESTRUCT, NULL, NULL, 0, NULL, 0,
                                       NULL, NULL);
    report("...and a group by its ID", PMIX_ERR_BAD_PARAM == rc);

    /* --- a follower's block is its own --- *
     * A follower names no procs and a bootstrap participant names only
     * itself, so each gets a block of its own, handed to the host at once
     * with no participant check: the host matches them up. A construct
     * that lists its participants used to find such a block by ID, join it
     * with no check at all - the block lists nobody - and stop there, since
     * the block was already with the host. The construct then never reached
     * the host, and its participants were answered with the follower's
     * result. Without the change the construct below never reaches the
     * host. */
    group_accept = true;
    nheld = 0;
    progress_barrier();
    baseline = pmix_list_get_size(&pmix_server_globals.grp_collectives);
    {
        pmix_peer_t *other = other_peer(GRPUT_NSPACE, 9);
        pmix_proc_t mine[1];

        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.solo", NULL, 0, other);
        report("another caller's follower construct goes to the host",
               PMIX_SUCCESS == rc && group_fired && 1 == nheld);
        PMIX_LOAD_PROCID(&mine[0], GRPUT_NSPACE, 0);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.solo", mine, 1, NULL);
        report("a construct of the same ID does not join the follower's block",
               PMIX_SUCCESS == rc && group_fired && 2 == nheld);
        report("...and both blocks are with the host",
               baseline + 2 == pmix_list_get_size(&pmix_server_globals.grp_collectives));
        if (2 == nheld) {
            held_cbfunc[0](PMIX_SUCCESS, NULL, 0, held_cbdata[0], NULL, NULL);
            progress_barrier();
            held_cbfunc[1](PMIX_SUCCESS, NULL, 0, held_cbdata[1], NULL, NULL);
            progress_barrier();
        } else if (1 == nheld) {
            held_cbfunc[0](PMIX_SUCCESS, NULL, 0, held_cbdata[0], NULL, NULL);
            progress_barrier();
        }
        report("their completions leave nothing parked",
               baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
        PMIX_RELEASE(other);
    }

    /* --- a follower's completion answers only blocks the host holds --- *
     * The completion sweep answers every block sharing the ID, so that a
     * host answering several up-calls with one completion still reaches
     * every participant. It also reached a block still collecting its
     * local participants - one the host had never seen - and answered and
     * freed it with the follower's result. Against an unfixed library the
     * collecting block is gone after the follower's completion. */
    nheld = 0;
    progress_barrier();
    baseline = pmix_list_get_size(&pmix_server_globals.grp_collectives);
    {
        pmix_peer_t *other = other_peer(GRPUT_NSPACE, 9);
        pmix_proc_t two[1];

        PMIX_LOAD_PROCID(&two[0], GRPUT_TWO, PMIX_RANK_WILDCARD);
        rc = drive_group_procs_as("grput.sweep", two, 1, false, two0);
        report("the first of two local participants waits for the second",
               PMIX_SUCCESS == rc && !group_fired &&
                   baseline + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives));
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.sweep", NULL, 0, other);
        report("a follower of the same ID goes to the host",
               PMIX_SUCCESS == rc && group_fired && 1 == nheld);
        if (1 == nheld) {
            held_cbfunc[0](PMIX_SUCCESS, NULL, 0, held_cbdata[0], NULL, NULL);
            progress_barrier();
        }
        report("the follower's completion leaves the collecting block alone",
               baseline + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives));
        rc = drive_group_procs_as("grput.sweep", two, 1, false, two1);
        report("the second local participant sends the block to the host",
               PMIX_SUCCESS == rc && group_fired && 2 == nheld);
        if (2 == nheld) {
            held_cbfunc[1](PMIX_SUCCESS, NULL, 0, held_cbdata[1], NULL, NULL);
            progress_barrier();
        }
        report("and its completion leaves nothing parked",
               baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
        PMIX_RELEASE(other);
    }

    /* --- no local timer on a block the host holds --- *
     * PMIX_TIMEOUT bounds the wait for the local participants, so its timer
     * belongs to a block still collecting them. A call joining a block
     * already with the host armed one anyway, and when it fired it sent the
     * host a cancel for the ID and completed the block itself - freeing it
     * while the host still held it. Without the change the timer below
     * cancels the construct with the host. */
    nheld = 0;
    progress_barrier();
    baseline = pmix_list_get_size(&pmix_server_globals.grp_collectives);
    {
        pmix_proc_t mine[1];

        PMIX_LOAD_PROCID(&mine[0], GRPUT_NSPACE, 0);
        rc = drive_op(PMIX_GROUP_CONSTRUCT, "grput.tmo", mine, 1, NULL);
        report("a construct goes to the host", PMIX_SUCCESS == rc && 1 == nheld);
        rc = drive_group_tmo("grput.tmo", mine, 1, 1);
        report("a later call with a timeout joins the block the host holds",
               PMIX_SUCCESS == rc && !group_fired);
        sleep(2);
        progress_barrier();
        report("its timeout does not cancel the construct with the host",
               PMIX_GROUP_CANCEL != group_op && 1 == nheld);
        report("...nor take the block from the host",
               baseline + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives));
        if (baseline + 1 == pmix_list_get_size(&pmix_server_globals.grp_collectives) &&
            1 <= nheld) {
            held_cbfunc[0](PMIX_SUCCESS, NULL, 0, held_cbdata[0], NULL, NULL);
            progress_barrier();
        }
        report("the host's completion answers it and leaves nothing parked",
               baseline == pmix_list_get_size(&pmix_server_globals.grp_collectives));
    }
    group_accept = false;
    nheld = 0;

    test_returning_member();
    test_ended_job();
    test_callers_gone();
    test_dropped_room();

    if (NULL != two0) {
        PMIX_RELEASE(two0);
    }
    if (NULL != two1) {
        PMIX_RELEASE(two1);
    }
    if (NULL != group_id) {
        free(group_id);
        group_id = NULL;
    }
    PMIx_server_finalize();

    fprintf(stdout, "server_group: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
