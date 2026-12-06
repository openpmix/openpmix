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
 * Copyright (c) 2011      Oak Ridge National Labs.  All rights reserved.
 * Copyright (c) 2013-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Mellanox Technologies, Inc.  All rights reserved.
 * Copyright (c) 2019      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022      ParTec AG.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */

#define _GNU_SOURCE
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "examples.h"
#include <pmix.h>

/* fetch a uint32 job-level value */
static pmix_status_t get_u32(const pmix_proc_t *proc, const char *key, uint32_t *out)
{
    pmix_value_t *val = NULL;
    pmix_status_t rc;

    rc = PMIx_Get(proc, key, NULL, 0, &val);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Value_get_number(val, out, PMIX_UINT32);
        PMIX_VALUE_RELEASE(val);
    }
    return rc;
}

int main(int argc, char **argv)
{
    pmix_proc_t myproc;
    pmix_status_t rc;
    pmix_value_t *val = NULL;
    pmix_proc_t proc;
    char *me = NULL;
    uint32_t jsize = 0, nnodes = 0, napps = 0, mynode = 0;
    int exit_code = 1;

    EXAMPLES_HIDE_UNUSED_PARAMS(argc, argv);

    if (PMIX_SUCCESS != (rc = PMIx_Init(&myproc, NULL, 0))) {
        me = PMIx_Proc_string(&myproc);
        if (PMIX_ERR_UNREACH == rc) {
            fprintf(stderr, "%s: Cannot operate as singleton\n", me);
        } else {
            fprintf(stderr, "%s: PMIx_Init failed: %s\n", me, PMIx_Error_string(rc));
        }
        free(me);
        exit(1);
    }
    /* our identity is fixed, so cache its string form and reuse it - the
     * string returned by PMIx_Proc_string is allocated and must be freed */
    me = PMIx_Proc_string(&myproc);
    fprintf(stderr, "%s: Running\n", me);

    // get our rank
    PMIX_LOAD_PROCID(&proc, myproc.nspace, PMIX_RANK_INVALID);
    rc = PMIx_Get(&proc, PMIX_RANK, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "%s: Get rank failed - %s\n", me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    if (val->data.rank != myproc.rank) {
        fprintf(stderr, "%s: Get rank returned wrong rank - %u instead of %u\n",
                me, val->data.rank, myproc.rank);
        fflush(stderr);
        goto done;
    }
    fprintf(stderr, "%s: Rank return correct\n", me);
    PMIX_VALUE_RELEASE(val);

    /* The checks below know where each rank is, because the job has a
     * fixed shape: two processes, one on each of two nodes and one in
     * each of two apps - e.g. "prterun --map-by node -n 1 client4 : -n 1
     * client4" across two nodes. Rank N is then on node N and in app N.
     * Say so, rather than report the values of any other shape wrong. */
    PMIX_LOAD_PROCID(&proc, myproc.nspace, PMIX_RANK_WILDCARD);
    if (PMIX_SUCCESS != (rc = get_u32(&proc, PMIX_JOB_SIZE, &jsize)) ||
        PMIX_SUCCESS != (rc = get_u32(&proc, PMIX_NUM_NODES, &nnodes)) ||
        PMIX_SUCCESS != (rc = get_u32(&proc, PMIX_JOB_NUM_APPS, &napps))) {
        fprintf(stderr, "%s: Get job shape failed - %s\n", me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    if (2 != jsize || 2 != nnodes || 2 != napps) {
        if (0 == myproc.rank) {
            fprintf(stderr, "%s: client4 requires 2 processes, one on each of 2 nodes and "
                    "one in each of 2 apps - this job has %u on %u node(s) in %u app(s)\n",
                    me, jsize, nnodes, napps);
            fflush(stderr);
        }
        goto done;
    }

    // get our node ID
    rc = PMIx_Get(&myproc, PMIX_NODEID, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "%s: Get my nodeID failed - %s\n", me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    // rank=0 is on node 0, rank=1 on node 1
    if (val->data.uint32 != myproc.rank) {
        fprintf(stderr, "%s: Get my nodeID returned wrong value - %u instead of %u\n",
                me, val->data.uint32, myproc.rank);
        fflush(stderr);
        goto done;
    }
    fprintf(stderr, "%s: NodeID return correct\n", me);
    mynode = val->data.uint32;
    PMIX_VALUE_RELEASE(val);

    // get our node ID with rank=WILDCARD - a node-level key asked of the
    // wildcard rank is about our own node
    PMIX_LOAD_PROCID(&proc, myproc.nspace, PMIX_RANK_WILDCARD);
    rc = PMIx_Get(&proc, PMIX_NODEID, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "%s: Get my nodeID with WILDCARD rank failed - %s\n",
                me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    if (val->data.uint32 != mynode) {
        fprintf(stderr, "%s: Get my nodeID with WILDCARD rank returned %u instead of %u\n",
                me, val->data.uint32, mynode);
        fflush(stderr);
        goto done;
    }
    fprintf(stderr, "%s: NodeID with WILDCARD rank return correct\n", me);
    PMIX_VALUE_RELEASE(val);

    // get our peer's nodeID
    if (0 == myproc.rank) {
        proc.rank = 1;
    } else {
        proc.rank = 0;
    }
    rc = PMIx_Get(&proc, PMIX_NODEID, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "%s: Get peer's nodeID failed - %s\n", me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    // rank=0 is on node 0, rank=1 on node 1
    if (val->data.uint32 != proc.rank) {
        fprintf(stderr, "%s: Get peer's nodeID returned wrong value - %u instead of %u\n",
                me, val->data.uint32, proc.rank);
        fflush(stderr);
        goto done;
    }
    fprintf(stderr, "%s: Peer's NodeID return correct\n", me);
    PMIX_VALUE_RELEASE(val);

    // get our appnum
    rc = PMIx_Get(&myproc, PMIX_APPNUM, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "%s: Get my appnum failed - %s\n", me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    // rank=0 is on node 0, rank=1 on node 1
    if (val->data.uint32 != myproc.rank) {
        fprintf(stderr, "%s: Get my appnum returned wrong value - %u instead of %u\n",
                me, val->data.uint32, myproc.rank);
        fflush(stderr);
        goto done;
    }
    fprintf(stderr, "%s: Appnum return correct\n", me);
    PMIX_VALUE_RELEASE(val);

    // get our appnum with rank=WILDCARD - asked of our own namespace's
    // wildcard rank, it is about our own app, as the nodeID is
    PMIX_LOAD_PROCID(&proc, myproc.nspace, PMIX_RANK_WILDCARD);
    rc = PMIx_Get(&proc, PMIX_APPNUM, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "%s: Get my appnum with WILDCARD rank failed - %s\n",
                me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    if (val->data.uint32 != myproc.rank) {
        fprintf(stderr, "%s: Get my appnum with WILDCARD rank returned %u instead of %u\n",
                me, val->data.uint32, myproc.rank);
        fflush(stderr);
        goto done;
    }
    fprintf(stderr, "%s: Appnum with WILDCARD rank return correct\n", me);
    PMIX_VALUE_RELEASE(val);

    // get peer's appnum
    if (0 == myproc.rank) {
        proc.rank = 1;
    } else {
        proc.rank = 0;
    }
    rc = PMIx_Get(&proc, PMIX_APPNUM, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "%s: Get peer's appnum failed - %s\n", me, PMIx_Error_string(rc));
        fflush(stderr);
        goto done;
    }
    // rank=0 is in appnum 0, rank=1 is in appnum 1
    if (val->data.uint32 != proc.rank) {
        fprintf(stderr, "%s: Get peer's appnum returned wrong value - %u instead of %u\n",
                me, val->data.uint32, proc.rank);
        fflush(stderr);
        goto done;
    }
    fprintf(stderr, "%s: Peer's Appnum return correct\n", me);
    PMIX_VALUE_RELEASE(val);
    /* every failure above jumps past this */
    exit_code = 0;

done:
    /* release the value from whichever Get we bailed out on (the
     * success paths already released and NULLed it) */
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }
    free(me);
    /* finalize us */
    rc = PMIx_Finalize(NULL, 0);
    if (PMIX_SUCCESS != rc) {
        exit_code = 1;
    }
    fflush(stderr);
    return exit_code;
}
