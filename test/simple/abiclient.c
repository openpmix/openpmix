/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* An application as one is built against an earlier release and then run
 * on this release's library: the cross-version CI compiles this file
 * against an older PMIx's installed headers and library, points the
 * loader at this release's libpmix, and starts it under this release's
 * simptest.
 *
 * So it includes nothing but <pmix.h> - not pmix_config.h, nor anything
 * else internal - and uses only calls and macros every release since v3.2
 * provides: init, the job size, a few puts, commit, a fence that collects
 * the data, a get of every peer's values, and finalize. Macros a release
 * may lack are used where its header defines them; with the v4.0 - v4.1.2
 * headers several of them compile into calls to library functions, which
 * this release still exports for exactly this program.
 *
 * Exits non-zero on the first failure, which simptest reports. */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pmix.h>

#define ABI_STR_KEY   "abi.str"
#define ABI_U32_KEY   "abi.u32"
#define ABI_LOCAL_KEY "abi.local"

static pmix_proc_t myproc;

static int fail(const char *what, pmix_status_t rc)
{
    fprintf(stderr, "abiclient %s:%u: %s failed: %s\n", myproc.nspace, (unsigned) myproc.rank,
            what, PMIx_Error_string(rc));
    return 1;
}

static uint32_t u32_for(pmix_rank_t rank)
{
    return 7u * (uint32_t) rank + 1u;
}

/* fetch one of a peer's values and check its type and contents */
static int check_peer(pmix_rank_t rank)
{
    pmix_proc_t peer;
    pmix_value_t *val = NULL;
    pmix_status_t rc;
    char expect[64];
    int bad = 0;

    PMIX_PROC_LOAD(&peer, myproc.nspace, rank);
    snprintf(expect, sizeof(expect), "abi-%u", (unsigned) rank);

    rc = PMIx_Get(&peer, ABI_STR_KEY, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        return fail("get of a peer's string", rc);
    }
    if (PMIX_STRING != val->type || NULL == val->data.string ||
        0 != strcmp(val->data.string, expect)) {
        fprintf(stderr, "abiclient %s:%u: rank %u's string is wrong\n", myproc.nspace,
                (unsigned) myproc.rank, (unsigned) rank);
        bad = 1;
    }
#ifdef PMIX_VALUE_UNLOAD
    if (0 == bad) {
        /* the same string taken out of the value as an application would */
        void *data = NULL;
        size_t sz = 0;
        PMIX_VALUE_UNLOAD(rc, val, &data, &sz);
        if (PMIX_SUCCESS != rc || NULL == data || 0 != strcmp((char *) data, expect)) {
            fprintf(stderr, "abiclient %s:%u: unloading rank %u's string failed\n",
                    myproc.nspace, (unsigned) myproc.rank, (unsigned) rank);
            bad = 1;
        }
        free(data);
    }
#endif
    PMIX_VALUE_RELEASE(val);
    if (bad) {
        return 1;
    }

    val = NULL;
    rc = PMIx_Get(&peer, ABI_U32_KEY, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        return fail("get of a peer's uint32", rc);
    }
    if (PMIX_UINT32 != val->type || u32_for(rank) != val->data.uint32) {
        fprintf(stderr, "abiclient %s:%u: rank %u's uint32 is wrong\n", myproc.nspace,
                (unsigned) myproc.rank, (unsigned) rank);
        bad = 1;
    }
    PMIX_VALUE_RELEASE(val);
    if (bad) {
        return 1;
    }

    /* simptest runs every rank on one node, so a local value is visible */
    val = NULL;
    rc = PMIx_Get(&peer, ABI_LOCAL_KEY, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        return fail("get of a peer's local value", rc);
    }
    if (PMIX_INT != val->type || (int) rank != val->data.integer) {
        fprintf(stderr, "abiclient %s:%u: rank %u's local value is wrong\n", myproc.nspace,
                (unsigned) myproc.rank, (unsigned) rank);
        bad = 1;
    }
    PMIX_VALUE_RELEASE(val);
    return bad;
}

