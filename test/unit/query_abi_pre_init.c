/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * The Standard ABI versions can be queried before initialization.
 *
 * PMIX_QUERY_STABLE_ABI_VERSION and PMIX_QUERY_PROVISIONAL_ABI_VERSION
 * are answered from the library itself, and the Standard lets a program
 * ask for them through the blocking PMIx_Query_info before it calls any
 * init routine, so it can decide how to initialize. This holds that:
 *
 *   - a call made only of those keys succeeds before init and returns
 *     one result per key, in order, carrying the versions this library
 *     was built to report;
 *   - a call that adds any other key still fails with PMIX_ERR_INIT, and
 *     returns no results;
 *   - so does an empty call.
 *
 * Nothing here calls an init routine.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int npass = 0, nfail = 0;

static void report(const char *what, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        ++npass;
    } else {
        ++nfail;
    }
}

static bool holds(const pmix_info_t *info, const char *key, const char *val)
{
    return PMIX_CHECK_KEY(info, key) && PMIX_STRING == info->value.type &&
           NULL != info->value.data.string && 0 == strcmp(info->value.data.string, val);
}

/* the answer to one query: a PMIX_QUERY_RESULTS of size entries */
static pmix_info_t *answer(const pmix_info_t *info, size_t size)
{
    if (!PMIX_CHECK_KEY(info, PMIX_QUERY_RESULTS) || PMIX_DATA_ARRAY != info->value.type ||
        NULL == info->value.data.darray || PMIX_INFO != info->value.data.darray->type ||
        size != info->value.data.darray->size) {
        return NULL;
    }
    return (pmix_info_t *) info->value.data.darray->array;
}

int main(void)
{
    pmix_query_t *query;
    pmix_info_t *info, *ans;
    size_t ninfo;
    pmix_status_t rc;

    fprintf(stdout, "Standard ABI versions queried before initialization\n");

    /* the two keys, in two queries, the provisional one first */
    PMIX_QUERY_CREATE(query, 2);
    PMIx_Argv_append_nosize(&query[0].keys, PMIX_QUERY_PROVISIONAL_ABI_VERSION);
    PMIx_Argv_append_nosize(&query[1].keys, PMIX_QUERY_STABLE_ABI_VERSION);
    info = NULL;
    ninfo = 0;
    rc = PMIx_Query_info(query, 2, &info, &ninfo);
    report("the two ABI keys are answered before init", PMIX_SUCCESS == rc);
    report("the results of each query, in the order asked",
           2 == ninfo && NULL != info && NULL != (ans = answer(&info[0], 1)) &&
           holds(&ans[0], PMIX_QUERY_PROVISIONAL_ABI_VERSION, PMIX_STD_ABI_PROVISIONAL_VERSION) &&
           NULL != (ans = answer(&info[1], 1)) &&
           holds(&ans[0], PMIX_QUERY_STABLE_ABI_VERSION, PMIX_STD_ABI_STABLE_VERSION));
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    PMIX_QUERY_FREE(query, 2);

    /* both keys in one query */
    PMIX_QUERY_CREATE(query, 1);
    PMIx_Argv_append_nosize(&query[0].keys, PMIX_QUERY_STABLE_ABI_VERSION);
    PMIx_Argv_append_nosize(&query[0].keys, PMIX_QUERY_PROVISIONAL_ABI_VERSION);
    info = NULL;
    ninfo = 0;
    rc = PMIx_Query_info(query, 1, &info, &ninfo);
    report("both keys in one query are answered",
           PMIX_SUCCESS == rc && 1 == ninfo && NULL != info &&
           NULL != (ans = answer(&info[0], 2)) &&
           holds(&ans[0], PMIX_QUERY_STABLE_ABI_VERSION, PMIX_STD_ABI_STABLE_VERSION) &&
           holds(&ans[1], PMIX_QUERY_PROVISIONAL_ABI_VERSION, PMIX_STD_ABI_PROVISIONAL_VERSION));
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    PMIX_QUERY_FREE(query, 1);

    /* any other key needs an initialized library */
    PMIX_QUERY_CREATE(query, 2);
    PMIx_Argv_append_nosize(&query[0].keys, PMIX_QUERY_STABLE_ABI_VERSION);
    PMIx_Argv_append_nosize(&query[1].keys, PMIX_QUERY_NAMESPACES);
    info = NULL;
    ninfo = 0;
    rc = PMIx_Query_info(query, 2, &info, &ninfo);
    report("a call that adds another key fails with PMIX_ERR_INIT",
           PMIX_ERR_INIT == rc && NULL == info && 0 == ninfo);
    PMIX_QUERY_FREE(query, 2);

    /* a query with no keys is not made only of ABI keys */
    PMIX_QUERY_CREATE(query, 1);
    info = NULL;
    ninfo = 0;
    rc = PMIx_Query_info(query, 1, &info, &ninfo);
    report("a query with no keys fails with PMIX_ERR_INIT",
           PMIX_ERR_INIT == rc && NULL == info && 0 == ninfo);
    PMIX_QUERY_FREE(query, 1);

    fprintf(stdout, "%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? EXIT_SUCCESS : EXIT_FAILURE;
}
