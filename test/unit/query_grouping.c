/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * What the host is asked when part of a query cannot be answered here.
 *
 * PMIx_Query_info answers what it can from the local datastore and hands
 * the rest to the host's query upcall. The keys of one query that are
 * left over stay together in one query, carrying that query's
 * qualifiers, so the host sees the question as the caller put it rather
 * than once per key. Keys from different queries stay in different
 * queries, since each carries its own qualifiers.
 *
 * The caller gets the results as the Standard lays them out: one
 * PMIX_QUERY_RESULTS per query, in query order, each starting with the
 * query's PMIX_QUERY_QUALIFIERS and holding the answers to its keys -
 * those found here and those from the host alike. That holds whether the
 * host answers per query or flat, one entry per key.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KEY_A "qgrp.a"
#define KEY_B "qgrp.b"
#define KEY_C "qgrp.c"
#define QUAL  "qgrp.qual"

static int npass = 0, nfail = 0;

static void report(const char *what, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        npass++;
    } else {
        nfail++;
    }
}

/* what the host was asked */
static size_t seen_nqueries = 0;
static char **seen_keys[4] = {NULL};
static size_t seen_nqual[4] = {0};
static char *seen_qual[4] = {NULL};
/* how the host answers: one PMIX_QUERY_RESULTS per query, or flat */
static bool answer_per_query = false;

static pmix_status_t myquery(pmix_proc_t *proct, pmix_query_t *queries, size_t nqueries,
                             pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t *info;
    size_t n, m, ninfo = 0;
    uint32_t v = 1;
    PMIX_HIDE_UNUSED_PARAMS(proct);

    seen_nqueries = nqueries;
    for (n = 0; n < nqueries; n++) {
        ninfo += PMIx_Argv_count(queries[n].keys);
        if (n < 4) {
            seen_keys[n] = PMIx_Argv_copy(queries[n].keys);
            seen_nqual[n] = queries[n].nqual;
            for (m = 0; m < queries[n].nqual; m++) {
                if (PMIX_CHECK_KEY(&queries[n].qualifiers[m], QUAL) &&
                    PMIX_STRING == queries[n].qualifiers[m].value.type) {
                    seen_qual[n] = strdup(queries[n].qualifiers[m].value.data.string);
                }
            }
        }
    }
    /* answer each key, so the caller gets everything it asked */
    if (answer_per_query) {
        PMIX_INFO_CREATE(info, nqueries);
        for (n = 0; n < nqueries; n++) {
            pmix_data_array_t darray;
            pmix_info_t *iptr;
            PMIX_DATA_ARRAY_CONSTRUCT(&darray, PMIx_Argv_count(queries[n].keys), PMIX_INFO);
            iptr = (pmix_info_t *) darray.array;
            for (m = 0; NULL != queries[n].keys[m]; m++) {
                PMIX_INFO_LOAD(&iptr[m], queries[n].keys[m], &v, PMIX_UINT32);
            }
            PMIX_INFO_LOAD(&info[n], PMIX_QUERY_RESULTS, &darray, PMIX_DATA_ARRAY);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
        }
        ninfo = nqueries;
    } else {
        PMIX_INFO_CREATE(info, ninfo);
        ninfo = 0;
        for (n = 0; n < nqueries; n++) {
            for (m = 0; NULL != queries[n].keys[m]; m++) {
                PMIX_INFO_LOAD(&info[ninfo], queries[n].keys[m], &v, PMIX_UINT32);
                ninfo++;
            }
        }
    }
    cbfunc(PMIX_SUCCESS, info, ninfo, cbdata, NULL, NULL);
    PMIX_INFO_FREE(info, ninfo);
    return PMIX_SUCCESS;
}

static pmix_server_module_t mymodule = {
    .query = myquery
};

static bool keys_are(size_t n, const char *k0, const char *k1)
{
    if (NULL == seen_keys[n]) {
        return false;
    }
    if (NULL == k1) {
        return 1 == PMIx_Argv_count(seen_keys[n]) && 0 == strcmp(k0, seen_keys[n][0]);
    }
    return 2 == PMIx_Argv_count(seen_keys[n]) && 0 == strcmp(k0, seen_keys[n][0]) &&
           0 == strcmp(k1, seen_keys[n][1]);
}

static bool has_key(pmix_info_t *results, size_t nresults, const char *key)
{
    for (size_t n = 0; n < nresults; n++) {
        if (PMIX_CHECK_KEY(&results[n], key)) {
            return true;
        }
    }
    return false;
}

/* the results array of query n, or NULL if it is not laid out as the
 * Standard says */