int main(int argc, char **argv)
{
    pmix_proc_t wildcard;
    pmix_value_t value, *val = NULL;
    pmix_info_t *info = NULL;
    size_t ninfo = 0;
    pmix_status_t rc;
    uint32_t size, u32, n;
    char str[64];
    int local, bad = 0;
    bool collect = true;

    (void) argc;
    (void) argv;
    memset(&myproc, 0, sizeof(myproc));

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        return fail("PMIx_Init", rc);
    }

    PMIX_PROC_LOAD(&wildcard, myproc.nspace, PMIX_RANK_WILDCARD);
    rc = PMIx_Get(&wildcard, PMIX_JOB_SIZE, NULL, 0, &val);
    if (PMIX_SUCCESS != rc) {
        bad = fail("get of the job size", rc);
        goto done;
    }
    if (PMIX_UINT32 != val->type || 0 == val->data.uint32) {
        fprintf(stderr, "abiclient %s:%u: the job size is not a positive uint32\n",
                myproc.nspace, (unsigned) myproc.rank);
        PMIX_VALUE_RELEASE(val);
        bad = 1;
        goto done;
    }
    size = val->data.uint32;
    PMIX_VALUE_RELEASE(val);

    /* a few values of different types and scopes */
    snprintf(str, sizeof(str), "abi-%u", (unsigned) myproc.rank);
    PMIX_VALUE_LOAD(&value, str, PMIX_STRING);
    rc = PMIx_Put(PMIX_GLOBAL, ABI_STR_KEY, &value);
    PMIX_VALUE_DESTRUCT(&value);
    if (PMIX_SUCCESS != rc) {
        bad = fail("put of a string", rc);
        goto done;
    }
    u32 = u32_for(myproc.rank);
    PMIX_VALUE_LOAD(&value, &u32, PMIX_UINT32);
    rc = PMIx_Put(PMIX_GLOBAL, ABI_U32_KEY, &value);
    PMIX_VALUE_DESTRUCT(&value);
    if (PMIX_SUCCESS != rc) {
        bad = fail("put of a uint32", rc);
        goto done;
    }
    local = (int) myproc.rank;
    PMIX_VALUE_LOAD(&value, &local, PMIX_INT);
    rc = PMIx_Put(PMIX_LOCAL, ABI_LOCAL_KEY, &value);
    PMIX_VALUE_DESTRUCT(&value);
    if (PMIX_SUCCESS != rc) {
        bad = fail("put of a local value", rc);
        goto done;
    }

    rc = PMIx_Commit();
    if (PMIX_SUCCESS != rc) {
        bad = fail("PMIx_Commit", rc);
        goto done;
    }

    /* the fence's directive, through an info list where the header has one */
#ifdef PMIX_INFO_LIST_START
    {
        void *list;
        pmix_data_array_t darray;

        PMIX_INFO_LIST_START(list);
        PMIX_INFO_LIST_ADD(rc, list, PMIX_COLLECT_DATA, &collect, PMIX_BOOL);
        if (PMIX_SUCCESS != rc) {
            PMIX_INFO_LIST_RELEASE(list);
            bad = fail("adding to an info list", rc);
            goto done;
        }
        PMIX_INFO_LIST_CONVERT(rc, list, &darray);
        PMIX_INFO_LIST_RELEASE(list);
        if (PMIX_SUCCESS != rc) {
            bad = fail("converting an info list", rc);
            goto done;
        }
        info = (pmix_info_t *) darray.array;
        ninfo = darray.size;
    }
#else
    PMIX_INFO_CREATE(info, 1);
    ninfo = 1;
    PMIX_INFO_LOAD(&info[0], PMIX_COLLECT_DATA, &collect, PMIX_BOOL);
#endif
    rc = PMIx_Fence(&wildcard, 1, info, ninfo);
    PMIX_INFO_FREE(info, ninfo);
    if (PMIX_SUCCESS != rc) {
        bad = fail("PMIx_Fence", rc);
        goto done;
    }

    for (n = 0; n < size; n++) {
        if (0 != check_peer((pmix_rank_t) n)) {
            bad = 1;
            break;
        }
    }

done:
    rc = PMIx_Finalize(NULL, 0);
    if (PMIX_SUCCESS != rc) {
        bad = fail("PMIx_Finalize", rc);
    }
    if (0 == bad) {
        fprintf(stderr, "abiclient %s:%u: OK\n", myproc.nspace, (unsigned) myproc.rank);
    }
    return bad;
}
