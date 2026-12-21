/*
 * Copyright (c) 2004-2010 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2011 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2006-2013 Los Alamos National Security, LLC.
 *                         All rights reserved.
 * Copyright (c) 2009-2012 Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2023-2024 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

/*
 * Unit tests for "one datastore per namespace":
 *
 *   - PMIX_GDS_PEER_MODULE() is the peer's namespace's module.
 *   - PMIX_REQ_CMD records the datastore the client's job data went out
 *     in. A client is answered once: a second request is refused, and is
 *     not counted as a delivery.
 *   - PMIX_GDS_FALLBACK_CMD: a client that could not use the datastore
 *     its job data went out in reports hash. The server switches the
 *     namespace to hash while no client is using the namespace's
 *     datastore, and answers with the job data in the new format; once a
 *     client is, it refuses, and the namespace keeps its module. A
 *     module the server does not have is refused too, and so is a report
 *     from a client not yet sent its job data, or a second report.
 *   - Any other command from a client whose job data is in the
 *     namespace's datastore puts it in use. One from a client whose job
 *     data went out before the namespace switched closes the client's
 *     connection, and is not answered. An abort is let through.
 *
 * The connect-time half - a client that does not offer its namespace's
 * datastore is refused - is in ptl_base_connection_hdlr.c's choose() and
 * accept_client(), reached only through a real handshake.
 */

#include "src/include/pmix_config.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "src/class/pmix_list.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/gds.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/ptl/ptl_types.h"
#include "src/server/pmix_server_ops.h"

#define FBNS "gds-fb-ut"

static int failures = 0;

static void check(const char *what, int ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        ++failures;
    }
}

static pmix_server_module_t mymodule = {0};

/* a datastore of the server's that is not hash: the namespace's module
 * before a client switches it. Never called - only compared */
static pmix_gds_base_module_t other = {.name = "unit-other"};

/* what the server answered a command with */
typedef enum {
    NO_ANSWER,
    JOB_DATA,
    OTHER_ANSWER
} answer_t;

static pmix_status_t register_job(void)
{
    pmix_info_t info[3];
    pmix_nspace_t ns;
    char *nodelist = NULL, *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = 2;
    pmix_status_t rc;

    nodelist = strdup(pmix_globals.hostname);
    PMIx_generate_regex(nodelist, &noderegex);
    PMIx_generate_ppn("0,1", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, FBNS);
    rc = PMIx_server_register_nspace(ns, 2, info, 3, NULL, NULL);
    /* and its clients, as the host registers them before starting them */
    for (pmix_rank_t r = 0; r < 2 && (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
         r++) {
        pmix_proc_t proc;

        PMIX_LOAD_PROCID(&proc, FBNS, r);
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, NULL, NULL);
    }
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    free(nodelist);
    free(noderegex);
    free(ppnregex);
    return rc;
}

static pmix_namespace_t *find_job(void)
{
    pmix_namespace_t *nptr;

    PMIX_LIST_FOREACH (nptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(nptr->nspace, FBNS)) {
            return nptr;
        }
    }
    return NULL;
}

/* The client of "rank", connected: its namespace has the wire format
 * its connection would have given it */
static pmix_peer_t *client_of(pmix_namespace_t *nptr, pmix_rank_t rank)
{
    pmix_peer_t *peer;
    pmix_rank_info_t *rinfo, *found = NULL;

    PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {
        if (rank == rinfo->pname.rank) {
            found = rinfo;
            break;
        }
    }
    if (NULL == found) {
        return NULL;
    }
    peer = PMIX_NEW(pmix_peer_t);
    if (NULL == peer) {
        return NULL;
    }
    nptr->compat.bfrops = pmix_globals.mypeer->nptr->compat.bfrops;
    nptr->compat.type = pmix_globals.mypeer->nptr->compat.type;
    nptr->compat.psec = pmix_globals.mypeer->nptr->compat.psec;
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    PMIX_RETAIN(found);
    peer->info = found;
    peer->proc_type.type = PMIX_PROC_CLIENT;
    peer->sd = -1;
    return peer;
}