static pmix_info_t *query_results(pmix_info_t *results, size_t nresults, size_t n,
                                  size_t *nres)
{
    if (NULL == results || n >= nresults ||
        !PMIX_CHECK_KEY(&results[n], PMIX_QUERY_RESULTS) ||
        PMIX_DATA_ARRAY != results[n].value.type ||
        NULL == results[n].value.data.darray ||
        PMIX_INFO != results[n].value.data.darray->type) {
        return NULL;
    }
    *nres = results[n].value.data.darray->size;
    return (pmix_info_t *) results[n].value.data.darray->array;
}

/* does a results array start with the echo of the one qualifier QUAL=val? */
static bool echoes(pmix_info_t *res, size_t nres, const char *val)
{
    pmix_info_t *q;

    if (NULL == res || 0 == nres || !PMIX_CHECK_KEY(&res[0], PMIX_QUERY_QUALIFIERS) ||
        PMIX_DATA_ARRAY != res[0].value.type || NULL == res[0].value.data.darray ||
        PMIX_INFO != res[0].value.data.darray->type ||
        1 != res[0].value.data.darray->size) {
        return false;
    }
    q = (pmix_info_t *) res[0].value.data.darray->array;
    return PMIX_CHECK_KEY(&q[0], QUAL) && PMIX_STRING == q[0].value.type &&
           0 == strcmp(val, q[0].value.data.string);
}

static void run(const char *how)
{
    pmix_query_t *q;
    pmix_info_t *results = NULL, *res;
    size_t nresults = 0, nres = 0, n;
    pmix_status_t rc;

    fprintf(stdout, "--- the host answers %s\n", how);
    seen_nqueries = 0;
    for (n = 0; n < 4; n++) {
        PMIx_Argv_free(seen_keys[n]);
        seen_keys[n] = NULL;
        seen_nqual[n] = 0;
        free(seen_qual[n]);
        seen_qual[n] = NULL;
    }

    /* query 0: one key answered here, between two the host must answer,
     *          with a qualifier;
     * query 1: one key for the host, with a different qualifier */
    PMIX_QUERY_CREATE(q, 2);
    PMIx_Argv_append_nosize(&q[0].keys, KEY_A);
    PMIx_Argv_append_nosize(&q[0].keys, PMIX_QUERY_STABLE_ABI_VERSION);
    PMIx_Argv_append_nosize(&q[0].keys, KEY_B);
    q[0].nqual = 1;
    PMIX_INFO_CREATE(q[0].qualifiers, 1);
    PMIX_INFO_LOAD(&q[0].qualifiers[0], QUAL, "first", PMIX_STRING);
    PMIx_Argv_append_nosize(&q[1].keys, KEY_C);
    q[1].nqual = 1;
    PMIX_INFO_CREATE(q[1].qualifiers, 1);
    PMIX_INFO_LOAD(&q[1].qualifiers[0], QUAL, "second", PMIX_STRING);

    rc = PMIx_Query_info(q, 2, &results, &nresults);
    report("the query succeeds", PMIX_SUCCESS == rc);
    report("the host is asked two queries, not one per key", 2 == seen_nqueries);
    report("the first holds both of its unanswered keys, in order",
           keys_are(0, KEY_A, KEY_B));
    report("and its own qualifier",
           1 == seen_nqual[0] && NULL != seen_qual[0] && 0 == strcmp("first", seen_qual[0]));
    report("the second holds its key", keys_are(1, KEY_C, NULL));
    report("and its own qualifier",
           1 == seen_nqual[1] && NULL != seen_qual[1] && 0 == strcmp("second", seen_qual[1]));
    report("the caller gets one PMIX_QUERY_RESULTS per query", 2 == nresults);
    res = query_results(results, nresults, 0, &nres);
    report("the first starts with its qualifier", echoes(res, nres, "first"));
    report("and holds the answers to its three keys, found here or by the host",
           NULL != res && 4 == nres && has_key(res, nres, KEY_A) && has_key(res, nres, KEY_B) &&
           has_key(res, nres, PMIX_QUERY_STABLE_ABI_VERSION));
    res = query_results(results, nresults, 1, &nres);
    report("the second starts with its qualifier", echoes(res, nres, "second"));
    report("and holds the answer to its key",
           NULL != res && 2 == nres && has_key(res, nres, KEY_C));

    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_QUERY_FREE(q, 2);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    size_t n;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    setvbuf(stdout, NULL, _IOLBF, 0);
    fprintf(stdout, "=== a query's unresolved keys reach the host together ===\n");
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    answer_per_query = false;
    run("flat, one entry per key");
    answer_per_query = true;
    run("one PMIX_QUERY_RESULTS per query");

    for (n = 0; n < 4; n++) {
        PMIx_Argv_free(seen_keys[n]);
        free(seen_qual[n]);
    }

    PMIx_server_finalize();
    fprintf(stdout, "\n=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail && 0 < npass) ? 0 : 1;
}