/* Send "cmd" from "peer" - with "modname" after it if given, as
 * PMIX_GDS_FALLBACK_CMD carries. Any other command goes with no body,
 * which its handler answers with an error. Says what was answered */
static answer_t send_cmd(pmix_peer_t *peer, pmix_cmd_t cmd, const char *modname)
{
    pmix_buffer_t *buf;
    pmix_ptl_hdr_t hdr;
    pmix_ptl_send_t *snd;
    char *name = (char *) modname, *nspace = NULL;
    int32_t cnt = 1;
    pmix_status_t rc;
    answer_t ans = OTHER_ANSWER;

    buf = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, peer, buf, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS == rc && NULL != name) {
        PMIX_BFROPS_PACK(rc, peer, buf, &name, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return NO_ANSWER;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.tag = PMIX_PTL_TAG_DYNAMIC + 7;
    pmix_server_message_handler(peer, &hdr, buf, NULL);
    PMIX_RELEASE(buf);

    snd = (pmix_ptl_send_t *) peer->send_msg;
    peer->send_msg = NULL;
    /* taken off the queue by hand, so out of its counts too */
    peer->queued_bytes = 0;
    peer->queued_fd_msgs = 0;
    if (NULL == snd || NULL == snd->data) {
        return NO_ANSWER;
    }
    /* the job data opens with the namespace; a refusal is a status. The
     * buffer may also be gds/hash's cache of the job data, which the next
     * client is given a copy of from where it is read to - so it is read
     * and then put back as it was */
    {
        char *mark = snd->data->unpack_ptr;

        PMIX_BFROPS_UNPACK(rc, peer, snd->data, &nspace, &cnt, PMIX_STRING);
        snd->data->unpack_ptr = mark;
    }
    if (PMIX_SUCCESS == rc && NULL != nspace && PMIX_CHECK_NSPACE(nspace, FBNS)) {
        ans = JOB_DATA;
    }
    free(nspace);
    PMIX_RELEASE(snd);
    return ans;
}

/* The namespace on "mod", with no client using it yet, and both
 * clients sent their job data in it and neither yet reporting another */
static void reset(pmix_namespace_t *nptr, pmix_gds_base_module_t *mod,
                  pmix_peer_t *a, pmix_peer_t *b)
{
    nptr->compat.gds = mod;
    nptr->gds_in_use = false;
    a->jobdata_gds = mod;
    b->jobdata_gds = mod;
    a->jobdata_fallback = false;
    b->jobdata_fallback = false;
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_namespace_t *nptr;
    pmix_gds_base_module_t *hash;
    pmix_peer_t *a = NULL, *b = NULL, *third = NULL, *again = NULL;
    size_t ndelivered;
    pmix_info_t ginfo;
    int sv[2];
    char c;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    if (PMIX_SUCCESS != (rc = PMIx_server_init(&mymodule, NULL, 0))) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    fprintf(stdout, "=== one datastore per namespace ===\n\n");

    PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, "hash", PMIX_STRING);
    hash = pmix_gds_base_assign_module(&ginfo, 1);
    PMIX_INFO_DESTRUCT(&ginfo);
    check("the server has gds/hash", NULL != hash && 0 == strcmp(hash->name, "hash"));

    rc = register_job();
    nptr = find_job();
    check("the job is registered", PMIX_SUCCESS == rc && NULL != nptr);
    if (NULL == hash || NULL == nptr) {
        goto done;
    }
    a = client_of(nptr, 0);
    b = client_of(nptr, 1);
    if (NULL == a || NULL == b) {
        check("two client peers", false);
        goto done;
    }

    nptr->compat.gds = &other;
    check("a peer's module is its namespace's", &other == PMIX_GDS_PEER_MODULE(a));

    /* the job-data request records the datastore it went out in */
    nptr->compat.gds = hash;
    check("a job-data request gets the job data", JOB_DATA == send_cmd(a, PMIX_REQ_CMD, NULL));
    check("...and records its datastore", hash == a->jobdata_gds);
    check("...which does not put it in use", !nptr->gds_in_use);

    /* every client fails: the first switches, the rest agree */
    reset(nptr, &other, a, b);
    check("the first client to report hash switches its namespace, and gets its job data",
          JOB_DATA == send_cmd(a, PMIX_GDS_FALLBACK_CMD, "hash"));
    check("...the namespace is on hash now", hash == nptr->compat.gds);
    check("...and so is the peer", hash == PMIX_GDS_PEER_MODULE(a));
    check("...whose job data is recorded as hash", hash == a->jobdata_gds);
    check("the next client to report hash gets its job data",
          JOB_DATA == send_cmd(b, PMIX_GDS_FALLBACK_CMD, "hash"));
    check("...and the namespace keeps hash", hash == nptr->compat.gds);
    check("a client with hash job data is answered", OTHER_ANSWER == send_cmd(a, PMIX_QUERY_CMD, NULL));
    check("...and puts hash in use", nptr->gds_in_use);
    /* another client, sent its job data before the switch */
    third = client_of(nptr, 1);
    if (NULL == third) {
        check("a third client peer", false);
        goto done;
    }
    third->jobdata_gds = &other;
    check("a client reporting the namespace's datastore once it is in use gets its job data",
          JOB_DATA == send_cmd(third, PMIX_GDS_FALLBACK_CMD, "hash"));

    /* each is answered with the whole of the job data, so each comes once */
    check("a client reporting a datastore a second time is refused",
          OTHER_ANSWER == send_cmd(third, PMIX_GDS_FALLBACK_CMD, "hash"));
    third->jobdata_gds = NULL;
    third->jobdata_fallback = false;
    check("a client reporting a datastore before it was sent job data is refused",
          OTHER_ANSWER == send_cmd(third, PMIX_GDS_FALLBACK_CMD, "hash"));
    ndelivered = nptr->ndelivered;
    check("a client's job-data request gets the job data",
          JOB_DATA == send_cmd(third, PMIX_REQ_CMD, NULL));
    check("...and is counted as one delivery", ndelivered + 1 == nptr->ndelivered);
    check("a second job-data request from it is refused",
          OTHER_ANSWER == send_cmd(third, PMIX_REQ_CMD, NULL));
    check("...and is not counted", ndelivered + 1 == nptr->ndelivered);
    /* rank 0 again, as a process that connects again - a new peer for a
     * rank already counted */
    again = client_of(nptr, 0);
    if (NULL == again) {
        check("a peer connecting again", false);
        goto done;
    }
    check("a rank connecting again gets the job data",
          JOB_DATA == send_cmd(again, PMIX_REQ_CMD, NULL));
    check("...and is not counted again", ndelivered + 1 == nptr->ndelivered);

    /* gds/hash keeps the packed job data until every local rank has had
     * it, counted the same way: a rank connecting again does not bring
     * that closer. From the start - no rank delivered, nothing packed */
    {
        pmix_rank_info_t *rinfo;
        pmix_peer_t *p[3] = {NULL, NULL, NULL};
        pmix_rank_t ranks[3] = {0, 0, 1};

        PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {
            rinfo->jobdata_counted = false;
        }
        nptr->ndelivered = 0;
        if (NULL != nptr->jobbkt) {
            PMIX_RELEASE(nptr->jobbkt);
            nptr->jobbkt = NULL;
        }
        nptr->compat.gds = hash;
        for (int i = 0; i < 3; i++) {
            p[i] = client_of(nptr, ranks[i]);
        }
        if (NULL == p[0] || NULL == p[1] || NULL == p[2]) {
            check("three peers for the packed-copy case", false);
        } else {
            check("the first rank's job data is packed",
                  JOB_DATA == send_cmd(p[0], PMIX_REQ_CMD, NULL));
            check("...and kept for the rank still to come", NULL != nptr->jobbkt);
            check("that rank connecting again gets the job data",
                  JOB_DATA == send_cmd(p[1], PMIX_REQ_CMD, NULL));
            check("...and the packed copy is still kept", NULL != nptr->jobbkt);
            check("the last rank gets the job data",
                  JOB_DATA == send_cmd(p[2], PMIX_REQ_CMD, NULL));
            check("...and the packed copy is dropped",
                  NULL == nptr->jobbkt && 2 == nptr->ndelivered);
        }
        for (int i = 0; i < 3; i++) {
            if (NULL != p[i]) {
                PMIX_RELEASE(p[i]);
            }
        }
    }

    /* a client is using the namespace's datastore: a switch is refused */
    reset(nptr, &other, a, b);
    check("a client with job data in the namespace's datastore is answered",
          OTHER_ANSWER == send_cmd(a, PMIX_QUERY_CMD, NULL));
    check("...and puts it in use", nptr->gds_in_use);
    check("a client reporting hash once another uses the namespace's datastore is refused",
          OTHER_ANSWER == send_cmd(b, PMIX_GDS_FALLBACK_CMD, "hash"));
    check("...and the namespace keeps its module", &other == nptr->compat.gds);
    check("...and the client's record is unchanged", &other == b->jobdata_gds);

    /* a client with no job data yet does not put the datastore in use */
    reset(nptr, &other, a, b);
    a->jobdata_gds = NULL;
    check("a client with no job data is answered", OTHER_ANSWER == send_cmd(a, PMIX_QUERY_CMD, NULL));
    check("...and does not put the datastore in use", !nptr->gds_in_use);

    /* a module the server does not have */
    reset(nptr, &other, a, b);
    check("a module the server does not have is refused",
          OTHER_ANSWER == send_cmd(a, PMIX_GDS_FALLBACK_CMD, "no-such-gds-module"));
    check("...and the namespace keeps its module", &other == nptr->compat.gds);

    /* one client switches before the other, which got its job data in
     * the old datastore, sends anything */
    reset(nptr, &other, a, b);
    check("a client reporting hash before another sends a command switches the namespace",
          JOB_DATA == send_cmd(b, PMIX_GDS_FALLBACK_CMD, "hash"));
    check("...to hash", hash == nptr->compat.gds);
    check("a client with job data from before the switch may still abort",
          OTHER_ANSWER == send_cmd(a, PMIX_ABORT_CMD, NULL));
    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        check("a socket pair", false);
        goto done;
    }
    /* neither end may wait: a read of one left open fails at once */
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
    fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL, 0) | O_NONBLOCK);
    a->sd = sv[0];
    /* a reply queued to a peer with a socket starts its send event, which
     * this peer has none of: say it is running, so that a reply - which
     * there should not be - stays queued for send_cmd() to find */
    a->send_ev_active = true;
    check("any other command from it is not answered",
          NO_ANSWER == send_cmd(a, PMIX_QUERY_CMD, NULL));
    check("...the client sees its connection close", 0 == read(sv[1], &c, 1));
    check("...and so does the server's end, which handles it as the client's loss",
          0 == read(sv[0], &c, 1));
    check("...and hash is not put in use", !nptr->gds_in_use);
    a->sd = -1;
    a->send_ev_active = false;
    close(sv[0]);
    close(sv[1]);

    nptr->compat.gds = hash;

done:
    if (NULL != a) {
        PMIX_RELEASE(a);
    }
    if (NULL != b) {
        PMIX_RELEASE(b);
    }
    if (NULL != third) {
        PMIX_RELEASE(third);
    }
    if (NULL != again) {
        PMIX_RELEASE(again);
    }
    fprintf(stdout, "\nResults: %d failed\n", failures);
    if (PMIX_SUCCESS != (rc = PMIx_server_finalize())) {
        fprintf(stderr, "PMIx_server_finalize failed: %s\n", PMIx_Error_string(rc));
    }
    return (0 == failures) ? 0 : 1;
}
